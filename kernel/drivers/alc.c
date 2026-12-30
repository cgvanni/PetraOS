/* alc.c -- Qualcomm Atheros AR816x/AR817x and Killer E2200/E2400/E2500
 * PCIe Gigabit/Fast Ethernet driver for PetraOS (NetDev in net.h).
 *
 * Verified on hardware: Killer E2200 (1969:e091, MSI X99 board).
 * Other AR816x/AR817x/E2400/E2500 models share the same register layout and
 * FreeBSD alc(4) sequences; not verified on hardware.
 *
 * Register offsets, bitmasks, PHY initialization sequences, and silicon errata
 * workarounds are derived from FreeBSD's BSD-2-Clause alc(4) driver
 * (sys/dev/alc/if_alc.c and sys/dev/alc/if_alcreg.h):
 *
 *   Copyright (c) 2009, Pyun YongHyeon <yongari@FreeBSD.org>
 *   All rights reserved.
 *
 *   Redistribution and use in source and binary forms, with or without
 *   modification, are permitted provided that the following conditions
 *   are met:
 *   1. Redistributions of source code must retain the above copyright
 *      notice unmodified, this list of conditions, and the following
 *      disclaimer.
 *   2. Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer in the
 *      documentation and/or other materials provided with the distribution.
 *
 *   THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 *   ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 *   IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 *   ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 *   FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 *   DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 *   OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 *   HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 *   LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 *   OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 *   SUCH DAMAGE.
 *
 * Architecture:
 *   - Single TX priority-0 ring (256 x 16 B) and single RX free/return ring
 *     pair (256 x 8 B + 256 x 16 B) allocated in 3 contiguous pages so TX and
 *     RX rings each share a single 32-bit upper base address.
 *   - 2048-byte aligned packet buffers per slot; ALC_RX_BUF_SIZE is set to
 *     1536 bytes (FreeBSD RX_BUF_SIZE_MAX), so every standard Ethernet frame
 *     fits in a single RX descriptor. Hardware does not strip the 4-byte
 *     Ethernet FCS, so alc_recv() trims 4 bytes.
 *   - Non-Killer AR816x/AR817x parts prefer MSI-X with MSI fallback; Killer
 *     E2x00 disables MSI-X and uses MSI (per FreeBSD alc(4)), clearing
 *     PCI_COMMAND_INTX_DISABLE after enabling MSI due to the AR816x silicon
 *     bug where INTxDIS suppresses MSI assertions. Falls back to polling if
 *     neither MSI-X nor MSI is available.
 *   - Forces DMA write burst to 128 bytes on AR816x/E2x00 to avoid DMA write
 *     errors, disables CMB/SMB (silicon bugs), and polls the PHY and MIB
 *     counters every 250 ms in the "alc" kernel thread.
 */
#include "net.h"
#include "disk.h"

/* ----------------------------------------------------------- PCI IDs & config regs */
#define PCI_COMMAND                 0x04
#define PCI_COMMAND_MEMORY          0x0002u
#define PCI_COMMAND_MASTER          0x0004u
#define PCI_COMMAND_INTX_DISABLE    0x0400u
#define PCI_REVISION_ID             0x08
#define PCI_SUBSYSTEM_VENDOR_ID     0x2C
#define PCI_SUBSYSTEM_ID            0x2E
#define PCI_CAP_ID_MSI              0x05
#define PCI_CAP_ID_EXP              0x10
#define PCI_CAP_ID_MSIX             0x11
#define PCI_MSI_FLAGS               2
#define PCI_MSI_FLAGS_ENABLE        0x0001u
#define PCI_MSIX_FLAGS              2
#define PCI_EXP_DEVCTL              8
#define PCI_EXP_DEVCTL_RELAX_EN     (1u << 4)
#define PCI_EXP_DEVCTL_NOSNOOP_EN   (1u << 11)
#define PCI_EXP_DEVCTL_READRQ       0x7000u
#define PCI_EXP_DEVCTL_READRQ_1024B 0x3000u

#define ALC_VENDOR_ATHEROS          0x1969u
#define ALC_DEV_AR8162              0x1090u
#define ALC_DEV_AR8161              0x1091u
#define ALC_DEV_AR8172              0x10A0u
#define ALC_DEV_AR8171              0x10A1u
#define ALC_DEV_E2200               0xE091u
#define ALC_DEV_E2400               0xE0A1u
#define ALC_DEV_E2500               0xE0B1u

#define AR816X_REV_A1               1u
#define AR816X_REV_B0               2u
#define AR816X_REV(r)               ((u32)(r) >> 3)

/* ----------------------------------------------------------- Registers */
#define ALC_PEX_UNC_ERR_SEV         0x010Cu
#define PEX_UNC_ERR_SEV_DLP         0x00000010u
#define PEX_UNC_ERR_SEV_FCP         0x00002000u

#define ALC_EEPROM_LD               0x0204u
#define EEPROM_LD_START             0x00000001u
#define EEPROM_LD_PROGRESS          0x00000020u
#define EEPROM_LD_EEPROM_EXIST      0x00000200u
#define EEPROM_LD_FLASH_EXIST       0x00000400u

#define ALC_SLD                     0x0218u
#define SLD_START                   0x00000800u
#define SLD_PROGRESS                0x00001000u

#define ALC_PDLL_TRNS1              0x1104u
#define PDLL_TRNS1_D3PLLOFF_ENB     0x00000800u

#define ALC_PM_CFG                  0x12F8u
#define PM_CFG_ASPM_L1_ENB          0x00000008u
#define PM_CFG_SERDES_L1_ENB        0x00000010u
#define PM_CFG_SERDES_PLL_L1_ENB    0x00000020u
#define PM_CFG_SERDES_PD_EX_L1      0x00000040u
#define PM_CFG_SERDES_BUDS_RX_L1    0x00000080u
#define PM_CFG_RX_L1_AFTER_L0S      0x00000800u
#define PM_CFG_ASPM_L0S_ENB         0x00001000u
#define PM_CFG_CLK_SWH_L1           0x00002000u
#define PM_CFG_PCIE_RECV            0x00008000u
#define PM_CFG_L1_TIMER_816X_MASK   0x00070000u
#define PM_CFG_L1_TIMER_SHIFT       16
#define PM_CFG_L1_TIMER_816X_DEF    4u
#define PM_CFG_TX_L1_AFTER_L0S      0x00080000u
#define PM_CFG_PM_REQ_TIMER_MASK    0x00F00000u
#define PM_CFG_PM_REQ_TIMER_SHIFT   20
#define PM_CFG_PM_REQ_TIMER_DEF     15u
#define PM_CFG_LCKDET_TIMER_MASK    0x0F000000u
#define PM_CFG_LCKDET_TIMER_SHIFT   24
#define PM_CFG_LCKDET_TIMER_DEF     12u
#define PM_CFG_SA_DLY_ENB           0x20000000u
#define PM_CFG_MAC_ASPM_CHK         0x40000000u
#define PM_CFG_HOTRST               0x80000000u

#define ALC_MASTER_CFG              0x1400u
#define MASTER_RESET                0x00000001u
#define MASTER_WAKEN_25M            0x00000020u
#define MASTER_OOB_DIS_OFF          0x00000040u
#define MASTER_SA_TIMER_ENB         0x00000080u
#define MASTER_IM_TX_TIMER_ENB      0x00000400u
#define MASTER_IM_RX_TIMER_ENB      0x00000800u
#define MASTER_CLK_SEL_DIS          0x00001000u

#define ALC_IM_TIMER                0x1408u
#define IM_TIMER_RX_SHIFT           16
#define ALC_IM_RX_TICKS             50u         /* 50 * 2 us = 100 us moderation */

#define ALC_GPHY_CFG                0x140Cu
#define GPHY_CFG_EXT_RESET          0x00000001u
#define GPHY_CFG_LED_MODE           0x00000004u
#define GPHY_CFG_GATE_25M_ENB       0x00000020u
#define GPHY_CFG_PHY_IDDQ           0x00000080u
#define GPHY_CFG_HIB_EN             0x00000400u
#define GPHY_CFG_HIB_PULSE          0x00000800u
#define GPHY_CFG_SEL_ANA_RESET      0x00001000u
#define GPHY_CFG_PHY_PLL_ON         0x00002000u
#define GPHY_CFG_PWDOWN_HW          0x00004000u
#define GPHY_CFG_100AB_ENB          0x00020000u

#define ALC_IDLE_STATUS             0x1410u
#define IDLE_STATUS_RXMAC           0x00000001u
#define IDLE_STATUS_TXMAC           0x00000002u
#define IDLE_STATUS_RXQ             0x00000004u
#define IDLE_STATUS_TXQ             0x00000008u
#define IDLE_STATUS_ALL_MAC_Q       (IDLE_STATUS_RXMAC | IDLE_STATUS_TXMAC | \
                                     IDLE_STATUS_RXQ | IDLE_STATUS_TXQ)

#define ALC_MDIO                    0x1414u
#define MDIO_DATA_MASK              0x0000FFFFu
#define MDIO_REG_ADDR_SHIFT         16
#define MDIO_REG_ADDR_MASK          0x001F0000u
#define MDIO_OP_READ                0x00200000u
#define MDIO_SUP_PREAMBLE           0x00400000u
#define MDIO_OP_EXECUTE             0x00800000u
#define MDIO_CLK_25_4               0x00000000u
#define MDIO_CLK_25_128             0x07000000u
#define MDIO_OP_BUSY                0x08000000u
#define MDIO_MODE_EXT               0x40000000u

