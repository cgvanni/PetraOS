/* e1000.c -- driver for Intel gigabit Ethernet controllers: one NetDev
 * (net.h) per controller.
 *
 * Families (device IDs in s_models):
 *   FAM_8254X  82540EM (PCI). QEMU "e1000".
 *   FAM_82574  82574L (PCIe). QEMU "e1000e".
 *   FAM_PCH    I217 and I218 MACs inside the Intel platform controller hub
 *              (PCH), with the external PHY. Sequences rewritten from FreeBSD's
 *              BSD-3-Clause em(4) driver (sys/dev/e1000/e1000_ich8lan.c); not
 *              verified on hardware.
 *   FAM_IGB    82576 (QEMU "igb") and I210 (not verified on hardware): queue
 *              registers at 0xC000/0xE000 and their own interrupt mapping.
 *
 * Descriptors are 16 bytes: legacy format for transmit (all families) and
 * receive (all but igb); igb receives into "advanced one-buffer"
 * descriptors (SRRCTL.DESCTYPE = 1, Intel 82576/I210 datasheet and FreeBSD
 * igb(4)); QEMU 11's igb model writes this format back even when SRRCTL selects
 * the legacy one. One receive queue and one transmit queue, 2048-byte buffers,
 * receive filter = own unicast address + broadcast + all multicast, Ethernet
 * CRC stripped by the controller (RCTL.SECRC), no flow control.
 *
 * Interrupts: MSI-X entry 0 or MSI (message-signalled interrupts) through
 * pci_setup_irq(). The handler reads and acknowledges the interrupt cause
 * register (ICR), updates NetDev.link/speed_mbps on a link status change,
 * and calls net_wake() for receive and link causes; transmit completions
 * are masked unless the transmit ring is full. A controller without
 * MSI/MSI-X (the 82540EM) uses its PCI INTx line through the 8259 input the
 * firmware routed it to (config register 0x3C, irq_legacy()). It is polled
 * instead (the "e1000" thread runs the same handler every timer tick)
 * without a usable routing, and from the moment INTX_IDLE_MAX interrupts in
 * a row find no cause of its own (another device holds the shared line
 * asserted) or a received frame waited through two 250 ms checks without an
 * interrupt (the line does not reach the 8259); the input is then masked
 * again. The same thread checks every controller each 250 ms:
 * registers reading all ones, transmit ring stopped for 2 s with the link
 * up (either sets NetDev.failed), missed link changes, statistics.
 *
 * Kernel code is not preempted and runs on one CPU at a time (kernel.h), so
 * send(), recv(), the interrupt handler and the thread need no lock.
 */
#include "net.h"
#include "disk.h"

/* ---------------------------------------------------------------- PCI config & IDs */
#define PCI_VENDOR_ID             0x00
#define PCI_COMMAND               0x04
#define PCI_COMMAND_MEMORY        0x0002u
#define PCI_COMMAND_MASTER        0x0004u
#define PCI_COMMAND_INTX_DISABLE  0x0400u
#define PCI_INTERRUPT_LINE        0x3C
#define PCI_INTERRUPT_PIN         0x3D
#define PCI_CAP_ID_EXP            0x10
#define PCI_CAP_ID_MSIX           0x11
#define PCI_MSIX_FLAGS            2
#define PCI_EXP_DEVCTL            8
#define PCI_EXP_DEVCTL_RELAX_EN   (1u << 4)
#define PCI_EXP_DEVCTL_NOSNOOP_EN (1u << 11)

#define E1000_DEV_ID_82574L          0x10D3
#define E1000_DEV_ID_PCH_LPT_I217_LM 0x153A
#define E1000_DEV_ID_PCH_LPT_I217_V  0x153B
#define E1000_DEV_ID_PCH_I218_LM2    0x15A0
#define E1000_DEV_ID_PCH_I218_V2     0x15A1

/* ---------------------------------------------------------------- registers */
#define REG_CTRL        0x00000
#define REG_STATUS      0x00008
#define REG_STRAP       0x0000C /* RO strap register (PCH reset delay fence) */
#define REG_EECD        0x00010 /* NVM (EEPROM/flash) control */
#define REG_EERD        0x00014 /* NVM read */
#define REG_CTRL_EXT    0x00018
#define REG_MDIC        0x00020 /* PHY register access (MDI control) */
#define REG_FEXTNVM3    0x0003C /* PCH: PHY config counter */
#define REG_ICR         0x000C0 /* interrupt cause read */
#define REG_ITR         0x000C4 /* interrupt throttling, 256 ns units */
#define REG_IMS         0x000D0 /* interrupt mask set */
#define REG_IMC         0x000D8 /* interrupt mask clear */
#define REG_EIAC_82574  0x000DC /* MSI-X auto-clear */
#define REG_IVAR_82574  0x000E4 /* MSI-X vector of each cause */
#define REG_RCTL        0x00100
#define REG_TCTL        0x00400
#define REG_TIPG        0x00410
#define REG_EXTCNF_CTRL 0x00F00 /* software/firmware semaphore (82574, PCH) */
#define REG_GPIE        0x01514 /* igb: general purpose interrupt enable */
#define REG_EIMS        0x01524 /* igb: extended interrupt mask set */
#define REG_EIAC        0x0152C /* igb: extended auto-clear */
#define REG_EIAM        0x01530 /* igb: extended auto-mask */
#define REG_EITR0       0x01680 /* igb: interrupt throttling for vector 0, 256 ns units (bits 14:2) */
#define REG_IVAR0       0x01700 /* igb: MSI-X vector of queue 0 causes */
#define REG_IVAR_MISC   0x01740 /* igb: MSI-X vector of the other causes */
#define REG_CRCERRS     0x04000 /* statistics, cleared on read */
#define REG_ALGNERRC    0x04004
#define REG_RXERRC      0x0400C
#define REG_MPC         0x04010 /* missed packets: no room in the receive FIFO */
#define REG_ROC         0x04054 /* receive oversize */
#define REG_RXCSUM      0x05000 /* receive checksum offload control */
#define REG_MTA         0x05200 /* multicast table */
#define REG_RAL0        0x05400 /* receive address 0 low/high; entry i at +8*i */
#define REG_RAH0        0x05404
#define REG_FWSM        0x05B54 /* firmware semaphore / status (PCH) */

/* Queue 0 registers: base + offset. */
#define RXQ_LEGACY 0x02800
#define TXQ_LEGACY 0x03800
#define RXQ_IGB    0x0C000
#define TXQ_IGB    0x0E000
#define Q_BAL      0x00
#define Q_BAH      0x04
#define Q_LEN      0x08
#define Q_SRRCTL   0x0C /* igb receive only */
#define Q_HEAD     0x10
#define Q_TAIL     0x18
#define Q_DTR      0x20 /* RDTR / TIDV: delay timer (not igb) */
#define Q_DCTL     0x28 /* RXDCTL / TXDCTL */
#define Q_ADV      0x2C /* RADV / TADV: absolute delay (not igb) */

