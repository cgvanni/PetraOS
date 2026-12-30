/* iwl_ax201.c -- Intel 22000-series Wi-Fi 6 Gen2 driver (AX201 / AX200).
 *
 * Supports PCIe Gen2 TFH Intel Wi-Fi 6 adapters including Comet Lake-H CNVi
 * AX201 (8086:06f0), AX201 siblings (02f0, 34f0, 3df0, 43f0, 4df0, a0f0),
 * and discrete AX200 (8086:2723).
 *
 * Implements only WifiOps (wifi.h): hardware init, TLV API-77 firmware boot,
 * NVM MAC/channel query, UMAC scan, PHY/MAC/Binding/STA contexts, hardware
 * CCMP key installation, and TFH TX/RX rings. All 802.11 management and
 * WPA2-PSK logic lives cleanly in wifi_core.c.
 */
#include "wifi.h"
#include "iwl_ax201_reg.h"
#include "disk.h"
#include "file32.h"

#define IWL_FW_DIR       "C:\\PetraOS\\firmware\\iwlwifi"
#define IWL_MAX_FW_BYTES (4u << 20)
#define IWL_CMD_RESP_MAX 4096u
#define IWL_MAX_CMD_VERS 256

/* Note: IwlScanPeriodicParmsV1 layout inside IwlScanReqUmacV14:
 * schedule[2] is two packed { u16 interval; u8 iter_count; u8 reserved; } entries!
 * Let's verify offset via helper when filling periodic_params. */

typedef struct IwlFwSect {
    const u8 *data;
    u32 len;
    u32 devoff;
} IwlFwSect;

typedef struct IwlDmaBuf {
    u8 *cpu;
    u64 pa;
    u64 pages;
    u64 size;
} IwlDmaBuf;

typedef struct IwlCmdVer {
    u8 cmd;
    u8 group;
    u8 cmd_ver;
    u8 notif_ver;
} IwlCmdVer;

typedef struct IwlTxRing {
    int qid;
    u32 cur;
    u32 tail;
    u32 queued;
    IwlDmaBuf desc_dma;                   /* IwlTfhTfd[256] */
    IwlDmaBuf cmd_dma;                    /* IwlDeviceCmd[256] */
    IwlDmaBuf bc_dma;                     /* IwlScdBcTbl */
    IwlDmaBuf ext_dma[IWL_TX_RING_COUNT]; /* big cmd or data payload copy */
    u8 narrow_flag[IWL_TX_RING_COUNT];
    volatile int cmd_done[IWL_TX_RING_COUNT];
} IwlTxRing;

typedef struct IwlRxRing {
    u32 cur;
    IwlDmaBuf free_dma; /* u64[512] */
    IwlDmaBuf used_dma; /* u32[512] */
    IwlDmaBuf stat_dma; /* IwlRbStatus */
    IwlDmaBuf rbuf[IWL_RX_RING_COUNT];
} IwlRxRing;

typedef struct IwlSoftc {
    WifiDev wdev;
    PciDev pci;
    volatile u8 *mmio;
    u64 mmio_size;
    int msix;
    int irq_vec;
    int pcie_cap;

    u32 hw_rev;
    u32 hw_rf_id;
    int integrated;
    u32 ltr_delay;
    u32 xtal_latency;
    int low_latency_xtal;
    int ltr_enabled;

    /* Firmware metadata & DMA sections */
    char fw_name[64];
    char fw_ver[48];
    u8 *fw_raw;
    u64 fw_raw_pages;
    u32 fw_raw_size;
    IwlFwSect rt_sects[IWL_MAX_SECTS];
    int rt_nsects;
    u32 fw_phy_cfg;
    u32 ucode_api[4];
    u32 enabled_capa[8];
    IwlCmdVer cmd_vers[IWL_MAX_CMD_VERS];
    int n_cmd_vers;
    u32 max_scan_chans;
    u32 rate_n_flags_ver;

    IwlDmaBuf ctxt_dma;
    IwlDmaBuf fw_img_dma[IWL_MAX_DRAM_ENTRY * 2];
    int fw_img_cnt;
    IwlDmaBuf paging_dma[IWL_MAX_DRAM_ENTRY];
    int paging_cnt;
    IwlDmaBuf ict_dma;
    u32 ict_cur;
    int use_ict;

    /* Rings */
    IwlRxRing rxq;
    IwlTxRing txq[IWL_NUM_TXQ];

    /* Sync command response slots */
    u8 *cmd_resp_buf[IWL_TX_RING_COUNT];
    u32 cmd_resp_cap[IWL_TX_RING_COUNT];
    u32 cmd_resp_got[IWL_TX_RING_COUNT];
    int cmd_resp_fail[IWL_TX_RING_COUNT];

    /* Interrupt & boot state */
    u32 fh_mask, fh_init_mask;
    u32 hw_mask, hw_init_mask;
    u32 intmask;
    volatile int alive_intr;
    volatile int alive_ok;
    volatile int init_complete;
    int rfkill;
    int hw_err;
    int nic_locks;

    /* NVM / capabilities */
    u8 valid_tx_ant;
    u8 valid_rx_ant;
    int lar_enabled;
    int band_24_en;
    int band_52_en;
    int has_11n;
    int has_11ac;

    /* Active firmware context flags */
    int phy_active;
    int mac_active;
    int bind_active;
    int sta_active;
    int data_q_active;
    int sess_prot_active;
    u8 cur_chan;
    u8 cur_band;

    /* Diagnostics */
    u64 irqs;
    u64 rx_mpdus;
    u64 tx_completions;
    u64 fw_errors;
} IwlSoftc;

static IwlSoftc *s_iwl;

/* ----------------------------------------------------------- MMIO & PRPH */

static __inline u32 iwl_rd32(IwlSoftc *sc, u32 reg) { return *(volatile u32 *)(sc->mmio + reg); }

static __inline void iwl_wr32(IwlSoftc *sc, u32 reg, u32 val)
{
    *(volatile u32 *)(sc->mmio + reg) = val;
}

static __inline void iwl_wr8(IwlSoftc *sc, u32 reg, u8 val)
{
    *(volatile u8 *)(sc->mmio + reg) = val;
}

static __inline void iwl_setbits(IwlSoftc *sc, u32 reg, u32 bits)
{
    iwl_wr32(sc, reg, iwl_rd32(sc, reg) | bits);
}

static __inline void iwl_clrbits(IwlSoftc *sc, u32 reg, u32 bits)
{
    iwl_wr32(sc, reg, iwl_rd32(sc, reg) & ~bits);
}

static void iwl_udelay(u32 us)
{
    u64 end = time_us() + (u64)us;
    while (time_us() < end) {
        _mm_pause();
    }
}

static int iwl_poll_bit(IwlSoftc *sc, u32 reg, u32 bits, u32 mask, u32 timeout_us)
{
    u64 deadline = time_us() + (u64)timeout_us;
    for (;;) {
        if ((iwl_rd32(sc, reg) & mask) == (bits & mask)) {
            return 1;
        }

        if (time_us() >= deadline) {
            return 0;
        }

        iwl_udelay(10);
    }
}

static int iwl_nic_lock(IwlSoftc *sc)
{
    if (sc->nic_locks > 0) {
        sc->nic_locks++;
        return 1;
    }

    iwl_setbits(sc, IWL_CSR_GP_CNTRL, IWL_GP_MAC_ACCESS_REQ);
    iwl_udelay(2);

    if (iwl_poll_bit(sc, IWL_CSR_GP_CNTRL, IWL_GP_MAC_CLOCK_READY,
                     IWL_GP_MAC_CLOCK_READY | IWL_GP_GOING_TO_SLEEP, 15000)) {
        sc->nic_locks = 1;
        return 1;
    }

    iwl_clrbits(sc, IWL_CSR_GP_CNTRL, IWL_GP_MAC_ACCESS_REQ);
    kprintf("iwl: nic_lock timeout (GP_CNTRL=0x%08x)\n", iwl_rd32(sc, IWL_CSR_GP_CNTRL));
    return 0;
}

static void iwl_nic_unlock(IwlSoftc *sc)
{
    if (sc->nic_locks <= 0) {
        return;
    }

    sc->nic_locks--;

    if (sc->nic_locks == 0) {
        iwl_clrbits(sc, IWL_CSR_GP_CNTRL, IWL_GP_MAC_ACCESS_REQ);
    }
}

static u32 iwl_rd_prph(IwlSoftc *sc, u32 addr)
{
    iwl_wr32(sc, IWL_HBUS_TARG_PRPH_RADDR, (addr & 0x000FFFFFu) | (3u << 24));
    return iwl_rd32(sc, IWL_HBUS_TARG_PRPH_RDAT);
}

static void iwl_wr_prph(IwlSoftc *sc, u32 addr, u32 val)
{
    iwl_wr32(sc, IWL_HBUS_TARG_PRPH_WADDR, (addr & 0x000FFFFFu) | (3u << 24));
    iwl_wr32(sc, IWL_HBUS_TARG_PRPH_WDAT, val);
}

/* ----------------------------------------------------------- DMA helpers */

static int iwl_dma_alloc(IwlDmaBuf *d, u64 size)
{
    memset(d, 0, sizeof *d);

    if (!size) {
        return 1;
    }

    u64 pages = (size + PAGE_SIZE - 1ull) / PAGE_SIZE;

    u8 *p = (u8 *)pages_alloc(pages, 1); /* below 4 GB identity-mapped */
    if (!p) {
        return 0;
    }

    memset(p, 0, pages * PAGE_SIZE);
    d->cpu = p;
    d->pa = (u64)p;
    d->pages = pages;
    d->size = size;
    return 1;
}

static void iwl_dma_free(IwlDmaBuf *d)
{
    if (d->cpu && d->pages) {
        pages_free(d->cpu, d->pages);
    }

    memset(d, 0, sizeof *d);
}

/* ----------------------------------------------------------- FW metadata */

static int iwl_has_api(const IwlSoftc *sc, u32 bit)
{
    if (bit >= 128u) {
        return 0;
    }

    return (sc->ucode_api[bit / 32u] & (1u << (bit & 31u))) != 0;
}

static int iwl_has_capa(const IwlSoftc *sc, u32 bit)
{
    if (bit >= 256u) {
        return 0;
    }

    return (sc->enabled_capa[bit / 32u] & (1u << (bit & 31u))) != 0;
}

static u8 iwl_cmd_ver(const IwlSoftc *sc, u8 grp, u8 cmd)
{
    for (int i = 0; i < sc->n_cmd_vers; i++) {
        if (sc->cmd_vers[i].group == grp && sc->cmd_vers[i].cmd == cmd) {
            return sc->cmd_vers[i].cmd_ver;
        }
    }
    return IWL_FW_CMD_VER_UNKNOWN;
}

static u8 iwl_notif_ver(const IwlSoftc *sc, u8 grp, u8 cmd)
{
    for (int i = 0; i < sc->n_cmd_vers; i++) {
        if (sc->cmd_vers[i].group == grp && sc->cmd_vers[i].cmd == cmd) {
            return sc->cmd_vers[i].notif_ver;
        }
    }
    return IWL_FW_CMD_VER_UNKNOWN;
}

static u8 iwl_valid_tx_ant(const IwlSoftc *sc)
{
    u8 a = (u8)((sc->fw_phy_cfg >> FW_PHY_CFG_TX_CHAIN_POS) &
                (FW_PHY_CFG_TX_CHAIN >> FW_PHY_CFG_TX_CHAIN_POS));

    if (sc->valid_tx_ant) {
        a &= sc->valid_tx_ant;
    }

    return a ? a : 3u;
}

static u8 iwl_valid_rx_ant(const IwlSoftc *sc)
{
    u8 a = (u8)((sc->fw_phy_cfg >> FW_PHY_CFG_RX_CHAIN_POS) &
                (FW_PHY_CFG_RX_CHAIN >> FW_PHY_CFG_RX_CHAIN_POS));

    if (sc->valid_rx_ant) {
        a &= sc->valid_rx_ant;
    }

    return a ? a : 3u;
}

/* ----------------------------------------------------------- TLV parser */