#define ALC_SERDES_LOCK             0x1424u
#define SERDES_MAC_CLK_SLOWDOWN     0x00020000u
#define SERDES_PHY_CLK_SLOWDOWN     0x00040000u

#define ALC_LPI_CTL                 0x1440u
#define LPI_CTL_ENB                 0x00000001u

#define ALC_EXT_MDIO                0x1448u
#define EXT_MDIO_REG(r)             ((u32)(r) & 0xFFFFu)
#define EXT_MDIO_DEVADDR(d)         (((u32)(d) & 0x1Fu) << 16)

#define ALC_IDLE_DECISN_TIMER       0x1474u
#define IDLE_DECISN_TIMER_1MS       0x00000400u

#define ALC_MAC_CFG                 0x1480u
#define MAC_CFG_TX_ENB              0x00000001u
#define MAC_CFG_RX_ENB              0x00000002u
#define MAC_CFG_FULL_DUPLEX         0x00000020u
#define MAC_CFG_TX_CRC_ENB          0x00000040u
#define MAC_CFG_TX_AUTO_PAD         0x00000080u
#define MAC_CFG_PREAMBLE_SHIFT      10
#define MAC_CFG_PREAMBLE_DEFAULT    7u
#define MAC_CFG_SPEED_10_100        0x00100000u
#define MAC_CFG_SPEED_1000          0x00200000u
#define MAC_CFG_ALLMULTI            0x02000000u
#define MAC_CFG_BCAST               0x04000000u
#define MAC_CFG_HASH_ALG_CRC32      0x20000000u
#define MAC_CFG_SPEED_MODE_SW       0x40000000u

#define ALC_PAR0                    0x1488u
#define ALC_PAR1                    0x148Cu
#define ALC_MAR0                    0x1490u
#define ALC_MAR1                    0x1494u
#define ALC_FRAME_SIZE              0x149Cu
#define ALC_WOL_CFG                 0x14A0u

#define ALC_TD_PRI2_HEAD_ADDR_LO    0x14E0u
#define ALC_TD_PRI3_HEAD_ADDR_LO    0x14E4u
#define ALC_SRAM_RX_FIFO_LEN        0x1524u
#define SRAM_RX_FIFO_LEN_MASK       0x00000FFFu
#define ALC_DMA_BLOCK               0x1534u
#define DMA_BLOCK_LOAD              0x00000001u

#define ALC_RX_BASE_ADDR_HI         0x1540u
#define ALC_TX_BASE_ADDR_HI         0x1544u
#define ALC_SMB_BASE_ADDR_HI        0x1548u
#define ALC_SMB_BASE_ADDR_LO        0x154Cu
#define ALC_RD0_HEAD_ADDR_LO        0x1550u
#define ALC_RD_RING_CNT             0x1560u
#define ALC_RX_BUF_SIZE             0x1564u
#define ALC_RRD0_HEAD_ADDR_LO       0x1568u
#define ALC_RRD_RING_CNT            0x1578u
#define ALC_TD_PRI1_HEAD_ADDR_LO    0x157Cu
#define ALC_TD_PRI0_HEAD_ADDR_LO    0x1580u
#define ALC_TD_RING_CNT             0x1584u
#define ALC_CMB_BASE_ADDR_LO        0x1588u

#define ALC_TXQ_CFG                 0x1590u
#define TXQ_CFG_TD_BURST_DEFAULT    5u
#define TXQ_CFG_IP_OPTION_ENB       0x00000010u
#define TXQ_CFG_ENB                 0x00000020u
#define TXQ_CFG_ENHANCED_MODE       0x00000040u
#define TXQ_CFG_8023_ENB            0x00000080u
#define TXQ_CFG_TX_FIFO_BURST_SHIFT 16

#define ALC_TSO_OFFLOAD_THRESH      0x1594u
#define TSO_OFFLOAD_ERRLGPKT_DROP   0x00000800u

#define ALC_RXQ_CFG                 0x15A0u
#define RXQ_CFG_ASPM_100M           0x00000003u
#define RXQ_CFG_816X_IDT_SZ_SHIFT   8
#define RXQ_CFG_816X_IDT_SZ_DEF     0x100u
#define RXQ_CFG_RD_BURST_SHIFT      20
#define RXQ_CFG_RD_BURST_DEF        8u
#define RXQ_CFG_QUEUE0_ENB          0x80000000u

#define ALC_RX_FIFO_PAUSE_THRESH    0x15A8u
#define RX_FIFO_PAUSE_LO_SHIFT      0
#define RX_FIFO_PAUSE_HI_SHIFT      16
#define RX_FIFO_PAUSE_816X_RSVD     3212u

#define ALC_DMA_CFG                 0x15C0u
#define DMA_CFG_OUT_ORDER           0x00000004u
#define DMA_CFG_RCB_64              0x00000000u
#define DMA_CFG_RD_BURST_SHIFT      4
#define DMA_CFG_WR_BURST_SHIFT      7
#define DMA_CFG_RD_REQ_PRI          0x00000400u
#define DMA_CFG_RD_DELAY_SHIFT      11
#define DMA_CFG_RD_DELAY_DEF        15u
#define DMA_CFG_WR_DELAY_SHIFT      16
#define DMA_CFG_WR_DELAY_DEF        4u
#define DMA_CFG_SMB_DIS             0x01000000u
#define DMA_CFG_RD_CHNL_SEL_2       0x04000000u
#define DMA_CFG_RD_CHNL_SEL_4       0x0C000000u

#define ALC_SMB_STAT_TIMER          0x15C4u
#define ALC_MBOX_RD0_PROD_IDX       0x15E0u
#define ALC_MBOX_TD_PRI0_PROD_IDX   0x15F2u     /* 16-bit on AR816x */
#define ALC_MBOX_TD_PRI0_CONS_IDX   0x15F6u     /* 16-bit on AR816x */

#define ALC_INTR_STATUS             0x1600u
#define ALC_INTR_MASK               0x1604u
#define ALC_INTR_RETRIG_TIMER       0x1608u
#define INTR_RX_FIFO_OFLOW          0x00000008u
#define INTR_RD0_UNDERRUN           0x00000010u
#define INTR_TX_FIFO_UNDERRUN       0x00000100u
#define INTR_DMA_RD_TO_RST          0x00000200u
#define INTR_DMA_WR_TO_RST          0x00000400u
#define INTR_TXQ_TO_RST             0x00004000u
#define INTR_RX_PKT0                0x00010000u
#define INTR_DIS_INT                0x80000000u

#define ALC_INTRS_FATAL (INTR_DMA_RD_TO_RST | INTR_DMA_WR_TO_RST | INTR_TXQ_TO_RST)
#define ALC_INTRS       (ALC_INTRS_FATAL | INTR_RX_PKT0 | INTR_RX_FIFO_OFLOW | \
                         INTR_RD0_UNDERRUN | INTR_TX_FIFO_UNDERRUN)

/* Hardware MIB registers (read-to-clear, 32-bit each) */
#define ALC_RX_MIB_BASE             0x1700u
#define ALC_RX_MIB_COUNT            24u
#define ALC_RX_MIB_FIFO_OFLOW       0x1748u
#define ALC_RX_MIB_RRS_ERR          0x174Cu
#define ALC_TX_MIB_BASE             0x1760u
#define ALC_TX_MIB_COUNT            26u

#define ALC_CLK_GATING_CFG          0x1814u
#define CLK_GATING_ALL              0x0000003Fu

#define ALC_MSI_RETRANS_TIMER       0x1920u
#define MSI_RETRANS_MASK_SEL_LINE   0x00010000u

#define ALC_WRR                     0x1938u
#define WRR_PRI_RESTRICT_NONE       0x60000000u
#define WRR_PRI0_SHIFT              0
#define WRR_PRI1_SHIFT              8
#define WRR_PRI2_SHIFT              16
#define WRR_PRI3_SHIFT              24
#define WRR_PRI_DEFAULT             4u

#define ALC_HQTD_CFG                0x193Cu
#define HQTD_CFG_Q1_SHIFT           0
#define HQTD_CFG_Q2_SHIFT           4
#define HQTD_CFG_Q3_SHIFT           8
#define HQTD_CFG_BURST_ENB          0x80000000u

#define ALC_MISC                    0x19C0u
#define MISC_INTNLOSC_OPEN          0x00000008u
#define MISC_ISO_ENB                0x00001000u
#define MISC_PSW_OCP_MASK           0x00E00000u
#define MISC_PSW_OCP_SHIFT          21
#define MISC_PSW_OCP_DEFAULT        7u

#define ALC_MISC2                   0x19C8u
#define MISC2_CALB_START            0x00000001u

#define ALC_MISC3                   0x19CCu
#define MISC3_25M_NOTO_INTNL        0x00000001u
#define MISC3_25M_BY_SW             0x00000002u

/* ----------------------------------------------------------- PHY / MII */
#define MII_BMCR                    0x00u
#define BMCR_RESET                  0x8000u
#define BMCR_AUTOEN                 0x1000u
#define BMCR_STARTNEG               0x0200u

#define MII_ANAR                    0x04u
#define ANAR_CSMA                   0x0001u
#define ANAR_10                     0x0020u
#define ANAR_10_FD                  0x0040u
#define ANAR_100                    0x0080u
#define ANAR_100_FD                 0x0100u

#define MII_1000CR                  0x09u
#define GTCR_ADV_1000FD             0x0200u

/* Atheros AR803x/F1 PHY Specific Status Register */
#define MII_AT_SSR                  0x11u
#define AT_SSR_LINK                 0x0400u
#define AT_SSR_RESOLVED             0x0800u
#define AT_SSR_FDX                  0x2000u
#define AT_SSR_SPEED_MASK           0xC000u
#define AT_SSR_SPEED_100            0x4000u
#define AT_SSR_SPEED_1000           0x8000u