#define CTRL_GIO_MASTER_DIS    (1u << 2)
#define CTRL_LRST              (1u << 3)
#define CTRL_ASDE              (1u << 5)
#define CTRL_SLU               (1u << 6) /* set link up */
#define CTRL_ILOS              (1u << 7)
#define CTRL_FRCSPD            (1u << 11)
#define CTRL_FRCDPX            (1u << 12)
#define CTRL_LANPHYPC_OVERRIDE (1u << 16)
#define CTRL_LANPHYPC_VALUE    (1u << 17)
#define CTRL_RST               (1u << 26)
#define CTRL_RFCE              (1u << 27)
#define CTRL_TFCE              (1u << 28)
#define CTRL_VME               (1u << 30)
#define CTRL_PHY_RST           (1u << 31)

#define STATUS_LU               (1u << 1) /* link up */
#define STATUS_GIO_MASTER_EN    (1u << 19)
#define E1000_STATUS_SPEED_MASK 0x000000C0

#define EECD_AUTO_RD           (1u << 9) /* hardware finished reading the NVM after reset */
#define E1000_NVM_RW_REG_START 1u
#define E1000_NVM_RW_REG_DONE  (1u << 1)

#define CTRL_EXT_LPCD        (1u << 2) /* PCH: LANPHYPC cycle done */
#define CTRL_EXT_FORCE_SMBUS (1u << 11)
#define CTRL_EXT_IAME        (1u << 27)
#define CTRL_EXT_DRV_LOAD    (1u << 28)
#define CTRL_EXT_PBA_CLR     (1u << 31) /* 82574 MSI-X */

#define E1000_MDIC_REG_SHIFT 16
#define E1000_MDIC_PHY_SHIFT 21
#define MDIC_OP_WRITE        (1u << 26)
#define MDIC_OP_READ         (2u << 26)
#define MDIC_READY           (1u << 28)
#define MDIC_ERROR           (1u << 30)

#define EXTCNF_SWFLAG (1u << 5)

#define FWSM_RSPCIPHY (1u << 6)  /* PCH: 0 = ME blocks PHY reset */
#define FWSM_FW_VALID (1u << 15) /* PCH: ME firmware valid */

#define FEXTNVM3_PHY_CFG_MASK 0x0C000000u
#define FEXTNVM3_PHY_CFG_50MS 0x08000000u

#define ICR_TXDW   (1u << 0)  /* transmit descriptor written back */
#define ICR_LSC    (1u << 2)  /* link status change */
#define ICR_RXDMT0 (1u << 4)  /* receive descriptors below threshold */
#define ICR_RXO    (1u << 6)  /* receiver overrun */
#define ICR_RXT0   (1u << 7)  /* receive timer: frames written back */
#define ICR_RXQ0   (1u << 20) /* 82574 MSI-X: receive queue 0 */
#define ICR_TXQ0   (1u << 22) /* 82574 MSI-X: transmit queue 0 */
#define ICR_OTHER  (1u << 24) /* 82574 MSI-X: any other cause */

#define RCTL_EN    (1u << 1)
#define RCTL_MPE   (1u << 4)  /* accept all multicast */
#define RCTL_BAM   (1u << 15) /* accept broadcast */
#define RCTL_SECRC (1u << 26) /* strip the Ethernet CRC */
                              /* BSIZE (bits 17:16) = 0: 2048-byte buffers */

#define TCTL_EN   (1u << 1)
#define TCTL_PSP  (1u << 3)     /* pad short packets */
#define TCTL_CT   (0x0Fu << 4)  /* collision threshold 15 */
#define TCTL_COLD (0x3Fu << 12) /* collision distance 63 (full duplex) */
#define TCTL_RTLC (1u << 24)    /* retransmit on late collision */

#define TIPG_COPPER 0x00602008u /* IPGT 8, IPGR1 8, IPGR2 6 */
#define ITR_20K     195u        /* 195 * 256 ns = 50 us: at most 20,000 interrupts/s */

#define GPIE_NSICR            (1u << 0) /* igb: reading ICR clears every bit */
#define GPIE_MSIX_MODE        (1u << 4)
#define GPIE_PBA              (1u << 31)
#define IVAR_VALID            0x80u /* igb: entry valid; low bits = vector */
#define IVAR82574_VALID       0x8u  /* 82574: entry valid; low 3 bits = vector */
#define IVAR82574_TX_EVERY_WB (1u << 31)
#define DCTL_ENABLE           (1u << 25)      /* igb: queue enable */
#define DCTL_WTHRESH1         (1u << 16)      /* igb: write back every descriptor */
#define SRRCTL_2K_ADV         (2u | 1u << 25) /* igb: 2 KB buffers, advanced one-buffer descriptors */

#define RAH_AV (1u << 31) /* address valid */

/* PHY registers (IEEE 802.3 clause 22) */
#define MII_BMCR       0
#define MII_PHYID1     2
#define MII_PHYID2     3
#define BMCR_ANRESTART (1u << 9)
#define BMCR_ISOLATE   (1u << 10)
#define BMCR_PDOWN     (1u << 11)
#define BMCR_ANENABLE  (1u << 12)
/* PCH PHY page select (FreeBSD e1000_ich8lan.c: page >= 768 via PHY addr 1, reg 31). */
#define PHY_PAGE_SHIFT 5
#define HV_PAGE_SELECT 31
#define CV_SMB_PAGE    769
#define CV_SMB_REG     23
#define CV_SMB_FORCE   0x0001u

/* ---------------------------------------------------------------- descriptors */
/* Receive descriptor: two 64-bit words.
   Legacy: w0 = buffer address (kept by the controller); w1 bits 15:0 length,
     39:32 status, 47:40 errors.
   Advanced (igb): read format w0 = buffer address, w1 = 0; the write-back
     replaces both: w1 bits 19:0 status, 31:20 errors, 47:32 length. */
typedef struct RxDesc {
    u64 w0, w1;
} RxDesc;

typedef struct TxDesc {
    u64 addr;
    u16 len;
    u8 cso;
    u8 cmd;
    u8 status;
    u8 css;
    u16 special;
} TxDesc;

#define RXCSUM_IPOFLD (1u << 8) /* IPv4 header checksum offload */
#define RXCSUM_TUOFLD (1u << 9) /* TCP/UDP checksum offload */

#define RXD_DD         0x01        /* descriptor done */
#define RXD_EOP        0x02        /* end of packet */
#define RXD_STAT_TCPCS 0x20        /* TCP/UDP checksum calculated */
#define RXD_STAT_IPCS  0x40        /* IPv4 checksum calculated */
#define RXE_TCPE       0x20        /* legacy TCP/UDP checksum error */
#define RXE_IPE        0x40        /* legacy IPv4 checksum error */
#define RXE_ADV_L4E    (1u << 29)  /* advanced TCP/UDP checksum error */
#define RXE_ADV_IPE    (1u << 30)  /* advanced IPv4 checksum error */
#define RXE_MASK       0x97u       /* legacy errors CE | SE | SEQ | CXE | RXE: frame damaged */
#define RXE_ADV_MASK   0x97000000u /* the same bits in advanced w1 bits 31:24 */
#define TXD_EOP        0x01
#define TXD_IFCS       0x02 /* insert the CRC */
#define TXD_RS         0x08 /* report status (DD) */
#define TXD_DD         0x01