static int iwl_load_fw_file(IwlSoftc *sc)
{
    if (sc->fw_raw) {
        return 1;
    }

    if (!fs_mounted()) {
        kprintf("iwl: filesystem not mounted; cannot load %s\n", sc->fw_name);
        return 0;
    }

    char path[VFS_PATH];
    ksnprintf(path, sizeof path, "%s\\%s", IWL_FW_DIR, sc->fw_name);
    FsStat st;

    if (vfs_stat(path, &st) != FS_OK || (st.attr & FS_ATTR_DIR) || st.size < 96 ||
        st.size > IWL_MAX_FW_BYTES) {
        kprintf("iwl: firmware not found or invalid: %s\n", path);
        return 0;
    }

    u64 np = (st.size + PAGE_SIZE - 1ull) / PAGE_SIZE;

    u8 *buf = (u8 *)pages_alloc(np, 0);
    if (!buf) {
        return 0;
    }

    if (vfs_read_file(path, buf, (usize)st.size) != (i64)st.size) {
        pages_free(buf, np);
        kprintf("iwl: failed reading %s\n", path);
        return 0;
    }

    /* Validate 88-byte iwl_tlv_ucode_header */
    u32 zero = *(const u32 *)(buf + 0);
    u32 magic = *(const u32 *)(buf + 4);
    u32 ver = *(const u32 *)(buf + 72);

    if (zero != 0 || magic != IWL_TLV_UCODE_MAGIC) {
        pages_free(buf, np);
        kprintf("iwl: bad firmware magic in %s\n", path);
        return 0;
    }

    sc->fw_raw = buf;
    sc->fw_raw_pages = np;
    sc->fw_raw_size = (u32)st.size;
    sc->rt_nsects = 0;
    sc->n_cmd_vers = 0;
    sc->max_scan_chans = 42;
    memset(sc->ucode_api, 0, sizeof sc->ucode_api);
    memset(sc->enabled_capa, 0, sizeof sc->enabled_capa);
    ksnprintf(sc->fw_ver, sizeof sc->fw_ver, "%u.%u.%u", (ver >> 24) & 0xFFu, (ver >> 16) & 0xFFu,
              ver & 0xFFu);

    u64 off = 88;
    while (off + 8 <= st.size) {
        u32 ttype = *(const u32 *)(buf + off);
        u32 tlen = *(const u32 *)(buf + off + 4);
        off += 8;

        if ((u64)tlen > st.size - off) {
            break;
        }

        const u8 *val = buf + off;

        switch (ttype) {
        case IWL_TLV_SEC_RT:
            if (tlen >= 4 && sc->rt_nsects < IWL_MAX_SECTS) {
                sc->rt_sects[sc->rt_nsects].devoff = *(const u32 *)val;
                sc->rt_sects[sc->rt_nsects].data = val + 4;
                sc->rt_sects[sc->rt_nsects].len = tlen - 4u;
                sc->rt_nsects++;
            }

            break;
        case IWL_TLV_PHY_SKU:
            if (tlen == 4) {
                sc->fw_phy_cfg = *(const u32 *)val;
            }

            break;
        case IWL_TLV_API_CHANGES_SET:
            if (tlen == 8) {
                u32 idx = *(const u32 *)(val + 0);
                u32 fl = *(const u32 *)(val + 4);

                if (idx < 4) {
                    sc->ucode_api[idx] |= fl;
                }
            }

            break;
        case IWL_TLV_ENABLED_CAPA:
            if (tlen == 8) {
                u32 idx = *(const u32 *)(val + 0);
                u32 fl = *(const u32 *)(val + 4);

                if (idx < 8) {
                    sc->enabled_capa[idx] |= fl;
                }
            }

            break;
        case IWL_TLV_N_SCAN_CHANNELS:
            if (tlen == 4) {
                sc->max_scan_chans = *(const u32 *)val;
            }

            break;
        case IWL_TLV_FW_VERSION:
            if (tlen == 12) {
                u32 maj = *(const u32 *)(val + 0);
                u32 min = *(const u32 *)(val + 4);
                u32 api = *(const u32 *)(val + 8);
                ksnprintf(sc->fw_ver, sizeof sc->fw_ver, "%u.%08x.%u", maj, min, api);
            }

            break;
        case IWL_TLV_CMD_VERSIONS: {
            u32 cnt = tlen / 4u;
            if (cnt > IWL_MAX_CMD_VERS) {
                cnt = IWL_MAX_CMD_VERS;
            }

            memcpy(sc->cmd_vers, val, (usize)cnt * 4u);
            sc->n_cmd_vers = (int)cnt;
            break;
        }
        default: break;
        }

        u64 adv = ((u64)tlen + 3ull) & ~3ull;
        if (adv > st.size - off) {
            break;
        }

        off += adv;
    }

    if (sc->rt_nsects < 3) {
        kprintf("iwl: firmware %s missing RT sections (%d)\n", sc->fw_name, sc->rt_nsects);
        pages_free(sc->fw_raw, sc->fw_raw_pages);
        sc->fw_raw = NULL;
        sc->fw_raw_pages = 0;
        sc->fw_raw_size = 0;
        return 0;
    }

    kprintf("iwl: loaded %s (fw %s, %d RT sections, phy_cfg=0x%08x)\n", sc->fw_name, sc->fw_ver,
            sc->rt_nsects, sc->fw_phy_cfg);
    return 1;
}

/* ----------------------------------------------------------- Rings */

static void iwl_update_rx_desc(IwlSoftc *sc, u32 idx)
{
    u64 *desc = (u64 *)sc->rxq.free_dma.cpu;
    desc[idx] = sc->rxq.rbuf[idx].pa | (u64)(idx & 0x0FFFu);
}

static int iwl_alloc_rings(IwlSoftc *sc)
{
    if (!iwl_dma_alloc(&sc->rxq.free_dma, (u64)IWL_RX_RING_COUNT * sizeof(u64))) {
        return 0;
    }

    if (!iwl_dma_alloc(&sc->rxq.used_dma, (u64)IWL_RX_RING_COUNT * sizeof(u32))) {
        return 0;
    }

    if (!iwl_dma_alloc(&sc->rxq.stat_dma, sizeof(IwlRbStatus))) {
        return 0;
    }

    for (u32 i = 0; i < IWL_RX_RING_COUNT; i++) {
        if (!iwl_dma_alloc(&sc->rxq.rbuf[i], IWL_RBUF_SIZE)) {
            return 0;
        }

        iwl_update_rx_desc(sc, i);
    }

    for (int q = 0; q < IWL_NUM_TXQ; q++) {
        IwlTxRing *r = &sc->txq[q];
        r->qid = q;

        if (!iwl_dma_alloc(&r->desc_dma, (u64)IWL_TX_RING_COUNT * sizeof(IwlTfhTfd))) {
            return 0;
        }

        if (!iwl_dma_alloc(&r->cmd_dma, (u64)IWL_TX_RING_COUNT * sizeof(IwlDeviceCmd))) {
            return 0;
        }

        if (!iwl_dma_alloc(&r->bc_dma, sizeof(IwlScdBcTbl))) {
            return 0;
        }
    }

    if (!iwl_dma_alloc(&sc->ctxt_dma, sizeof(IwlContextInfo))) {
        return 0;
    }

    if (!iwl_dma_alloc(&sc->ict_dma, 4096)) {
        return 0;
    }

    return 1;
}

static void iwl_reset_tx_ring(IwlTxRing *r)
{
    for (u32 i = 0; i < IWL_TX_RING_COUNT; i++) {
        iwl_dma_free(&r->ext_dma[i]);
        r->cmd_done[i] = 0;
        r->narrow_flag[i] = 0;
    }

    if (r->desc_dma.cpu) {
        memset(r->desc_dma.cpu, 0, r->desc_dma.size);
    }

    if (r->bc_dma.cpu) {
        memset(r->bc_dma.cpu, 0, r->bc_dma.size);
    }

    r->cur = 0;
    r->tail = 0;
    r->queued = 0;
}

static void iwl_reset_rx_ring(IwlSoftc *sc)
{
    sc->rxq.cur = 0;

    if (sc->rxq.stat_dma.cpu) {
        memset(sc->rxq.stat_dma.cpu, 0, sizeof(IwlRbStatus));
    }

    for (u32 i = 0; i < IWL_RX_RING_COUNT; i++) {
        iwl_update_rx_desc(sc, i);
    }
}

static void iwl_free_fw_img(IwlSoftc *sc)
{
    for (int i = 0; i < sc->fw_img_cnt; i++) {
        iwl_dma_free(&sc->fw_img_dma[i]);
    }
    sc->fw_img_cnt = 0;
}

static void iwl_free_paging(IwlSoftc *sc)
{
    for (int i = 0; i < sc->paging_cnt; i++) {
        iwl_dma_free(&sc->paging_dma[i]);
    }
    sc->paging_cnt = 0;
}

/* ----------------------------------------------------------- Interrupts */

static void iwl_disable_irqs(IwlSoftc *sc)
{
    if (sc->msix) {
        iwl_wr32(sc, IWL_CSR_MSIX_FH_MASK, sc->fh_init_mask ? sc->fh_init_mask : ~0u);
        iwl_wr32(sc, IWL_CSR_MSIX_HW_MASK, sc->hw_init_mask ? sc->hw_init_mask : ~0u);
    } else {
        iwl_wr32(sc, IWL_CSR_INT_MASK, 0);
        iwl_wr32(sc, IWL_CSR_INT, ~0u);
        iwl_wr32(sc, IWL_CSR_FH_INT_STATUS, ~0u);
    }
}

static void iwl_conf_msix_hw(IwlSoftc *sc, int stopped)
{
    if (!sc->msix) {
        if (!stopped && iwl_nic_lock(sc)) {
            iwl_wr_prph(sc, IWL_UREG_CHICK, IWL_UREG_CHICK_MSI_EN);
            iwl_nic_unlock(sc);
        }

        return;
    }

    if (!stopped && iwl_nic_lock(sc)) {
        iwl_wr_prph(sc, IWL_UREG_CHICK, IWL_UREG_CHICK_MSIX_EN);
        iwl_nic_unlock(sc);
    }

    iwl_wr32(sc, IWL_CSR_MSIX_FH_MASK, ~0u);
    iwl_wr32(sc, IWL_CSR_MSIX_HW_MASK, ~0u);

    u8 v = IWL_MSIX_NON_AUTO_CLEAR; /* vector 0 */
    iwl_wr8(sc, IWL_CSR_MSIX_RX_IVAR(0), v);
    iwl_wr8(sc, IWL_CSR_MSIX_RX_IVAR(1), v);

    static const u8 ivars[] = {
        IWL_IVAR_D2S_CH0, IWL_IVAR_D2S_CH1,  IWL_IVAR_S2D,        IWL_IVAR_FH_ERR,
        IWL_IVAR_ALIVE,   IWL_IVAR_WAKEUP,   IWL_IVAR_RESET_DONE, IWL_IVAR_CT_KILL,
        IWL_IVAR_RF_KILL, IWL_IVAR_PERIODIC, IWL_IVAR_SW_ERR,     IWL_IVAR_SW_ERR_V2,
        IWL_IVAR_SCD,     IWL_IVAR_FH_TX,    IWL_IVAR_HW_ERR,     IWL_IVAR_HAP};
    for (usize i = 0; i < ARRAY_LEN(ivars); i++) {
        iwl_wr8(sc, IWL_CSR_MSIX_IVAR(ivars[i]), v);
    }

    u32 fh_en = IWL_MSIX_FH_Q0 | IWL_MSIX_FH_Q1 | IWL_MSIX_FH_D2S_CH0 | IWL_MSIX_FH_D2S_CH1 |
                IWL_MSIX_FH_S2D | IWL_MSIX_FH_ERR;
    u32 hw_en = IWL_MSIX_HW_ALIVE | IWL_MSIX_HW_WAKEUP | IWL_MSIX_HW_RESET_DONE |
                IWL_MSIX_HW_CT_KILL | IWL_MSIX_HW_RF_KILL | IWL_MSIX_HW_PERIODIC |
                IWL_MSIX_HW_SW_ERR | IWL_MSIX_HW_SW_ERR_V2 | IWL_MSIX_HW_SCD | IWL_MSIX_HW_FH_TX |
                IWL_MSIX_HW_HW_ERR | IWL_MSIX_HW_HAP;

    iwl_clrbits(sc, IWL_CSR_MSIX_FH_MASK, fh_en);
    iwl_clrbits(sc, IWL_CSR_MSIX_HW_MASK, hw_en);

    sc->fh_init_mask = ~iwl_rd32(sc, IWL_CSR_MSIX_FH_MASK);
    sc->fh_mask = sc->fh_init_mask;
    sc->hw_init_mask = ~iwl_rd32(sc, IWL_CSR_MSIX_HW_MASK);
    sc->hw_mask = sc->hw_init_mask;
}

static void iwl_enable_fwload_irqs(IwlSoftc *sc)
{
    if (sc->msix) {
        sc->hw_mask = IWL_MSIX_HW_ALIVE;
        sc->fh_mask = sc->fh_init_mask;
        iwl_wr32(sc, IWL_CSR_MSIX_HW_MASK, ~sc->hw_mask);
        iwl_wr32(sc, IWL_CSR_MSIX_FH_MASK, ~sc->fh_mask);
    } else {
        sc->intmask = IWL_INT_ALIVE | IWL_INT_FH_RX;
        iwl_wr32(sc, IWL_CSR_INT_MASK, sc->intmask);
    }
}

static void iwl_enable_irqs(IwlSoftc *sc)
{
    if (sc->msix) {
        sc->hw_mask = sc->hw_init_mask;
        sc->fh_mask = sc->fh_init_mask;
        iwl_wr32(sc, IWL_CSR_MSIX_FH_MASK, ~sc->fh_mask);
        iwl_wr32(sc, IWL_CSR_MSIX_HW_MASK, ~sc->hw_mask);
    } else {
        sc->intmask = IWL_INT_INI_MASK;
        iwl_wr32(sc, IWL_CSR_INT_MASK, sc->intmask);
    }
}

/* ----------------------------------------------------------- TX / Command */

static void iwl_tx_update_bc(IwlTxRing *r, u32 idx, u16 byte_cnt, u16 num_tbs)
{
    u32 filled = 2u + (u32)num_tbs * (u32)sizeof(IwlTfhTb);

    u32 chunks = ((filled + 63u) / 64u);
    if (chunks > 0) {
        chunks--;
    }

    u16 dws = (u16)((byte_cnt + 3u) / 4u);
    IwlScdBcTbl *bc = (IwlScdBcTbl *)r->bc_dma.cpu;
    bc->tfd_offset[idx] = (u16)(dws | (chunks << 12));
}

