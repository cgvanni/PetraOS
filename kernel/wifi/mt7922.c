/* mt7922.c -- MediaTek MT7922 / MT7921 (Connac2) PCIe Wi-Fi driver (2.4 GHz & 5 GHz).
 *
 * Supports PCIe MediaTek Connac2 adapters including AMD RZ616 / MT7922
 * (14c3:0616, 14c3:7922, 0e8d:7922) and MT7921/MT7920 siblings
 * (14c3:7961, 14c3:0608, 14c3:7920).
 *
 * Implements WifiOps (wifi.h): WFDMA0 32-bit DMA rings, ROM patch and WM RAM
 * firmware boot, NIC capability & CLC setup, hardware scan, BSS/STA/WTBL
 * contexts, hardware CCMP offload (with software fallback), and 802.11 TX/RX.
 * All 802.11 STA state machine and WPA2-PSK logic lives in wifi_core.c.
 *
 * Hardware register layout, WFDMA0 init, and Connac2 MCU sequences cross-checked
 * against the ISC-licensed mt76 driver (Linux v6.12).
 */
#include "wifi.h"
#include "mt7922_reg.h"
#include "disk.h"
#include "file32.h"

#define MT_FW_DIR         "C:\\PetraOS\\firmware\\mediatek"
#define MT_MAX_FW_BYTES   (4u << 20)
#define MT_RING_BUF_SZ    4096u
#define MT_MCU_RESP_MAX   4096u
#define MT_FW_SCATTER_MAX 4096u

#define MT_TX_DATA_NDESC   256u
#define MT_TX_FWDL_NDESC   64u
#define MT_TX_MCU_NDESC    64u
#define MT_RX_MCU_NDESC    16u
#define MT_RX_MCU_WA_NDESC 64u
#define MT_RX_DATA_NDESC   256u
#define MT_NUM_TOKENS      128u

#define MT_FILTER_FCSFAIL   MT_BIT(2)
#define MT_FILTER_CONTROL   MT_BIT(5)
#define MT_FILTER_OTHER_BSS MT_BIT(6)
#define MT_FILTER_ENABLE    MT_BIT(31)

typedef struct MtDmaBuf {
    u8 *cpu;
    u64 pa;
    u64 pages;
    u32 size;
} MtDmaBuf;

typedef struct MtRing {
    u32 reg_base;
    u32 ndesc;
    u32 head;
    u32 tail;
    u32 queued;
    int rx_dropping; /* true while discarding remaining segments of multi-buf RX */
    MtDmaBuf desc_dma;
    MtDmaBuf *slots; /* array of ndesc single-page 32-bit DMA buffers (NULL for tx_data) */
} MtRing;

typedef struct MtSoftc {
    WifiDev wdev;
    PciDev pci;
    volatile u8 *mmio;
    u64 mmio_size;
    int msix;
    int irq_vec;

    u16 chip_id;
    u8 chip_rev;
    u32 irq_mask;
    volatile int stopping;
    volatile int quiesced;
    volatile int hw_err;

    char patch_name[64];
    char ram_name[64];
    char fw_ver[32];

    /* WFDMA0 rings */
    MtRing tx_data;
    MtRing tx_fwdl;
    MtRing tx_mcu;
    MtRing rx_mcu;
    MtRing rx_mcu_wa;
    MtRing rx_data;

    /* Pre-allocated 32-bit DMA buffers for in-flight TX data frames (TXD+TXP+802.11) */
    MtDmaBuf tok_buf[MT_NUM_TOKENS];
    u64 tok_ts[MT_NUM_TOKENS];
    u8 tok_used[MT_NUM_TOKENS];
    u32 tok_in_flight;

    /* Synchronous MCU command state (serialized by mcu_mtx) */
    KMutex mcu_mtx;
    u8 mcu_seq;
    volatile u8 mcu_wait_seq;
    volatile int mcu_waiting;
    volatile int mcu_resp_ready;
    u32 mcu_resp_len;
    u8 mcu_resp_buf[MT_MCU_RESP_MAX];

    /* Hardware capabilities */
    u8 antenna_mask;
    u8 has_2ghz;
    u8 has_5ghz;
    u8 has_6ghz;
    u64 chip_cap;

    /* Active connection / scan state */
    int fw_running;
    int dev_active;
    int bss_active;
    int sta_active;
    u8 scan_seq;
    u8 cur_chan;
    u8 cur_band;
    u8 cur_bssid[ETH_ALEN];
    u8 slottime;

    /* Diagnostics */
    u64 irqs;
    u64 rx_frames;
    u64 tx_frames;
    u64 tx_completions;
    u64 mcu_events;
    u64 fw_asserts;
    u32 tx_err_log_cnt;
} MtSoftc;

static MtSoftc *s_mt;

/* ----------------------------------------------------------- Fixed MMIO map & L1 remap */

typedef struct MtRegMap {
    u32 phys;
    u32 maps;
    u32 size;
} MtRegMap;

static const MtRegMap k_fixed_map[] = {
    {0x820D0000u, 0x30000u, 0x10000u},            /* WF_LMAC_TOP (WF_WTBLON) */
    {MT_WF_MIB_BASE(0), 0x24800u, 0x00800u},      /* WF_LMAC_TOP BN0 (WF_MIB) */
    {MT_WF_TMAC_BASE(0), 0x21000u, 0x00400u},     /* WF_LMAC_TOP BN0 (WF_TMAC) */
    {MT_WF_DMA_BASE(0), 0x21E00u, 0x00200u},      /* WF_LMAC_TOP BN0 (WF_DMA) */
    {0x820EB000u, 0x24200u, 0x00400u},            /* WF_LMAC_TOP BN0 (WF_LPON) */
    {MT_WF_AGG_BASE(0), 0x20800u, 0x00400u},      /* WF_LMAC_TOP BN0 (WF_AGG) */
    {MT_WF_ARB_BASE(0), 0x20C00u, 0x00400u},      /* WF_LMAC_TOP BN0 (WF_ARB) */
    {MT_WF_RMAC_BASE(0), 0x21400u, 0x00800u},     /* WF_LMAC_TOP BN0 (WF_RMAC) */
    {0x00400000u, 0x80000u, 0x10000u},            /* WF_MCU_SYSRAM */
    {0x00410000u, 0x90000u, 0x10000u},            /* WF_MCU_SYSRAM (config) */
    {0x40000000u, 0x70000u, 0x10000u},            /* WF_UMAC_SYSRAM */
    {0x54000000u, 0x02000u, 0x01000u},            /* WFDMA PCIE0 MCU DMA0 */
    {0x55000000u, 0x03000u, 0x01000u},            /* WFDMA PCIE0 MCU DMA1 */
    {0x58000000u, 0x06000u, 0x01000u},            /* WFDMA PCIE1 MCU DMA0 */
    {0x59000000u, 0x07000u, 0x01000u},            /* WFDMA PCIE1 MCU DMA1 */
    {0x7C000000u, 0xF0000u, 0x10000u},            /* CONN_INFRA */
    {0x7C020000u, 0xD0000u, 0x10000u},            /* CONN_INFRA, WFDMA */
    {0x7C060000u, 0xE0000u, 0x10000u},            /* CONN_INFRA, conn_host_csr_top */
    {0x80020000u, 0xB0000u, 0x10000u},            /* WF_TOP_MISC_OFF */
    {0x81020000u, 0xC0000u, 0x10000u},            /* WF_TOP_MISC_ON */
    {0x820C0000u, 0x08000u, 0x04000u},            /* WF_UMAC_TOP (PLE) */
    {0x820C8000u, 0x0C000u, 0x02000u},            /* WF_UMAC_TOP (PSE) */
    {0x820CC000u, 0x0E000u, 0x01000u},            /* WF_UMAC_TOP (PP) */
    {MT_MDP_DCR0, 0x0F000u, 0x01000u},            /* WF_MDP_TOP */
    {0x74030000u, MT_PCIE_MAC_BASE, 0x10000u},    /* PCIE_MAC_IREG */
    {0x820CE000u, 0x21C00u, 0x00200u},            /* WF_LMAC_TOP (WF_SEC) */
    {0x820CF000u, 0x22000u, 0x01000u},            /* WF_LMAC_TOP (WF_PF) */
    {0x820E0000u, 0x20000u, 0x00400u},            /* WF_LMAC_TOP BN0 (WF_CFG) */
    {0x820E1000u, 0x20400u, 0x00200u},            /* WF_LMAC_TOP BN0 (WF_TRB) */
    {MT_WTBLOFF_TOP_BASE(0), 0x23400u, 0x00200u}, /* WF_LMAC_TOP BN0 (WF_WTBLOFF) */
    {0x820EA000u, 0x24000u, 0x00200u},            /* WF_LMAC_TOP BN0 (WF_ETBF) */
    {0x820EC000u, 0x24600u, 0x00200u},            /* WF_LMAC_TOP BN0 (WF_INT) */
    {0x820F0000u, 0xA0000u, 0x00400u},            /* WF_LMAC_TOP BN1 (WF_CFG) */
    {0x820F1000u, 0xA0600u, 0x00200u},            /* WF_LMAC_TOP BN1 (WF_TRB) */
    {MT_WF_AGG_BASE(1), 0xA0800u, 0x00400u},      /* WF_LMAC_TOP BN1 (WF_AGG) */
    {MT_WF_ARB_BASE(1), 0xA0C00u, 0x00400u},      /* WF_LMAC_TOP BN1 (WF_ARB) */
    {MT_WF_TMAC_BASE(1), 0xA1000u, 0x00400u},     /* WF_LMAC_TOP BN1 (WF_TMAC) */
    {MT_WF_RMAC_BASE(1), 0xA1400u, 0x00800u},     /* WF_LMAC_TOP BN1 (WF_RMAC) */
    {MT_WF_DMA_BASE(1), 0xA1E00u, 0x00200u},      /* WF_LMAC_TOP BN1 (WF_DMA) */
    {MT_WTBLOFF_TOP_BASE(1), 0xA3400u, 0x00200u}, /* WF_LMAC_TOP BN1 (WF_WTBLOFF) */
    {0x820FA000u, 0xA4000u, 0x00200u},            /* WF_LMAC_TOP BN1 (WF_ETBF) */
    {0x820FB000u, 0xA4200u, 0x00400u},            /* WF_LMAC_TOP BN1 (WF_LPON) */
    {0x820FC000u, 0xA4600u, 0x00200u},            /* WF_LMAC_TOP BN1 (WF_INT) */
    {MT_WF_MIB_BASE(1), 0xA4800u, 0x00800u},      /* WF_LMAC_TOP BN1 (WF_MIB) */
};