/* Ring sizes. 512 receive buffers hold a burst of 256 full-size frames while
   the "net" thread is 20 ms late, with 255 to spare; at 1 Gbit/s they fill
   in 6.2 ms. */
#define RXN           512
#define TXN           256
#define BUFSZ         2048
#define RX_POST_BATCH 32 /* give receive descriptors back every 32 */

enum { FAM_8254X, FAM_82574, FAM_PCH, FAM_IGB };

typedef struct Model {
    u16 id;
    u8 fam;
    const char *name;
} Model;

static const Model s_models[] = {
    {0x100E, FAM_8254X, "Intel 82540EM"},
    {E1000_DEV_ID_82574L, FAM_82574, "Intel 82574L"},
    {0x10C9, FAM_IGB, "Intel 82576"},
    {0x1533, FAM_IGB, "Intel I210"},
    {E1000_DEV_ID_PCH_LPT_I217_LM, FAM_PCH, "Intel I217-LM"},
    {E1000_DEV_ID_PCH_LPT_I217_V, FAM_PCH, "Intel I217-V"},
    {E1000_DEV_ID_PCH_I218_LM2, FAM_PCH, "Intel I218-LM"},
    {E1000_DEV_ID_PCH_I218_V2, FAM_PCH, "Intel I218-V"},
};

typedef struct Nic {
    NetDev nd; /* nd.ctx points to this Nic */
    PciDev pci;
    const Model *m;
    volatile u8 *regs;
    volatile RxDesc *rx;
    volatile TxDesc *tx;
    u8 *rxbuf, *txbuf;
    u32 rxq, txq;          /* queue 0 register base */
    int rx_adv;            /* 1 = advanced receive descriptors (igb) */
    u32 rx_next;           /* next receive descriptor to look at */
    u32 rx_unposted;       /* looked at, not yet given back through RDT */
    int rx_partial;        /* inside a frame longer than one buffer: drop up to EOP */
    u32 tx_tail, tx_clean; /* next free / oldest pending transmit descriptor */
    int tx_unposted;       /* descriptors queued while tx_hold is set */
    int tx_full;           /* transmit ring filled: TXDW/TXQ0 temporarily enabled */
    u64 tx_tick;           /* g_ticks of the last progress of the transmit ring */
    u32 ims;               /* causes enabled in normal operation */
    u32 tx_ims;            /* TX-completion cause bit(s) enabled only while tx_full */
    int vector;            /* interrupt vector, -1 = polled */
    int msix;              /* 1 = MSI-X, 0 = MSI (or polled) */
    int dead;              /* the handler read all ones */
    int phy_addr;
    u32 intx;       /* 8259 input of the INTx line, 0 = none */
    u32 intx_idle;  /* INTx interrupts in a row with ICR = 0 */
    u32 intx_quiet; /* 250 ms checks in a row: frame waiting, no interrupt */
    u64 intx_seen;  /* st.irqs at the last 250 ms check */
} Nic;

#define INTX_IDLE_MAX 1000

static Nic s_nics[MAX_NETDEV];
static int s_nnics;
static int s_polled; /* some controller has no interrupt */
static u64 s_last_check;
static int s_chan, s_sleep_chan; /* sched_sleep channels (addresses only) */

static u32 rd(const Nic *n, u32 off) { return *(volatile u32 *)(n->regs + off); }
static void wr(const Nic *n, u32 off, u32 v) { *(volatile u32 *)(n->regs + off) = v; }

/* ---------------------------------------------------------------- waits (boot only) */
/* Sleep at least ms milliseconds (other threads run meanwhile). */
static void sleep_ms(u32 ms)
{
    u64 end = time_us() + (u64)ms * 1000;
    while (time_us() < end) {
        sched_sleep(&s_sleep_chan, ((u64)ms * HZ + 999) / 1000 + 1);
    }
}

/* Wait until (register & mask) == want: polls for up to 1 ms, then once per
   timer tick until ms milliseconds have passed. 1 = reached, 0 = timeout or
   the register reads all ones. */
static int wait_reg(const Nic *n, u32 off, u32 mask, u32 want, u32 ms)
{
    u64 t0 = time_us();
    for (;;) {
        u32 v = rd(n, off);
        if (v == 0xFFFFFFFFu) {
            return 0;
        }

        if ((v & mask) == want) {
            return 1;
        }

        u64 dt = time_us() - t0;
        if (dt >= (u64)ms * 1000) {
            return 0;
        }

        if (dt < 1000) {
            udelay(10);
        } else {
            sched_sleep(&s_sleep_chan, 1);
        }
    }
}

/* ---------------------------------------------------------------- semaphore, PHY */
/* Take the semaphore that 82574 and PCH share with firmware for PHY and reset
   access (EXTCNF_CTRL.SWFLAG). For PCH, wait up to 100 ms for any prior holder
   to release before attempting acquisition (up to 1000 ms). 1 = taken. */
static int swflag_get(const Nic *n)
{
    if (n->m->fam == FAM_PCH && !wait_reg(n, REG_EXTCNF_CTRL, EXTCNF_SWFLAG, 0, 100)) {
        return 0;
    }

    u32 limit_ms = n->m->fam == FAM_PCH ? 1000u : 20u;
    u64 t0 = time_us();
    for (;;) {
        wr(n, REG_EXTCNF_CTRL, rd(n, REG_EXTCNF_CTRL) | EXTCNF_SWFLAG);

        u32 v = rd(n, REG_EXTCNF_CTRL);
        if (v != 0xFFFFFFFFu && (v & EXTCNF_SWFLAG)) {
            return 1;
        }

        if (v == 0xFFFFFFFFu || time_us() - t0 > (u64)limit_ms * 1000ull) {
            return 0;
        }

        sleep_ms(2);
    }
}

static void swflag_put(const Nic *n)
{
    wr(n, REG_EXTCNF_CTRL, rd(n, REG_EXTCNF_CTRL) & ~EXTCNF_SWFLAG);
}

static int has_swflag(const Nic *n) { return n->m->fam == FAM_82574 || n->m->fam == FAM_PCH; }

/* One MDIC transaction (caller holds the semaphore where there is one). */
static int mdic(const Nic *n, u32 phy, u32 reg, u32 op, u16 *data)
{
    wr(n, REG_MDIC,
       (reg & 0x1F) << E1000_MDIC_REG_SHIFT | (phy & 0x1F) << E1000_MDIC_PHY_SHIFT | op |
           (op == MDIC_OP_WRITE ? *data : 0));

    if (!wait_reg(n, REG_MDIC, MDIC_READY, MDIC_READY, 100)) {
        return 0;
    }

    u32 v = rd(n, REG_MDIC);
    if (v & MDIC_ERROR) {
        return 0;
    }

    if (op == MDIC_OP_READ) {
        *data = (u16)v;
    }

    return 1;
}

static int phy_rw(const Nic *n, u32 phy, u32 reg, u32 op, u16 *data)
{
    int sem = has_swflag(n);
    if (sem && !swflag_get(n)) {
        return 0;
    }

    int ok = mdic(n, phy, reg, op, data);

    if (sem) {
        swflag_put(n);
    }

    return ok;
}