#define ALC_MII_DBG_ADDR            0x1Du
#define ALC_MII_DBG_DATA            0x1Eu

#define MII_DBG_ANACTL              0x00u
#define DBG_ANACTL_DEFAULT          0x02EFu
#define MII_DBG_SRDSYSMOD           0x05u
#define DBG_SRDSYSMOD_DEFAULT       0x2C46u
#define MII_DBG_HIBNEG              0x0Bu
#define DBG_HIBNEG_DEFAULT          0xBC40u
#define DBG_HIBNEG_HIB_PULSE        0x1000u
#define DBG_HIBNEG_PSHIB_EN         0x8000u
#define MII_DBG_TST10BTCFG          0x12u
#define DBG_TST10BTCFG_DEFAULT      0x4C04u
#define MII_DBG_LEGCYPS             0x29u
#define DBG_LEGCYPS_DEFAULT         0x129Du
#define DBG_LEGCYPS_ENB             0x8000u
#define MII_DBG_TST100BTCFG         0x36u
#define DBG_TST100BTCFG_DEFAULT     0xE12Cu
#define MII_DBG_GREENCFG            0x3Bu
#define DBG_GREENCFG_DEFAULT        0x7078u
#define MII_DBG_GREENCFG2           0x3Du
#define DBG_GREENCFG2_GATE_DFSE_EN  0x0080u
#define DBG_GREENCFG2_BP_GREEN      0x8000u

#define MII_EXT_PCS                 3u
#define MII_EXT_CLDCTL3             0x8003u
#define EXT_CLDCTL3_BP_CABLE1TH     0x8000u
#define MII_EXT_CLDCTL5             0x8005u
#define EXT_CLDCTL5_BP_VD_HLFBIAS   0x4000u

#define MII_EXT_ANEG                7u
#define MII_EXT_ANEG_LOCAL_EEEADV   0x003Cu
#define MII_EXT_ANEG_S3DIG10        0x8023u
#define MII_EXT_ANEG_NLP78          0x8027u
#define ANEG_NLP78_120M_DEFAULT     0x8A05u

/* ----------------------------------------------------------- Descriptors */
#define ALC_TXN                     256u
#define ALC_RXN                     256u
#define ALC_BUFSZ                   2048u
#define ALC_RX_HW_BUFSZ             1536u   /* FreeBSD RX_BUF_SIZE_MAX */
#define ALC_FCS_LEN                 4u
#define ALC_RX_POST_BATCH           16u
#define ALC_TX_RECLAIM_LOW          16u
#define ALC_MAX_CONSEC_RESETS       3u

#pragma pack(push, 1)
typedef struct AlcTxDesc {
    u32 len;                        /* bits 13:0 = byte count */
    u32 flags;                      /* bit 31 = TD_EOP */
    u64 addr;
} AlcTxDesc;

typedef struct AlcRxDesc {
    u64 addr;
} AlcRxDesc;

typedef struct AlcRrDesc {
    u32 rdinfo;                     /* 31:20 = rd_idx, 19:16 = rd_cnt */
    u32 rss;
    u32 vtag;
    u32 status;                     /* 31 = VALID, 13:0 = len (incl. FCS) */
} AlcRrDesc;
#pragma pack(pop)

typedef char alc_chk_tx[sizeof(AlcTxDesc) == 16 ? 1 : -1];
typedef char alc_chk_rx[sizeof(AlcRxDesc) == 8 ? 1 : -1];
typedef char alc_chk_rr[sizeof(AlcRrDesc) == 16 ? 1 : -1];

#define TD_EOP                      0x80000000u
#define RRD_RD_CNT(x)               (((x) >> 16) & 0x0Fu)
#define RRD_RD_IDX(x)               (((x) >> 20) & 0xFFFu)
#define RRD_BYTES(x)                ((x) & 0x3FFFu)
#define RRD_ERR_CRC                 0x00200000u
#define RRD_ERR_ALIGN               0x00400000u
#define RRD_ERR_TRUNC               0x00800000u
#define RRD_ERR_RUNT                0x01000000u
#define RRD_VALID                   0x80000000u

/* ----------------------------------------------------------- Driver state */
typedef struct AlcModel {
    u16         id;
    int         fast_eth;           /* 1 = 10/100 only (AR8162/AR8172) */
    int         is_killer;          /* 1 = Killer E2x00 (disable MSI-X) */
    int         has_link_war;       /* 1 = AR8161 / E2x00 link workaround */
    const char *name;
} AlcModel;

static const AlcModel s_models[] = {
    { ALC_DEV_E2200,  0, 1, 1, "Qualcomm Killer E2200" },
    { ALC_DEV_E2400,  0, 1, 1, "Qualcomm Killer E2400" },
    { ALC_DEV_E2500,  0, 1, 1, "Qualcomm Killer E2500" },
    { ALC_DEV_AR8161, 0, 0, 1, "Qualcomm Atheros AR8161" },
    { ALC_DEV_AR8162, 1, 0, 0, "Qualcomm Atheros AR8162" },
    { ALC_DEV_AR8171, 0, 0, 0, "Qualcomm Atheros AR8171" },
    { ALC_DEV_AR8172, 1, 0, 0, "Qualcomm Atheros AR8172" },
};

typedef struct AlcNic {
    NetDev             nd;
    PciDev             pci;
    const AlcModel    *m;
    volatile u8       *regs;
    u8                 rev;
    int                link_war;
    u32                dma_rd_burst;    /* encoded 0..3 (128..1024 B) */
    int                vector;          /* >= 0 when MSI/MSI-X active, -1 polled */
    int                is_msix;
    int                need_reset;
    u32                consec_resets;
    int                full_duplex;

    /* 3 contiguous pages: page 0 = tx_ring, page 1 = rx_ring, page 2 = rr_ring */
    u8                *ring_mem;
    volatile AlcTxDesc *tx;
    volatile AlcRxDesc *rx;
    volatile AlcRrDesc *rr;
    u8                *rxbuf;
    u8                *txbuf;

    u32                tx_prod;
    u32                tx_cons;
    int                tx_dirty;
    u32                rr_cons;
    u32                rx_prod;
    u32                rx_unposted;
    u64                tx_tick;
} AlcNic;

static AlcNic s_nics[MAX_NETDEV];
static int    s_nnics;
static int    s_polled;
static volatile int s_alc_quiescing;
static int    s_chan, s_sleep_chan;

static const u32 s_dma_burst_bytes[8] = { 128, 256, 512, 1024, 2048, 4096, 128, 128 };

/* ----------------------------------------------------------- MMIO & waits */
static inline u32 rd32(const AlcNic *n, u32 off)
{
    return *(volatile u32 *)(n->regs + off);
}

static inline void wr32(const AlcNic *n, u32 off, u32 v)
{
    *(volatile u32 *)(n->regs + off) = v;
}

static inline u16 rd16(const AlcNic *n, u32 off)
{
    return *(volatile u16 *)(n->regs + off);
}

static inline void wr16(const AlcNic *n, u32 off, u16 v)
{
    *(volatile u16 *)(n->regs + off) = v;
}

/* Wait until (rd32(off) & mask) == want: busy-poll <= 1 ms, then yield per tick. */
static int alc_wait_reg(const AlcNic *n, u32 off, u32 mask, u32 want, u32 ms)
{
    u64 t0 = time_us();
    for (;;) {
        u32 v = rd32(n, off);
        if (v == 0xFFFFFFFFu) return 0;
        if ((v & mask) == want) return 1;
        u64 dt = time_us() - t0;
        if (dt >= (u64)ms * 1000u) return 0;
        if (dt < 1000u) udelay(10);
        else            sched_sleep(&s_sleep_chan, 1);
    }
}

static void alc_disable_pci_irqs(const PciDev *d)
{
    int msix = pci_find_cap(d, PCI_CAP_ID_MSIX);
    if (msix) {
        u16 x = pci_read16(d, (u32)msix + PCI_MSIX_FLAGS);
        if (x & 0x8000u) pci_write16(d, (u32)msix + PCI_MSIX_FLAGS, (u16)((x | 0x4000u) & ~0x8000u));
    }
    int msi = pci_find_cap(d, PCI_CAP_ID_MSI);
    if (msi) {
        u16 m = pci_read16(d, (u32)msi + PCI_MSI_FLAGS);
        if (m & PCI_MSI_FLAGS_ENABLE) pci_write16(d, (u32)msi + PCI_MSI_FLAGS, (u16)(m & ~PCI_MSI_FLAGS_ENABLE));
    }
    pci_write16(d, PCI_COMMAND, (u16)((pci_read16(d, PCI_COMMAND) | PCI_COMMAND_INTX_DISABLE) & ~PCI_COMMAND_MASTER));
}

/* ----------------------------------------------------------- MDIO / PHY */
static int mdio_wait(const AlcNic *n, u16 *out)
{
    for (int i = 0; i < 200; i++) {         /* <= 1 ms total */
        udelay(5);
        u32 v = rd32(n, ALC_MDIO);
        if (v == 0xFFFFFFFFu) return 0;
        if (!(v & MDIO_OP_BUSY)) {
            if (out) *out = (u16)(v & MDIO_DATA_MASK);
            return 1;
        }
    }
    return 0;
}