static __inline u32 mt_raw_rr(MtSoftc *sc, u32 ofs) { return *(volatile u32 *)(sc->mmio + ofs); }

static __inline void mt_raw_wr(MtSoftc *sc, u32 ofs, u32 val)
{
    *(volatile u32 *)(sc->mmio + ofs) = val;
}

static u32 mt_l1_map(MtSoftc *sc, u32 addr)
{
    u32 ofs = addr & MT_HIF_REMAP_L1_MASK;
    u32 base = (addr >> 16) & MT_HIF_REMAP_L1_MASK;
    u32 cur = mt_raw_rr(sc, MT_HIF_REMAP_L1);
    mt_raw_wr(sc, MT_HIF_REMAP_L1, (cur & ~MT_HIF_REMAP_L1_MASK) | base);
    (void)mt_raw_rr(sc, MT_HIF_REMAP_L1); /* flush posted write */
    return MT_HIF_REMAP_BASE_L1 + ofs;
}

static u32 mt_reg_addr(MtSoftc *sc, u32 addr)
{
    if (addr < 0x100000u) {
        return addr;
    }

    for (u32 i = 0; i < (u32)(sizeof(k_fixed_map) / sizeof(k_fixed_map[0])); i++) {
        if (addr >= k_fixed_map[i].phys) {
            u32 ofs = addr - k_fixed_map[i].phys;
            if (ofs <= k_fixed_map[i].size) {
                return k_fixed_map[i].maps + ofs;
            }
        }
    }

    if ((addr >= 0x18000000u && addr < 0x18C00000u) ||
        (addr >= 0x70000000u && addr < 0x78000000u) ||
        (addr >= 0x7C000000u && addr < 0x7C400000u)) {
        return mt_l1_map(sc, addr);
    }

    kprintf("mt7922: unsupported register address 0x%08x\n", addr);
    return 0;
}

static u32 mt_rr(MtSoftc *sc, u32 addr) { return mt_raw_rr(sc, mt_reg_addr(sc, addr)); }

static void mt_wr(MtSoftc *sc, u32 addr, u32 val) { mt_raw_wr(sc, mt_reg_addr(sc, addr), val); }

static void mt_rmw(MtSoftc *sc, u32 addr, u32 mask, u32 val)
{
    u32 ofs = mt_reg_addr(sc, addr);
    u32 cur = mt_raw_rr(sc, ofs);
    mt_raw_wr(sc, ofs, (cur & ~mask) | val);
}

static void mt_set(MtSoftc *sc, u32 addr, u32 bits) { mt_rmw(sc, addr, 0u, bits); }

static void mt_clear(MtSoftc *sc, u32 addr, u32 bits) { mt_rmw(sc, addr, bits, 0u); }

static u32 mt_l1_rr(MtSoftc *sc, u32 addr) { return mt_raw_rr(sc, mt_l1_map(sc, addr)); }

static int mt_poll_us(MtSoftc *sc, u32 addr, u32 mask, u32 val, u32 timeout_us)
{
    u64 deadline = time_us() + (u64)timeout_us;
    for (;;) {
        if ((mt_rr(sc, addr) & mask) == val) {
            return 1;
        }

        if (time_us() >= deadline) {
            return 0;
        }

        udelay(20);
    }
}

static int mt_poll_ms(MtSoftc *sc, u32 addr, u32 mask, u32 val, u32 timeout_ms)
{
    u64 deadline = time_us() + (u64)timeout_ms * 1000ull;
    for (;;) {
        if ((mt_rr(sc, addr) & mask) == val) {
            return 1;
        }

        if (time_us() >= deadline) {
            return 0;
        }

        sched_sleep(NULL, 1);
    }
}

static u32 mt_be32(u32 v)
{
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) |
           ((v & 0xFF000000u) >> 24);
}

static u8 mt_popcount8(u8 v)
{
    u8 c = 0;
    while (v) {
        c += (u8)(v & 1u);
        v >>= 1;
    }
    return c;
}

static void mt_zero_mem(void *p, usize n)
{
    volatile u8 *v = (volatile u8 *)p;
    while (n--) {
        *v++ = 0;
    }
}

/* ----------------------------------------------------------- 32-bit DMA helpers */

static int mt_dma_alloc(MtDmaBuf *d, u32 size)
{
    memset(d, 0, sizeof *d);

    if (!size) {
        return 1;
    }

    u64 pages = ((u64)size + PAGE_SIZE - 1ull) / PAGE_SIZE;

    u8 *p = (u8 *)pages_alloc(pages, 1); /* below 4 GB identity-mapped */
    if (!p) {
        return 0;
    }

    u64 pa = (u64)p;
    if (pa + pages * PAGE_SIZE > 0x100000000ull) {
        pages_free(p, pages);
        kprintf("mt7922: DMA allocation above 4 GB (pa=0x%llx)\n", pa);
        return 0;
    }

    memset(p, 0, pages * PAGE_SIZE);
    d->cpu = p;
    d->pa = pa;
    d->pages = pages;
    d->size = size;
    return 1;
}

static void mt_dma_free(MtDmaBuf *d)
{
    if (d->cpu && d->pages) {
        pages_free(d->cpu, d->pages);
    }

    memset(d, 0, sizeof *d);
}

/* ----------------------------------------------------------- WFDMA0 Rings */

static __inline void mt_ring_wr(MtSoftc *sc, const MtRing *r, u32 ofs, u32 val)
{
    mt_raw_wr(sc, r->reg_base + ofs, val);
}

static __inline u32 mt_ring_rr(MtSoftc *sc, const MtRing *r, u32 ofs)
{
    return mt_raw_rr(sc, r->reg_base + ofs);
}

static int mt_ring_alloc(MtRing *r, u32 reg_base, u32 ndesc, int alloc_slots)
{
    memset(r, 0, sizeof *r);
    r->reg_base = reg_base;
    r->ndesc = ndesc;

    if (!mt_dma_alloc(&r->desc_dma, ndesc * (u32)sizeof(MtDesc))) {
        return 0;
    }

    if (alloc_slots) {
        u64 spages = ((u64)ndesc * sizeof(MtDmaBuf) + PAGE_SIZE - 1ull) / PAGE_SIZE;

        r->slots = (MtDmaBuf *)pages_alloc(spages, 0);
        if (!r->slots) {
            return 0;
        }

        memset(r->slots, 0, spages * PAGE_SIZE);
        for (u32 i = 0; i < ndesc; i++) {
            if (!mt_dma_alloc(&r->slots[i], MT_RING_BUF_SZ)) {
                return 0;
            }
        }
    }

    return 1;
}

static void mt_ring_reset(MtSoftc *sc, MtRing *r)
{
    MtDesc *descs = (MtDesc *)r->desc_dma.cpu;
    for (u32 i = 0; i < r->ndesc; i++) {
        descs[i].buf0 = 0;
        descs[i].buf1 = 0;
        descs[i].info = 0;
        descs[i].ctrl = MT_DMA_CTL_DMA_DONE;
    }
    _mm_sfence();
    mt_ring_wr(sc, r, MT_RING_REG_BASE, (u32)r->desc_dma.pa);
    mt_ring_wr(sc, r, MT_RING_REG_CNT, r->ndesc);
    mt_ring_wr(sc, r, MT_RING_REG_CIDX, 0u);
    mt_ring_wr(sc, r, MT_RING_REG_DIDX, 0u);
    r->head = mt_ring_rr(sc, r, MT_RING_REG_DIDX);
    r->tail = r->head;
    r->queued = 0;
    r->rx_dropping = 0;
}