/* Check whether the external PHY responds with a valid ID over MDIO
   (caller already holds SWFLAG on PCH). */
static int pch_phy_accessible_locked(const Nic *n)
{
    u16 id1 = 0, id2 = 0;
    for (int i = 0; i < 2; i++) {
        if (mdic(n, (u32)n->phy_addr, MII_PHYID1, MDIC_OP_READ, &id1) && id1 != 0xFFFFu &&
            id1 != 0u && mdic(n, (u32)n->phy_addr, MII_PHYID2, MDIC_OP_READ, &id2) &&
            id2 != 0xFFFFu) {
            return 1;
        }
    }
    return 0;
}

/* Power the PHY up and turn auto-negotiation on if it is off; restart
   auto-negotiation if the link is down. A PHY whose link is up is left as
   it is. */
static int phy_power_up(const Nic *n)
{
    u16 bmcr;

    if (!phy_rw(n, (u32)n->phy_addr, MII_BMCR, MDIC_OP_READ, &bmcr)) {
        return 0;
    }

    if ((bmcr & (BMCR_PDOWN | BMCR_ISOLATE)) || !(bmcr & BMCR_ANENABLE) ||
        !(rd(n, REG_STATUS) & STATUS_LU)) {
        bmcr = (u16)((bmcr & ~(BMCR_PDOWN | BMCR_ISOLATE)) | BMCR_ANENABLE | BMCR_ANRESTART);
        if (!phy_rw(n, (u32)n->phy_addr, MII_BMCR, MDIC_OP_WRITE, &bmcr)) {
            return 0;
        }
    }

    return 1;
}

/* ---------------------------------------------------------------- PCH (I217, I218) */
/* Toggle LANPHYPC to power-cycle the external PHY and return the MAC-PHY link
   to PCIe mode. Rewritten from FreeBSD sys/dev/e1000/e1000_ich8lan.c
   (e1000_toggle_lanphypc_pch_lpt, BSD-3-Clause). */
static void pch_toggle_lanphypc(const Nic *n)
{
    u32 mac_reg = rd(n, REG_FEXTNVM3);
    mac_reg = (mac_reg & ~FEXTNVM3_PHY_CFG_MASK) | FEXTNVM3_PHY_CFG_50MS;
    wr(n, REG_FEXTNVM3, mac_reg);

    mac_reg = rd(n, REG_CTRL);
    mac_reg |= CTRL_LANPHYPC_OVERRIDE;
    mac_reg &= ~CTRL_LANPHYPC_VALUE;
    wr(n, REG_CTRL, mac_reg);
    (void)rd(n, REG_STATUS);
    sleep_ms(1);

    mac_reg &= ~CTRL_LANPHYPC_OVERRIDE;
    wr(n, REG_CTRL, mac_reg);
    (void)rd(n, REG_STATUS);

    for (u16 count = 20; count > 0; count--) {
        sleep_ms(5);

        if (rd(n, REG_CTRL_EXT) & CTRL_EXT_LPCD) {
            break;
        }
    }
    sleep_ms(30);
}

/* Ensure the PCH external PHY is reachable over MDIO and exit SMBus mode.
   Rewritten from FreeBSD sys/dev/e1000/e1000_ich8lan.c
   (e1000_init_phy_workarounds_pchlan for pch_lpt, BSD-3-Clause). */
static int pch_phy_init(const Nic *n, const char **why)
{
    u32 fwsm = rd(n, REG_FWSM);

    if (!swflag_get(n)) {
        *why = "PCH firmware semaphore (SWFLAG) busy";
        return 0;
    }

    int ok = pch_phy_accessible_locked(n);
    if (!ok) {
        /* Force MAC to SMBus mode and wait 50 ms for pending retries before toggling LANPHYPC. */
        wr(n, REG_CTRL_EXT, rd(n, REG_CTRL_EXT) | CTRL_EXT_FORCE_SMBUS);
        sleep_ms(50);
        ok = pch_phy_accessible_locked(n);
    }

    if (!ok) {
        if (!(rd(n, REG_FWSM) & FWSM_RSPCIPHY)) {
            swflag_put(n);
            *why = "PCH PHY unreachable and LANPHYPC toggle blocked by ME";
            return 0;
        }

        pch_toggle_lanphypc(n);

        ok = pch_phy_accessible_locked(n);
        if (!ok) {
            /* LANPHYPC toggle brings PHY out of SMBus mode; bring MAC out too. */
            wr(n, REG_CTRL_EXT, rd(n, REG_CTRL_EXT) & ~CTRL_EXT_FORCE_SMBUS);
            ok = pch_phy_accessible_locked(n);
        }
    }

    if (ok && !(fwsm & FWSM_FW_VALID)) {
        /* Unmanaged PCH: clear forced SMBus mode in PHY (page 769 reg 23) and MAC. */
        u16 page = CV_SMB_PAGE << PHY_PAGE_SHIFT, v = 0;
        if (mdic(n, 1, HV_PAGE_SELECT, MDIC_OP_WRITE, &page) &&
            mdic(n, 1, CV_SMB_REG, MDIC_OP_READ, &v) && (v & CV_SMB_FORCE)) {
            v &= (u16)~CV_SMB_FORCE;
            mdic(n, 1, CV_SMB_REG, MDIC_OP_WRITE, &v);
        }

        wr(n, REG_CTRL_EXT, rd(n, REG_CTRL_EXT) & ~CTRL_EXT_FORCE_SMBUS);
    }

    swflag_put(n);

    if (!ok) {
        *why = "PCH PHY does not respond on MDIO after LANPHYPC toggle";
        return 0;
    }

    return 1;
}

/* ---------------------------------------------------------------- reset, MAC address */
/* Reset the MAC without resetting the PHY. PCH reset sequence follows FreeBSD
   sys/dev/e1000/e1000_ich8lan.c (e1000_reset_hw_ich8lan, BSD-3-Clause).
   0 + *why on failure. */