static int mdio_read(const AlcNic *n, u32 reg, u16 *out)
{
    u32 clk = n->nd.link ? MDIO_CLK_25_128 : MDIO_CLK_25_4;
    wr32(n, ALC_MDIO, MDIO_OP_EXECUTE | MDIO_OP_READ | MDIO_SUP_PREAMBLE | clk |
         ((reg << MDIO_REG_ADDR_SHIFT) & MDIO_REG_ADDR_MASK));
    return mdio_wait(n, out);
}

static int mdio_write(const AlcNic *n, u32 reg, u16 val)
{
    u32 clk = n->nd.link ? MDIO_CLK_25_128 : MDIO_CLK_25_4;
    wr32(n, ALC_MDIO, MDIO_OP_EXECUTE | ((u32)val & MDIO_DATA_MASK) |
         MDIO_SUP_PREAMBLE | clk | ((reg << MDIO_REG_ADDR_SHIFT) & MDIO_REG_ADDR_MASK));
    return mdio_wait(n, NULL);
}

static int miidbg_read(const AlcNic *n, u16 reg, u16 *out)
{
    if (!mdio_write(n, ALC_MII_DBG_ADDR, reg)) return 0;
    return mdio_read(n, ALC_MII_DBG_DATA, out);
}

static int miidbg_write(const AlcNic *n, u16 reg, u16 val)
{
    if (!mdio_write(n, ALC_MII_DBG_ADDR, reg)) return 0;
    return mdio_write(n, ALC_MII_DBG_DATA, val);
}

static int miiext_read(const AlcNic *n, u32 devaddr, u16 reg, u16 *out)
{
    u32 clk = n->nd.link ? MDIO_CLK_25_128 : MDIO_CLK_25_4;
    wr32(n, ALC_EXT_MDIO, EXT_MDIO_REG(reg) | EXT_MDIO_DEVADDR(devaddr));
    wr32(n, ALC_MDIO, MDIO_OP_EXECUTE | MDIO_OP_READ | MDIO_SUP_PREAMBLE | clk | MDIO_MODE_EXT);
    return mdio_wait(n, out);
}

static int miiext_write(const AlcNic *n, u32 devaddr, u16 reg, u16 val)
{
    u32 clk = n->nd.link ? MDIO_CLK_25_128 : MDIO_CLK_25_4;
    wr32(n, ALC_EXT_MDIO, EXT_MDIO_REG(reg) | EXT_MDIO_DEVADDR(devaddr));
    wr32(n, ALC_MDIO, MDIO_OP_EXECUTE | ((u32)val & MDIO_DATA_MASK) |
         MDIO_SUP_PREAMBLE | clk | MDIO_MODE_EXT);
    return mdio_wait(n, NULL);
}

static void alc_phy_reset(AlcNic *n)
{
    u32 v = rd32(n, ALC_GPHY_CFG);
    v &= ~(GPHY_CFG_EXT_RESET | GPHY_CFG_LED_MODE | GPHY_CFG_GATE_25M_ENB |
           GPHY_CFG_PHY_IDDQ | GPHY_CFG_PHY_PLL_ON | GPHY_CFG_PWDOWN_HW |
           GPHY_CFG_100AB_ENB | GPHY_CFG_HIB_PULSE | GPHY_CFG_HIB_EN);
    v |= GPHY_CFG_SEL_ANA_RESET;
    wr32(n, ALC_GPHY_CFG, v);
    udelay(20);
    wr32(n, ALC_GPHY_CFG, v | GPHY_CFG_EXT_RESET);
    udelay(1000);

    /* Disable PHY hibernation and EEE per FreeBSD alc_phy_reset_816x(). */
    miidbg_write(n, MII_DBG_LEGCYPS, (u16)(DBG_LEGCYPS_DEFAULT & ~DBG_LEGCYPS_ENB));
    miidbg_write(n, MII_DBG_HIBNEG,
                 (u16)(DBG_HIBNEG_DEFAULT & ~(DBG_HIBNEG_PSHIB_EN | DBG_HIBNEG_HIB_PULSE)));
    miidbg_write(n, MII_DBG_GREENCFG, DBG_GREENCFG_DEFAULT);

    wr32(n, ALC_LPI_CTL, rd32(n, ALC_LPI_CTL) & ~LPI_CTL_ENB);
    miiext_write(n, MII_EXT_ANEG, MII_EXT_ANEG_LOCAL_EEEADV, 0);

    miidbg_write(n, MII_DBG_TST10BTCFG, DBG_TST10BTCFG_DEFAULT);
    miidbg_write(n, MII_DBG_SRDSYSMOD, DBG_SRDSYSMOD_DEFAULT);
    miidbg_write(n, MII_DBG_TST100BTCFG, DBG_TST100BTCFG_DEFAULT);
    miidbg_write(n, MII_DBG_ANACTL, DBG_ANACTL_DEFAULT);
    u16 g2 = 0;
    if (miidbg_read(n, MII_DBG_GREENCFG2, &g2))
        miidbg_write(n, MII_DBG_GREENCFG2, (u16)(g2 & ~DBG_GREENCFG2_GATE_DFSE_EN));

    miiext_write(n, MII_EXT_ANEG, MII_EXT_ANEG_NLP78, ANEG_NLP78_120M_DEFAULT);
    miiext_write(n, MII_EXT_ANEG, MII_EXT_ANEG_S3DIG10, 0);

    if (n->link_war) {
        u16 w = 0;
        if (miiext_read(n, MII_EXT_PCS, MII_EXT_CLDCTL3, &w))
            miiext_write(n, MII_EXT_PCS, MII_EXT_CLDCTL3, (u16)(w | EXT_CLDCTL3_BP_CABLE1TH));
        if (miidbg_read(n, MII_DBG_GREENCFG2, &w))
            miidbg_write(n, MII_DBG_GREENCFG2, (u16)(w | DBG_GREENCFG2_BP_GREEN));
        if (miiext_read(n, MII_EXT_PCS, MII_EXT_CLDCTL5, &w))
            miiext_write(n, MII_EXT_PCS, MII_EXT_CLDCTL5, (u16)(w | EXT_CLDCTL5_BP_VD_HLFBIAS));
    }

    /* Advertise 10/100/(1000), soft-reset PHY, and restart autonegotiation. */
    mdio_write(n, MII_ANAR, (u16)(ANAR_CSMA | ANAR_10 | ANAR_10_FD | ANAR_100 | ANAR_100_FD));
    mdio_write(n, MII_1000CR, n->m->fast_eth ? 0u : (u16)GTCR_ADV_1000FD);
    mdio_write(n, MII_BMCR, (u16)(BMCR_RESET | BMCR_AUTOEN | BMCR_STARTNEG));
}

/* ----------------------------------------------------------- Stop / Reset / Fail */
static int alc_stop_mac(AlcNic *n)
{
    u32 rxq = rd32(n, ALC_RXQ_CFG);
    if (rxq != 0xFFFFFFFFu && (rxq & RXQ_CFG_QUEUE0_ENB))
        wr32(n, ALC_RXQ_CFG, rxq & ~RXQ_CFG_QUEUE0_ENB);
    u32 txq = rd32(n, ALC_TXQ_CFG);
    if (txq != 0xFFFFFFFFu && (txq & TXQ_CFG_ENB))
        wr32(n, ALC_TXQ_CFG, txq & ~TXQ_CFG_ENB);
    udelay(40);
    int q_ok = alc_wait_reg(n, ALC_IDLE_STATUS, IDLE_STATUS_RXQ | IDLE_STATUS_TXQ, 0, 20);

    /* Always disable MAC TX/RX even if the queues timed out so callers do not leave
       the MAC receiving/transmitting during MASTER_RESET or failure teardown. */
    u32 mac = rd32(n, ALC_MAC_CFG);
    if (mac != 0xFFFFFFFFu && (mac & (MAC_CFG_TX_ENB | MAC_CFG_RX_ENB)))
        wr32(n, ALC_MAC_CFG, mac & ~(MAC_CFG_TX_ENB | MAC_CFG_RX_ENB));
    int m_ok = alc_wait_reg(n, ALC_IDLE_STATUS, IDLE_STATUS_RXMAC | IDLE_STATUS_TXMAC, 0, 20);
    return q_ok && m_ok;
}

static void alc_fail(AlcNic *n, const char *why)
{
    if (n->nd.failed) return;
    n->nd.failed = 1;
    n->nd.link = 0;
    n->nd.speed_mbps = 0;
    n->need_reset = 0;
    kprintf("net: %s %s at %s: %s; the device is stopped\n",
            n->nd.name[0] ? n->nd.name : "-", n->nd.model, n->nd.loc, why);
    if (n->regs && rd32(n, ALC_MASTER_CFG) != 0xFFFFFFFFu) {
        wr32(n, ALC_INTR_MASK, 0);
        wr32(n, ALC_INTR_STATUS, 0xFFFFFFFFu);
        (void)alc_stop_mac(n);
    }
    alc_disable_pci_irqs(&n->pci);
    net_wake();
}

static void alc_osc_reset(AlcNic *n)
{
    u32 reg = rd32(n, ALC_MISC3);
    reg = (reg & ~MISC3_25M_BY_SW) | MISC3_25M_NOTO_INTNL;
    wr32(n, ALC_MISC3, reg);

    reg = rd32(n, ALC_MISC);
    if (AR816X_REV(n->rev) >= AR816X_REV_B0) {
        reg &= ~(MISC_PSW_OCP_MASK | MISC_INTNLOSC_OPEN);
        reg |= (MISC_PSW_OCP_DEFAULT << MISC_PSW_OCP_SHIFT);
        wr32(n, ALC_MISC, reg);
        wr32(n, ALC_MISC, reg | MISC_INTNLOSC_OPEN);
        u32 m2 = rd32(n, ALC_MISC2) & ~MISC2_CALB_START;
        wr32(n, ALC_MISC2, m2);
        wr32(n, ALC_MISC2, m2 | MISC2_CALB_START);
    } else {
        reg &= ~MISC_INTNLOSC_OPEN;
        if (AR816X_REV(n->rev) <= AR816X_REV_A1) reg &= ~MISC_ISO_ENB;
        wr32(n, ALC_MISC, reg | MISC_INTNLOSC_OPEN);
        wr32(n, ALC_MISC, reg);
    }
    udelay(20);
}