static int iwl_send_cmd(IwlSoftc *sc, u32 wide_id, const void *payload, u32 plen, void *resp_out,
                        u32 resp_cap, u32 *resp_got, int async)
{
    IwlTxRing *r = &sc->txq[IWL_DQA_CMD_Q];
    if (sc->hw_err || r->queued >= IWL_TX_RING_COUNT - 4 || plen > 4000u) {
        return 0;
    }

    u32 idx = r->cur;
    u8 ver = (u8)((wide_id >> 16) & 0xFFu);
    u8 grp = (u8)((wide_id >> 8) & 0xFFu);
    u8 op = (u8)(wide_id & 0xFFu);
    int narrow = 0;

    if (grp == 0) {
        grp = IWL_GRP_LONG;
        narrow = 1;
    }

    r->narrow_flag[idx] = (u8)narrow;
    r->cmd_done[idx] = 0;
    sc->cmd_resp_buf[idx] = async ? NULL : (u8 *)resp_out;
    sc->cmd_resp_cap[idx] = (async || !resp_out) ? 0 : resp_cap;
    sc->cmd_resp_got[idx] = 0;
    sc->cmd_resp_fail[idx] = 0;

    u32 hdrlen = (u32)sizeof(IwlCmdHdrWide);
    u32 totlen = hdrlen + plen;
    IwlDeviceCmd *cmd;
    u64 paddr;

    if (plen > sizeof(cmd->wide.data)) {
        iwl_dma_free(&r->ext_dma[idx]);

        if (!iwl_dma_alloc(&r->ext_dma[idx], totlen)) {
            sc->cmd_resp_buf[idx] = NULL;
            return 0;
        }

        cmd = (IwlDeviceCmd *)r->ext_dma[idx].cpu;
        paddr = r->ext_dma[idx].pa;
    } else {
        cmd = ((IwlDeviceCmd *)r->cmd_dma.cpu) + idx;
        paddr = r->cmd_dma.pa + (u64)idx * sizeof(IwlDeviceCmd);
    }

    memset(&cmd->wide.hdr, 0, sizeof(cmd->wide.hdr));
    cmd->wide.hdr.opcode = op;
    cmd->wide.hdr.group_id = grp;
    cmd->wide.hdr.idx = (u8)idx;
    cmd->wide.hdr.qid = (u8)r->qid;
    cmd->wide.hdr.length = (u16)plen;
    cmd->wide.hdr.version = ver;

    if (plen && payload) {
        memcpy(cmd->wide.data, payload, plen);
    }

    IwlTfhTfd *tfd = ((IwlTfhTfd *)r->desc_dma.cpu) + idx;
    memset(tfd, 0, sizeof *tfd);
    u16 tb0 = (u16)(totlen < IWL_FIRST_TB_SIZE ? totlen : IWL_FIRST_TB_SIZE);
    tfd->tbs[0].tb_len = tb0;
    tfd->tbs[0].addr = paddr;

    if (totlen > IWL_FIRST_TB_SIZE) {
        tfd->tbs[1].tb_len = (u16)(totlen - IWL_FIRST_TB_SIZE);
        tfd->tbs[1].addr = paddr + IWL_FIRST_TB_SIZE;
        tfd->num_tbs = 2;
    } else {
        tfd->num_tbs = 1;
    }

    _mm_sfence();
    r->queued++;
    r->cur = (r->cur + 1u) % IWL_TX_RING_COUNT;
    iwl_wr32(sc, IWL_HBUS_TARG_WRPTR, ((u32)r->qid << 16) | r->cur);

    if (async) {
        return 1;
    }

    u64 deadline = time_us() + 2000000ull;
    while (!r->cmd_done[idx] && !sc->hw_err && time_us() < deadline) {
        sched_sleep((void *)&r->cmd_done[idx], 10);
    }

    sc->cmd_resp_buf[idx] = NULL;
    sc->cmd_resp_cap[idx] = 0;

    if (!r->cmd_done[idx]) {
        kprintf("iwl: cmd 0x%04x timed out (idx=%u)\n", wide_id, idx);
        return 0;
    }

    if (sc->cmd_resp_fail[idx]) {
        kprintf("iwl: cmd 0x%04x failed by firmware\n", wide_id);
        return 0;
    }

    if (resp_got) {
        *resp_got = sc->cmd_resp_got[idx];
    }

    return 1;
}

static int iwl_send_cmd_status(IwlSoftc *sc, u32 wide_id, const void *payload, u32 plen,
                               u32 *st_out)
{
    u8 rsp[16];

    u32 got = 0;
    if (!iwl_send_cmd(sc, wide_id, payload, plen, rsp, sizeof rsp, &got, 0)) {
        return 0;
    }

    if (got < 4) {
        return 0;
    }

    if (st_out) {
        *st_out = *(const u32 *)rsp;
    }

    return 1;
}

/* ----------------------------------------------------------- RX Handling */

static void iwl_txq_advance(IwlSoftc *sc, IwlTxRing *r, u32 ssn)
{
    (void)sc;
    ssn %= IWL_TX_RING_COUNT;
    u32 dist = (ssn - r->tail) & (IWL_TX_RING_COUNT - 1u);

    u32 pending = (r->cur - r->tail) & (IWL_TX_RING_COUNT - 1u);
    if (dist == 0 || dist > pending) {
        return;
    }

    while (r->tail != ssn) {
        IwlTfhTfd *tfd = ((IwlTfhTfd *)r->desc_dma.cpu) + r->tail;
        u16 ntbs = tfd->num_tbs & 0x1Fu;
        for (u16 i = 1; i < ntbs && i < IWL_TFH_NUM_TBS; i++) {
            tfd->tbs[i].tb_len = 0;
            tfd->tbs[i].addr = 0;
        }
        tfd->num_tbs = 1;
        iwl_tx_update_bc(r, r->tail, 0, 0);
        iwl_dma_free(&r->ext_dma[r->tail]);

        if (r->queued > 0) {
            r->queued--;
        }

        r->tail = (r->tail + 1u) % IWL_TX_RING_COUNT;
    }
}

static void iwl_handle_rx_mpdu(IwlSoftc *sc, const u8 *pkt_data, u32 max_len)
{
    if (max_len < sizeof(IwlRxMpduDescV1)) {
        return;
    }

    const IwlRxMpduDescV1 *d = (const IwlRxMpduDescV1 *)pkt_data;

    u32 st = d->status;
    if (!(st & IWL_RX_ST_CRC_OK) || !(st & IWL_RX_ST_OVERRUN_OK)) {
        return;
    }

    u32 mpdu_len = d->mpdu_len;
    if (mpdu_len < 16 || mpdu_len > max_len - (u32)sizeof(IwlRxMpduDescV1)) {
        return;
    }

    if (mpdu_len > WIFI_MAX_FRAME) {
        return;
    }

    static u8 frame_buf[WIFI_MAX_FRAME];
    const u8 *raw = pkt_data + sizeof(IwlRxMpduDescV1);
    u32 flen = mpdu_len;

    if (d->mac_flags2 & IWL_RX_MFLG2_PAD) {
        /* Hardware inserted 2 bytes of alignment padding after MAC header (+ CCMP IV). */
        u32 hlen = 24;

        u8 fc0 = raw[0], fc1 = raw[1];
        if ((fc0 & FC0_TYPE_MASK) == FC0_TYPE_DATA && (fc0 & FC0_SUB_QOS_DATA)) {
            hlen += IEEE80211_QOS_CTL_LEN;

            if (fc1 & FC1_ORDER) {
                hlen += 4; /* HT Control (Order bit) */
            }
        }

        if ((fc1 & (FC1_TODS | FC1_FROMDS)) == (FC1_TODS | FC1_FROMDS)) {
            hlen += ETH_ALEN;
        }

        if ((st & IWL_RX_ST_SEC_MSK) == IWL_RX_ST_SEC_CCM) {
            hlen += IEEE80211_CCMP_HDR_LEN;
        }

        if (hlen + 2u > flen) {
            return;
        }

        memcpy(frame_buf, raw, hlen);
        memcpy(frame_buf + hlen, raw + hlen + 2u, flen - hlen - 2u);
        flen -= 2u;
    } else {
        memcpy(frame_buf, raw, flen);
    }

    /* Hardware de-aggregates A-MSDUs into individual frames; clear stale A-MSDU bit. */
    int rx_flags = 0;

    if ((d->mac_flags2 & IWL_RX_MFLG2_AMSDU) && (frame_buf[0] & FC0_TYPE_MASK) == FC0_TYPE_DATA &&
        (frame_buf[0] & FC0_SUB_QOS_DATA) && flen >= 26) {
        u32 qoff =
            ((frame_buf[1] & (FC1_TODS | FC1_FROMDS)) == (FC1_TODS | FC1_FROMDS)) ? 30u : 24u;
        if (qoff + 2u <= flen) {
            frame_buf[qoff] &= (u8)~IEEE80211_QOS_CTL_A_MSDU_PRESENT;
        }

        if ((d->amsdu_info & IWL_RX_MPDU_AMSDU_SUBFRAME_IDX_MASK) > 0) {
            rx_flags |= WIFI_RX_HWDEC_SAME_PN;
        }
    }

    if (frame_buf[1] & FC1_PROTECTED) { /* Protected bit */
        if ((st & IWL_RX_ST_SEC_MSK) == IWL_RX_ST_SEC_CCM && (st & IWL_RX_ST_DEC_DONE)) {
            if (!(st & IWL_RX_ST_MIC_OK)) {
                return; /* drop bad hardware MIC */
            }

            rx_flags |= WIFI_RX_HWDEC;
        }
    }

    int ea = d->energy_a ? -(int)d->energy_a : -127;
    int eb = d->energy_b ? -(int)d->energy_b : -127;

    int rssi = ea > eb ? ea : eb;
    if (rssi < -127) {
        rssi = -127;
    }

    if (rssi > 0) {
        rssi = 0;
    }

    sc->rx_mpdus++;
    wifi_rx_80211(&sc->wdev, frame_buf, flen, (i8)rssi, d->channel, d->gp2_on_air_rise, rx_flags);
}

static void iwl_process_rx_buf(IwlSoftc *sc, const u8 *buf)
{
    u32 offset = 0;
    const u32 minsz = 8u; /* len_n_flags(4) + hdr(4) */

    while (offset + minsz <= IWL_RBUF_SIZE) {
        const IwlRxPkt *pkt = (const IwlRxPkt *)(buf + offset);

        u32 lnf = pkt->len_n_flags;
        if ((lnf & IWL_RSCSR_SIZE_MSK) == 0 || (lnf & ~IWL_RSCSR_SIZE_MSK) == IWL_RSCSR_INVALID) {
            break;
        }

        u32 pkt_len = 4u + (lnf & IWL_RSCSR_SIZE_MSK);
        if (pkt_len < minsz || pkt_len > IWL_RBUF_SIZE - offset) {
            break;
        }

        u8 qid = pkt->hdr.qid;
        u8 idx = pkt->hdr.idx;
        u32 code = IWL_WIDE_ID(pkt->hdr.flags, pkt->hdr.code);
        u32 pay_len = pkt_len - minsz;

        /* Unwrap LONG_GROUP back to legacy narrow opcode for narrow commands. */
        if ((code >> 8) == IWL_GRP_LONG && (qid & 0x7Fu) == IWL_DQA_CMD_Q) {
            if (sc->txq[IWL_DQA_CMD_Q].narrow_flag[idx]) {
                code &= 0xFFu;
            }
        }

        switch (code) {
        case IWL_CMD_ALIVE:
            if (pay_len >= 4) {
                u16 st = *(const u16 *)(pkt->data);
                sc->alive_ok = (st == IWL_ALIVE_STATUS_OK) ? 1 : 0;
            }

            sc->alive_intr = 1;
            sched_wake((void *)&sc->alive_intr);
            break;

        case IWL_CMD_INIT_COMPLETE:
            sc->init_complete = 1;
            sched_wake((void *)&sc->init_complete);
            break;

        case IWL_CMD_RX_MPDU: iwl_handle_rx_mpdu(sc, pkt->data, pay_len); break;

        case IWL_CMD_TX:
            if (pay_len >= sizeof(IwlTxResp)) {
                const IwlTxResp *tr = (const IwlTxResp *)pkt->data;
                u8 tq = qid & 0x7Fu;

                u32 ssn_off = (u32)(sizeof(IwlTxResp) - 4u) + (u32)tr->frame_count * 4u;
                if (tq != IWL_DQA_CMD_Q && tq < IWL_NUM_TXQ && tr->frame_count <= 1 &&
                    ssn_off + 4u <= pay_len) {
                    u32 ssn = *(const u32 *)(pkt->data + ssn_off);
                    if (ssn < IWL_TX_RING_COUNT) {
                        iwl_txq_advance(sc, &sc->txq[tq], ssn);
                    }

                    sc->tx_completions++;
                }
            }

            break;

        case IWL_CMD_SCAN_COMPLETE_UMAC:
        case IWL_CMD_SCAN_ITER_COMPLETE: wifi_scan_done(&sc->wdev); break;

        case IWL_CMD_REPLY_ERROR:
            sc->fw_errors++;

            if (pay_len >= 8) {
                kprintf("iwl: FW REPLY_ERROR type=0x%x cmd=0x%x\n", *(const u32 *)pkt->data,
                        pkt->data[4]);
            }

            break;

        default:
            /* Copy response payload for synchronous command callers if requested. */
            if (!(qid & 0x80u) && qid == IWL_DQA_CMD_Q) {
                if (pkt->hdr.flags & IWL_CMD_FAILED_MSK) {
                    sc->cmd_resp_fail[idx] = 1;
                } else if (sc->cmd_resp_buf[idx] && sc->cmd_resp_cap[idx] > 0) {
                    u32 copy = pay_len < sc->cmd_resp_cap[idx] ? pay_len : sc->cmd_resp_cap[idx];
                    if (copy) {
                        memcpy(sc->cmd_resp_buf[idx], pkt->data, copy);
                    }

                    sc->cmd_resp_got[idx] = copy;
                }
            }

            break;
        }

        if (!(qid & 0x80u) && qid == IWL_DQA_CMD_Q) {
            IwlTxRing *cr = &sc->txq[IWL_DQA_CMD_Q];
            iwl_dma_free(&cr->ext_dma[idx]);

            if (cr->queued > 0) {
                cr->queued--;
            }

            cr->cmd_done[idx] = 1;
            sched_wake((void *)&cr->cmd_done[idx]);
        }

        offset += (pkt_len + IWL_RSCSR_ALIGN - 1u) & ~(IWL_RSCSR_ALIGN - 1u);
    }
}

static void iwl_notif_intr(IwlSoftc *sc)
{
    const IwlRbStatus *st = (const IwlRbStatus *)sc->rxq.stat_dma.cpu;
    u32 hw = (u32)(st->closed_rb_num & 0x0FFFu) % IWL_RX_RING_COUNT;
    while (sc->rxq.cur != hw) {
        iwl_process_rx_buf(sc, sc->rxq.rbuf[sc->rxq.cur].cpu);
        iwl_update_rx_desc(sc, sc->rxq.cur);
        sc->rxq.cur = (sc->rxq.cur + 1u) % IWL_RX_RING_COUNT;
    }
    u32 trig = (hw == 0) ? (IWL_RX_RING_COUNT - 1u) : (hw - 1u);
    iwl_wr32(sc, IWL_RFH_Q0_FRBDCB_WIDX_TRG, trig & ~7u);
}