static int nic_reset(Nic *n, const char **why)
{
    int fam = n->m->fam;
    if (fam == FAM_PCH) {
        /* Disable PCIe master before masking interrupts and stopping RX/TX (FreeBSD ich8lan). */
        wr(n, REG_CTRL, rd(n, REG_CTRL) | CTRL_GIO_MASTER_DIS);
        wait_reg(n, REG_STATUS, STATUS_GIO_MASTER_EN, 0, 80);
    }

    wr(n, REG_IMC, 0xFFFFFFFFu);
    wr(n, REG_RCTL, 0);
    wr(n, REG_TCTL, TCTL_PSP);
    (void)rd(n, REG_STATUS);

    if (fam != FAM_8254X && fam != FAM_PCH) { /* PCIe: let outstanding DMA finish (up to 80 ms) */
        wr(n, REG_CTRL, rd(n, REG_CTRL) | CTRL_GIO_MASTER_DIS);
        wait_reg(n, REG_STATUS, STATUS_GIO_MASTER_EN, 0, 80);
    }

    sleep_ms(10);
    int sem = has_swflag(n) && swflag_get(n);

    if (fam == FAM_PCH) {
        /* FreeBSD e1000_reset_hw_ich8lan: PCI config read + RO STRAP write fence
           ensures EXTCNF_CTRL read completes before global reset; do not flush
           MMIO after CTRL_RST, wait 20 ms, then repeat config/STRAP fence. */
        u16 vid = pci_read16(&n->pci, PCI_VENDOR_ID);
        wr(n, REG_STRAP, (u32)vid);
        wr(n, REG_CTRL, (rd(n, REG_CTRL) & ~CTRL_PHY_RST) | CTRL_RST);
        sleep_ms(20);
        vid = pci_read16(&n->pci, PCI_VENDOR_ID);
        wr(n, REG_STRAP, (u32)vid);
    } else {
        wr(n, REG_CTRL, (rd(n, REG_CTRL) & ~CTRL_PHY_RST) | CTRL_RST);
        sleep_ms(5);
    }

    if (fam == FAM_82574 && sem) {
        swflag_put(n);
    }

    if (!wait_reg(n, REG_CTRL, CTRL_RST, 0, 100)) {
        *why = "CTRL.RST did not clear within 100 ms";
        return 0;
    }

    if (fam == FAM_82574 || fam == FAM_IGB) {
        int ok = wait_reg(n, REG_EECD, EECD_AUTO_RD, EECD_AUTO_RD, 10);
        if (!ok && fam == FAM_82574) {
            *why = "NVM auto-read (EECD.AUTO_RD) did not finish within 10 ms of the reset";
            return 0;
        }

        if (fam == FAM_82574) {
            sleep_ms(25); /* PHY configuration from the NVM */
        }
    }

    wr(n, REG_IMC, 0xFFFFFFFFu);
    (void)rd(n, REG_ICR);

    if (rd(n, REG_STATUS) == 0xFFFFFFFFu) {
        *why = "registers read all ones after the reset";
        return 0;
    }

    return 1;
}

static int mac_ok(const u8 *m)
{
    if (m[0] & 1) {
        return 0; /* multicast, broadcast (all ones) */
    }

    return (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]) != 0;
}

/* One 16-bit NVM word through EERD (8254x and 82574 layouts). */
static int eerd(const Nic *n, u32 word, u16 *out)
{
    int old = n->m->fam == FAM_8254X;
    u32 done = old ? (1u << 4) : E1000_NVM_RW_REG_DONE;
    wr(n, REG_EERD, (old ? word << 8 : word << 2) | E1000_NVM_RW_REG_START);

    if (!wait_reg(n, REG_EERD, done, done, 10)) {
        return 0;
    }

    *out = (u16)(rd(n, REG_EERD) >> 16);
    return 1;
}

/* The address the hardware loaded from the NVM into receive address 0 at
   reset; else words 0..2 of the NVM (8254x, 82574). */
static int read_mac(Nic *n, u32 *ral_out, u32 *rah_out)
{
    u32 ral = rd(n, REG_RAL0), rah = rd(n, REG_RAH0);
    *ral_out = ral;
    *rah_out = rah;
    u8 *m = n->nd.mac;
    for (int i = 0; i < 4; i++) {
        m[i] = (u8)(ral >> (8 * i));
    }
    m[4] = (u8)rah;
    m[5] = (u8)(rah >> 8);

    if ((rah & RAH_AV) && mac_ok(m)) {
        return 1;
    }

    if (n->m->fam != FAM_8254X && n->m->fam != FAM_82574) {
        return 0;
    }

    for (u32 w = 0; w < 3; w++) {
        u16 v;

        if (!eerd(n, w, &v)) {
            return 0;
        }

        m[2 * w] = (u8)v;
        m[2 * w + 1] = (u8)(v >> 8);
    }
    return mac_ok(m);
}

/* ---------------------------------------------------------------- link, interrupts */
/* Take link and speed from STATUS. 1 = changed. */
static int link_update(Nic *n, u32 status)
{
    int up = (status & STATUS_LU) != 0;
    u32 sp = (status >> 6) & (E1000_STATUS_SPEED_MASK >> 6);

    u32 mbps = !up ? 0 : sp == 0 ? 10 : sp == 1 ? 100 : 1000;
    if (up == n->nd.link && mbps == n->nd.speed_mbps) {
        return 0;
    }

    n->nd.link = up;
    n->nd.speed_mbps = mbps;

    if (up) {
        n->tx_tick = g_ticks; /* the 2 s transmit timeout restarts */
    }

    return 1;
}

/* Stop using the INTx line: mask the 8259 input, poll from now on. */
static void intx_off(Nic *n, const char *why)
{
    irq_legacy_mask(n->intx);
    wr(n, REG_IMC, 0xFFFFFFFFu);
    n->vector = -1;
    n->tx_full = 0;
    s_polled = 1;
    kstrlcpy(n->nd.irq, "polled", sizeof n->nd.irq);
    kprintf("net: %s: IRQ %u %s; polled from now on\n", n->nd.name, n->intx, why);
    n->intx = 0;
}

/* Interrupt handler (and the poll of a controller without interrupts). */
static void nic_isr(void *arg)
{
    Nic *n = (Nic *)arg;
    if (n->nd.failed || n->dead) {
        return;
    }

    u32 icr = rd(n, REG_ICR);
    if (icr == 0xFFFFFFFFu) {
        n->dead = 1; /* the "e1000" thread marks it failed */

        if (n->intx) {
            irq_legacy_mask(n->intx);
        }

        net_wake();
        return;
    }

    if (n->msix && icr) {
        wr(n, REG_ICR, icr); /* MSI-X: ICR is not cleared by the read */
    }

    if (n->vector >= 0) {
        n->nd.st.irqs++;
    }

    if (n->intx && n->vector >= 0) {
        if (icr) {
            n->intx_idle = 0;
        } else if (++n->intx_idle >= INTX_IDLE_MAX) {
            intx_off(n, "kept interrupting without a cause of this controller");
            return;
        }
    }

    if (icr & ICR_LSC) {
        u32 st = rd(n, REG_STATUS);
        if (st == 0xFFFFFFFFu) {
            n->dead = 1;
        } else {
            link_update(n, st);
        }
    }

    if (n->tx_full && (icr & n->tx_ims)) {
        n->tx_full = 0;

        if (n->vector >= 0 && n->tx_ims) {
            wr(n, REG_IMC, n->tx_ims);
        }

        net_wake();
        return;
    }

    if (icr & n->ims) {
        net_wake();
    } else if (n->vector >= 0 && n->m->fam == FAM_IGB) {
        net_wake();
    }
}

/* ---------------------------------------------------------------- failure */
static void nic_fail(Nic *n, const char *why)
{
    if (n->nd.failed) {
        return;
    }

    n->nd.failed = 1;
    n->nd.link = 0;
    n->nd.speed_mbps = 0;

    if (n->intx) {
        irq_legacy_mask(n->intx); /* the handler no longer reads ICR */
    }

    kprintf("net: %s %s at %s: %s; the device is stopped\n", n->nd.name, n->nd.model, n->nd.loc,
            why);

    if (rd(n, REG_STATUS) != 0xFFFFFFFFu) {
        wr(n, REG_IMC, 0xFFFFFFFFu);
        wr(n, REG_RCTL, 0);
        wr(n, REG_TCTL, 0);
    }

    pci_write16(&n->pci, PCI_COMMAND,
                (u16)(pci_read16(&n->pci, PCI_COMMAND) & ~PCI_COMMAND_MASTER)); /* bus master off */
    net_wake();
}