static int alc_hw_reset(AlcNic *n)
{
    /* Always silence interrupts and attempt graceful queue/MAC drain before resetting.
       Do NOT abort if alc_stop_mac() times out (e.g. after kexec cleared PCI Bus Master
       mid-DMA): MASTER_RESET below hard-resets the stalled queues and MAC. */
    wr32(n, ALC_INTR_MASK, 0);
    wr32(n, ALC_INTR_STATUS, 0xFFFFFFFFu);
    (void)alc_stop_mac(n);

    u32 pmcfg = 0;
    /* AR816x reset workaround (FreeBSD alc_reset). */
    wr32(n, ALC_MBOX_RD0_PROD_IDX, 1);
    if (AR816X_REV(n->rev) <= AR816X_REV_A1 && (n->rev & 1u)) {
        pmcfg = rd32(n, ALC_PM_CFG);
        if (pmcfg & (PM_CFG_ASPM_L0S_ENB | PM_CFG_ASPM_L1_ENB))
            wr32(n, ALC_PM_CFG, pmcfg & ~(PM_CFG_ASPM_L0S_ENB | PM_CFG_ASPM_L1_ENB));
    }

    wr32(n, ALC_MASTER_CFG, rd32(n, ALC_MASTER_CFG) | MASTER_OOB_DIS_OFF | MASTER_RESET);
    udelay(10);

    if (!alc_wait_reg(n, ALC_MBOX_RD0_PROD_IDX, 0xFFFFFFFFu, 0, 100)) return 0;
    if (!alc_wait_reg(n, ALC_MASTER_CFG, MASTER_RESET, 0, 100)) return 0;
    if (!alc_wait_reg(n, ALC_IDLE_STATUS, IDLE_STATUS_ALL_MAC_Q, 0, 100)) return 0;

    if (AR816X_REV(n->rev) <= AR816X_REV_A1 && (n->rev & 1u)) {
        wr32(n, ALC_MASTER_CFG, rd32(n, ALC_MASTER_CFG) | MASTER_CLK_SEL_DIS);
        if (pmcfg & (PM_CFG_ASPM_L0S_ENB | PM_CFG_ASPM_L1_ENB))
            wr32(n, ALC_PM_CFG, pmcfg);
    }

    alc_osc_reset(n);
    wr32(n, ALC_MISC3, (rd32(n, ALC_MISC3) & ~MISC3_25M_BY_SW) | MISC3_25M_NOTO_INTNL);
    u32 misc = rd32(n, ALC_MISC) & ~MISC_INTNLOSC_OPEN;
    if (AR816X_REV(n->rev) <= AR816X_REV_A1) misc &= ~MISC_ISO_ENB;
    wr32(n, ALC_MISC, misc);
    udelay(20);

    wr32(n, ALC_SERDES_LOCK,
         rd32(n, ALC_SERDES_LOCK) | SERDES_MAC_CLK_SLOWDOWN | SERDES_PHY_CLK_SLOWDOWN);
    return 1;
}

static void alc_init_pcie(AlcNic *n)
{
    wr32(n, ALC_PEX_UNC_ERR_SEV,
         rd32(n, ALC_PEX_UNC_ERR_SEV) & ~(PEX_UNC_ERR_SEV_DLP | PEX_UNC_ERR_SEV_FCP));
    wr32(n, ALC_PDLL_TRNS1, rd32(n, ALC_PDLL_TRNS1) & ~PDLL_TRNS1_D3PLLOFF_ENB);

    u32 m = rd32(n, ALC_MASTER_CFG);
    m |= MASTER_WAKEN_25M;
    if (AR816X_REV(n->rev) <= AR816X_REV_A1 && (n->rev & 1u))
        m |= MASTER_CLK_SEL_DIS;
    else
        m &= ~MASTER_CLK_SEL_DIS;
    wr32(n, ALC_MASTER_CFG, m);

    /* Keep ASPM L0s/L1 disabled for predictable DMA latency. */
    u32 pm = rd32(n, ALC_PM_CFG);
    pm &= ~(PM_CFG_L1_TIMER_816X_MASK | PM_CFG_PM_REQ_TIMER_MASK | PM_CFG_LCKDET_TIMER_MASK |
            PM_CFG_RX_L1_AFTER_L0S | PM_CFG_TX_L1_AFTER_L0S |
            PM_CFG_ASPM_L1_ENB | PM_CFG_ASPM_L0S_ENB |
            PM_CFG_SERDES_L1_ENB | PM_CFG_SERDES_PLL_L1_ENB |
            PM_CFG_SERDES_BUDS_RX_L1 | PM_CFG_SA_DLY_ENB |
            PM_CFG_MAC_ASPM_CHK | PM_CFG_HOTRST);
    pm |= (PM_CFG_L1_TIMER_816X_DEF << PM_CFG_L1_TIMER_SHIFT) |
          (PM_CFG_PM_REQ_TIMER_DEF << PM_CFG_PM_REQ_TIMER_SHIFT) |
          (PM_CFG_LCKDET_TIMER_DEF << PM_CFG_LCKDET_TIMER_SHIFT) |
          PM_CFG_SERDES_PD_EX_L1 | PM_CFG_CLK_SWH_L1 | PM_CFG_PCIE_RECV;
    if (AR816X_REV(n->rev) <= AR816X_REV_A1 && (n->rev & 1u))
        pm |= PM_CFG_SERDES_L1_ENB | PM_CFG_SERDES_PLL_L1_ENB;
    wr32(n, ALC_PM_CFG, pm);
}

static int alc_read_mac(AlcNic *n)
{
    int reloaded = 0;
    if (alc_wait_reg(n, ALC_SLD, SLD_PROGRESS | SLD_START, 0, 100)) {
        wr32(n, ALC_SLD, rd32(n, ALC_SLD) | SLD_START);
        if (alc_wait_reg(n, ALC_SLD, SLD_START, 0, 100))
            reloaded = 1;
    }
    if (!reloaded) {
        u32 e = rd32(n, ALC_EEPROM_LD);
        if (e != 0xFFFFFFFFu && (e & (EEPROM_LD_EEPROM_EXIST | EEPROM_LD_FLASH_EXIST))) {
            if (alc_wait_reg(n, ALC_EEPROM_LD, EEPROM_LD_PROGRESS | EEPROM_LD_START, 0, 100)) {
                wr32(n, ALC_EEPROM_LD, rd32(n, ALC_EEPROM_LD) | EEPROM_LD_START);
                (void)alc_wait_reg(n, ALC_EEPROM_LD, EEPROM_LD_START, 0, 100);
            }
        }
    }

    u32 par0 = rd32(n, ALC_PAR0);
    u32 par1 = rd32(n, ALC_PAR1);
    u8 *mac = n->nd.mac;
    mac[0] = (u8)((par1 >> 8) & 0xFFu);
    mac[1] = (u8)(par1 & 0xFFu);
    mac[2] = (u8)((par0 >> 24) & 0xFFu);
    mac[3] = (u8)((par0 >> 16) & 0xFFu);
    mac[4] = (u8)((par0 >> 8) & 0xFFu);
    mac[5] = (u8)(par0 & 0xFFu);

    int all_zero = 1, all_ff = 1;
    for (int i = 0; i < 6; i++) {
        if (mac[i] != 0x00) all_zero = 0;
        if (mac[i] != 0xFF) all_ff = 0;
    }
    return (!all_zero && !all_ff && !(mac[0] & 1u));
}

/* ----------------------------------------------------------- Link & HW setup */
static void alc_apply_link(AlcNic *n, int up, u32 speed, int fdx)
{
    if (s_alc_quiescing) return;
    int changed = (n->nd.link != up) || (n->nd.speed_mbps != speed) || (n->full_duplex != fdx);
    if (!changed) return;

    (void)alc_stop_mac(n);
    n->nd.link = up;
    n->nd.speed_mbps = up ? speed : 0;
    n->full_duplex = fdx;

    if (up) {
        u32 reg = MAC_CFG_TX_CRC_ENB | MAC_CFG_TX_AUTO_PAD |
                  (MAC_CFG_PREAMBLE_DEFAULT << MAC_CFG_PREAMBLE_SHIFT) |
                  MAC_CFG_HASH_ALG_CRC32 | MAC_CFG_SPEED_MODE_SW |
                  MAC_CFG_BCAST | MAC_CFG_ALLMULTI;
        reg |= (speed == 1000u) ? MAC_CFG_SPEED_1000 : MAC_CFG_SPEED_10_100;
        if (fdx) reg |= MAC_CFG_FULL_DUPLEX;
        wr32(n, ALC_MAC_CFG, reg);

        wr32(n, ALC_RXQ_CFG, rd32(n, ALC_RXQ_CFG) | RXQ_CFG_QUEUE0_ENB);
        wr32(n, ALC_TXQ_CFG, rd32(n, ALC_TXQ_CFG) | TXQ_CFG_ENB);
        wr32(n, ALC_MAC_CFG, reg | MAC_CFG_TX_ENB | MAC_CFG_RX_ENB);
        n->tx_tick = g_ticks;
    }
    net_wake();
}