static void iwl_irq_handler(void *arg)
{
    IwlSoftc *sc = (IwlSoftc *)arg;
    if (!sc || !sc->mmio) {
        return;
    }

    sc->irqs++;

    if (sc->msix) {
        u32 fh = iwl_rd32(sc, IWL_CSR_MSIX_FH_CAUSES);
        u32 hw = iwl_rd32(sc, IWL_CSR_MSIX_HW_CAUSES);
        iwl_wr32(sc, IWL_CSR_MSIX_FH_CAUSES, fh);
        iwl_wr32(sc, IWL_CSR_MSIX_HW_CAUSES, hw);
        fh &= sc->fh_mask;
        hw &= sc->hw_mask;

        if (hw & IWL_MSIX_HW_ALIVE) {
            for (u32 i = 0; i < IWL_RX_RING_COUNT; i++) {
                iwl_update_rx_desc(sc, i);
            }
            iwl_wr32(sc, IWL_RFH_Q0_FRBDCB_WIDX_TRG, 8u);
        }

        if (fh & (IWL_MSIX_FH_Q0 | IWL_MSIX_FH_Q1)) {
            iwl_notif_intr(sc);
        }

        if ((fh & IWL_MSIX_FH_ERR) || (hw & (IWL_MSIX_HW_SW_ERR | IWL_MSIX_HW_SW_ERR_V2 |
                                             IWL_MSIX_HW_HW_ERR | IWL_MSIX_HW_TOP_FATAL))) {
            sc->hw_err = 1;
            sc->fw_errors++;
            kprintf("iwl: fault IRQ fh=0x%08x hw=0x%08x\n", fh, hw);
            wifi_hw_error(&sc->wdev, "firmware/hardware fault IRQ");
            return;
        }

        if (hw & IWL_MSIX_HW_RF_KILL) {
            sc->rfkill = (iwl_rd32(sc, IWL_CSR_GP_CNTRL) & IWL_GP_HW_RF_KILL_SW) == 0;
        }

        /* Re-arm MSI-X vector 0 */
        iwl_wr32(sc, IWL_CSR_MSIX_AUTOMASK_ST, 1u);
    } else {
        iwl_wr32(sc, IWL_CSR_INT_MASK, 0);

        u32 r1 = iwl_rd32(sc, IWL_CSR_INT);
        if (r1 == 0xFFFFFFFFu || (r1 & 0xFFFFFFF0u) == 0xA5A5A5A0u) {
            return;
        }

        u32 r2 = iwl_rd32(sc, IWL_CSR_FH_INT_STATUS);
        if (r1 || r2) {
            iwl_wr32(sc, IWL_CSR_INT, r1 | ~sc->intmask);

            if (r1 & IWL_INT_ALIVE) {
                for (u32 i = 0; i < IWL_RX_RING_COUNT; i++) {
                    iwl_update_rx_desc(sc, i);
                }
                iwl_wr32(sc, IWL_RFH_Q0_FRBDCB_WIDX_TRG, 8u);
            }

            if (r1 & (IWL_INT_FH_RX | IWL_INT_SW_RX | IWL_INT_RX_PERIODIC)) {
                if (r1 & (IWL_INT_FH_RX | IWL_INT_SW_RX)) {
                    iwl_wr32(sc, IWL_CSR_FH_INT_STATUS, IWL_FH_INT_RX_MASK);
                }

                if (r1 & IWL_INT_RX_PERIODIC) {
                    iwl_wr32(sc, IWL_CSR_INT, IWL_INT_RX_PERIODIC);
                }

                iwl_wr8(sc, IWL_CSR_INT_PERIODIC, IWL_INT_PERIODIC_DIS);

                if (r1 & (IWL_INT_FH_RX | IWL_INT_SW_RX)) {
                    iwl_wr8(sc, IWL_CSR_INT_PERIODIC, IWL_INT_PERIODIC_ENA);
                }

                iwl_notif_intr(sc);
            }

            if (r1 & (IWL_INT_SW_ERR | IWL_INT_HW_ERR)) {
                sc->hw_err = 1;
                sc->fw_errors++;
                wifi_hw_error(&sc->wdev, "MSI firmware/hardware fault");
                return;
            }
        }

        iwl_wr32(sc, IWL_CSR_INT_MASK, sc->intmask);
    }
}

/* ----------------------------------------------------------- HW Init & FW Boot */

static int iwl_set_hw_ready(IwlSoftc *sc)
{
    iwl_setbits(sc, IWL_CSR_HW_IF_CONFIG, IWL_CSR_HW_IF_NIC_READY);

    if (iwl_poll_bit(sc, IWL_CSR_HW_IF_CONFIG, IWL_CSR_HW_IF_NIC_READY, IWL_CSR_HW_IF_NIC_READY,
                     50)) {
        iwl_setbits(sc, IWL_CSR_MBOX_SET_REG, IWL_CSR_MBOX_OS_ALIVE);
        return 1;
    }

    return 0;
}

static int iwl_prepare_card_hw(IwlSoftc *sc)
{
    if (iwl_set_hw_ready(sc)) {
        return 1;
    }

    iwl_setbits(sc, IWL_CSR_DBG_LINK_PWR_MGMT, IWL_DBG_LINK_PWR_DIS);
    iwl_udelay(1000);
    for (int tries = 0; tries < 5; tries++) {
        iwl_setbits(sc, IWL_CSR_HW_IF_CONFIG, IWL_CSR_HW_IF_PREPARE);
        for (int t = 0; t < 150000; t += 200) {
            if (iwl_set_hw_ready(sc)) {
                return 1;
            }

            iwl_udelay(200);
        }
        sched_sleep(NULL, 25);
    }
    return 0;
}

static int iwl_apm_init(IwlSoftc *sc)
{
    iwl_setbits(sc, IWL_CSR_GIO_CHICKEN_BITS, IWL_GIO_CHICKEN_L1A_NO_L0S);
    iwl_setbits(sc, IWL_CSR_DBG_HPET_MEM, IWL_DBG_HPET_VAL);
    iwl_setbits(sc, IWL_CSR_HW_IF_CONFIG, IWL_CSR_HW_IF_HAP_WAKE_L1A);
    iwl_setbits(sc, IWL_CSR_GIO_REG, IWL_GIO_L0S_DISABLED);

    if (sc->pcie_cap) {
        u16 dcsr2 = pci_read16(&sc->pci, (u32)sc->pcie_cap + PCI_EXP_DEVCTL2);
        sc->ltr_enabled = (dcsr2 & PCI_EXP_DEVCTL2_LTR_EN) ? 1 : 0;
    }

    iwl_setbits(sc, IWL_CSR_GP_CNTRL, IWL_GP_INIT_DONE);

    if (!iwl_poll_bit(sc, IWL_CSR_GP_CNTRL, IWL_GP_MAC_CLOCK_READY, IWL_GP_MAC_CLOCK_READY,
                      25000)) {
        kprintf("iwl: APM clock stabilization timeout\n");
        return 0;
    }

    return 1;
}

static void iwl_stop_hw(IwlSoftc *sc)
{
    if (!sc || !sc->mmio) {
        return;
    }

    iwl_disable_irqs(sc);

    if (iwl_nic_lock(sc)) {
        iwl_wr_prph(sc, IWL_RFH_RXF_DMA_CFG, 0);
        for (int i = 0; i < 1000; i++) {
            if (iwl_rd_prph(sc, IWL_RFH_GEN_STATUS) & IWL_RXF_DMA_IDLE) {
                break;
            }

            iwl_udelay(10);
        }
        iwl_nic_unlock(sc);
    }

    iwl_clrbits(sc, IWL_CSR_GP_CNTRL, IWL_GP_MAC_ACCESS_REQ);
    sc->nic_locks = 0;

    /* APM stop + halt bus mastering BEFORE freeing any DMA ring/paging buffers */
    iwl_setbits(sc, IWL_CSR_DBG_LINK_PWR_MGMT, IWL_DBG_LINK_PWR_DIS);
    iwl_setbits(sc, IWL_CSR_HW_IF_CONFIG, IWL_CSR_HW_IF_PREPARE | IWL_CSR_HW_IF_ENABLE_PME);
    iwl_udelay(1000);
    iwl_clrbits(sc, IWL_CSR_DBG_LINK_PWR_MGMT, IWL_DBG_LINK_PWR_DIS);
    iwl_udelay(5000);
    iwl_setbits(sc, IWL_CSR_RESET, IWL_CSR_RESET_STOP_MASTER);
    (void)iwl_poll_bit(sc, IWL_CSR_RESET, IWL_CSR_RESET_MASTER_DIS, IWL_CSR_RESET_MASTER_DIS, 5000);
    iwl_clrbits(sc, IWL_CSR_GP_CNTRL, IWL_GP_INIT_DONE);
    iwl_setbits(sc, IWL_CSR_RESET, IWL_CSR_RESET_SW_RESET);
    iwl_udelay(5000);

    iwl_reset_rx_ring(sc);
    for (int q = 0; q < IWL_NUM_TXQ; q++) {
        iwl_reset_tx_ring(&sc->txq[q]);
    }
    for (u32 i = 0; i < IWL_TX_RING_COUNT; i++) {
        sc->cmd_resp_buf[i] = NULL;
        sc->cmd_resp_cap[i] = 0;
        sc->cmd_resp_got[i] = 0;
        sc->cmd_resp_fail[i] = 0;
    }

    iwl_free_fw_img(sc);
    iwl_free_paging(sc);
    sc->phy_active = sc->mac_active = sc->bind_active = sc->sta_active = 0;
    sc->data_q_active = sc->sess_prot_active = 0;
}

static int iwl_start_hw(IwlSoftc *sc)
{
    if (!iwl_prepare_card_hw(sc)) {
        kprintf("iwl: card HW not ready\n");
        return 0;
    }

    /* Clear persistence bit if present */
    u32 hpm = iwl_rd_prph(sc, IWL_HPM_DEBUG);
    if ((hpm & 0xFFFFFFF0u) != 0xA5A5A5A0u && (hpm & IWL_PERSISTENCE_BIT)) {
        u32 wprot = iwl_rd_prph(sc, IWL_PREG_PRPH_WPROT_22000);
        if (!(wprot & IWL_PREG_WFPM_ACCESS)) {
            iwl_wr_prph(sc, IWL_HPM_DEBUG, hpm & ~IWL_PERSISTENCE_BIT);
        }
    }

    iwl_setbits(sc, IWL_CSR_RESET, IWL_CSR_RESET_SW_RESET);
    iwl_udelay(5000);

    if (sc->integrated) {
        iwl_setbits(sc, IWL_CSR_GP_CNTRL, IWL_GP_INIT_DONE);
        iwl_udelay(20);

        if (!iwl_poll_bit(sc, IWL_CSR_GP_CNTRL, IWL_GP_MAC_CLOCK_READY, IWL_GP_MAC_CLOCK_READY,
                          25000)) {
            kprintf("iwl: integrated CNVi clock timeout\n");
            return 0;
        }

        /* Force power gating sequence (required on 22000 integrated CNVi like AX201) */
        if (iwl_nic_lock(sc)) {
            u32 v = iwl_rd_prph(sc, IWL_HPM_HIPM_GEN_CFG);
            iwl_wr_prph(sc, IWL_HPM_HIPM_GEN_CFG, v | IWL_HIPM_FORCE_ACTIVE);
            iwl_udelay(20);
            v = iwl_rd_prph(sc, IWL_HPM_HIPM_GEN_CFG);
            iwl_wr_prph(sc, IWL_HPM_HIPM_GEN_CFG, v | IWL_HIPM_PG_EN | IWL_HIPM_SLP_EN);
            iwl_udelay(20);
            v = iwl_rd_prph(sc, IWL_HPM_HIPM_GEN_CFG);
            iwl_wr_prph(sc, IWL_HPM_HIPM_GEN_CFG, v & ~IWL_HIPM_FORCE_ACTIVE);
            iwl_nic_unlock(sc);
        }

        iwl_setbits(sc, IWL_CSR_RESET, IWL_CSR_RESET_SW_RESET);
        iwl_udelay(5000);
    }

    if (!iwl_apm_init(sc)) {
        return 0;
    }

    iwl_conf_msix_hw(sc, 0);
    sc->rfkill = (iwl_rd32(sc, IWL_CSR_GP_CNTRL) & IWL_GP_HW_RF_KILL_SW) == 0;
    return 1;
}