/* ---------------------------------------------------------------- send, recv */
static void tx_reclaim(Nic *n)
{
    while (n->tx_clean != n->tx_tail && (n->tx[n->tx_clean].status & TXD_DD)) {
        n->tx_clean = (n->tx_clean + 1) & (TXN - 1);
        n->tx_tick = g_ticks;
    }
}

static void tx_check(Nic *n)
{
    if (n->tx_clean != n->tx_tail && n->nd.link && g_ticks - n->tx_tick > 2 * HZ) {
        nic_fail(n, "the transmit ring did not advance for 2 s with the link up");
    }
}

static void nic_tx_flush(void *ctx)
{
    Nic *n = (Nic *)ctx;
    if (!n->tx_unposted || n->nd.failed || n->dead) {
        return;
    }

    n->tx_unposted = 0;
    _mm_sfence();
    wr(n, n->txq + Q_TAIL, n->tx_tail);
}

static int nic_send(void *ctx, const void *frame, u32 len)
{
    Nic *n = (Nic *)ctx;
    if (n->nd.failed || n->dead || !n->nd.link || len < ETH_HDR || len > ETH_FRAME_MAX) {
        n->nd.st.tx_dropped++;
        return 0;
    }

    tx_reclaim(n);
    u32 i = n->tx_tail, next = (i + 1) & (TXN - 1);

    if (next == n->tx_clean) {
        nic_tx_flush(n);
        tx_check(n);

        if (n->vector >= 0 && n->tx_ims && !n->tx_full) {
            n->tx_full = 1;
            wr(n, REG_IMS, n->tx_ims);
        }

        n->nd.st.tx_dropped++;
        return 0;
    }

    u8 *buf = n->txbuf + (u64)i * BUFSZ;
    memcpy(buf, frame, len);

    if (len < ETH_FRAME_MIN) {
        memset(buf + len, 0, ETH_FRAME_MIN - len);
        len = ETH_FRAME_MIN;
    }

    volatile TxDesc *d = &n->tx[i];
    d->addr = (u64)buf;
    d->len = (u16)len;
    d->cso = 0;
    d->cmd = TXD_EOP | TXD_IFCS | TXD_RS;
    d->status = 0;
    d->css = 0;
    d->special = 0;

    if (n->tx_clean == i) {
        n->tx_tick = g_ticks; /* the ring was empty */
    }

    n->tx_tail = next;

    if (n->nd.tx_hold) {
        n->tx_unposted = 1;
    } else {
        _mm_sfence();
        wr(n, n->txq + Q_TAIL, next);
    }

    n->nd.st.tx_frames++;
    n->nd.st.tx_bytes += len;
    return 1;
}

static void rx_post(Nic *n)
{
    if (n->rx_unposted) {
        wr(n, n->rxq + Q_TAIL, (n->rx_next - 1) & (RXN - 1));
        n->rx_unposted = 0;
    }
}

static u32 nic_recv(void *ctx, u8 *buf, u32 cap)
{
    Nic *n = (Nic *)ctx;
    if (n->nd.failed || n->dead) {
        return 0;
    }

    for (;;) {
        u32 i = n->rx_next;
        volatile RxDesc *d = &n->rx[i];
        u64 w1 = d->w1;
        u32 status, damaged, len, out = 0, csum_ok = 0;

        if (n->rx_adv) {
            status = (u32)w1;
            damaged = (u32)w1 & RXE_ADV_MASK;
            len = (u32)(w1 >> 32) & 0xFFFF;

            if ((status & RXD_STAT_IPCS) && !(status & RXE_ADV_IPE)) {
                csum_ok |= NET_RXCSUM_IP;
            }

            if ((status & RXD_STAT_TCPCS) && !(status & RXE_ADV_L4E)) {
                csum_ok |= NET_RXCSUM_L4;
            }
        } else {
            u32 errs = (u32)(w1 >> 40) & 0xFF;
            status = (u32)(w1 >> 32) & 0xFF;
            damaged = errs & RXE_MASK;
            len = (u32)w1 & 0xFFFF;

            if ((status & RXD_STAT_IPCS) && !(errs & RXE_IPE)) {
                csum_ok |= NET_RXCSUM_IP;
            }

            if ((status & RXD_STAT_TCPCS) && !(errs & RXE_TCPE)) {
                csum_ok |= NET_RXCSUM_L4;
            }
        }

        if (!(status & RXD_DD)) {
            rx_post(n);
            return 0;
        }

        if (!(status & RXD_EOP)) {
            if (!n->rx_partial) {
                n->nd.st.rx_dropped++;
            }

            n->rx_partial = 1;
        } else if (n->rx_partial) {
            n->rx_partial = 0;
        } else if (damaged) {
            n->nd.st.rx_errors++;
        } else if (len < ETH_HDR) {
            n->nd.st.rx_errors++;
        } else if (len > ETH_FRAME_MAX || len > cap) {
            n->nd.st.rx_dropped++;
        } else {
            memcpy(buf, n->rxbuf + (u64)i * BUFSZ, len);
            n->nd.rx_csum_ok = csum_ok;
            n->nd.st.rx_frames++;
            n->nd.st.rx_bytes += len;
            out = len;
        }

        if (n->rx_adv) {
            d->w0 = (u64)(n->rxbuf + (u64)i * BUFSZ);
        }

        d->w1 = 0;
        n->rx_next = (i + 1) & (RXN - 1);

        if (++n->rx_unposted >= RX_POST_BATCH) {
            rx_post(n);
        }

        if (out) {
            return out;
        }
    }
}

/* ---------------------------------------------------------------- the "e1000" thread */
static void nic_thread(void *arg)
{
    (void)arg;
    for (;;) {
        for (int k = 0; k < s_nnics; k++) {
            if (s_nics[k].vector < 0) {
                nic_isr(&s_nics[k]);
            }
        }

        if (g_ticks - s_last_check >= HZ / 4) {
            s_last_check = g_ticks;
            for (int k = 0; k < s_nnics; k++) {
                Nic *n = &s_nics[k];
                if (n->nd.failed) {
                    continue;
                }

                u32 st = n->dead ? 0xFFFFFFFFu : rd(n, REG_STATUS);
                if (st == 0xFFFFFFFFu) {
                    nic_fail(n, "registers read all ones");
                    continue;
                }

                if (link_update(n, st)) {
                    net_wake();
                }

                if (n->intx && n->vector >= 0) {
                    int waiting = !n->rx_adv && ((u32)(n->rx[n->rx_next].w1 >> 32) & RXD_DD);
                    n->intx_quiet =
                        waiting && n->nd.st.irqs == n->intx_seen ? n->intx_quiet + 1 : 0;
                    n->intx_seen = n->nd.st.irqs;

                    if (n->intx_quiet >= 2) {
                        intx_off(n, "did not interrupt for a received frame in 500 ms");
                        net_wake();
                    }
                }

                tx_reclaim(n);
                tx_check(n);

                if (n->nd.failed) {
                    continue;
                }

                n->nd.st.rx_dropped += (u64)rd(n, REG_MPC) + rd(n, REG_ROC);
                n->nd.st.rx_errors +=
                    (u64)rd(n, REG_CRCERRS) + rd(n, REG_ALGNERRC) + rd(n, REG_RXERRC);
            }
        }

        sched_sleep(&s_chan, s_polled ? 1 : HZ / 4);
    }
}