static void mt_rx_fill(MtSoftc *sc, MtRing *r)
{
    MtDesc *descs = (MtDesc *)r->desc_dma.cpu;
    u32 added = 0;
    while (r->queued < r->ndesc - 1u) {
        u32 idx = r->head;
        descs[idx].buf0 = (u32)r->slots[idx].pa;
        descs[idx].buf1 = 0u;
        descs[idx].info = 0u;
        descs[idx].ctrl = MT_PREP(29, 16, MT_RING_BUF_SZ); /* DMA_DONE = 0 */
        r->head = (idx + 1u) % r->ndesc;
        r->queued++;
        added++;
    }

    if (added) {
        _mm_sfence();
        mt_ring_wr(sc, r, MT_RING_REG_CIDX, r->head);
    }
}

static void mt_tx_cleanup(MtSoftc *sc, MtRing *r)
{
    u32 dmaid = mt_ring_rr(sc, r, MT_RING_REG_DIDX);
    while (r->queued > 0 && r->tail != dmaid) {
        r->tail = (r->tail + 1u) % r->ndesc;
        r->queued--;

        if (r->tail == dmaid) {
            dmaid = mt_ring_rr(sc, r, MT_RING_REG_DIDX);
        }
    }
}

static int mt_tx_submit_raw(MtSoftc *sc, MtRing *r, u32 pa, u32 len)
{
    mt_tx_cleanup(sc, r);

    if (r->queued + 1u >= r->ndesc - 1u) {
        return 0;
    }

    MtDesc *descs = (MtDesc *)r->desc_dma.cpu;
    u32 idx = r->head;
    descs[idx].buf0 = pa;
    descs[idx].buf1 = 0u;
    descs[idx].info = 0u;
    descs[idx].ctrl = MT_PREP(29, 16, len) | MT_DMA_CTL_LAST_SEC0;
    r->head = (idx + 1u) % r->ndesc;
    r->queued++;
    _mm_sfence();
    mt_ring_wr(sc, r, MT_RING_REG_CIDX, r->head);
    return 1;
}

/* ----------------------------------------------------------- Power, Reset, DMA Init */

static int mt_fw_pmctrl(MtSoftc *sc)
{
    for (int i = 0; i < 10; i++) {
        mt_wr(sc, MT_CONN_ON_LPCTL, MT_PCIE_LPCR_HOST_SET_OWN);

        if (mt_poll_ms(sc, MT_CONN_ON_LPCTL, MT_PCIE_LPCR_HOST_OWN_SYNC, MT_PCIE_LPCR_HOST_OWN_SYNC,
                       50)) {
            return 1;
        }
    }
    kprintf("mt7922: firmware own timeout (LPCTL=0x%08x)\n", mt_rr(sc, MT_CONN_ON_LPCTL));
    return 0;
}

static int mt_drv_pmctrl(MtSoftc *sc)
{
    for (int i = 0; i < 10; i++) {
        mt_wr(sc, MT_CONN_ON_LPCTL, MT_PCIE_LPCR_HOST_CLR_OWN);
        sched_sleep(NULL, 3);

        if (mt_poll_ms(sc, MT_CONN_ON_LPCTL, MT_PCIE_LPCR_HOST_OWN_SYNC, 0u, 50)) {
            return 1;
        }
    }
    kprintf("mt7922: driver own timeout (LPCTL=0x%08x)\n", mt_rr(sc, MT_CONN_ON_LPCTL));
    return 0;
}

static int mt_wfsys_reset(MtSoftc *sc)
{
    mt_clear(sc, MT_WFSYS_SW_RST_B_ADDR, MT_WFSYS_SW_RST_B);
    sched_sleep(NULL, 50);
    mt_set(sc, MT_WFSYS_SW_RST_B_ADDR, MT_WFSYS_SW_RST_B);

    if (!mt_poll_ms(sc, MT_WFSYS_SW_RST_B_ADDR, MT_WFSYS_SW_INIT_DONE, MT_WFSYS_SW_INIT_DONE,
                    500)) {
        kprintf("mt7922: wfsys reset timeout (0x%08x)\n", mt_rr(sc, MT_WFSYS_SW_RST_B_ADDR));
        return 0;
    }

    return 1;
}

static int mt_dma_disable(MtSoftc *sc, int force)
{
    mt_clear(sc, MT_WFDMA0_GLO_CFG,
             MT_WFDMA0_GLO_CFG_TX_DMA_EN | MT_WFDMA0_GLO_CFG_RX_DMA_EN |
                 MT_WFDMA0_GLO_CFG_PTR_CHAIN_EN | MT_WFDMA0_GLO_CFG_OMIT_TX_INFO |
                 MT_WFDMA0_GLO_CFG_OMIT_RX_INFO | MT_WFDMA0_GLO_CFG_OMIT_RX_PFET2);

    if (!mt_poll_ms(sc, MT_WFDMA0_GLO_CFG,
                    MT_WFDMA0_GLO_CFG_TX_DMA_BUSY | MT_WFDMA0_GLO_CFG_RX_DMA_BUSY, 0u, 100)) {
        kprintf("mt7922: WFDMA0 disable busy timeout (GLO_CFG=0x%08x)\n",
                mt_rr(sc, MT_WFDMA0_GLO_CFG));
        return 0;
    }

    mt_clear(sc, MT_WFDMA0_GLO_CFG_EXT0, MT_WFDMA0_CSR_TX_DMASHDL_ENABLE);
    mt_set(sc, MT_DMASHDL_SW_CONTROL, MT_DMASHDL_DMASHDL_BYPASS);

    if (force) {
        mt_clear(sc, MT_WFDMA0_RST, MT_WFDMA0_RST_DMASHDL_ALL_RST | MT_WFDMA0_RST_LOGIC_RST);
        mt_set(sc, MT_WFDMA0_RST, MT_WFDMA0_RST_DMASHDL_ALL_RST | MT_WFDMA0_RST_LOGIC_RST);
    }

    return 1;
}

static void mt_dma_prefetch(MtSoftc *sc)
{
    mt_wr(sc, MT_WFDMA0_RX_RING0_EXT_CTRL, MT_PREFETCH(0x000u, 0x4u));
    mt_wr(sc, MT_WFDMA0_RX_RING2_EXT_CTRL, MT_PREFETCH(0x040u, 0x4u));
    mt_wr(sc, MT_WFDMA0_RX_RING3_EXT_CTRL, MT_PREFETCH(0x080u, 0x4u));
    mt_wr(sc, MT_WFDMA0_RX_RING4_EXT_CTRL, MT_PREFETCH(0x0C0u, 0x4u));
    mt_wr(sc, MT_WFDMA0_RX_RING5_EXT_CTRL, MT_PREFETCH(0x100u, 0x4u));

    mt_wr(sc, MT_WFDMA0_TX_RING0_EXT_CTRL, MT_PREFETCH(0x140u, 0x4u));
    mt_wr(sc, MT_WFDMA0_TX_RING1_EXT_CTRL, MT_PREFETCH(0x180u, 0x4u));
    mt_wr(sc, MT_WFDMA0_TX_RING2_EXT_CTRL, MT_PREFETCH(0x1C0u, 0x4u));
    mt_wr(sc, MT_WFDMA0_TX_RING3_EXT_CTRL, MT_PREFETCH(0x200u, 0x4u));
    mt_wr(sc, MT_WFDMA0_TX_RING4_EXT_CTRL, MT_PREFETCH(0x240u, 0x4u));
    mt_wr(sc, MT_WFDMA0_TX_RING5_EXT_CTRL, MT_PREFETCH(0x280u, 0x4u));
    mt_wr(sc, MT_WFDMA0_TX_RING6_EXT_CTRL, MT_PREFETCH(0x2C0u, 0x4u));
    mt_wr(sc, MT_WFDMA0_TX_RING16_EXT_CTRL, MT_PREFETCH(0x340u, 0x4u));
    mt_wr(sc, MT_WFDMA0_TX_RING17_EXT_CTRL, MT_PREFETCH(0x380u, 0x4u));
}

static void mt_dma_enable(MtSoftc *sc)
{
    mt_dma_prefetch(sc);
    mt_wr(sc, MT_WFDMA0_RST_DTX_PTR, ~0u);
    mt_wr(sc, MT_WFDMA0_PRI_DLY_INT_CFG0, 0u);

    mt_set(sc, MT_WFDMA0_GLO_CFG,
           MT_WFDMA0_GLO_CFG_TX_WB_DDONE | MT_WFDMA0_GLO_CFG_FIFO_LE |
               MT_WFDMA0_GLO_CFG_CLK_GAT_DIS | MT_WFDMA0_GLO_CFG_OMIT_TX_INFO |
               MT_WFDMA0_GLO_CFG_DMA_SIZE_3 | MT_WFDMA0_GLO_CFG_FIFO_DIS_CHECK |
               MT_WFDMA0_GLO_CFG_RX_WB_DDONE | MT_WFDMA0_GLO_CFG_PTR_CHAIN_EN |
               MT_WFDMA0_GLO_CFG_OMIT_RX_PFET2);

    mt_set(sc, MT_WFDMA0_GLO_CFG, MT_WFDMA0_GLO_CFG_TX_DMA_EN | MT_WFDMA0_GLO_CFG_RX_DMA_EN);

    mt_set(sc, MT_WFDMA_DUMMY_CR, MT_WFDMA_NEED_REINIT);

    sc->irq_mask = MT_INT_TX_DONE_ALL | MT_INT_RX_DONE_ALL | MT_INT_MCU_CMD;
    mt_wr(sc, MT_WFDMA0_HOST_INT_STA, ~0u);
    mt_wr(sc, MT_WFDMA0_HOST_INT_ENA, sc->irq_mask);
    mt_set(sc, MT_MCU2HOST_SW_INT_ENA, MT_MCU_CMD_WAKE_RX_PCIE);
}