static int iwl_boot_ucode(IwlSoftc *sc)
{
    if (!iwl_load_fw_file(sc)) {
        return 0;
    }

    iwl_disable_irqs(sc);
    iwl_wr32(sc, IWL_CSR_UCODE_DRV_GP1_CLR,
             CSR_UCODE_SW_BIT_RFKILL | CSR_UCODE_DRV_GP1_BIT_CMD_BLOCKED);
    iwl_wr32(sc, IWL_CSR_INT, ~0u);

    if (!iwl_apm_init(sc)) {
        return 0;
    }

    /* Program HW_IF_CONFIG radio & MAC step/dash bits (pre-AX210) */
    u32 rtype = (sc->fw_phy_cfg >> FW_PHY_CFG_RADIO_TYPE_POS) & FW_PHY_CFG_RADIO_TYPE;
    u32 rstep = (sc->fw_phy_cfg >> FW_PHY_CFG_RADIO_STEP_POS) &
                (FW_PHY_CFG_RADIO_STEP >> FW_PHY_CFG_RADIO_STEP_POS);
    u32 rdash = (sc->fw_phy_cfg >> FW_PHY_CFG_RADIO_DASH_POS) &
                (FW_PHY_CFG_RADIO_DASH >> FW_PHY_CFG_RADIO_DASH_POS);
    u32 rv = (IWL_HW_REV_STEP(sc->hw_rev) << CSR_HW_IF_CONFIG_REG_POS_MAC_STEP) |
             IWL_HW_REV_DASH(sc->hw_rev) | (rtype << CSR_HW_IF_CONFIG_REG_POS_PHY_TYPE) |
             (rdash << CSR_HW_IF_CONFIG_REG_POS_PHY_DASH) |
             (rstep << CSR_HW_IF_CONFIG_REG_POS_PHY_STEP);
    u32 cur = iwl_rd32(sc, IWL_CSR_HW_IF_CONFIG);
    iwl_wr32(sc, IWL_CSR_HW_IF_CONFIG, (cur & ~IWL_CSR_HW_IF_CFG_MASK) | rv);

    iwl_wr8(sc, IWL_CSR_INT_COALESCING, IWL_HOST_INT_TIMEOUT_DEF);
    iwl_setbits(sc, IWL_CSR_MAC_SHADOW_CTRL, 0x800FFFFFu);
    iwl_enable_fwload_irqs(sc);

    /* Populate Gen2 IwlContextInfo */
    IwlContextInfo *ci = (IwlContextInfo *)sc->ctxt_dma.cpu;
    memset(ci, 0, sizeof *ci);
    ci->version = 0;
    ci->mac_id = (u16)iwl_rd32(sc, IWL_CSR_HW_REV);
    ci->size = (u16)(sizeof(IwlContextInfo) / 4u);
    /* RX ring = 512 -> log2(512) = 9; 4 KB RB size -> 4; long TFD format */
    ci->control_flags = IWL_CTXT_TFD_LONG | (9u << IWL_CTXT_RB_CB_SIZE_POS) |
                        (IWL_CTXT_RB_SIZE_4K << IWL_CTXT_RB_SIZE_POS);
    ci->free_rbd_addr = sc->rxq.free_dma.pa;
    ci->used_rbd_addr = sc->rxq.used_dma.pa;
    ci->status_wr_ptr = sc->rxq.stat_dma.pa;
    ci->cmd_queue_addr = sc->txq[IWL_DQA_CMD_Q].desc_dma.pa;
    ci->cmd_queue_size = 5u; /* log2(256) - 3 */

    /* Count LMAC / UMAC / PAGING sections separated by 0xFFFFCCCC and 0xAAAABBBB */
    int lmac_cnt = 0, umac_cnt = 0, page_cnt = 0;
    while (lmac_cnt < sc->rt_nsects && sc->rt_sects[lmac_cnt].devoff != IWL_CPU1_CPU2_SEP) {
        lmac_cnt++;
    }
    int ustart = lmac_cnt + 1;
    while (ustart + umac_cnt < sc->rt_nsects &&
           sc->rt_sects[ustart + umac_cnt].devoff != IWL_PAGING_SEP) {
        umac_cnt++;
    }
    int pstart = ustart + umac_cnt + 1;
    while (pstart + page_cnt < sc->rt_nsects) {
        page_cnt++;
    }

    if (lmac_cnt > IWL_MAX_DRAM_ENTRY || umac_cnt > IWL_MAX_DRAM_ENTRY ||
        page_cnt > IWL_MAX_DRAM_ENTRY) {
        kprintf("iwl: firmware section overflow (l=%d u=%d p=%d)\n", lmac_cnt, umac_cnt, page_cnt);
        return 0;
    }

    iwl_free_fw_img(sc);
    iwl_free_paging(sc);
    for (int i = 0; i < lmac_cnt; i++) {
        IwlDmaBuf *d = &sc->fw_img_dma[sc->fw_img_cnt++];
        if (!iwl_dma_alloc(d, sc->rt_sects[i].len)) {
            return 0;
        }

        memcpy(d->cpu, sc->rt_sects[i].data, sc->rt_sects[i].len);
        ci->lmac_img[i] = d->pa;
    }
    for (int i = 0; i < umac_cnt; i++) {
        IwlDmaBuf *d = &sc->fw_img_dma[sc->fw_img_cnt++];
        if (!iwl_dma_alloc(d, sc->rt_sects[ustart + i].len)) {
            return 0;
        }

        memcpy(d->cpu, sc->rt_sects[ustart + i].data, sc->rt_sects[ustart + i].len);
        ci->umac_img[i] = d->pa;
    }
    for (int i = 0; i < page_cnt; i++) {
        IwlDmaBuf *d = &sc->paging_dma[sc->paging_cnt++];
        if (!iwl_dma_alloc(d, sc->rt_sects[pstart + i].len)) {
            return 0;
        }

        memcpy(d->cpu, sc->rt_sects[pstart + i].data, sc->rt_sects[pstart + i].len);
        ci->virtual_img[i] = d->pa;
    }

    _mm_sfence();
    sc->alive_intr = 0;
    sc->alive_ok = 0;

    /* Write 64-bit Context Info PA as two 32-bit writes (AX201 quirk!) */
    iwl_wr32(sc, IWL_CSR_CTXT_INFO_BA, (u32)(sc->ctxt_dma.pa & 0xFFFFFFFFull));
    iwl_wr32(sc, IWL_CSR_CTXT_INFO_BA + 4, (u32)(sc->ctxt_dma.pa >> 32));

    if (!iwl_nic_lock(sc)) {
        return 0;
    }

    iwl_wr_prph(sc, IWL_HPM_MAC_LTR_CSR, 0xFu);
    iwl_wr_prph(sc, IWL_HPM_UMAC_LTR, 0x90039003u);
    iwl_wr_prph(sc, IWL_UREG_CPU_INIT_RUN, 1u);
    iwl_nic_unlock(sc);

    /* Wait up to 2 seconds for ALIVE notification */
    u64 deadline = time_us() + 2000000ull;
    while (!sc->alive_intr && time_us() < deadline) {
        sched_sleep((void *)&sc->alive_intr, 10);
    }

    if (!sc->alive_intr || !sc->alive_ok) {
        kprintf("iwl: firmware ALIVE failed (intr=%d ok=%d irqs=%llu)\n", sc->alive_intr,
                sc->alive_ok, sc->irqs);
        return 0; /* caller iwl_op_up calls iwl_stop_hw to halt DMA before freeing */
    }

    iwl_free_fw_img(sc);

    iwl_enable_irqs(sc);
    u8 tx_nv = iwl_notif_ver(sc, IWL_GRP_LONG, IWL_CMD_TX);
    sc->rate_n_flags_ver = (tx_nv != IWL_FW_CMD_VER_UNKNOWN && tx_nv > 6u) ? 2u : 1u;

    /* Run INIT_EXTENDED_CFG + NVM_ACCESS_COMPLETE -> wait for INIT_COMPLETE_NOTIF */
    sc->init_complete = 0;
    u32 init_cfg = (1u << IWL_INIT_NVM);
    u32 nvm_done = 0;

    if (!iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_SYSTEM, IWL_SYS_INIT_EXT_CFG), &init_cfg, 4, NULL, 0,
                      NULL, 0)) {
        return 0;
    }

    if (!iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_REG_NVM, IWL_NVM_ACCESS_COMPLETE), &nvm_done, 4, NULL,
                      0, NULL, 0)) {
        return 0;
    }

    deadline = time_us() + 2000000ull;
    while (!sc->init_complete && time_us() < deadline) {
        sched_sleep((void *)&sc->init_complete, 10);
    }

    if (!sc->init_complete) {
        kprintf("iwl: timeout waiting for INIT_COMPLETE_NOTIF\n");
        return 0;
    }

    return 1;
}

static void iwl_read_mac_csr(IwlSoftc *sc, u8 mac[6])
{
    memset(mac, 0, 6);

    if (!iwl_nic_lock(sc)) {
        return;
    }

    u32 a0 = iwl_rd32(sc, IWL_CSR_MAC_ADDR0_STRAP);
    u32 a1 = iwl_rd32(sc, IWL_CSR_MAC_ADDR1_STRAP);
    mac[0] = (u8)(a0 >> 24);
    mac[1] = (u8)(a0 >> 16);
    mac[2] = (u8)(a0 >> 8);
    mac[3] = (u8)(a0);
    mac[4] = (u8)(a1 >> 8);
    mac[5] = (u8)(a1);

    int valid = ((mac[0] & 1u) == 0) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
    if (!valid) {
        a0 = iwl_rd32(sc, IWL_CSR_MAC_ADDR0_OTP);
        a1 = iwl_rd32(sc, IWL_CSR_MAC_ADDR1_OTP);
        mac[0] = (u8)(a0 >> 24);
        mac[1] = (u8)(a0 >> 16);
        mac[2] = (u8)(a0 >> 8);
        mac[3] = (u8)(a0);
        mac[4] = (u8)(a1 >> 8);
        mac[5] = (u8)(a1);
    }

    iwl_nic_unlock(sc);
}

static void iwl_populate_default_chans(IwlSoftc *sc)
{
    static const u8 ch2[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    static const u8 ch5[] = {36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116,
                             120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};
    int n = 0;

    if (sc->band_24_en) {
        for (usize i = 0; i < ARRAY_LEN(ch2) && n < WIFI_MAX_CHANS; i++) {
            sc->wdev.chans[n].hw_val = ch2[i];
            sc->wdev.chans[n].band = WIFI_BAND_2GHZ;
            sc->wdev.chans[n].freq = wifi_chan_to_freq(ch2[i], WIFI_BAND_2GHZ);
            sc->wdev.chans[n].flags = 0;
            n++;
        }
    }

    if (sc->band_52_en) {
        for (usize i = 0; i < ARRAY_LEN(ch5) && n < WIFI_MAX_CHANS; i++) {
            sc->wdev.chans[n].hw_val = ch5[i];
            sc->wdev.chans[n].band = WIFI_BAND_5GHZ;
            sc->wdev.chans[n].freq = wifi_chan_to_freq(ch5[i], WIFI_BAND_5GHZ);
            sc->wdev.chans[n].flags = (ch5[i] >= 52 && ch5[i] <= 144) ? WIFI_CHAN_PASSIVE : 0;
            n++;
        }
    }

    sc->wdev.nchans = n;
}

static int iwl_read_nvm(IwlSoftc *sc)
{
    u32 req = 0;
    static IwlNvmGetInfoRsp rsp;
    u32 got = 0;
    memset(&rsp, 0, sizeof rsp);

    if (!iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_REG_NVM, IWL_NVM_GET_INFO), &req, sizeof req, &rsp,
                      sizeof rsp, &got, 0)) {
        return 0;
    }

    if (got < 28) {
        return 0;
    }

    iwl_read_mac_csr(sc, sc->wdev.netdev.mac);
    sc->band_24_en = (rsp.mac_sku_flags & NVM_MAC_SKU_FLAGS_BAND_2_4_ENABLED) ? 1 : 0;
    sc->band_52_en = (rsp.mac_sku_flags & NVM_MAC_SKU_FLAGS_BAND_5_2_ENABLED) ? 1 : 0;
    sc->has_11n = (rsp.mac_sku_flags & NVM_MAC_SKU_FLAGS_802_11N_ENABLED) ? 1 : 0;
    sc->has_11ac = (rsp.mac_sku_flags & NVM_MAC_SKU_FLAGS_802_11AC_ENABLED) ? 1 : 0;
    sc->valid_tx_ant = (u8)rsp.tx_chains;
    sc->valid_rx_ant = (u8)rsp.rx_chains;
    sc->lar_enabled = (rsp.lar_enabled && iwl_has_capa(sc, IWL_CAPA_LAR_SUPPORT)) ? 1 : 0;

    if (!sc->band_24_en && !sc->band_52_en) {
        sc->band_24_en = 1;
        sc->band_52_en = 1;
    }

    iwl_populate_default_chans(sc);
    return 1;
}