/* ---------------------------------------------------------------- bring-up */
/* Reset the controller and start it. 0 + *why on failure (the device is
   left with receive, transmit and interrupts off). */
static int nic_start(Nic *n, const char **why)
{
    const PciDev *d = &n->pci;
    int fam = n->m->fam;

    pci_to_d0(d);
    u16 cmd = pci_read16(d, PCI_COMMAND); /* memory on, bus master off until the reset */
    pci_write16(d, PCI_COMMAND,
                (u16)((cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_INTX_DISABLE) & ~PCI_COMMAND_MASTER));

    /* PCIe Device Control: clear Enable Relaxed Ordering (bit 4) and Enable
       No Snoop (bit 11), so that a descriptor write-back never passes the
       frame data it describes and every DMA write is cache coherent. */
    int pcie = pci_find_cap(d, PCI_CAP_ID_EXP);
    if (pcie) {
        u16 devctl = pci_read16(d, (u32)pcie + PCI_EXP_DEVCTL);
        pci_write16(d, (u32)pcie + PCI_EXP_DEVCTL,
                    (u16)(devctl & ~(PCI_EXP_DEVCTL_RELAX_EN | PCI_EXP_DEVCTL_NOSNOOP_EN)));
    }

    u64 size, bar = pci_bar(d, 0, &size);

    if (!bar || size < 0x10000) {
        *why = "BAR0 is not a memory BAR of at least 64 KB";
        return 0;
    }

    n->regs = (volatile u8 *)mmio_map(bar, size < 0x20000 ? size : 0x20000);
    if (!n->regs) {
        *why = "cannot map BAR0";
        return 0;
    }

    if (rd(n, REG_STATUS) == 0xFFFFFFFFu) {
        *why = "registers read all ones";
        return 0;
    }

    n->phy_addr = fam == FAM_PCH ? 2 : 1;

    if (fam == FAM_PCH && !pch_phy_init(n, why)) {
        return 0; /* before MAC reset, per FreeBSD em(4) */
    }

    if (!nic_reset(n, why)) {
        return 0;
    }

    pci_enable(d);
    wr(n, REG_CTRL_EXT,
       (rd(n, REG_CTRL_EXT) | (fam != FAM_8254X ? CTRL_EXT_DRV_LOAD : 0)) & ~CTRL_EXT_IAME);

    u32 ral, rah;

    if (!read_mac(n, &ral, &rah)) {
        *why = "no valid MAC address in RAL0/RAH0 or the NVM";
        return 0;
    }

    const u8 *m = n->nd.mac;
    wr(n, REG_RAL0, (u32)m[0] | (u32)m[1] << 8 | (u32)m[2] << 16 | (u32)m[3] << 24);
    wr(n, REG_RAH0, (u32)m[4] | (u32)m[5] << 8 | RAH_AV);

    if (fam != FAM_PCH) { /* PCH entries 1.. belong to the management engine */
        for (u32 i = 1; i < 16; i++) {
            wr(n, REG_RAH0 + 8 * i, 0);
            wr(n, REG_RAL0 + 8 * i, 0);
        }
    }

    for (u32 i = 0; i < (fam == FAM_PCH ? 32u : 128u); i++) {
        wr(n, REG_MTA + 4 * i, 0);
    }

    /* Link: speed and duplex from the PHY, no flow control. */
    u32 ctrl = rd(n, REG_CTRL);
    ctrl &= ~(CTRL_GIO_MASTER_DIS | CTRL_LRST | CTRL_ILOS | CTRL_FRCSPD | CTRL_FRCDPX | CTRL_RFCE |
              CTRL_TFCE | CTRL_VME | CTRL_PHY_RST);
    wr(n, REG_CTRL, ctrl | CTRL_SLU | (fam == FAM_8254X ? CTRL_ASDE : 0));

    if (!phy_power_up(n)) {
        kprintf("net: %s at %s: PHY register 0 not accessible through MDIC; PHY left as it is\n",
                n->nd.model, n->nd.loc);
    }

    /* Rings. */
    n->rx = (volatile RxDesc *)pages_alloc(RXN * sizeof(RxDesc) / PAGE_SIZE, 1);
    n->tx = (volatile TxDesc *)pages_alloc(TXN * sizeof(TxDesc) / PAGE_SIZE, 1);
    n->rxbuf = (u8 *)pages_alloc((u64)RXN * BUFSZ / PAGE_SIZE, 0);

    n->txbuf = (u8 *)pages_alloc((u64)TXN * BUFSZ / PAGE_SIZE, 0);
    if (!n->rx || !n->tx || !n->rxbuf || !n->txbuf) {
        *why = "out of memory for the rings (387 pages)";
        return 0;
    }

    for (u32 i = 0; i < RXN; i++) {
        n->rx[i].w0 = (u64)(n->rxbuf + (u64)i * BUFSZ);
    }
    n->rx_adv = fam == FAM_IGB;
    n->rxq = fam == FAM_IGB ? RXQ_IGB : RXQ_LEGACY;
    n->txq = fam == FAM_IGB ? TXQ_IGB : TXQ_LEGACY;

    if (fam == FAM_IGB) {
        wr(n, n->rxq + Q_DCTL, 0);
        wr(n, n->txq + Q_DCTL, 0);
    }

    wr(n, n->rxq + Q_BAL, (u32)(u64)n->rx);
    wr(n, n->rxq + Q_BAH, (u32)((u64)n->rx >> 32));
    wr(n, n->rxq + Q_LEN, RXN * sizeof(RxDesc));
    wr(n, n->rxq + Q_HEAD, 0);
    wr(n, n->rxq + Q_TAIL, 0);
    wr(n, n->txq + Q_BAL, (u32)(u64)n->tx);
    wr(n, n->txq + Q_BAH, (u32)((u64)n->tx >> 32));
    wr(n, n->txq + Q_LEN, TXN * sizeof(TxDesc));
    wr(n, n->txq + Q_HEAD, 0);
    wr(n, n->txq + Q_TAIL, 0);

    if (fam == FAM_IGB) {
        wr(n, n->rxq + Q_SRRCTL, SRRCTL_2K_ADV);
        wr(n, n->rxq + Q_DCTL, DCTL_ENABLE | DCTL_WTHRESH1);
        wr(n, n->txq + Q_DCTL, DCTL_ENABLE | DCTL_WTHRESH1);

        if (!wait_reg(n, n->rxq + Q_DCTL, DCTL_ENABLE, DCTL_ENABLE, 10) ||
            !wait_reg(n, n->txq + Q_DCTL, DCTL_ENABLE, DCTL_ENABLE, 10)) {
            *why = "queue 0 did not report enabled (RXDCTL/TXDCTL) within 10 ms";
            return 0;
        }

        wr(n, REG_EITR0, ITR_20K & ~3u);
    } else {
        wr(n, n->rxq + Q_DTR, 0);
        wr(n, n->rxq + Q_ADV, 0);
        wr(n, n->txq + Q_DTR, 0);
        wr(n, n->txq + Q_ADV, 0);
        wr(n, REG_TIPG, TIPG_COPPER);
        wr(n, REG_ITR, ITR_20K);
    }

    n->rx_next = 0;
    n->rx_unposted = 0;
    wr(n, n->rxq + Q_TAIL, RXN - 1);

    /* Interrupts: TX completions are masked until the transmit ring fills. */
    n->ims = ICR_LSC | ICR_RXDMT0 | ICR_RXO | ICR_RXT0;
    n->tx_ims = ICR_TXDW;

    n->vector = pci_setup_irq(d, nic_isr, n);
    if (n->vector >= 0) {
        int c = pci_find_cap(d, PCI_CAP_ID_MSIX);
        n->msix = c && (pci_read16(d, (u32)c + PCI_MSIX_FLAGS) & 0x8000);
        kstrlcpy(n->nd.irq, n->msix ? "MSI-X" : "MSI", sizeof n->nd.irq);
    } else if (fam == FAM_8254X) {
        u8 pin = pci_read8(d, PCI_INTERRUPT_PIN), line = pci_read8(d, PCI_INTERRUPT_LINE);
        if (pin >= 1 && pin <= 4 && irq_legacy(line, nic_isr, n)) {
            n->intx = line;
            n->vector = 0x20 + line; /* not used as a number: >= 0 means not polled */
            pci_write16(
                d, PCI_COMMAND,
                (u16)(pci_read16(d, PCI_COMMAND) & ~PCI_COMMAND_INTX_DISABLE)); /* INTx on */
            ksnprintf(n->nd.irq, sizeof n->nd.irq, "INTx IRQ %u", line);
        }
    }

    if (n->vector < 0) {
        kstrlcpy(n->nd.irq, "polled", sizeof n->nd.irq);
    }

    if (n->msix && fam == FAM_82574) { /* RXQ0, TXQ0, OTHER on vector 0 */
        wr(n, REG_IVAR_82574, (IVAR82574_VALID << 16) | (IVAR82574_VALID << 8) | IVAR82574_VALID);
        wr(n, REG_EIAC_82574, 0);
        wr(n, REG_CTRL_EXT, rd(n, REG_CTRL_EXT) | CTRL_EXT_PBA_CLR);
        n->ims |= ICR_RXQ0 | ICR_OTHER;
        n->tx_ims |= ICR_TXQ0;
    } else if (n->msix && fam == FAM_IGB) { /* RXQ0 and other causes on vector 0 */
        wr(n, REG_GPIE, GPIE_NSICR | GPIE_MSIX_MODE | GPIE_PBA);
        wr(n, REG_IVAR0, IVAR_VALID);
        wr(n, REG_IVAR_MISC, IVAR_VALID << 8);
        wr(n, REG_EIAC, 1); /* EICR bit 0 clears when the message is sent */
        wr(n, REG_EIAM, 0);
        wr(n, REG_EIMS, 1);
    }

    if (n->vector < 0) {
        s_polled = 1;
    }

    (void)rd(n, REG_ICR);

    if (n->vector >= 0) {
        wr(n, REG_IMS, n->ims);
    }

    wr(n, REG_RXCSUM, RXCSUM_IPOFLD | RXCSUM_TUOFLD);
    wr(n, REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_MPE | RCTL_SECRC);
    wr(n, REG_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD | TCTL_RTLC);
    link_update(n, rd(n, REG_STATUS));
    n->tx_tick = g_ticks;
    return 1;
}