static void alc_link_poll(AlcNic *n)
{
    if (n->nd.failed) return;
    if (rd32(n, ALC_MASTER_CFG) == 0xFFFFFFFFu) {
        alc_fail(n, "registers read all ones");
        return;
    }

    u16 ssr = 0;
    if (!mdio_read(n, MII_AT_SSR, &ssr))
        return;                             /* transient MDIO timeout: keep prior state */

    if (!(ssr & AT_SSR_LINK) || !(ssr & AT_SSR_RESOLVED)) {
        alc_apply_link(n, 0, 0, 1);
        return;
    }

    u16 sp = ssr & AT_SSR_SPEED_MASK;
    u32 speed = (sp == AT_SSR_SPEED_1000 && !n->m->fast_eth) ? 1000u :
                (sp == AT_SSR_SPEED_100 ? 100u : 10u);
    int fdx = (ssr & AT_SSR_FDX) != 0;
    alc_apply_link(n, 1, speed, fdx);
}

static void alc_clear_mib(const AlcNic *n)
{
    for (u32 i = 0; i < ALC_RX_MIB_COUNT; i++) (void)rd32(n, ALC_RX_MIB_BASE + i * 4u);
    for (u32 i = 0; i < ALC_TX_MIB_COUNT; i++) (void)rd32(n, ALC_TX_MIB_BASE + i * 4u);
}

static void alc_setup_rings(AlcNic *n)
{
    memset((void *)n->tx, 0, ALC_TXN * sizeof(AlcTxDesc));
    memset((void *)n->rr, 0, ALC_RXN * sizeof(AlcRrDesc));
    for (u32 i = 0; i < ALC_RXN; i++)
        n->rx[i].addr = (u64)(n->rxbuf + (u64)i * ALC_BUFSZ);
    n->tx_prod = 0;
    n->tx_cons = 0;
    n->tx_dirty = 0;
    n->rr_cons = 0;
    n->rx_prod = ALC_RXN - 1u;
    n->rx_unposted = 0;
    _mm_sfence();

    u64 tx_pa = (u64)n->tx;
    u64 rx_pa = (u64)n->rx;
    u64 rr_pa = (u64)n->rr;
    wr32(n, ALC_TX_BASE_ADDR_HI, (u32)(tx_pa >> 32));
    wr32(n, ALC_TD_PRI0_HEAD_ADDR_LO, (u32)tx_pa);
    wr32(n, ALC_TD_PRI1_HEAD_ADDR_LO, 0);
    wr32(n, ALC_TD_PRI2_HEAD_ADDR_LO, 0);
    wr32(n, ALC_TD_PRI3_HEAD_ADDR_LO, 0);
    wr32(n, ALC_TD_RING_CNT, ALC_TXN);

    wr32(n, ALC_RX_BASE_ADDR_HI, (u32)(rx_pa >> 32));
    wr32(n, ALC_RD0_HEAD_ADDR_LO, (u32)rx_pa);
    wr32(n, ALC_RD_RING_CNT, ALC_RXN);
    wr32(n, ALC_RX_BUF_SIZE, ALC_RX_HW_BUFSZ);

    wr32(n, ALC_RRD0_HEAD_ADDR_LO, (u32)rr_pa);
    wr32(n, ALC_RRD_RING_CNT, ALC_RXN);

    wr32(n, ALC_CMB_BASE_ADDR_LO, 0);
    wr32(n, ALC_SMB_BASE_ADDR_HI, 0);
    wr32(n, ALC_SMB_BASE_ADDR_LO, 0);

    wr32(n, ALC_DMA_BLOCK, DMA_BLOCK_LOAD);
    wr16(n, ALC_MBOX_RD0_PROD_IDX, (u16)n->rx_prod);
}

static void alc_setup_queues_dma(const AlcNic *n)
{
    wr32(n, ALC_FRAME_SIZE, ALC_RX_HW_BUFSZ);
    wr32(n, ALC_TSO_OFFLOAD_THRESH, (ALC_RX_HW_BUFSZ >> 3) | TSO_OFFLOAD_ERRLGPKT_DROP);

    u32 txq = ((s_dma_burst_bytes[n->dma_rd_burst & 7u] << TXQ_CFG_TX_FIFO_BURST_SHIFT) & 0xFFFF0000u) |
              TXQ_CFG_TD_BURST_DEFAULT | TXQ_CFG_IP_OPTION_ENB |
              TXQ_CFG_8023_ENB | TXQ_CFG_ENHANCED_MODE;
    wr32(n, ALC_TXQ_CFG, txq);
    wr32(n, ALC_HQTD_CFG,
         (TXQ_CFG_TD_BURST_DEFAULT << HQTD_CFG_Q1_SHIFT) |
         (TXQ_CFG_TD_BURST_DEFAULT << HQTD_CFG_Q2_SHIFT) |
         (TXQ_CFG_TD_BURST_DEFAULT << HQTD_CFG_Q3_SHIFT) |
         HQTD_CFG_BURST_ENB);
    wr32(n, ALC_WRR, WRR_PRI_RESTRICT_NONE |
         (WRR_PRI_DEFAULT << WRR_PRI0_SHIFT) | (WRR_PRI_DEFAULT << WRR_PRI1_SHIFT) |
         (WRR_PRI_DEFAULT << WRR_PRI2_SHIFT) | (WRR_PRI_DEFAULT << WRR_PRI3_SHIFT));

    /* RX FIFO pause thresholds (FreeBSD alc_init_locked). */
    u32 rxf = (rd32(n, ALC_SRAM_RX_FIFO_LEN) & SRAM_RX_FIFO_LEN_MASK) * 8u;
    u32 rxf_lo = (rxf > 8192u) ? (rxf - RX_FIFO_PAUSE_816X_RSVD) :
                 (rxf > ALC_RX_HW_BUFSZ ? rxf - ALC_RX_HW_BUFSZ : 0u);
    wr32(n, ALC_RX_FIFO_PAUSE_THRESH,
         (((rxf_lo / 8u) & 0xFFFu) << RX_FIFO_PAUSE_LO_SHIFT) |
         (((RX_FIFO_PAUSE_816X_RSVD / 8u) & 0xFFFu) << RX_FIFO_PAUSE_HI_SHIFT));

    u32 rxq = (RXQ_CFG_RD_BURST_DEF << RXQ_CFG_RD_BURST_SHIFT) |
              (RXQ_CFG_816X_IDT_SZ_DEF << RXQ_CFG_816X_IDT_SZ_SHIFT);
    if (!n->m->fast_eth) rxq |= RXQ_CFG_ASPM_100M;
    wr32(n, ALC_RXQ_CFG, rxq);

    /* Force 128 B write burst (wr_burst=0) for AR816x/E2x00 erratum; disable CMB/SMB. */
    u32 dma = DMA_CFG_OUT_ORDER | DMA_CFG_RD_REQ_PRI | DMA_CFG_RCB_64 | DMA_CFG_SMB_DIS |
              ((n->dma_rd_burst & 7u) << DMA_CFG_RD_BURST_SHIFT) |
              (0u << DMA_CFG_WR_BURST_SHIFT) |
              (DMA_CFG_RD_DELAY_DEF << DMA_CFG_RD_DELAY_SHIFT) |
              (DMA_CFG_WR_DELAY_DEF << DMA_CFG_WR_DELAY_SHIFT);
    dma |= (AR816X_REV(n->rev) >= AR816X_REV_B0) ? DMA_CFG_RD_CHNL_SEL_4 : DMA_CFG_RD_CHNL_SEL_2;
    wr32(n, ALC_DMA_CFG, dma);
}

static void alc_setup_mac_irqs(const AlcNic *n)
{
    wr32(n, ALC_CLK_GATING_CFG, CLK_GATING_ALL);
    if (AR816X_REV(n->rev) >= AR816X_REV_B0)
        wr32(n, ALC_IDLE_DECISN_TIMER, IDLE_DECISN_TIMER_1MS);

    const u8 *m = n->nd.mac;
    wr32(n, ALC_PAR0, ((u32)m[2] << 24) | ((u32)m[3] << 16) | ((u32)m[4] << 8) | m[5]);
    wr32(n, ALC_PAR1, ((u32)m[0] << 8) | m[1]);
    (void)rd32(n, ALC_WOL_CFG);
    wr32(n, ALC_WOL_CFG, 0);

    wr32(n, ALC_IM_TIMER, ALC_IM_RX_TICKS << IM_TIMER_RX_SHIFT);
    u32 master = rd32(n, ALC_MASTER_CFG);
    master &= ~(MASTER_IM_TX_TIMER_ENB | MASTER_IM_RX_TIMER_ENB);
    master |= MASTER_SA_TIMER_ENB | MASTER_IM_RX_TIMER_ENB;
    wr32(n, ALC_MASTER_CFG, master);
    wr32(n, ALC_INTR_RETRIG_TIMER, 0);
    wr32(n, ALC_SMB_STAT_TIMER, 0);
    alc_clear_mib(n);

    /* Accept own unicast, broadcast, and all multicast (matching e1000.c). */
    wr32(n, ALC_MAR0, 0xFFFFFFFFu);
    wr32(n, ALC_MAR1, 0xFFFFFFFFu);
    u32 mac = MAC_CFG_TX_CRC_ENB | MAC_CFG_TX_AUTO_PAD | MAC_CFG_FULL_DUPLEX |
              (MAC_CFG_PREAMBLE_DEFAULT << MAC_CFG_PREAMBLE_SHIFT) |
              MAC_CFG_HASH_ALG_CRC32 | MAC_CFG_SPEED_MODE_SW |
              MAC_CFG_BCAST | MAC_CFG_ALLMULTI |
              (n->m->fast_eth ? MAC_CFG_SPEED_10_100 : MAC_CFG_SPEED_1000);
    wr32(n, ALC_MAC_CFG, mac);

    if (n->vector >= 0) {
        wr32(n, ALC_MSI_RETRANS_TIMER,
             n->is_msix ? ALC_IM_RX_TICKS : (ALC_IM_RX_TICKS | MSI_RETRANS_MASK_SEL_LINE));
        wr32(n, ALC_INTR_MASK, ALC_INTRS);
        wr32(n, ALC_INTR_STATUS, 0x7FFFFFFFu);
    } else {
        wr32(n, ALC_MSI_RETRANS_TIMER, 0);
        wr32(n, ALC_INTR_MASK, 0);
        wr32(n, ALC_INTR_STATUS, 0xFFFFFFFFu);
    }
}