static int mt_dma_reinit_rings(MtSoftc *sc)
{
    mt_wr(sc, MT_WFDMA0_HOST_INT_ENA, 0u);
    mt_wr(sc, MT_PCIE_MAC_INT_ENABLE, 0xFFu);

    if (!mt_dma_disable(sc, 1)) {
        return 0;
    }

    mt_ring_reset(sc, &sc->tx_data);
    mt_ring_reset(sc, &sc->tx_fwdl);
    mt_ring_reset(sc, &sc->tx_mcu);
    mt_ring_reset(sc, &sc->rx_mcu);
    mt_ring_reset(sc, &sc->rx_mcu_wa);
    mt_ring_reset(sc, &sc->rx_data);

    memset(sc->tok_used, 0, sizeof sc->tok_used);
    sc->tok_in_flight = 0;

    mt_rx_fill(sc, &sc->rx_mcu);
    mt_rx_fill(sc, &sc->rx_mcu_wa);
    mt_rx_fill(sc, &sc->rx_data);

    mt_dma_enable(sc);
    return 1;
}

/* ----------------------------------------------------------- RX & TX-Free Handlers */

static void mt_handle_tx_free(MtSoftc *sc, const u8 *data, u32 len)
{
    if (len < sizeof(MtTxFreeHdr)) {
        return;
    }

    const MtTxFreeHdr *hdr = (const MtTxFreeHdr *)data;
    u32 count = MT_TX_FREE_MSDU_CNT(hdr->ctrl);
    const u32 *info = (const u32 *)(data + sizeof(MtTxFreeHdr));
    u32 max_entries = (len - (u32)sizeof(MtTxFreeHdr)) / 4u;

    mt_tx_cleanup(sc, &sc->tx_data);

    for (u32 i = 0; i < count && i < max_entries; i++) {
        u32 v = info[i];
        if (v & MT_TX_FREE_PAIR) {
            count++; /* pair header does not consume MSDU count */
            continue;
        }

        u32 msdu = MT_TX_FREE_MSDU_ID(v);
        if (msdu < MT_NUM_TOKENS && sc->tok_used[msdu]) {
            sc->tok_used[msdu] = 0;

            if (sc->tok_in_flight > 0) {
                sc->tok_in_flight--;
            }

            sc->tx_completions++;
        }
    }
}

static void mt_handle_mcu_event(MtSoftc *sc, const u8 *data, u32 len)
{
    if (len < sizeof(MtMcuRxd)) {
        return;
    }

    const MtMcuRxd *rxd = (const MtMcuRxd *)data;
    sc->mcu_events++;

    if (rxd->option & MT_MCU_UNI_UNSOL_EVENT) {
        return;
    }

    int unsolicited = 0;

    if (rxd->eid != 0x06u) {
        if ((rxd->eid == 0xEDu && rxd->ext_eid == MT_EXT_EVT_RATE_REPORT) ||
            rxd->eid == MT_EVT_BSS_BEACON_LOSS || rxd->eid == MT_EVT_SCHED_SCAN_DONE ||
            rxd->eid == MT_EVT_RSSI_NOTIFY || rxd->eid == MT_EVT_SCAN_DONE ||
            rxd->eid == MT_EVT_TX_DONE || rxd->eid == MT_EVT_DBG_MSG ||
            rxd->eid == MT_EVT_COREDUMP || rxd->eid == MT_EVT_LP_INFO || rxd->seq == 0u) {
            unsolicited = 1;
        }
    }

    if (unsolicited) {
        if (rxd->eid == MT_EVT_SCAN_DONE || rxd->eid == MT_EVT_SCHED_SCAN_DONE) {
            if (len > sizeof(MtMcuRxd)) {
                u8 ev_seq = data[sizeof(MtMcuRxd)] & 0x7Fu;
                if (ev_seq == sc->scan_seq) {
                    wifi_scan_done(&sc->wdev);
                }
            } else {
                wifi_scan_done(&sc->wdev);
            }
        } else if (rxd->eid == MT_EVT_COREDUMP) {
            sc->fw_asserts++;

            if (sc->fw_asserts <= 4) {
                kprintf("mt7922: firmware assert event (count=%llu)\n", sc->fw_asserts);
            }

            if (!sc->hw_err) {
                sc->hw_err = 1;
                sc->fw_running = 0;
                sched_wake((void *)&sc->mcu_resp_ready);
                wifi_hw_error(&sc->wdev, "MT7922 firmware assert");
            }
        }

        return;
    }

    if (sc->mcu_waiting && rxd->seq == sc->mcu_wait_seq && !sc->mcu_resp_ready) {
        u32 copy = len < MT_MCU_RESP_MAX ? len : MT_MCU_RESP_MAX;
        memcpy(sc->mcu_resp_buf, data, copy);
        sc->mcu_resp_len = copy;
        sc->mcu_resp_ready = 1;
        sched_wake((void *)&sc->mcu_resp_ready);
    }
}

static void mt_handle_rx_normal(MtSoftc *sc, const u8 *data, u32 len)
{
    if (len < 24u) {
        return;
    }

    const u32 *rxd = (const u32 *)data;
    u32 rxd0 = rxd[0];
    u32 rxd1 = rxd[1];
    u32 rxd2 = rxd[2];
    u32 rxd3 = rxd[3];

    u32 pkt_len = MT_RXD0_LENGTH(rxd0);
    if (pkt_len < 24u || pkt_len > len) {
        pkt_len = len;
    }

    if (rxd1 & MT_RXD1_NORMAL_BAND_IDX) {
        return;
    }

    if (rxd2 & (MT_RXD2_NORMAL_AMSDU_ERR | MT_RXD2_NORMAL_MAX_LEN_ERROR)) {
        return;
    }

    if (rxd2 & MT_RXD2_NORMAL_HDR_TRANS) {
        return; /* we keep native 802.11 */
    }

    if (rxd1 & (MT_RXD1_NORMAL_FCS_ERR | MT_RXD1_NORMAL_ICV_ERR | MT_RXD1_NORMAL_TKIP_MIC_ERR)) {
        return;
    }

    u32 off = 24u;
    const u8 *g1 = NULL;
    u32 rstamp = 0;
    int rssi = -70;

    if (rxd1 & MT_RXD1_NORMAL_GROUP_4) {
        off += 16u;

        if (off >= pkt_len) {
            return;
        }
    }

    if (rxd1 & MT_RXD1_NORMAL_GROUP_1) {
        if (off + 16u >= pkt_len) {
            return;
        }

        g1 = data + off;
        off += 16u;
    }

    if (rxd1 & MT_RXD1_NORMAL_GROUP_2) {
        if (off + 8u >= pkt_len) {
            return;
        }

        rstamp = *(const u32 *)(data + off);
        off += 8u;
    }

    if (rxd1 & MT_RXD1_NORMAL_GROUP_3) {
        if (off + 8u >= pkt_len) {
            return;
        }

        u32 v1 = *(const u32 *)(data + off + 4u);
        off += 8u;

        if (rxd1 & MT_RXD1_NORMAL_GROUP_5) {
            if (off + 72u >= pkt_len) {
                return;
            }

            v1 = *(const u32 *)(data + off + 24u);
            off += 72u;
        }

        int best = -127;
        u8 amask = sc->antenna_mask ? sc->antenna_mask : 3u;
        for (int a = 0; a < 4; a++) {
            if (!(amask & (1u << a))) {
                continue;
            }

            int rcpi = (int)((v1 >> (a * 8)) & 0xFFu);

            int sig = (rcpi - 220) / 2;
            if (sig < 0 && sig > best) {
                best = sig;
            }
        }

        if (best > -127) {
            rssi = best;
        }
    }

    u32 remove_pad = MT_RXD2_NORMAL_HDR_OFFSET(rxd2);
    off += 2u * remove_pad;

    if (off >= pkt_len) {
        return;
    }

    const u8 *frame = data + off;

    u32 flen = pkt_len - off;
    if (flen < 16u || flen > WIFI_MAX_FRAME) {
        return;
    }

    u8 chfreq = (u8)MT_RXD3_NORMAL_CH_FREQ(rxd3);
    u8 chan = chfreq;

    if (chfreq > 180u) {
        return; /* 6 GHz not yet represented in wifi_core */
    }

    int rx_flags = 0;

    u32 sec_mode = MT_RXD1_NORMAL_SEC_MODE(rxd1);
    if (sec_mode != 0u && !(rxd1 & (MT_RXD1_NORMAL_CLM | MT_RXD1_NORMAL_CM))) {
        /* Hardware decrypted CCMP and stripped the 8-byte CCMP IV + 8-byte MIC.
         * Re-insert the CCMP header from GROUP_1 PN so wifi_core.c can enforce
         * per-TID replay protection uniformly across all Wi-Fi drivers. */
        if (!g1 || sec_mode != MT_CIPHER_AES_CCMP) {
            if (sc->tx_err_log_cnt < 10) {
                sc->tx_err_log_cnt++;
                kprintf("mt7922: unexpected HW decrypt frame (sec=%u g1=%d)\n", sec_mode,
                        g1 ? 1 : 0);
            }

            return;
        }

        u32 hlen = 24u;

        u8 fc0 = frame[0], fc1 = frame[1];
        if ((fc0 & FC0_TYPE_MASK) == FC0_TYPE_DATA && (fc0 & FC0_SUB_QOS_DATA)) {
            hlen += IEEE80211_QOS_CTL_LEN;

            if (fc1 & FC1_ORDER) {
                hlen += 4u;
            }
        }

        if ((fc1 & (FC1_TODS | FC1_FROMDS)) == (FC1_TODS | FC1_FROMDS)) {
            hlen += ETH_ALEN;
        }

        if (hlen > flen || flen + IEEE80211_CCMP_HDR_LEN > WIFI_MAX_FRAME) {
            return;
        }

        static u8 ccmp_frame[WIFI_MAX_FRAME];
        u8 kid = (u8)MT_RXD1_NORMAL_KEY_ID(rxd1);
        memcpy(ccmp_frame, frame, hlen);
        ccmp_frame[hlen + 0] = g1[0];
        ccmp_frame[hlen + 1] = g1[1];
        ccmp_frame[hlen + 2] = 0u;
        ccmp_frame[hlen + 3] = (u8)(0x20u | ((kid & 3u) << 6));
        ccmp_frame[hlen + 4] = g1[2];
        ccmp_frame[hlen + 5] = g1[3];
        ccmp_frame[hlen + 6] = g1[4];
        ccmp_frame[hlen + 7] = g1[5];
        memcpy(ccmp_frame + hlen + IEEE80211_CCMP_HDR_LEN, frame + hlen, flen - hlen);
        frame = ccmp_frame;
        flen += IEEE80211_CCMP_HDR_LEN;
        rx_flags |= WIFI_RX_HWDEC;
    }

    sc->rx_frames++;
    wifi_rx_80211(&sc->wdev, frame, flen, (i8)rssi, chan, rstamp, rx_flags);
}