static int iwl_init_runtime_mvm(IwlSoftc *sc)
{
    int ok = 0;

    if (!iwl_nic_lock(sc)) {
        return 0;
    }

    /* TX antenna config */
    u32 ant = iwl_valid_tx_ant(sc);
    if (!iwl_send_cmd(sc, IWL_CMD_TX_ANT_CFG, &ant, 4, NULL, 0, NULL, 0)) {
        goto out;
    }

    /* BT coex: Wi-Fi priority */
    u32 bt[2] = {3u /* IWL_BT_COEX_WIFI */, 0u};

    if (!iwl_send_cmd(sc, IWL_CMD_BT_CONFIG, bt, sizeof bt, NULL, 0, NULL, 0)) {
        goto out;
    }

    /* SOC config: bit0=discrete, bit1=low_latency_xtal, bits2..3=ltr_delay */
    u32 soc[2];
    soc[0] = sc->integrated ? (((sc->ltr_delay << 2) & 0xCu) |
                               (sc->low_latency_xtal ? SOC_CONFIG_CMD_FLAGS_LOW_LATENCY : 0u))
                            : SOC_CONFIG_CMD_FLAGS_DISCRETE;
    soc[1] = sc->xtal_latency;

    if (!iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_SYSTEM, IWL_SYS_SOC_CFG), soc, sizeof soc, NULL, 0,
                      NULL, 0)) {
        goto out;
    }

    /* Enable DQA */
    if (iwl_has_capa(sc, IWL_CAPA_DQA_SUPPORT)) {
        u32 dqa = IWL_DQA_CMD_Q;
        if (!iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_DATA_PATH, IWL_DP_DQA_ENABLE), &dqa, 4, NULL, 0,
                          NULL, 0)) {
            goto out;
        }
    }

    /* LTR config if PCIe LTR is enabled (32 bytes: struct iwx_ltr_config_cmd) */
    if (sc->ltr_enabled) {
        u32 ltr[8];
        memset(ltr, 0, sizeof ltr);
        ltr[0] = LTR_CFG_FLAG_FEATURE_ENABLE;
        (void)iwl_send_cmd(sc, IWL_CMD_LTR_CONFIG, ltr, sizeof ltr, NULL, 0, NULL, 0);
    }

    /* Temperature reporting thresholds (20 bytes: num_temps(4) + thresholds[8](16)) */
    if (iwl_has_capa(sc, IWL_CAPA_CT_KILL_BY_FW)) {
        u8 ths[20];
        memset(ths, 0, sizeof ths);
        (void)iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_PHY_OPS, IWL_PHY_TEMP_THS), ths, sizeof ths,
                           NULL, 0, NULL, 0);
    }

    /* Disable power save for low latency */
    u32 dev_pwr = 0; /* flags=0 */
    (void)iwl_send_cmd(sc, IWL_CMD_POWER_TABLE, &dev_pwr, 4, NULL, 0, NULL, 0);

    /* LAR MCC update ("ZZ" = world default, firmware refines from AP beacons) */
    if (sc->lar_enabled) {
        IwlMccUpdateCmd mcc;
        memset(&mcc, 0, sizeof mcc);
        mcc.mcc = (u16)(('Z' << 8) | 'Z');
        mcc.source_id = iwl_has_api(sc, IWL_API_WIFI_MCC_UPDATE) ? 10u : 0u;
        static u8 mcc_rsp[1024];
        (void)iwl_send_cmd(sc, IWL_CMD_MCC_UPDATE, &mcc, sizeof mcc, mcc_rsp, sizeof mcc_rsp, NULL,
                           0);
    }

    /* Reduced UMAC scan config */
    IwlScanCfgCmd scfg;
    memset(&scfg, 0, sizeof scfg);

    u8 scv = iwl_cmd_ver(sc, IWL_GRP_LONG, IWL_CMD_SCAN_CFG);
    if (scv == IWL_FW_CMD_VER_UNKNOWN || scv < 5u) {
        scfg.bcast_sta_id = IWL_INVALID_STA;
    }

    scfg.tx_chains = iwl_valid_tx_ant(sc);
    scfg.rx_chains = iwl_valid_rx_ant(sc);

    if (!iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_LONG, IWL_CMD_SCAN_CFG), &scfg, sizeof scfg, NULL, 0,
                      NULL, 0)) {
        goto out;
    }

    /* Disable beacon filter so wifi_core sees AP beacons cleanly */
    u32 bf[15];
    memset(bf, 0, sizeof bf);
    (void)iwl_send_cmd(sc, IWL_CMD_BEACON_FILTER, bf, sizeof bf, NULL, 0, NULL, 0);
    ok = 1;

out:
    iwl_nic_unlock(sc);
    return ok;
}

/* ----------------------------------------------------------- WifiOps impl */

static int iwl_op_up(void *ctx)
{
    IwlSoftc *sc = (IwlSoftc *)ctx;
    sc->hw_err = 0;

    if (!iwl_start_hw(sc)) {
        iwl_stop_hw(sc);
        return 0;
    }

    if (sc->rfkill) {
        kprintf("iwl: radio disabled by hardware RF-kill switch\n");
        iwl_stop_hw(sc);
        return 0;
    }

    if (!iwl_boot_ucode(sc)) {
        iwl_stop_hw(sc);
        return 0;
    }

    if (!iwl_read_nvm(sc)) {
        kprintf("iwl: failed to read NVM\n");
        iwl_stop_hw(sc);
        return 0;
    }

    if (!iwl_init_runtime_mvm(sc)) {
        kprintf("iwl: runtime MVM init failed\n");
        iwl_stop_hw(sc);
        return 0;
    }

    kprintf("iwl: AX201 online (fw %s, %d channels, ant tx=0x%x rx=0x%x)\n", sc->fw_ver,
            sc->wdev.nchans, iwl_valid_tx_ant(sc), iwl_valid_rx_ant(sc));
    return 1;
}

static void iwl_op_down(void *ctx) { iwl_stop_hw((IwlSoftc *)ctx); }

static int iwl_op_scan(void *ctx, const char *ssid, u8 ssid_len)
{
    IwlSoftc *sc = (IwlSoftc *)ctx;
    u64 np = (sizeof(IwlScanReqUmacV14) + PAGE_SIZE - 1ull) / PAGE_SIZE;

    IwlScanReqUmacV14 *cmd = (IwlScanReqUmacV14 *)pages_alloc(np, 0);
    if (!cmd) {
        return 0;
    }

    memset(cmd, 0, sizeof *cmd);

    cmd->uid = 0;
    cmd->ooc_priority = IWL_SCAN_PRIORITY_EXT_6;
    u16 gflags = IWL_UMAC_SCAN_GEN_FLAGS_V2_PASS_ALL |
                 IWL_UMAC_SCAN_GEN_FLAGS_V2_NTFY_ITER_COMPLETE |
                 IWL_UMAC_SCAN_GEN_FLAGS_V2_ADAPTIVE_DWELL;

    if (ssid_len == 0) {
        gflags |= IWL_UMAC_SCAN_GEN_FLAGS_V2_FORCE_PASSIVE;
    }

    cmd->gen_flags = gflags;
    cmd->active_dwell[0] = IWL_SCAN_DWELL_ACTIVE;
    cmd->active_dwell[1] = IWL_SCAN_DWELL_ACTIVE;
    cmd->passive_dwell[0] = IWL_SCAN_DWELL_PASSIVE;
    cmd->passive_dwell[1] = IWL_SCAN_DWELL_PASSIVE;
    cmd->adwell_default_2g = IWL_SCAN_ADWELL_DEFAULT_LB_N_APS;
    cmd->adwell_default_5g = IWL_SCAN_ADWELL_DEFAULT_HB_N_APS;
    cmd->adwell_default_social = IWL_SCAN_ADWELL_DEFAULT_N_APS_SOCIAL;
    cmd->adwell_max_budget = IWL_SCAN_ADWELL_MAX_BUDGET_FULL_SCAN;
    cmd->scan_priority = IWL_SCAN_PRIORITY_EXT_6;

    /* Periodic schedule[0]: single iteration immediately */
    cmd->sched[0].interval = 0;
    cmd->sched[0].iter_count = 1;
    cmd->sched[0].reserved = 0;

    /* Probe Request template */
    u8 *p = cmd->preq_buf;
    p[0] = FC0_SUB_PROBE_REQ;
    p[1] = 0x00; /* ProbeReq */
    memset(p + 4, 0xFF, 6);
    memcpy(p + 10, sc->wdev.netdev.mac, 6);
    memset(p + 16, 0xFF, 6);
    u32 off = 24;
    p[off++] = 0;
    p[off++] = 0; /* empty SSID IE placeholder filled by FW */
    cmd->preq_mac_hdr.offset = 0;
    cmd->preq_mac_hdr.len = (u16)off;

    /* 2.4 GHz band IEs */
    cmd->preq_band[0].offset = (u16)off;
    u32 b0 = off;
    static const u8 r2[10] = {IE_RATES, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24};
    static const u8 rx[6] = {IE_EXT_RATES, 4, 0x30, 0x48, 0x60, 0x6C};
    memcpy(p + off, r2, sizeof r2);
    off += sizeof r2;
    memcpy(p + off, rx, sizeof rx);
    off += sizeof rx;

    if (iwl_has_capa(sc, IWL_CAPA_DS_PARAM_IE)) {
        p[off++] = IE_DS_PARAM;
        p[off++] = 1;
        p[off++] = 0;
    }

    cmd->preq_band[0].len = (u16)(off - b0);

    /* 5 GHz band IEs */
    cmd->preq_band[1].offset = (u16)off;
    static const u8 r5[10] = {IE_RATES, 8, 0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C};
    memcpy(p + off, r5, sizeof r5);
    off += sizeof r5;
    cmd->preq_band[1].len = (u16)sizeof r5;

    u32 ch_flags = 0;

    if (ssid && ssid_len > 0 && ssid_len <= WIFI_MAX_SSID) {
        cmd->direct_scan[0].id = 0;
        cmd->direct_scan[0].len = ssid_len;
        memcpy(cmd->direct_scan[0].ssid, ssid, ssid_len);
        ch_flags = 1u; /* bit 0 = probe direct_scan[0] */
    }

    /* Channel list */
    cmd->ch_flags = IWL_SCAN_CHANNEL_FLAG_ENABLE_CHAN_ORDER;
    cmd->n_aps_override[0] = IWL_SCAN_ADWELL_N_APS_GO_FRIENDLY;
    cmd->n_aps_override[1] = IWL_SCAN_ADWELL_N_APS_SOCIAL_CHS;
    int nc = 0;
    for (int i = 0;
         i < sc->wdev.nchans && nc < SCAN_MAX_NUM_CHANS_V3 && (u32)nc < sc->max_scan_chans; i++) {
        const WifiChan *c = &sc->wdev.chans[i];
        cmd->channels[nc].flags = ch_flags;
        cmd->channels[nc].channel_num = c->hw_val;
        cmd->channels[nc].band = (c->band == WIFI_BAND_2GHZ) ? PHY_BAND_24 : PHY_BAND_5;
        cmd->channels[nc].iter_count = 1;
        cmd->channels[nc].iter_interval = 0;
        nc++;
    }
    cmd->ch_count = (u8)nc;

    int ok = iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_LONG, IWL_CMD_SCAN_REQ_UMAC), cmd,
                          (u32)sizeof(*cmd), NULL, 0, NULL, 0);
    pages_free(cmd, np);
    return ok;
}

static int iwl_phy_send_rlc(IwlSoftc *sc, u8 chains)
{
    IwlRlcConfigCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.phy_id = 0;
    cmd.rx_chain_info = ((u32)iwl_valid_rx_ant(sc) << PHY_RX_CHAIN_VALID_POS) |
                        ((u32)chains << PHY_RX_CHAIN_CNT_POS) |
                        ((u32)chains << PHY_RX_CHAIN_MIMO_CNT_POS);
    return iwl_send_cmd(sc, IWL_WIDE_ID_VER(IWL_GRP_DATA_PATH, IWL_DP_RLC_CFG, 2), &cmd, sizeof cmd,
                        NULL, 0, NULL, 0);
}

static int iwl_phy_ctx(IwlSoftc *sc, u8 chan, u8 band, u8 chains, u32 action)
{
    u8 rlc_ver = iwl_cmd_ver(sc, IWL_GRP_DATA_PATH, IWL_DP_RLC_CFG);
    u32 lmac = (band == WIFI_BAND_2GHZ || !iwl_has_capa(sc, IWL_CAPA_CDB_SUPPORT)) ? 0u : 1u;
    u32 rxchain = (rlc_ver == 2u) ? 0u
                                  : (((u32)iwl_valid_rx_ant(sc) << PHY_RX_CHAIN_VALID_POS) |
                                     ((u32)chains << PHY_RX_CHAIN_CNT_POS) |
                                     ((u32)chains << PHY_RX_CHAIN_MIMO_CNT_POS));
    int ok;

    if (iwl_has_capa(sc, IWL_CAPA_ULTRA_HB_CHANNELS)) {
        IwlPhyCtxCmdUhb cmd;
        memset(&cmd, 0, sizeof cmd);
        cmd.id_and_color = 0;
        cmd.action = action;
        cmd.channel = chan;
        cmd.band = (band == WIFI_BAND_2GHZ) ? PHY_BAND_24 : PHY_BAND_5;
        cmd.width = 0;    /* 20 MHz */
        cmd.ctrl_pos = 0; /* 1_BELOW */
        cmd.lmac_id = lmac;
        cmd.rxchain_info = rxchain;
        ok = iwl_send_cmd(sc, IWL_CMD_PHY_CONTEXT, &cmd, sizeof cmd, NULL, 0, NULL, 0);
    } else {
        IwlPhyCtxCmd cmd;
        memset(&cmd, 0, sizeof cmd);
        cmd.id_and_color = 0;
        cmd.action = action;
        cmd.band = (band == WIFI_BAND_2GHZ) ? PHY_BAND_24 : PHY_BAND_5;
        cmd.channel = chan;
        cmd.width = 0;
        cmd.ctrl_pos = 0;
        cmd.lmac_id = lmac;
        cmd.rxchain_info = rxchain;
        ok = iwl_send_cmd(sc, IWL_CMD_PHY_CONTEXT, &cmd, sizeof cmd, NULL, 0, NULL, 0);
    }

    if (ok && action != IWL_CTXT_REMOVE && rlc_ver == 2u) {
        ok = iwl_phy_send_rlc(sc, chains);
    }

    return ok;
}

static int iwl_mac_ctx(IwlSoftc *sc, const WifiScanEntry *bss, u32 action, int assoc, u16 aid)
{
    IwlMacCtxCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.id_and_color = 0;
    cmd.action = action;

    if (action == IWL_CTXT_REMOVE) {
        return iwl_send_cmd(sc, IWL_CMD_MAC_CONTEXT, &cmd, sizeof cmd, NULL, 0, NULL, 0);
    }

    cmd.mac_type = FW_MAC_TYPE_BSS_STA;
    cmd.tsf_id = 0u;
    memcpy(cmd.node_addr, sc->wdev.netdev.mac, 6);
    memcpy(cmd.bssid_addr, bss->bssid, 6);
    cmd.cck_rates = (bss->band == WIFI_BAND_2GHZ) ? 0x0Fu : 0u;
    cmd.ofdm_rates = 0x15u; /* 6, 12, 24 Mbps basic ACK rates */
    cmd.short_slot = (bss->band == WIFI_BAND_5GHZ) ? MAC_FLG_SHORT_SLOT : 0u;
    cmd.filter_flags = MAC_FILTER_ACCEPT_GRP;

    if (!assoc) {
        cmd.filter_flags |= MAC_FILTER_IN_BEACON;
    }

    /* Default EDCA params for BE/BK/VI/VO */
    static const struct {
        u8 txf, aifsn;
        u16 cmin, cmax, txop;
    } edca[4] = {
        {IWL_GEN2_EDCA_TX_FIFO_BE, 3, 15, 1023, 0}, /* BE */
        {IWL_GEN2_EDCA_TX_FIFO_BK, 7, 15, 1023, 0}, /* BK */
        {IWL_GEN2_EDCA_TX_FIFO_VI, 2, 7, 15, 3008}, /* VI */
        {IWL_GEN2_EDCA_TX_FIFO_VO, 2, 3, 7, 1504},  /* VO */
    };
    for (int i = 0; i < 4; i++) {
        u8 t = edca[i].txf;
        cmd.ac[t].cw_min = edca[i].cmin;
        cmd.ac[t].cw_max = edca[i].cmax;
        cmd.ac[t].aifsn = edca[i].aifsn;
        cmd.ac[t].fifos_mask = (u8)(1u << t);
        cmd.ac[t].edca_txop = edca[i].txop;
    }

    cmd.is_assoc = (u32)(assoc ? 1u : 0u);
    cmd.bi = bss->beacon_int ? bss->beacon_int : 100u;
    cmd.dtim_interval = cmd.bi * (bss->dtim_period ? bss->dtim_period : 1u);
    cmd.listen_interval = 10u;
    cmd.assoc_id = aid;

    if (assoc) {
        u32 dtim_off = (u32)bss->dtim_count * cmd.bi * 1024u;
        cmd.dtim_time = bss->rstamp + dtim_off;
        cmd.dtim_tsf = bss->tsf + dtim_off;
        cmd.assoc_beacon_arrive_time = bss->rstamp;
    }

    return iwl_send_cmd(sc, IWL_CMD_MAC_CONTEXT, &cmd, sizeof cmd, NULL, 0, NULL, 0);
}