static int alc_program_hw(AlcNic *n)
{
    if (s_alc_quiescing) return 0;
    if (!alc_hw_reset(n)) return 0;
    if (s_alc_quiescing) return 0;
    alc_init_pcie(n);
    alc_setup_rings(n);
    alc_setup_queues_dma(n);
    alc_setup_mac_irqs(n);
    return 1;
}

/* ----------------------------------------------------------- TX / RX / ISR */
static void alc_request_reset(AlcNic *n)
{
    if (n->regs && rd32(n, ALC_MASTER_CFG) != 0xFFFFFFFFu) {
        wr32(n, ALC_INTR_MASK, 0);
        wr32(n, ALC_INTR_STATUS, INTR_DIS_INT);
    }
    n->need_reset = 1;
    sched_wake(&s_chan);
}

static void alc_tx_reclaim(AlcNic *n)
{
    u32 cons = (u32)rd16(n, ALC_MBOX_TD_PRI0_CONS_IDX) & (ALC_TXN - 1u);
    if (cons != n->tx_cons) {
        n->tx_cons = cons;
        n->tx_tick = g_ticks;
        n->consec_resets = 0;
    }
}

static void alc_tx_flush(void *ctx)
{
    AlcNic *n = (AlcNic *)ctx;
    if (!n->tx_dirty || n->nd.failed || n->need_reset) return;
    _mm_sfence();
    wr16(n, ALC_MBOX_TD_PRI0_PROD_IDX, (u16)n->tx_prod);
    n->tx_dirty = 0;
}

static int alc_send(void *ctx, const void *frame, u32 len)
{
    AlcNic *n = (AlcNic *)ctx;
    if (n->nd.failed || n->need_reset || !n->nd.link || len < ETH_HDR || len > ETH_FRAME_MAX) {
        n->nd.st.tx_dropped++;
        return 0;
    }

    u32 used = (n->tx_prod - n->tx_cons) & (ALC_TXN - 1u);
    if (ALC_TXN - 1u - used < ALC_TX_RECLAIM_LOW)
        alc_tx_reclaim(n);

    u32 next = (n->tx_prod + 1u) & (ALC_TXN - 1u);
    if (next == n->tx_cons) {
        if (n->tx_dirty) alc_tx_flush(n);
        n->nd.st.tx_dropped++;
        return 0;
    }

    u8 *buf = n->txbuf + (u64)n->tx_prod * ALC_BUFSZ;
    memcpy(buf, frame, len);
    volatile AlcTxDesc *td = &n->tx[n->tx_prod];
    td->len   = len & 0x3FFFu;
    td->flags = TD_EOP;
    td->addr  = (u64)buf;
    _mm_sfence();

    if (n->tx_prod == n->tx_cons) n->tx_tick = g_ticks;
    n->tx_prod = next;
    n->nd.st.tx_frames++;
    n->nd.st.tx_bytes += len;

    if (n->nd.tx_hold) {
        n->tx_dirty = 1;
    } else {
        wr16(n, ALC_MBOX_TD_PRI0_PROD_IDX, (u16)n->tx_prod);
        n->tx_dirty = 0;
    }
    return 1;
}

static inline void alc_rx_post(AlcNic *n, int force)
{
    if (!n->rx_unposted) return;
    if (!force && n->rx_unposted < ALC_RX_POST_BATCH) return;
    _mm_sfence();
    wr16(n, ALC_MBOX_RD0_PROD_IDX, (u16)n->rx_prod);
    n->rx_unposted = 0;
}

static u32 alc_recv(void *ctx, u8 *buf, u32 cap)
{
    AlcNic *n = (AlcNic *)ctx;
    if (n->nd.failed || n->need_reset) return 0;
    n->nd.rx_csum_ok = 0;

    for (;;) {
        volatile AlcRrDesc *rrd = &n->rr[n->rr_cons];
        u32 status = rrd->status;
        if (!(status & RRD_VALID)) {
            alc_rx_post(n, 1);
            return 0;
        }
        _mm_lfence();

        u32 rdinfo = rrd->rdinfo;
        u32 idx    = RRD_RD_IDX(rdinfo);
        u32 nsegs  = RRD_RD_CNT(rdinfo);
        u32 rawlen = RRD_BYTES(status);
        u32 expect = (n->rx_prod + 1u) & (ALC_RXN - 1u);

        rrd->status = 0;
        n->rr_cons = (n->rr_cons + 1u) & (ALC_RXN - 1u);

        if (nsegs == 0 || idx != expect) {
            n->nd.st.rx_errors++;
            alc_request_reset(n);
            return 0;
        }

        u32 out_len = 0;
        if (status & (RRD_ERR_CRC | RRD_ERR_ALIGN | RRD_ERR_TRUNC | RRD_ERR_RUNT)) {
            n->nd.st.rx_errors++;
        } else if (nsegs != 1u) {
            n->nd.st.rx_dropped++;
        } else if (rawlen < ETH_HDR + ALC_FCS_LEN) {
            n->nd.st.rx_errors++;
        } else {
            u32 flen = rawlen - ALC_FCS_LEN;
            if (flen > ETH_FRAME_MAX || flen > cap) {
                n->nd.st.rx_dropped++;
            } else {
                const u8 *src = n->rxbuf + (u64)idx * ALC_BUFSZ;
                memcpy(buf, src, flen);
                n->nd.st.rx_frames++;
                n->nd.st.rx_bytes += flen;
                n->consec_resets = 0;
                out_len = flen;
            }
        }

        /* Advance producer AFTER copying out so hardware cannot overwrite src. */
        n->rx_prod = (n->rx_prod + nsegs) & (ALC_RXN - 1u);
        n->rx_unposted += nsegs;
        alc_rx_post(n, 0);

        if (out_len) return out_len;
    }
}

static void alc_isr(void *arg)
{
    AlcNic *n = (AlcNic *)arg;
    if (!n->regs || n->nd.failed) return;
    u32 st = rd32(n, ALC_INTR_STATUS);
    if (st == 0xFFFFFFFFu || !(st & ALC_INTRS)) return;

    /* Ack current causes with INTR_DIS_INT set so a fresh edge fires on re-enable. */
    wr32(n, ALC_INTR_STATUS, st | INTR_DIS_INT);
    if (n->vector >= 0) n->nd.st.irqs++;

    if (st & ALC_INTRS_FATAL) {
        wr32(n, ALC_INTR_MASK, 0);
        n->need_reset = 1;
        sched_wake(&s_chan);
        return;
    }

    if (st & (INTR_RX_PKT0 | INTR_RX_FIFO_OFLOW | INTR_RD0_UNDERRUN))
        net_wake();

    if (n->vector >= 0)
        wr32(n, ALC_INTR_STATUS, 0);
}

static void alc_handle_reset(AlcNic *n)
{
    n->need_reset = 0;
    if (++n->consec_resets > ALC_MAX_CONSEC_RESETS) {
        alc_fail(n, "repeated DMA/ring resets without progress");
        return;
    }
    kprintf("net: %s: DMA/ring error, resetting controller (%u/%u)\n",
            n->nd.name, n->consec_resets, ALC_MAX_CONSEC_RESETS);
    int was_link = n->nd.link;
    n->nd.link = 0;
    n->nd.speed_mbps = 0;
    if (!alc_program_hw(n)) {
        alc_fail(n, "controller reset failed");
        return;
    }
    alc_link_poll(n);
    if (was_link && !n->nd.link) net_wake();
}

static void alc_thread(void *arg)
{
    (void)arg;
    u64 last_check = g_ticks;
    for (;;) {
        if (s_alc_quiescing) return;
        for (int i = 0; i < s_nnics; i++) {
            AlcNic *n = &s_nics[i];
            if (n->nd.failed) continue;
            if (n->need_reset) {
                alc_handle_reset(n);
                continue;
            }
            if (n->vector < 0) {
                alc_isr(n);
                if (!n->need_reset && (n->rr[n->rr_cons].status & RRD_VALID))
                    net_wake();
            }
        }
        if (g_ticks - last_check >= HZ / 4) {
            last_check = g_ticks;
            for (int i = 0; i < s_nnics; i++) {
                AlcNic *n = &s_nics[i];
                if (n->nd.failed || n->need_reset) continue;
                alc_link_poll(n);
                if (n->nd.failed) continue;
                alc_tx_reclaim(n);
                n->nd.st.rx_dropped += (u64)rd32(n, ALC_RX_MIB_FIFO_OFLOW) +
                                       (u64)rd32(n, ALC_RX_MIB_RRS_ERR);
                if (n->rr[n->rr_cons].status & RRD_VALID)
                    net_wake();
                if (n->nd.link && n->tx_prod != n->tx_cons && g_ticks - n->tx_tick >= 2 * HZ) {
                    alc_request_reset(n);
                }
            }
        }
        sched_sleep(&s_chan, s_polled ? 1 : HZ / 4);
    }
}