static void mt_drain_rx_ring(MtSoftc *sc, MtRing *r)
{
    MtDesc *descs = (MtDesc *)r->desc_dma.cpu;
    u32 budget = r->ndesc;

    while (r->queued > 0 && budget--) {
        u32 idx = r->tail;

        u32 ctrl = descs[idx].ctrl;
        if (!(ctrl & MT_DMA_CTL_DMA_DONE)) {
            break;
        }

        u32 len = MT_GET(29, 16, ctrl);
        int more = !(ctrl & MT_DMA_CTL_LAST_SEC0);
        const u8 *buf = r->slots[idx].cpu;

        r->tail = (idx + 1u) % r->ndesc;
        r->queued--;

        if (r->rx_dropping) {
            if (!more) {
                r->rx_dropping = 0;
            }

            continue;
        }

        if (more) {
            r->rx_dropping = 1;
            continue;
        }

        if (len >= 4u && len <= MT_RING_BUF_SZ) {
            u32 rxd0 = *(const u32 *)buf;
            u32 type = MT_RXD0_PKT_TYPE(rxd0);

            u32 flag = MT_RXD0_PKT_FLAG(rxd0);
            if (type == MT_PKT_TYPE_RX_EVENT && flag == 1u) {
                type = MT_PKT_TYPE_NORMAL_MCU;
            }

            switch (type) {
            case MT_PKT_TYPE_TXRX_NOTIFY: mt_handle_tx_free(sc, buf, len); break;
            case MT_PKT_TYPE_RX_EVENT: mt_handle_mcu_event(sc, buf, len); break;
            case MT_PKT_TYPE_NORMAL:
            case MT_PKT_TYPE_NORMAL_MCU: mt_handle_rx_normal(sc, buf, len); break;
            default: break;
            }
        }
    }
    mt_rx_fill(sc, r);
}

static void mt_irq_handler(void *ctx)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (!sc || !sc->mmio || sc->stopping) {
        return;
    }

    mt_raw_wr(sc, MT_WFDMA0_HOST_INT_ENA, 0u);

    u32 sta = mt_raw_rr(sc, MT_WFDMA0_HOST_INT_STA);
    if (sta == 0xFFFFFFFFu) {
        return;
    }

    u32 intr = sta & sc->irq_mask;
    if (intr) {
        sc->irqs++;
        mt_raw_wr(sc, MT_WFDMA0_HOST_INT_STA, intr);

        if (intr & MT_INT_MCU_CMD) {
            u32 sw = mt_raw_rr(sc, MT_WFDMA0_MCU_CMD);
            mt_raw_wr(sc, MT_WFDMA0_MCU_CMD, sw);

            if (sw & MT_MCU_CMD_WAKE_RX_PCIE) {
                intr |= MT_INT_RX_DONE_DATA;
            }
        }

        if (intr & MT_INT_TX_DONE_ALL) {
            mt_tx_cleanup(sc, &sc->tx_mcu);
            mt_tx_cleanup(sc, &sc->tx_fwdl);
            mt_tx_cleanup(sc, &sc->tx_data);
        }

        if (intr & MT_INT_RX_DONE_WM) {
            mt_drain_rx_ring(sc, &sc->rx_mcu);
        }

        if (intr & MT_INT_RX_DONE_WM2) {
            mt_drain_rx_ring(sc, &sc->rx_mcu_wa);
        }

        if (intr & MT_INT_RX_DONE_DATA) {
            mt_drain_rx_ring(sc, &sc->rx_data);
        }
    }

    if (!sc->stopping) {
        mt_raw_wr(sc, MT_WFDMA0_HOST_INT_ENA, sc->irq_mask);
    }
}

#include "mt7922_mcu.inl"

/* ----------------------------------------------------------- WifiOps */

static void mt_stop_hw(MtSoftc *sc)
{
    if (!sc || !sc->mmio) {
        return;
    }

    sc->stopping = 1;
    mt_raw_wr(sc, MT_WFDMA0_HOST_INT_ENA, 0u);
    mt_raw_wr(sc, MT_PCIE_MAC_INT_ENABLE, 0u);
    (void)mt_dma_disable(sc, 1);
    (void)mt_wfsys_reset(sc);
    sc->fw_running = 0;
    sc->dev_active = 0;
    sc->bss_active = 0;
    sc->sta_active = 0;
}

static int mt_op_up(void *ctx)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (sc->quiesced) {
        return 0;
    }

    if (sc->fw_running && !sc->hw_err) {
        return 1;
    }

    sc->stopping = 0;
    sc->hw_err = 0;

    if (!mt_drv_pmctrl(sc)) {
        goto fail;
    }

    if (!mt_wfsys_reset(sc)) {
        goto fail;
    }

    if (!mt_dma_reinit_rings(sc)) {
        goto fail;
    }

    /* Normal firmware operation mode before firmware download */
    mt_wr(sc, MT_SWDEF_MODE, MT_SWDEF_NORMAL_MODE);

    /* Band 0 driver own */
    mt_wr(sc, MT_TOP_LPCR_HOST_BAND0, MT_TOP_LPCR_HOST_DRV_OWN);

    if (!mt_poll_ms(sc, MT_TOP_LPCR_HOST_BAND0, MT_TOP_LPCR_HOST_FW_OWN, 0u, 500)) {
        kprintf("mt7922: band0 driver own timeout\n");
        goto fail;
    }

    /* Disable PCIe L0S */
    mt_set(sc, MT_PCIE_MAC_PM, MT_PCIE_MAC_PM_L0S_DIS);

    if (!mt_load_patch(sc)) {
        goto fail;
    }

    if (!mt_load_ram_and_boot(sc)) {
        goto fail;
    }

    /* Switch eFuse buffer mode */
    struct {
        u8 buffer_mode;
        u8 format;
        u16 len;
    } ee_mode = {0u, 1u, 0u};

    if (!mt_mcu_send(sc, MT_MCU_EXT_CMD(MT_EXT_EFUSE_BUFFER_MODE), &ee_mode, sizeof ee_mode, 1,
                     NULL, 0, NULL, NULL)) {
        kprintf("mt7922: EFUSE_BUFFER_MODE failed\n");
        goto fail;
    }

    if (!mt_mac_init(sc)) {
        kprintf("mt7922: MAC init failed\n");
        goto fail;
    }

    /* Enable MAC band 0 */
    struct {
        u8 enable;
        u8 band;
        u8 rsv[2];
    } mac_en = {1u, 0u, {0, 0}};

    if (!mt_mcu_send(sc, MT_MCU_EXT_CMD(MT_EXT_MAC_INIT_CTRL), &mac_en, sizeof mac_en, 1, NULL, 0,
                     NULL, NULL)) {
        kprintf("mt7922: MAC_INIT_CTRL enable failed\n");
        goto fail;
    }

    mt_populate_channels(sc);
    (void)mt_set_channel_domain(sc);

    sc->cur_chan = sc->has_2ghz ? 1u : 36u;
    sc->cur_band = sc->has_2ghz ? WIFI_BAND_2GHZ : WIFI_BAND_5GHZ;
    sc->slottime = 9u;

    if (!mt_set_chan_info(sc, MT_MCU_EXT_CMD(MT_EXT_SET_RX_PATH), sc->cur_chan, sc->cur_band)) {
        kprintf("mt7922: SET_RX_PATH failed\n");
        goto fail;
    }

    /* Keep radio LED on and disable firmware deep sleep so WFDMA stays awake */
    u8 led_en[4] = {MT_RADIO_LED_CTRL_ENABLE, 0, 0, 0};
    u8 led_on[4] = {MT_RADIO_ON_LED, 0, 0, 0};
    (void)mt_mcu_send(sc, MT_MCU_EXT_CMD(MT_EXT_RADIO_ON_OFF_CTRL), led_en, sizeof led_en, 0, NULL,
                      0, NULL, NULL);
    (void)mt_mcu_send(sc, MT_MCU_EXT_CMD(MT_EXT_RADIO_ON_OFF_CTRL), led_on, sizeof led_on, 0, NULL,
                      0, NULL, NULL);
    (void)mt_set_deep_sleep(sc, 0);

    if (!mt_uni_add_dev(sc, 1)) {
        kprintf("mt7922: UNI_ADD_DEV failed\n");
        goto fail;
    }

    /* Accept beacons/probe-responses across BSSes for scanning */
    (void)mt_set_rx_filter(sc, MT_FILTER_ENABLE | MT_FILTER_OTHER_BSS, 0, 0);
    (void)mt_set_edca(sc);
    mt_mac_set_timing(sc);

    sc->fw_running = 1;
    kprintf("mt7922: ready mac=%02x:%02x:%02x:%02x:%02x:%02x bands=%s%s ant=0x%x chans=%d\n",
            sc->wdev.netdev.mac[0], sc->wdev.netdev.mac[1], sc->wdev.netdev.mac[2],
            sc->wdev.netdev.mac[3], sc->wdev.netdev.mac[4], sc->wdev.netdev.mac[5],
            sc->has_2ghz ? "2.4G " : "", sc->has_5ghz ? "5G" : "", sc->antenna_mask,
            sc->wdev.nchans);
    return 1;