static const Model *find_model(u16 id)
{
    for (u32 i = 0; i < ARRAY_LEN(s_models); i++) {
        if (s_models[i].id == id) {
            return &s_models[i];
        }
    }
    return NULL;
}

int e1000_init(void)
{
    PciDev d;
    for (int idx = 0; pci_find_vendor(PCI_VENDOR_INTEL, idx, &d); idx++) {
        const Model *m = find_model(d.device);
        if (!m) {
            continue;
        }

        char loc[16];

        if (d.seg) {
            ksnprintf(loc, sizeof loc, "%04x:%02x:%02x.%u", d.seg, d.bus, d.dev, d.fn);
        } else {
            ksnprintf(loc, sizeof loc, "%02x:%02x.%u", d.bus, d.dev, d.fn);
        }

        if (s_nnics == MAX_NETDEV) {
            kprintf("net: %s at %s not used: MAX_NETDEV (%d) controllers already started\n",
                    m->name, loc, MAX_NETDEV);
            continue;
        }

        Nic *n = &s_nics[s_nnics];
        memset(n, 0, sizeof *n);
        n->pci = d;
        n->m = m;
        n->vector = -1;
        kstrlcpy(n->nd.model, m->name, sizeof n->nd.model);
        kstrlcpy(n->nd.loc, loc, sizeof n->nd.loc);
        n->nd.ctx = n;
        n->nd.send = nic_send;
        n->nd.tx_flush = nic_tx_flush;
        n->nd.recv = nic_recv;

        const char *why = "";
        if (!nic_start(n, &why)) {
            kprintf("net: %s at %s not used: %s\n", m->name, loc, why);

            if (n->regs && rd(n, REG_STATUS) != 0xFFFFFFFFu) {
                wr(n, REG_IMC, 0xFFFFFFFFu);
                wr(n, REG_RCTL, 0);
                wr(n, REG_TCTL, 0);
            }

            pci_write16(&d, PCI_COMMAND, (u16)(pci_read16(&d, PCI_COMMAND) & ~PCI_COMMAND_MASTER));
            continue; /* its pages and vector stay allocated */
        }

        s_nnics++; /* before net_register: the thread may poll it */

        if (!net_register(&n->nd)) { /* the stack has logged why */
            kstrlcpy(n->nd.name, "-", sizeof n->nd.name);
            nic_fail(n, "not registered with the stack");
            continue;
        }

        const u8 *a = n->nd.mac;
        kprintf("net: %s %s at %s, MAC %02x:%02x:%02x:%02x:%02x:%02x\n", n->nd.name, n->nd.model,
                n->nd.loc, a[0], a[1], a[2], a[3], a[4], a[5]);
    }
    int registered = 0;
    for (int k = 0; k < s_nnics; k++) {
        if (!s_nics[k].nd.failed) {
            registered++;
        }
    }

    if (s_nnics && !thread_create("e1000", nic_thread, NULL, NULL, as_kernel(), 0)) {
        for (int k = 0; k < s_nnics; k++) {
            nic_fail(&s_nics[k], "cannot create the \"e1000\" thread");
        }
        return 0;
    }

    return registered;
}