static int iwl_binding_ctx(IwlSoftc *sc, u8 band, u32 action)
{
    IwlBindingCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.id_and_color = 0;
    cmd.action = action;
    cmd.macs[0] = 0;
    cmd.macs[1] = IWL_CTXT_INVALID;
    cmd.macs[2] = IWL_CTXT_INVALID;
    cmd.phy = 0;
    cmd.lmac_id = (band == WIFI_BAND_2GHZ || !iwl_has_capa(sc, IWL_CAPA_CDB_SUPPORT)) ? 0u : 1u;
    u32 st = 0;
    return iwl_send_cmd_status(sc, IWL_CMD_BINDING_CONTEXT, &cmd, sizeof cmd, &st) && st == 0;
}

static int iwl_add_sta(IwlSoftc *sc, const WifiScanEntry *bss, int update)
{
    IwlAddStaCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.sta_id = IWL_STATION_ID;
    cmd.station_type = IWL_STA_LINK;
    cmd.mac_id_n_color = 0;
    cmd.add_modify = (u8)(update ? 1u : 0u);

    if (!update) {
        memcpy(cmd.addr, bss->bssid, 6);
    }

    cmd.station_flags_msk = STA_FLG_FAT_EN_MSK | STA_FLG_MIMO_EN_MSK;

    if (bss->has_ht) {
        cmd.station_flags_msk |= STA_FLG_MAX_AGG_SIZE_MSK | STA_FLG_AGG_MPDU_DENS_MSK;
        cmd.station_flags |= STA_FLG_MAX_AGG_SIZE_64K | STA_FLG_AGG_MPDU_DENS_8US;
    }

    u32 st = 0;
    return iwl_send_cmd_status(sc, IWL_CMD_ADD_STA, &cmd, sizeof cmd, &st) &&
           ((st & IWL_ADD_STA_STATUS_MASK) == IWL_ADD_STA_SUCCESS);
}

static int iwl_enable_data_txq(IwlSoftc *sc, int enable)
{
    IwlTxRing *r = &sc->txq[IWL_DQA_DATA_Q];

    if (enable) {
        iwl_reset_tx_ring(r);
    }

    u8 scd_ver = iwl_cmd_ver(sc, IWL_GRP_DATA_PATH, IWL_DP_SCD_QUEUE_CFG);
    IwlTxqCfgRsp rsp;
    u32 got = 0;
    int ok;

    if (scd_ver == 3u) {
        IwlScdQueueCfgCmd cmd;
        memset(&cmd, 0, sizeof cmd);

        if (enable) {
            cmd.operation = IWL_SCD_QUEUE_ADD;
            cmd.u.add.sta_mask = (1u << IWL_STATION_ID);
            cmd.u.add.tid = IWL_MGMT_TID;
            cmd.u.add.flags = 0;
            cmd.u.add.cb_size = 5u; /* log2(256) - 3 */
            cmd.u.add.bc_dram_addr = r->bc_dma.pa;
            cmd.u.add.tfdq_dram_addr = r->desc_dma.pa;
        } else {
            cmd.operation = IWL_SCD_QUEUE_REMOVE;
            cmd.u.remove.sta_mask = (1u << IWL_STATION_ID);
            cmd.u.remove.tid = IWL_MGMT_TID;
        }

        ok = iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_DATA_PATH, IWL_DP_SCD_QUEUE_CFG), &cmd,
                          sizeof cmd, &rsp, sizeof rsp, &got, 0);
    } else {
        IwlTxqCfgCmd cmd;
        memset(&cmd, 0, sizeof cmd);
        cmd.sta_id = IWL_STATION_ID;
        cmd.tid = IWL_MGMT_TID;

        if (enable) {
            cmd.flags = TX_QUEUE_CFG_ENABLE_QUEUE;
            cmd.cb_size = 5u; /* log2(256) - 3 */
            cmd.byte_cnt_addr = r->bc_dma.pa;
            cmd.tfdq_addr = r->desc_dma.pa;
        }

        ok = iwl_send_cmd(sc, IWL_CMD_SCD_QUEUE_CFG, &cmd, sizeof cmd, &rsp, sizeof rsp, &got, 0);
    }

    if (!ok) {
        return 0;
    }

    if (enable && (got < sizeof(rsp) || rsp.queue_number != IWL_DQA_DATA_Q)) {
        kprintf("iwl: SCD_QUEUE_CFG unexpected q=%u (got=%u)\n", rsp.queue_number, got);
        return 0;
    }

    sc->data_q_active = enable ? 1 : 0;

    if (!enable) {
        iwl_reset_tx_ring(r);
    }

    return 1;
}

static int iwl_op_disconnect(void *ctx)
{
    IwlSoftc *sc = (IwlSoftc *)ctx;
    if (sc->sess_prot_active) {
        IwlSessionProtCmd sp;
        memset(&sp, 0, sizeof sp);
        sp.action = IWL_CTXT_REMOVE;
        (void)iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_MAC_CONF, IWL_MAC_SESSION_PROT), &sp, sizeof sp,
                           NULL, 0, NULL, 0);
        sc->sess_prot_active = 0;
    }

    if (sc->data_q_active) {
        (void)iwl_enable_data_txq(sc, 0);
    }

    if (sc->sta_active) {
        u8 rm[4] = {IWL_STATION_ID, 0, 0, 0};
        (void)iwl_send_cmd(sc, IWL_CMD_REMOVE_STA, rm, sizeof rm, NULL, 0, NULL, 0);
        sc->sta_active = 0;
    }

    if (sc->bind_active) {
        (void)iwl_binding_ctx(sc, sc->cur_band, IWL_CTXT_REMOVE);
        sc->bind_active = 0;
    }

    if (sc->mac_active) {
        (void)iwl_mac_ctx(sc, &sc->wdev.bss, IWL_CTXT_REMOVE, 0, 0);
        sc->mac_active = 0;
    }

    if (sc->phy_active) {
        (void)iwl_phy_ctx(sc, sc->cur_chan, sc->cur_band, 1, IWL_CTXT_REMOVE);
        sc->phy_active = 0;
    }

    return 1;
}

static int iwl_op_auth_prep(void *ctx, const WifiScanEntry *bss)
{
    IwlSoftc *sc = (IwlSoftc *)ctx;
    iwl_op_disconnect(sc);
    sc->cur_chan = bss->channel;
    sc->cur_band = bss->band;

    if (!iwl_phy_ctx(sc, bss->channel, bss->band, 1, IWL_CTXT_ADD)) {
        goto fail;
    }

    sc->phy_active = 1;

    if (!iwl_mac_ctx(sc, bss, IWL_CTXT_ADD, 0, 0)) {
        goto fail;
    }

    sc->mac_active = 1;

    if (!iwl_binding_ctx(sc, bss->band, IWL_CTXT_ADD)) {
        goto fail;
    }

    sc->bind_active = 1;

    if (!iwl_add_sta(sc, bss, 0)) {
        goto fail;
    }

    sc->sta_active = 1;

    if (!iwl_enable_data_txq(sc, 1)) {
        goto fail;
    }

    /* Protect the auth/assoc/4-way window on channel */
    IwlSessionProtCmd sp;
    memset(&sp, 0, sizeof sp);
    sp.action = IWL_CTXT_ADD;
    sp.conf_id = 0; /* ASSOC */
    sp.duration_tu = 1200u;

    if (iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_MAC_CONF, IWL_MAC_SESSION_PROT), &sp, sizeof sp, NULL,
                     0, NULL, 0)) {
        sc->sess_prot_active = 1;
    }

    return 1;

fail:
    iwl_op_disconnect(sc);
    return 0;
}

static int iwl_op_assoc_done(void *ctx, const WifiScanEntry *bss, u16 aid)
{
    IwlSoftc *sc = (IwlSoftc *)ctx;
    if (!iwl_add_sta(sc, bss, 1)) {
        return 0;
    }

    if (!iwl_mac_ctx(sc, bss, IWL_CTXT_MODIFY, 1, aid)) {
        return 0;
    }

    /* Enable smart FIFO (FULL_ON) */
    IwlSfCfgCmd sf;
    memset(&sf, 0, sizeof sf);
    sf.state = SF_FULL_ON;
    sf.watermark[0] = SF_W_MARK_LEGACY;
    sf.watermark[1] = SF_W_MARK_LEGACY;
    (void)iwl_send_cmd(sc, IWL_CMD_SF_CFG, &sf, sizeof sf, NULL, 0, NULL, 1);

    /* Allow multicast/broadcast from AP BSSID */
    IwlMcastFilterCmd mc;
    memset(&mc, 0, sizeof mc);
    mc.filter_own = 1;
    mc.pass_all = 1;
    memcpy(mc.bssid, bss->bssid, 6);
    (void)iwl_send_cmd(sc, IWL_CMD_MCAST_FILTER, &mc, sizeof mc, NULL, 0, NULL, 0);

    /* MAC PM power table (no power save) */
    IwlMacPowerCmd mp;
    memset(&mp, 0, sizeof mp);
    mp.keep_alive_seconds = 10;
    mp.rx_data_timeout = IWL_MVM_DEFAULT_PS_RX_DATA_TIMEOUT;
    mp.tx_data_timeout = IWL_MVM_DEFAULT_PS_TX_DATA_TIMEOUT;
    (void)iwl_send_cmd(sc, IWL_CMD_MAC_PM_POWER_TABLE, &mp, sizeof mp, NULL, 0, NULL, 0);

    /* Initialize TLC rate scaling (v4) */
    IwlTlcCfgV4 tlc;
    memset(&tlc, 0, sizeof tlc);
    tlc.sta_id = IWL_STATION_ID;
    tlc.max_ch_width = 0; /* 20 MHz */
    tlc.mode = bss->has_ht ? IWL_TLC_MNG_MODE_HT : IWL_TLC_MNG_MODE_NON_HT;
    tlc.chains = IWL_TLC_MNG_CHAIN_A_MSK;
    tlc.non_ht_rates = (bss->band == WIFI_BAND_5GHZ) ? 0x0FF0u : 0x0FFFu;

    if (bss->has_ht) {
        tlc.ht_rates[0][0] = 0x00FFu; /* MCS 0..7 */
    }

    tlc.max_mpdu_len = bss->has_ht ? IEEE80211_MAX_MPDU_LEN_HT_3839 : IEEE80211_MAX_DATA_LEN;
    (void)iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_DATA_PATH, IWL_DP_TLC_MNG_CFG), &tlc, sizeof tlc,
                       NULL, 0, NULL, 0);
    return 1;
}

static void iwl_zero_mem(void *p, usize n)
{
    volatile u8 *v = (volatile u8 *)p;
    while (n--) {
        *v++ = 0;
    }
}

static int iwl_op_set_key(void *ctx, const WifiKey *k)
{
    IwlSoftc *sc = (IwlSoftc *)ctx;

    if (!k || k->cipher != WIFI_CIPHER_CCMP || k->len != WLAN_KEY_LEN_CCMP) {
        return 0;
    }

    u8 sec_ver = iwl_cmd_ver(sc, IWL_GRP_DATA_PATH, IWL_DP_SEC_KEY);
    if (sec_ver != 0 && sec_ver != IWL_FW_CMD_VER_UNKNOWN) {
        IwlSecKeyCmd cmd;
        memset(&cmd, 0, sizeof cmd);
        cmd.action = IWL_CTXT_ADD;
        cmd.sta_mask = (1u << IWL_STATION_ID);
        cmd.key_id = (u32)(k->id & 3u);
        cmd.key_flags = IWL_SEC_KEY_CCMP | (k->is_group ? IWL_SEC_KEY_MCAST : 0u);
        memcpy(cmd.key, k->key, WLAN_KEY_LEN_CCMP);
        cmd.tx_seq = k->pn;
        int ok = iwl_send_cmd(sc, IWL_WIDE_ID(IWL_GRP_DATA_PATH, IWL_DP_SEC_KEY), &cmd, sizeof cmd,
                              NULL, 0, NULL, 0);
        iwl_zero_mem(&cmd, sizeof cmd);

        if (!ok) {
            kprintf("iwl: SEC_KEY_CMD failed (group=%u id=%u); falling back to SW CCMP\n",
                    k->is_group, k->id);
            return 0;
        }

        return 1;
    }

    IwlAddStaKeyCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.sta_id = IWL_STATION_ID;
    cmd.key_offset = k->is_group ? 1u : 0u;
    cmd.key_flags =
        (u16)(IWL_STA_KEY_CCM | IWL_STA_KEY_WEP_MAP | (((u16)k->id & 3u) << IWL_STA_KEY_ID_POS) |
              (k->is_group ? IWL_STA_KEY_MCAST : 0u));
    memcpy(cmd.key, k->key, WLAN_KEY_LEN_CCMP);
    cmd.transmit_seq_cnt = k->pn;

    u32 st = 0;
    int ok = iwl_send_cmd_status(sc, IWL_CMD_ADD_STA_KEY, &cmd, sizeof cmd, &st);
    iwl_zero_mem(&cmd, sizeof cmd);

    if (!ok || (st & IWL_ADD_STA_STATUS_MASK) != IWL_ADD_STA_SUCCESS) {
        kprintf("iwl: ADD_STA_KEY failed (group=%u id=%u st=0x%x); falling back to SW CCMP\n",
                k->is_group, k->id, st);
        return 0;
    }

    return 1; /* hardware CCMP active */
}