fail:
    mt_stop_hw(sc);
    return 0;
}

static void mt_op_down(void *ctx)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (sc->fw_running) {
        if (sc->sta_active) {
            (void)mt_sta_update_ap(sc, NULL, 0, MT_STA_INFO_STATE_NONE, 0, 0);
            (void)mt_wtbl_update(sc, MT7922_WTBL_STA_WCID, MT_WTBL_UPDATE_ADM_COUNT_CLEAR);
            sc->sta_active = 0;
        }

        if (sc->dev_active) {
            (void)mt_uni_add_dev(sc, 0);
        }

        u8 led_off[4] = {MT_RADIO_OFF_LED, 0, 0, 0};
        (void)mt_mcu_send(sc, MT_MCU_EXT_CMD(MT_EXT_RADIO_ON_OFF_CTRL), led_off, sizeof led_off, 0,
                          NULL, 0, NULL, NULL);
        struct {
            u8 enable;
            u8 band;
            u8 rsv[2];
        } mac_dis = {0u, 0u, {0, 0}};
        (void)mt_mcu_send(sc, MT_MCU_EXT_CMD(MT_EXT_MAC_INIT_CTRL), &mac_dis, sizeof mac_dis, 1,
                          NULL, 0, NULL, NULL);
    }

    mt_stop_hw(sc);
}

static int mt_op_scan(void *ctx, const char *ssid, u8 ssid_len)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (!sc->fw_running) {
        return 0;
    }

    static MtHwScanReq req;
    memset(&req, 0, sizeof req);

    sc->scan_seq = (u8)((sc->scan_seq + 1u) & 0x7Fu);
    req.seq_num = sc->scan_seq;
    req.bss_idx = 0;
    req.scan_type = 1; /* active scan */
    req.probe_req_num = 2;
    req.scan_func = MT_SCAN_FUNC_SPLIT_SCAN;
    req.version = 1;

    if (ssid && ssid_len > 0 && ssid_len <= WIFI_MAX_SSID) {
        req.ssids[0].ssid_len = ssid_len;
        memcpy(req.ssids[0].ssid, ssid, ssid_len);
        req.ssids_num = 1;
        req.ssid_type = MT_BIT(2);
        req.ssid_type_ext = MT_BIT(0);
    } else {
        req.ssids_num = 0;
        req.ssid_type = MT_BIT(0); /* wildcard */
        req.ssid_type_ext = 0;
    }

    int nch = sc->wdev.nchans;
    if (nch <= 0 || nch > 64) {
        req.channel_type = 0;
    } else {
        req.channel_type = 4;
        req.channels_num = (u8)(nch > 32 ? 32 : nch);
        req.ext_channels_num = (u8)(nch > 32 ? (nch - 32) : 0);
        for (int i = 0; i < nch; i++) {
            MtScanChan *c = (i < 32) ? &req.channels[i] : &req.ext_channels[i - 32];
            c->band = (sc->wdev.chans[i].band == WIFI_BAND_5GHZ) ? 2u : 1u;
            c->channel_num = sc->wdev.chans[i].hw_val;
        }
    }

    memset(req.bssid, 0xFF, ETH_ALEN);
    return mt_mcu_send(sc, MT_MCU_CE_CMD(MT_CE_START_HW_SCAN), &req, sizeof req, 0, NULL, 0, NULL,
                       NULL);
}

static int mt_op_disconnect(void *ctx)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (!sc->fw_running) {
        return 1;
    }

    if (sc->sta_active) {
        (void)mt_sta_update_ap(sc, NULL, 0, MT_STA_INFO_STATE_NONE, 0, 0);
        (void)mt_wtbl_update(sc, MT7922_WTBL_STA_WCID, MT_WTBL_UPDATE_ADM_COUNT_CLEAR);
        (void)mt_sta_update_bmc(sc, NULL, 0, 0);
        (void)mt_wtbl_update(sc, MT7922_WTBL_RESERVED, MT_WTBL_UPDATE_ADM_COUNT_CLEAR);
        sc->sta_active = 0;
    }

    if (sc->bss_active) {
        (void)mt_uni_add_bss(sc, NULL, 0);
        sc->bss_active = 0;
    }

    return 1;
}

static int mt_op_auth_prep(void *ctx, const WifiScanEntry *bss)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (!sc->fw_running || !bss) {
        return 0;
    }

    (void)mt_op_disconnect(sc);

    sc->cur_chan = bss->channel;
    sc->cur_band = bss->band;
    memcpy(sc->cur_bssid, bss->bssid, ETH_ALEN);
    sc->slottime = 9u;

    if (!mt_set_chan_info(sc, MT_MCU_EXT_CMD(MT_EXT_CHANNEL_SWITCH), bss->channel, bss->band)) {
        kprintf("mt7922: CHANNEL_SWITCH to ch %u failed\n", bss->channel);
        return 0;
    }

    mt_mac_set_timing(sc);

    if (!mt_uni_add_bss(sc, bss, 0)) {
        kprintf("mt7922: UNI_ADD_BSS (pre-assoc) failed\n");
        return 0;
    }

    (void)mt_wtbl_update(sc, MT7922_WTBL_RESERVED, MT_WTBL_UPDATE_ADM_COUNT_CLEAR);
    (void)mt_wtbl_update(sc, MT7922_WTBL_STA_WCID, MT_WTBL_UPDATE_ADM_COUNT_CLEAR);

    if (!mt_sta_update_bmc(sc, bss, 0, 1)) {
        kprintf("mt7922: BMC STA update failed\n");
        goto fail;
    }

    if (!mt_sta_update_ap(sc, bss, 0, MT_STA_INFO_STATE_NONE, 1, 1)) {
        kprintf("mt7922: AP STA add failed\n");
        goto fail;
    }

    sc->sta_active = 1;
    return 1;

fail:
    (void)mt_op_disconnect(sc);
    return 0;
}

static int mt_op_assoc_done(void *ctx, const WifiScanEntry *bss, u16 aid)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (!sc->fw_running || !bss) {
        return 0;
    }

    if (!mt_uni_add_bss(sc, bss, 1)) {
        return 0;
    }

    (void)mt_set_edca(sc);
    (void)mt_uni_set_bss_ps(sc, 0);
    (void)mt_wtbl_update(sc, MT7922_WTBL_STA_WCID, MT_WTBL_UPDATE_ADM_COUNT_CLEAR);

    if (!mt_sta_update_bmc(sc, bss, aid, 1)) {
        return 0;
    }

    if (!mt_sta_update_ap(sc, bss, aid, MT_STA_INFO_STATE_ASSOC, 1, 0)) {
        return 0;
    }

    return 1;
}