/* ----------------------------------------------------------- Bring-up */
static void alc_cleanup_failed_start(AlcNic *n)
{
    if (n->regs && rd32(n, ALC_MASTER_CFG) != 0xFFFFFFFFu) {
        wr32(n, ALC_INTR_MASK, 0);
        wr32(n, ALC_INTR_STATUS, 0xFFFFFFFFu);
        (void)alc_stop_mac(n);
    }
    alc_disable_pci_irqs(&n->pci);
    n->regs = NULL;
    n->vector = -1;
    if (n->ring_mem) { pages_free(n->ring_mem, 3); n->ring_mem = NULL; }
    if (n->rxbuf)    { pages_free(n->rxbuf, (u64)ALC_RXN * ALC_BUFSZ / PAGE_SIZE); n->rxbuf = NULL; }
    if (n->txbuf)    { pages_free(n->txbuf, (u64)ALC_TXN * ALC_BUFSZ / PAGE_SIZE); n->txbuf = NULL; }
}

static int alc_start(AlcNic *n, const char **why)
{
    const PciDev *d = &n->pci;
    pci_to_d0(d);
    /* Memory space on, bus master off and INTx off until controller is reset. */
    u16 cmd = pci_read16(d, PCI_COMMAND);
    pci_write16(d, PCI_COMMAND, (u16)((cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_INTX_DISABLE) & ~PCI_COMMAND_MASTER));

    n->rev = pci_read8(d, PCI_REVISION_ID);
    u16 subven = pci_read16(d, PCI_SUBSYSTEM_VENDOR_ID);
    u16 subdev = pci_read16(d, PCI_SUBSYSTEM_ID);
    n->link_war = n->m->has_link_war && subven == ALC_VENDOR_ATHEROS &&
                  subdev == 0x0091u && n->rev == 0;

    int pcie = pci_find_cap(d, PCI_CAP_ID_EXP);
    n->dma_rd_burst = 0;
    if (pcie) {
        u16 devctl = pci_read16(d, (u32)pcie + PCI_EXP_DEVCTL);
        /* Clear Relaxed Ordering & No Snoop for coherent descriptor write-back. */
        devctl &= (u16)~(PCI_EXP_DEVCTL_RELAX_EN | PCI_EXP_DEVCTL_NOSNOOP_EN);
        pci_write16(d, (u32)pcie + PCI_EXP_DEVCTL, devctl);
        u32 rrs = (u32)((devctl >> 12) & (PCI_EXP_DEVCTL_READRQ >> 12));
        n->dma_rd_burst = (rrs > (PCI_EXP_DEVCTL_READRQ_1024B >> 12)) ? (PCI_EXP_DEVCTL_READRQ_1024B >> 12) : rrs; /* cap at 1024 B */
    }

    u64 size = 0;
    u64 bar = pci_bar(d, 0, &size);
    if (!bar || size < 0x2000u) {
        *why = "BAR0 is not a memory BAR of at least 8 KB";
        return 0;
    }
    n->regs = (volatile u8 *)mmio_map(bar, size < 0x40000u ? size : 0x40000u);
    if (!n->regs) {
        *why = "cannot map BAR0";
        return 0;
    }
    if (rd32(n, ALC_MASTER_CFG) == 0xFFFFFFFFu) {
        *why = "registers read all ones";
        return 0;
    }

    /* Stop & reset BEFORE enabling bus mastering so stale rings after kexec cannot DMA. */
    if (!alc_hw_reset(n)) {
        *why = "initial controller reset timed out";
        return 0;
    }
    alc_init_pcie(n);
    pci_enable(d);

    if (!alc_read_mac(n)) {
        *why = "no valid MAC address in PAR0/PAR1 or EEPROM";
        return 0;
    }

    /* Allocate descriptor rings (3 contiguous pages) and 2 KB-aligned packet buffers. */
    n->ring_mem = (u8 *)pages_alloc(3, 1);
    n->rxbuf    = (u8 *)pages_alloc((u64)ALC_RXN * ALC_BUFSZ / PAGE_SIZE, 0);
    n->txbuf    = (u8 *)pages_alloc((u64)ALC_TXN * ALC_BUFSZ / PAGE_SIZE, 0);
    if (!n->ring_mem || !n->rxbuf || !n->txbuf) {
        *why = "out of memory for rings/buffers";
        return 0;
    }
    n->tx = (volatile AlcTxDesc *)(n->ring_mem + 0 * PAGE_SIZE);
    n->rx = (volatile AlcRxDesc *)(n->ring_mem + 1 * PAGE_SIZE);
    n->rr = (volatile AlcRrDesc *)(n->ring_mem + 2 * PAGE_SIZE);

    /* Non-Killer parts prefer MSI-X; Killer E2x00 disables MSI-X and uses MSI. */
    n->vector = -1;
    n->is_msix = 0;
    int has_msi  = pci_find_cap(d, PCI_CAP_ID_MSI) != 0;
    int has_msix = !n->m->is_killer && pci_find_cap(d, PCI_CAP_ID_MSIX) != 0;
    if (has_msi || has_msix) {
        int vec = irq_alloc(alc_isr, n);
        if (vec >= 0) {
            if (has_msix && pci_enable_msix(d, 0, vec)) {
                n->vector = vec;
                n->is_msix = 1;
                kstrlcpy(n->nd.irq, "MSI-X", sizeof n->nd.irq);
            } else if (has_msi && pci_enable_msi(d, vec)) {
                /* AR816x silicon bug: PCI_COMMAND_INTX_DISABLE suppresses MSI. */
                pci_write16(d, PCI_COMMAND, (u16)(pci_read16(d, PCI_COMMAND) & ~PCI_COMMAND_INTX_DISABLE));
                n->vector = vec;
                n->is_msix = 0;
                kstrlcpy(n->nd.irq, "MSI", sizeof n->nd.irq);
            }
        }
    }
    if (n->vector < 0) {
        s_polled = 1;
        kstrlcpy(n->nd.irq, "polled", sizeof n->nd.irq);
    }

    alc_phy_reset(n);
    if (!alc_program_hw(n)) {
        *why = "controller reset timed out";
        return 0;
    }

    alc_link_poll(n);
    n->tx_tick = g_ticks;
    return 1;
}

static const AlcModel *find_model(u16 id)
{
    for (u32 i = 0; i < ARRAY_LEN(s_models); i++)
        if (s_models[i].id == id) return &s_models[i];
    return NULL;
}

int alc_init(void)
{
    PciDev d;
    for (int idx = 0; pci_find_vendor(ALC_VENDOR_ATHEROS, idx, &d); idx++) {
        const AlcModel *m = find_model(d.device);
        if (!m) continue;
        char loc[16];
        if (d.seg) ksnprintf(loc, sizeof loc, "%04x:%02x:%02x.%u", d.seg, d.bus, d.dev, d.fn);
        else       ksnprintf(loc, sizeof loc, "%02x:%02x.%u", d.bus, d.dev, d.fn);
        if (s_nnics == MAX_NETDEV) {
            kprintf("net: %s at %s not used: MAX_NETDEV (%d) reached\n", m->name, loc, MAX_NETDEV);
            continue;
        }
        AlcNic *n = &s_nics[s_nnics];
        memset(n, 0, sizeof *n);
        n->pci = d;
        n->m = m;
        n->vector = -1;
        kstrlcpy(n->nd.model, m->name, sizeof n->nd.model);
        kstrlcpy(n->nd.loc, loc, sizeof n->nd.loc);
        n->nd.ctx      = n;
        n->nd.send     = alc_send;
        n->nd.tx_flush = alc_tx_flush;
        n->nd.recv     = alc_recv;

        const char *why = "";
        if (!alc_start(n, &why)) {
            kprintf("net: %s at %s not used: %s\n", m->name, loc, why);
            alc_cleanup_failed_start(n);
            continue;
        }
        s_nnics++;
        if (!net_register(&n->nd)) {
            kstrlcpy(n->nd.name, "-", sizeof n->nd.name);
            alc_fail(n, "not registered with the stack");
            continue;
        }
        const u8 *a = n->nd.mac;
        kprintf("net: %s %s at %s, MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
                n->nd.name, n->nd.model, n->nd.loc,
                a[0], a[1], a[2], a[3], a[4], a[5]);
    }
    int registered = 0;
    for (int i = 0; i < s_nnics; i++)
        if (!s_nics[i].nd.failed) registered++;
    if (s_nnics && !thread_create("alc", alc_thread, NULL, NULL, as_kernel(), 0)) {
        for (int i = 0; i < s_nnics; i++)
            alc_fail(&s_nics[i], "cannot create the \"alc\" thread");
        return 0;
    }
    return registered;
}

void alc_kexec_quiesce(void)
{
    s_alc_quiescing = 1;
    for (int i = 0; i < s_nnics; i++) {
        AlcNic *n = &s_nics[i];
        n->nd.failed = 1;
        n->nd.link = 0;
        n->need_reset = 0;
        if (!n->regs || rd32(n, ALC_MASTER_CFG) == 0xFFFFFFFFu)
            continue;
        if (!alc_hw_reset(n))
            kprintf("net: %s: alc_kexec_quiesce reset timed out\n",
                    n->nd.name[0] ? n->nd.name : "alc");
        alc_disable_pci_irqs(&n->pci);
    }
}