static int iwl_op_tx_80211(void *ctx, const u8 *frame, u32 len, int high_prio, int encrypt_hw)
{
    IwlSoftc *sc = (IwlSoftc *)ctx;
    if (!sc->data_q_active || !frame || len < 24 || len > WIFI_MAX_FRAME) {
        return 0;
    }

    IwlTxRing *r = &sc->txq[IWL_DQA_DATA_Q];
    if (r->queued >= IWL_TX_RING_COUNT - 8) {
        return 0;
    }

    u32 hlen = 24;

    if ((frame[0] & FC0_TYPE_MASK) == FC0_TYPE_DATA && (frame[0] & FC0_SUB_QOS_DATA)) {
        hlen = 26;
    }

    if (len < hlen) {
        return 0;
    }

    u32 pad = (hlen & 3u) ? (4u - (hlen & 3u)) : 0u;
    u32 pay_len = len - hlen;

    u32 idx = r->cur;
    IwlDeviceCmd *cmd = ((IwlDeviceCmd *)r->cmd_dma.cpu) + idx;
    u64 cmd_pa = r->cmd_dma.pa + (u64)idx * sizeof(IwlDeviceCmd);

    memset(cmd, 0, sizeof *cmd);
    cmd->narrow.hdr.code = IWL_CMD_TX;
    cmd->narrow.hdr.flags = 0;
    cmd->narrow.hdr.qid = (u8)r->qid;
    cmd->narrow.hdr.idx = (u8)idx;

    u32 flags = 0;
    u32 rate_n_flags = 0;
    int is_data = ((frame[0] & FC0_TYPE_MASK) == FC0_TYPE_DATA);

    int is_mcast = (frame[4] & 1u) != 0;
    if (!is_data || is_mcast || high_prio) {
        flags |= IWL_TX_FLG_CMD_RATE;

        if (high_prio) {
            flags |= IWL_TX_FLG_HIGH_PRI;
        }

        if (sc->cur_band == WIFI_BAND_5GHZ) {
            rate_n_flags =
                IWL_RATE_ANT_A | (sc->rate_n_flags_ver >= 2 ? IWL_RATE_OFDM_V2 : IWL_RATE_6M_PLCP);
        } else {
            rate_n_flags =
                IWL_RATE_ANT_A | (sc->rate_n_flags_ver >= 2 ? IWL_RATE_CCK_V2
                                                            : (IWL_RATE_CCK_V1 | IWL_RATE_1M_PLCP));
        }
    }

    if (!encrypt_hw) {
        flags |= IWL_TX_FLG_ENCRYPT_DIS;
    }

    u16 offload = IWL_TX_OFFLD_MH_SIZE((hlen / 2u) & 0x1Fu);

    if (pad) {
        offload |= IWL_TX_OFFLD_PAD;
    }

    IwlTxCmdGen2 *tx = (IwlTxCmdGen2 *)cmd->narrow.data;
    tx->len = (u16)len;
    tx->offload_assist = offload;
    tx->flags = flags;
    tx->rate_n_flags = rate_n_flags;
    memcpy(cmd->narrow.data + sizeof(IwlTxCmdGen2), frame, hlen);

    IwlTfhTfd *tfd = ((IwlTfhTfd *)r->desc_dma.cpu) + idx;
    memset(tfd, 0, sizeof *tfd);
    u16 tb0_len = IWL_FIRST_TB_SIZE;
    u16 tb1_len = (u16)(sizeof(IwlCmdHdr) + sizeof(IwlTxCmdGen2) + hlen + pad - IWL_FIRST_TB_SIZE);
    tfd->tbs[0].tb_len = tb0_len;
    tfd->tbs[0].addr = cmd_pa;
    tfd->tbs[1].tb_len = tb1_len;
    tfd->tbs[1].addr = cmd_pa + IWL_FIRST_TB_SIZE;
    u16 ntbs = 2;

    if (pay_len > 0) {
        iwl_dma_free(&r->ext_dma[idx]);

        if (!iwl_dma_alloc(&r->ext_dma[idx], pay_len)) {
            return 0;
        }

        memcpy(r->ext_dma[idx].cpu, frame + hlen, pay_len);
        tfd->tbs[2].tb_len = (u16)pay_len;
        tfd->tbs[2].addr = r->ext_dma[idx].pa;
        ntbs = 3;
    }

    tfd->num_tbs = ntbs;
    iwl_tx_update_bc(r, idx, (u16)len, ntbs);

    _mm_sfence();
    r->queued++;
    r->cur = (r->cur + 1u) % IWL_TX_RING_COUNT;
    iwl_wr32(sc, IWL_HBUS_TARG_WRPTR, ((u32)r->qid << 16) | r->cur);
    return 1;
}

static void iwl_op_diag(void *ctx)
{
    IwlSoftc *sc = (IwlSoftc *)ctx;
    kprintf("  iwl: dev=%04x:%04x hw_rev=0x%04x rf_id=0x%08x fw=%s (%s)\n", sc->pci.vendor,
            sc->pci.device, sc->hw_rev, sc->hw_rf_id, sc->fw_name, sc->fw_ver);
    kprintf("  iwl: irq=%s vec=%d irqs=%llu rx_mpdus=%llu tx_done=%llu fw_err=%llu rfkill=%d\n",
            sc->msix ? "MSI-X" : "MSI", sc->irq_vec, sc->irqs, sc->rx_mpdus, sc->tx_completions,
            sc->fw_errors, sc->rfkill);
    kprintf("  iwl: ctx phy=%d mac=%d bind=%d sta=%d txq=%d prot=%d\n", sc->phy_active,
            sc->mac_active, sc->bind_active, sc->sta_active, sc->data_q_active,
            sc->sess_prot_active);
}

static void iwl_op_quiesce(void *ctx) { iwl_stop_hw((IwlSoftc *)ctx); }

static const WifiOps k_iwl_ops = {
    iwl_op_up,         iwl_op_down,    iwl_op_scan,     iwl_op_auth_prep, iwl_op_assoc_done,
    iwl_op_disconnect, iwl_op_set_key, iwl_op_tx_80211, iwl_op_diag,      iwl_op_quiesce,
};

/* ----------------------------------------------------------- PCI Probe */

static int iwl_pick_firmware(IwlSoftc *sc, u16 dev_id)
{
    u32 rev_type = sc->hw_rev & 0xFFFu;
    u32 rf_type = IWL_HW_RFID_TYPE(sc->hw_rf_id);

    if (dev_id == PCI_DEV_IWL_AX200) {
        kstrlcpy(sc->fw_name, "iwlwifi-cc-a0-77.ucode", sizeof sc->fw_name);
        sc->integrated = 0;
        sc->ltr_delay = 0;
        sc->xtal_latency = 0;
        return 1;
    }

    sc->integrated = 1;

    if (dev_id == PCI_DEV_IWL_AX201_CML_H || dev_id == PCI_DEV_IWL_AX201_CML_LP ||
        dev_id == PCI_DEV_IWL_AX201_TGL_LP) {
        sc->ltr_delay = 1u; /* 200 us */
        sc->xtal_latency = 500u;
    } else if (dev_id == PCI_DEV_IWL_AX201_TGL_H) {
        sc->ltr_delay = IWL_CFG_TRANS_LTR_DELAY_2500US;
        sc->xtal_latency = 12000u;
        sc->low_latency_xtal = 1;
    } else {
        sc->ltr_delay = IWL_CFG_TRANS_LTR_DELAY_1820US;
        sc->xtal_latency = 1820u;
    }

    if (rev_type == IWL_HW_REV_QU_C0) {
        kstrlcpy(sc->fw_name, "iwlwifi-Qu-c0-hr-b0-77.ucode", sizeof sc->fw_name);
    } else if (rev_type == IWL_HW_REV_QUZ) {
        if (rf_type == IWL_RF_TYPE_JF1) {
            kstrlcpy(sc->fw_name, "iwlwifi-QuZ-a0-jf-b0-77.ucode", sizeof sc->fw_name);
        } else {
            kstrlcpy(sc->fw_name, "iwlwifi-QuZ-a0-hr-b0-77.ucode", sizeof sc->fw_name);
        }
    } else {
        kstrlcpy(sc->fw_name, "iwlwifi-Qu-b0-hr-b0-77.ucode", sizeof sc->fw_name);
    }

    return 1;
}

static int iwl_dev_supported(u16 dev)
{
    switch (dev) {
    case PCI_DEV_IWL_AX200:
    case PCI_DEV_IWL_AX201_CML_LP:
    case PCI_DEV_IWL_AX201_CML_H:
    case PCI_DEV_IWL_AX201_ICL:
    case PCI_DEV_IWL_AX201_JSL:
    case PCI_DEV_IWL_AX201_TGL_H:
    case PCI_DEV_IWL_AX201_JSL2:
    case PCI_DEV_IWL_AX201_TGL_LP: return 1;
    default: return 0;
    }
}

int iwl_ax201_init(void)
{
    if (s_iwl) {
        return 1;
    }

    PciDev d;
    int found = 0;
    for (int i = 0; pci_find_vendor(PCI_VENDOR_INTEL, i, &d); i++) {
        if (d.class_code == PCI_BASE_CLASS_NETWORK &&
            d.subclass == (PCI_CLASS_NETWORK_OTHER & 0xFF) && iwl_dev_supported(d.device)) {
            found = 1;
            break;
        }
    }

    if (!found) {
        return 0;
    }

    u64 bar_sz = 0;

    u64 bar0 = pci_bar(&d, 0, &bar_sz);
    if (!bar0 || bar_sz < 0x4000u) {
        return 0;
    }

    u64 sc_pages = (sizeof(IwlSoftc) + PAGE_SIZE - 1ull) / PAGE_SIZE;

    IwlSoftc *sc = (IwlSoftc *)pages_alloc(sc_pages, 0);
    if (!sc) {
        return 0;
    }

    memset(sc, 0, sc_pages * PAGE_SIZE);
    sc->pci = d;
    sc->pcie_cap = pci_find_cap(&d, PCI_CAP_ID_EXP);

    /* Disable PCI RETRY_TIMEOUT (0x41) to avoid C3 interference (standard Intel quirk). */
    u32 r40 = pci_read32(&d, 0x40);
    pci_write32(&d, 0x40, r40 & ~0xFF00u);
    pci_enable(&d);

    sc->mmio = (volatile u8 *)mmio_map(bar0, bar_sz);
    sc->mmio_size = bar_sz;

    if (!sc->mmio) {
        pages_free(sc, sc_pages);
        return 0;
    }

    iwl_wr32(sc, IWL_CSR_INT_MASK, 0);
    iwl_wr32(sc, IWL_CSR_INT, ~0u);
    iwl_wr32(sc, IWL_CSR_FH_INT_STATUS, ~0u);

    u32 raw_rev = iwl_rd32(sc, IWL_CSR_HW_REV);
    sc->hw_rev =
        (raw_rev & 0xFFF0u) | (IWL_HW_REV_STEP(raw_rev << CSR_HW_IF_CONFIG_REG_POS_MAC_STEP)
                               << CSR_HW_IF_CONFIG_REG_POS_MAC_STEP);
    sc->hw_rf_id = iwl_rd32(sc, IWL_CSR_HW_RF_ID);
    iwl_pick_firmware(sc, d.device);

    if (!iwl_alloc_rings(sc)) {
        kprintf("iwl: OOM allocating DMA rings\n");
        pages_free(sc, sc_pages);
        return 0;
    }

    /* Prefer MSI-X, fall back to MSI */
    int vec = irq_alloc(iwl_irq_handler, sc);
    if (vec < 0) {
        kprintf("iwl: irq_alloc failed\n");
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
        kprintf("iwl: neither MSI-X nor MSI available\n");
        pages_free(sc, sc_pages);
        return 0;
    }

    /* Read MAC from CSR early only if MAC clock is already ready (else iwl_op_up reads it). */
    if (iwl_rd32(sc, IWL_CSR_GP_CNTRL) & IWL_GP_MAC_CLOCK_READY) {
        iwl_read_mac_csr(sc, sc->wdev.netdev.mac);
    }

    kstrlcpy(sc->wdev.netdev.model,
             d.device == PCI_DEV_IWL_AX200 ? "Intel Wi-Fi 6 AX200" : "Intel Wi-Fi 6 AX201",
             sizeof sc->wdev.netdev.model);
    ksnprintf(sc->wdev.netdev.loc, sizeof sc->wdev.netdev.loc, "%02x:%02x.%u", d.bus, d.dev, d.fn);
    kstrlcpy(sc->wdev.netdev.irq, sc->msix ? "MSI-X" : "MSI", sizeof sc->wdev.netdev.irq);
    sc->wdev.ops = &k_iwl_ops;
    sc->wdev.hw_ctx = sc;

    if (!wifi_register(&sc->wdev)) {
        return 0;
    }

    s_iwl = sc;

    /* Bring up firmware immediately if firmware blob is present on C: */
    if (iwl_op_up(sc)) {
        sc->wdev.hw_up = 1;
        sc->wdev.state = WIFI_STATE_IDLE;
    }

    return 1;
}