static int mt_op_set_key(void *ctx, const WifiKey *k)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (!sc->fw_running || !k || k->cipher != WIFI_CIPHER_CCMP || k->len != WLAN_KEY_LEN_CCMP) {
        return 0;
    }

    u16 wcid = k->is_group ? (u16)MT7922_WTBL_RESERVED : (u16)MT7922_WTBL_STA_WCID;
    u8 muar = k->is_group ? 0x0Eu : 0u;

    MtStaBuilder sb;
    mt_sb_init(&sb, wcid, muar);

    /* STA_REC_KEY_V2 with 1 cipher (sizeof(MtStaRecSec) - sizeof(MtSecKey) = 44 bytes) */
    u16 tlv_len = (u16)(sizeof(MtStaRecSec) - sizeof(MtSecKey));

    MtStaRecSec *sec = (MtStaRecSec *)mt_sb_add(&sb, MT_STA_REC_KEY_V2, tlv_len, NULL, NULL);
    if (!sec) {
        return 0;
    }

    sec->add = 0u; /* SET_KEY = 0 in Connac2 ABI */
    sec->n_cipher = 1u;
    sec->key[0].cipher_id = MT_MCU_CIPHER_AES_CCMP;
    sec->key[0].cipher_len = (u8)sizeof(MtSecKey);
    sec->key[0].key_id = (u8)(k->id & 3u);
    sec->key[0].key_len = WLAN_KEY_LEN_CCMP;
    memcpy(sec->key[0].key, k->key, WLAN_KEY_LEN_CCMP);

    int ok = mt_mcu_send(sc, MT_MCU_UNI_CMD(MT_UNI_STA_REC_UPDATE), sb.buf, sb.len, 1, NULL, 0,
                         NULL, NULL);
    mt_zero_mem(&sb, sizeof sb);

    if (!ok) {
        kprintf("mt7922: STA_REC_KEY_V2 failed (group=%u id=%u); falling back to SW CCMP\n",
                k->is_group, k->id);
        return 0;
    }

    return 1; /* hardware CCMP active */
}

static int mt_op_tx_80211(void *ctx, const u8 *frame, u32 len, int high_prio, int encrypt_hw)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (!sc->fw_running || !frame || len < 24u || len > WIFI_MAX_FRAME) {
        return 0;
    }

    mt_tx_cleanup(sc, &sc->tx_data);

    if (sc->tx_data.queued + 1u >= sc->tx_data.ndesc - 1u) {
        if (sc->tx_err_log_cnt < 10) {
            sc->tx_err_log_cnt++;
            kprintf("mt7922: tx_data ring full (queued=%u tok=%u)\n", sc->tx_data.queued,
                    sc->tok_in_flight);
        }

        return 0;
    }

    /* Allocate a pre-mapped 32-bit DMA token slot (reclaim stale >5s slots if any dropped) */
    int tok_id = -1;
    u64 now_us = time_us();
    for (u32 i = 0; i < MT_NUM_TOKENS; i++) {
        if (sc->tok_used[i] && now_us - sc->tok_ts[i] > 5000000ull) {
            sc->tok_used[i] = 0;

            if (sc->tok_in_flight > 0) {
                sc->tok_in_flight--;
            }
        }

        if (!sc->tok_used[i] && tok_id < 0) {
            sc->tok_used[i] = 1;
            sc->tok_ts[i] = now_us;
            sc->tok_in_flight++;
            tok_id = (int)i;
        }
    }

    if (tok_id < 0) {
        if (sc->tx_err_log_cnt < 10) {
            sc->tx_err_log_cnt++;
            kprintf("mt7922: TX token pool exhausted (in_flight=%u)\n", sc->tok_in_flight);
        }

        return 0;
    }

    u8 fc0 = frame[0], fc1 = frame[1];
    u8 fc_type = (fc0 >> 2) & (FC0_TYPE_MASK >> 2);
    u8 fc_stype = (fc0 >> 4) & (FC0_SUBTYPE_MASK >> 4);
    int is_data = (fc_type == (FC0_TYPE_DATA >> 2));
    int is_qos = (is_data && (fc_stype & (FC0_SUB_QOS_DATA >> 4)));
    int is_mcast = (frame[4] & 1u) != 0;

    u32 hlen = is_qos ? 26u : 24u;

    if (is_qos && (fc1 & FC1_ORDER)) {
        hlen += 4u;
    }

    if ((fc1 & (FC1_TODS | FC1_FROMDS)) == (FC1_TODS | FC1_FROMDS)) {
        hlen += ETH_ALEN;
    }

    if (hlen > len) {
        sc->tok_used[tok_id] = 0;
        sc->tok_in_flight--;
        return 0;
    }

    u8 tid = is_qos ? (u8)(frame[24] & IEEE80211_QOS_CTL_TAG1D_MASK) : 0u;
    u16 wcid = (is_data && !is_mcast && sc->sta_active) ? (u16)MT7922_WTBL_STA_WCID
                                                        : (u16)MT7922_WTBL_GLOBAL_WCID;
    u8 q_idx = (!is_data || high_prio) ? MT_LMAC_ALTX0 : MT_LMAC_AC01;

    u8 *slot = sc->tok_buf[tok_id].cpu;
    u32 slot_pa = (u32)sc->tok_buf[tok_id].pa;
    u32 *txd = (u32 *)slot;
    MtHwTxp *txp = (MtHwTxp *)(slot + MT_TXD_SIZE);
    u8 *payload = slot + MT_TXD_SIZE + sizeof(MtHwTxp);

    memset(slot, 0, MT_TXD_SIZE + sizeof(MtHwTxp));
    memcpy(payload, frame, len);

    txd[0] =
        MT_TXD0_TX_BYTES(len + MT_TXD_SIZE) | MT_TXD0_PKT_FMT(MT_TX_TYPE_CT) | MT_TXD0_Q_IDX(q_idx);

    txd[1] = MT_TXD1_LONG_FORMAT | MT_TXD1_WLAN_IDX(wcid) | MT_TXD1_OWN_MAC(0u) |
             MT_TXD1_HDR_FORMAT(MT_HDR_FORMAT_802_11) | MT_TXD1_HDR_INFO(hlen / 2u) |
             MT_TXD1_TID(tid);

    u32 dw2 = MT_TXD2_FRAME_TYPE(fc_type) | MT_TXD2_SUB_TYPE(fc_stype) |
              (is_mcast ? MT_TXD2_MULTICAST : 0u);

    u32 dw3 = MT_TXD3_REM_TX_COUNT(15u);

    if (encrypt_hw) {
        dw3 |= MT_TXD3_PROTECT_FRAME;
    }

    if (is_mcast) {
        dw3 |= MT_TXD3_NO_ACK;
    }

    if (!is_data || is_mcast || high_prio) {
        u16 rate = (sc->cur_band == WIFI_BAND_5GHZ)
                       ? (u16)(MT_TX_RATE_MODE(MT_PHY_TYPE_OFDM) | MT_TX_RATE_IDX(11u)) /* 6 Mbps */
                       : (u16)(MT_TX_RATE_MODE(MT_PHY_TYPE_CCK) | MT_TX_RATE_IDX(0u));  /* 1 Mbps */
        dw2 |= MT_TXD2_FIX_RATE | MT_TXD2_HTC_VLD;
        dw3 |= MT_TXD3_BA_DISABLE;
        txd[6] = MT_TXD6_FIXED_BW | MT_TXD6_TX_RATE(rate);
    }

    txd[2] = dw2;
    txd[3] = dw3;
    txd[7] = MT_TXD7_TYPE(fc_type) | MT_TXD7_SUB_TYPE(fc_stype);

    txp->msdu_id[0] = (u16)((u32)tok_id | MT_MSDU_ID_VALID);
    txp->ptr[0].buf0 = slot_pa + MT_TXD_SIZE + (u32)sizeof(MtHwTxp);
    txp->ptr[0].len0 = (u16)((len & MT_TXD_LEN_MASK) | MT_TXD_LEN_LAST);

    if (!mt_tx_submit_raw(sc, &sc->tx_data, slot_pa, MT_TXD_SIZE + (u32)sizeof(MtHwTxp))) {
        sc->tok_used[tok_id] = 0;
        sc->tok_in_flight--;
        return 0;
    }

    sc->tx_frames++;
    return 1;
}

static void mt_op_diag(void *ctx)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    kprintf("  mt7922: dev=%04x:%04x chip=0x%04x rev=0x%02x fw=%s\n", sc->pci.vendor,
            sc->pci.device, sc->chip_id, sc->chip_rev, sc->fw_ver);
    kprintf("  mt7922: irq=%s vec=%d irqs=%llu mcu_ev=%llu fw_asserts=%llu\n",
            sc->msix ? "MSI-X" : "MSI", sc->irq_vec, sc->irqs, sc->mcu_events, sc->fw_asserts);
    kprintf("  mt7922: rx=%llu tx=%llu tx_done=%llu tok_inflight=%u chan=%u band=%u\n",
            sc->rx_frames, sc->tx_frames, sc->tx_completions, sc->tok_in_flight, sc->cur_chan,
            sc->cur_band);
    kprintf("  mt7922: state fw=%d dev=%d bss=%d sta=%d\n", sc->fw_running, sc->dev_active,
            sc->bss_active, sc->sta_active);
}

static void mt_op_quiesce(void *ctx)
{
    MtSoftc *sc = (MtSoftc *)ctx;
    if (!sc) {
        return;
    }

    sc->quiesced = 1;
    mt_stop_hw(sc);
}

static const WifiOps k_mt7922_ops = {
    mt_op_up,         mt_op_down,    mt_op_scan,     mt_op_auth_prep, mt_op_assoc_done,
    mt_op_disconnect, mt_op_set_key, mt_op_tx_80211, mt_op_diag,      mt_op_quiesce,
};

/* ----------------------------------------------------------- PCI Probe */

static int mt_dev_supported(u16 vendor, u16 dev)
{
    if (vendor == PCI_VENDOR_MEDIATEK) {
        switch (dev) {
        case PCI_DEV_MT7922_AMD:
        case PCI_DEV_MT7922:
        case PCI_DEV_MT7921:
        case PCI_DEV_MT7921_AMD:
        case PCI_DEV_MT7920: return 1;
        default: return 0;
        }
    }

    if (vendor == PCI_VENDOR_ITTIM && dev == PCI_DEV_MT7922) {
        return 1;
    }

    return 0;
}

static void mt_pick_firmware(MtSoftc *sc)
{
    if (sc->chip_id == 0x7922u) {
        kstrlcpy(sc->patch_name, "WIFI_MT7922_patch_mcu_1_1_hdr.bin", sizeof sc->patch_name);
        kstrlcpy(sc->ram_name, "WIFI_RAM_CODE_MT7922_1.bin", sizeof sc->ram_name);
    } else if (sc->chip_id == 0x7920u) {
        kstrlcpy(sc->patch_name, "WIFI_MT7961_patch_mcu_1a_2_hdr.bin", sizeof sc->patch_name);
        kstrlcpy(sc->ram_name, "WIFI_RAM_CODE_MT7961_1a.bin", sizeof sc->ram_name);
    } else {
        kstrlcpy(sc->patch_name, "WIFI_MT7961_patch_mcu_1_2_hdr.bin", sizeof sc->patch_name);
        kstrlcpy(sc->ram_name, "WIFI_RAM_CODE_MT7961_1.bin", sizeof sc->ram_name);
    }
}

static void mt_ring_free(MtRing *r)
{
    if (r->slots) {
        for (u32 i = 0; i < r->ndesc; i++) {
            mt_dma_free(&r->slots[i]);
        }
        u64 spages = ((u64)r->ndesc * sizeof(MtDmaBuf) + PAGE_SIZE - 1ull) / PAGE_SIZE;
        pages_free(r->slots, spages);
        r->slots = NULL;
    }

    mt_dma_free(&r->desc_dma);
}

static void mt_free_all_rings(MtSoftc *sc)
{
    mt_ring_free(&sc->tx_data);
    mt_ring_free(&sc->tx_fwdl);
    mt_ring_free(&sc->tx_mcu);
    mt_ring_free(&sc->rx_mcu);
    mt_ring_free(&sc->rx_mcu_wa);
    mt_ring_free(&sc->rx_data);
    for (u32 i = 0; i < MT_NUM_TOKENS; i++) {
        mt_dma_free(&sc->tok_buf[i]);
    }
}

static int mt_alloc_all_rings(MtSoftc *sc)
{
    if (!mt_ring_alloc(&sc->tx_data, MT_TX_RING_BASE + MT_TXQ_BAND0_HW * MT_RING_STRIDE,
                       MT_TX_DATA_NDESC, 0)) {
        goto fail;
    }

    if (!mt_ring_alloc(&sc->tx_fwdl, MT_TX_RING_BASE + MT_TXQ_FWDL_HW * MT_RING_STRIDE,
                       MT_TX_FWDL_NDESC, 1)) {
        goto fail;
    }

    if (!mt_ring_alloc(&sc->tx_mcu, MT_TX_RING_BASE + MT_TXQ_MCU_WM_HW * MT_RING_STRIDE,
                       MT_TX_MCU_NDESC, 1)) {
        goto fail;
    }

    if (!mt_ring_alloc(&sc->rx_mcu, MT_RX_RING_MCU_BASE, MT_RX_MCU_NDESC, 1)) {
        goto fail;
    }

    if (!mt_ring_alloc(&sc->rx_mcu_wa, MT_RX_RING_MCU_WA_BASE, MT_RX_MCU_WA_NDESC, 1)) {
        goto fail;
    }

    if (!mt_ring_alloc(&sc->rx_data, MT_RX_RING_DATA_BASE, MT_RX_DATA_NDESC, 1)) {
        goto fail;
    }

    for (u32 i = 0; i < MT_NUM_TOKENS; i++) {
        if (!mt_dma_alloc(&sc->tok_buf[i], MT_RING_BUF_SZ)) {
            goto fail;
        }
    }
    return 1;
fail:
    mt_free_all_rings(sc);
    return 0;
}

int mt7922_init(void)
{
    if (s_mt) {
        return 1;
    }

    PciDev d;
    int found = 0;

    for (int i = 0; pci_find_vendor(PCI_VENDOR_MEDIATEK, i, &d); i++) {
        if (d.class_code == PCI_BASE_CLASS_NETWORK &&
            d.subclass == (PCI_CLASS_NETWORK_OTHER & 0xFF) &&
            mt_dev_supported(d.vendor, d.device)) {
            found = 1;
            break;
        }
    }

    if (!found) {
        for (int i = 0; pci_find_vendor(PCI_VENDOR_ITTIM, i, &d); i++) {
            if (d.class_code == PCI_BASE_CLASS_NETWORK &&
                d.subclass == (PCI_CLASS_NETWORK_OTHER & 0xFF) &&
                mt_dev_supported(d.vendor, d.device)) {
                found = 1;
                break;
            }
        }
    }

    if (!found) {
        return 0;
    }

    u64 bar_sz = 0;

    u64 bar0 = pci_bar(&d, 0, &bar_sz);
    if (!bar0 || bar_sz < 0x100000u) {
        kprintf("mt7922: invalid BAR0 (pa=0x%llx sz=0x%llx)\n", bar0, bar_sz);
        return 0;
    }

    u64 sc_pages = (sizeof(MtSoftc) + PAGE_SIZE - 1ull) / PAGE_SIZE;

    MtSoftc *sc = (MtSoftc *)pages_alloc(sc_pages, 0);
    if (!sc) {
        return 0;
    }

    memset(sc, 0, sc_pages * PAGE_SIZE);
    sc->pci = d;

    pci_enable(&d);
    sc->mmio = (volatile u8 *)mmio_map(bar0, bar_sz);
    sc->mmio_size = bar_sz;

    if (!sc->mmio) {
        pages_free(sc, sc_pages);
        return 0;
    }

    /* Take driver ownership and identify ASIC revision */
    if (!mt_fw_pmctrl(sc) || !mt_drv_pmctrl(sc)) {
        pages_free(sc, sc_pages);
        return 0;
    }

    u32 raw_id = mt_l1_rr(sc, MT_HW_CHIPID) & 0xFFFFu;
    if (raw_id == 0x7961u && (mt_l1_rr(sc, MT_HW_BOUND) & MT_BIT(7))) {
        raw_id = PCI_DEV_MT7920;
    }

    sc->chip_id = (u16)raw_id;
    sc->chip_rev = (u8)(mt_l1_rr(sc, MT_HW_REV) & 0xFFu);
    mt_pick_firmware(sc);

    kprintf("mt7922: found %04x:%04x at %02x:%02x.%u (ASIC 0x%04x rev 0x%02x)\n", d.vendor,
            d.device, d.bus, d.dev, d.fn, sc->chip_id, sc->chip_rev);

    if (!mt_alloc_all_rings(sc)) {
        kprintf("mt7922: OOM allocating 32-bit WFDMA rings\n");
        pages_free(sc, sc_pages);
        return 0;
    }

    int vec = irq_alloc(mt_irq_handler, sc);
    if (vec < 0) {
        kprintf("mt7922: irq_alloc failed\n");
        mt_free_all_rings(sc);
        pages_free(sc, sc_pages);
        return 0;
    }

    if (pci_find_cap(&d, PCI_CAP_ID_MSIX) && pci_enable_msix(&d, 0, vec)) {
        sc->msix = 1;
        sc->irq_vec = vec;
    } else if (pci_find_cap(&d, PCI_CAP_ID_MSI) && pci_enable_msi(&d, vec)) {
        sc->msix = 0;
        sc->irq_vec = vec;
    } else {
        kprintf("mt7922: neither MSI-X nor MSI available\n");
        mt_free_all_rings(sc);
        pages_free(sc, sc_pages);
        return 0;
    }

    kstrlcpy(sc->wdev.netdev.model,
             sc->chip_id == 0x7922u ? "MediaTek Wi-Fi 6E MT7922" : "MediaTek Wi-Fi 6 MT7921",
             sizeof sc->wdev.netdev.model);
    ksnprintf(sc->wdev.netdev.loc, sizeof sc->wdev.netdev.loc, "%02x:%02x.%u", d.bus, d.dev, d.fn);
    kstrlcpy(sc->wdev.netdev.irq, sc->msix ? "MSI-X" : "MSI", sizeof sc->wdev.netdev.irq);
    sc->wdev.ops = &k_mt7922_ops;
    sc->wdev.hw_ctx = sc;

    if (!wifi_register(&sc->wdev)) {
        mt_free_all_rings(sc);
        pages_free(sc, sc_pages);
        return 0;
    }

    s_mt = sc;

    if (mt_op_up(sc)) {
        sc->wdev.hw_up = 1;
        sc->wdev.state = WIFI_STATE_IDLE;
    }

    return 1;
}
