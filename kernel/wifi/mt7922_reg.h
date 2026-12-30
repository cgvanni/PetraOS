/* mt7922_reg.h -- MediaTek MT7922 / MT7921 (Connac2) register & MCU ABI definitions.
 *
 * Hardware register map, WFDMA0 ring layout, Connac2 TXD/RXD descriptors,
 * firmware patch/RAM headers, and MCU command/TLV structures cross-checked
 * against the ISC-licensed mt76 driver (Linux v6.12).
 */
#pragma once
#include "kernel.h"

/* PCI vendor / device IDs */
#define PCI_VENDOR_MEDIATEK              0x14C3u
#define PCI_VENDOR_ITTIM                 0x0E8Du
#define PCI_DEV_MT7922_AMD               0x0616u  /* AMD RZ616 / MT7922 */
#define PCI_DEV_MT7922                   0x7922u
#define PCI_DEV_MT7921                   0x7961u
#define PCI_DEV_MT7921_AMD               0x0608u  /* AMD RZ608 / MT7921 */
#define PCI_DEV_MT7920                   0x7920u

#ifndef PCI_BASE_CLASS_NETWORK
#define PCI_BASE_CLASS_NETWORK           0x02
#endif
#ifndef PCI_CLASS_NETWORK_OTHER
#define PCI_CLASS_NETWORK_OTHER          0x0280
#endif
#ifndef PCI_CAP_ID_MSI
#define PCI_CAP_ID_MSI                   0x05
#endif
#ifndef PCI_CAP_ID_MSIX
#define PCI_CAP_ID_MSIX                  0x11
#endif

/* Bitfield helpers */
#define MT_BIT(n)                        (1u << (n))
#define MT_MASK(hi, lo)                  (((~0u >> (31u - (hi))) >> (lo)) << (lo))
#define MT_PREP(hi, lo, v)               ((((u32)(v)) << (lo)) & MT_MASK(hi, lo))
#define MT_GET(hi, lo, v)                ((((u32)(v)) & MT_MASK(hi, lo)) >> (lo))

/* Static assertion macro (C11 / MSVC safe) */
#define MT_STATIC_ASSERT(name, cond)     typedef char mt_chk_##name[(cond) ? 1 : -1]

/* ----------------------------------------------------------- Hardware limits */

#define MT7922_MAX_INTERFACES            4u
#define MT7922_WTBL_SIZE                 20u
#define MT7922_WTBL_RESERVED             (MT7922_WTBL_SIZE - 1u)   /* 19: BMC/VIF WCID */
#define MT7922_WTBL_STA_WCID             1u                        /* 1: AP STA WCID */
#define MT7922_WTBL_GLOBAL_WCID          0u                        /* 0: mgmt/global WCID */

#define MT7922_CFEND_RATE_DEFAULT        0x49u                     /* OFDM 24M */
#define MT7922_CFEND_RATE_11B            0x03u                     /* 11b LP 11M */

#define MT7922_CHIP_CAP_CLC_EVT_EN       MT_BIT(0)

/* ----------------------------------------------------------- L1 Remap & Top */

#define MT_INFRA_CFG_BASE                0x000FE000u
#define MT_HIF_REMAP_L1                  (MT_INFRA_CFG_BASE + 0x24Cu)
#define MT_HIF_REMAP_L1_MASK             0x0000FFFFu
#define MT_HIF_REMAP_BASE_L1             0x00040000u

#define MT_PCIE_MAC_BASE                 0x00010000u
#define MT_PCIE_MAC_INT_ENABLE           (MT_PCIE_MAC_BASE + 0x188u)
#define MT_PCIE_MAC_PM                   (MT_PCIE_MAC_BASE + 0x194u)
#define MT_PCIE_MAC_PM_L0S_DIS           MT_BIT(8)

#define MT_HW_BOUND                      0x70010020u
#define MT_HW_CHIPID                     0x70010200u
#define MT_HW_REV                        0x70010204u

#define MT_WFSYS_SW_RST_B_ADDR           0x18000140u
#define MT_WFSYS_SW_RST_B                MT_BIT(0)
#define MT_WFSYS_SW_INIT_DONE            MT_BIT(4)

#define MT_TOP_LPCR_HOST_BAND0           0x18060010u
#define MT_TOP_LPCR_HOST_FW_OWN          MT_BIT(0)
#define MT_TOP_LPCR_HOST_DRV_OWN         MT_BIT(1)

#define MT_CONN_ON_LPCTL                 0x7C060010u
#define MT_PCIE_LPCR_HOST_SET_OWN        MT_BIT(0)
#define MT_PCIE_LPCR_HOST_CLR_OWN        MT_BIT(1)
#define MT_PCIE_LPCR_HOST_OWN_SYNC       MT_BIT(2)

#define MT_CONN_ON_MISC                  0x7C0600F0u
#define MT_TOP_MISC2_FW_PWR_ON           MT_BIT(0)
#define MT_TOP_MISC2_FW_N9_ON            MT_BIT(1)
#define MT_TOP_MISC2_FW_N9_RDY           0x00000003u

#define MT_SWDEF_MODE                    0x0041F23Cu
#define MT_SWDEF_NORMAL_MODE             0u

#define MT_WFDMA_DUMMY_CR                0x54000120u
#define MT_WFDMA_NEED_REINIT             MT_BIT(1)

#define MT_DMASHDL_SW_CONTROL            0x7C026004u
#define MT_DMASHDL_DMASHDL_BYPASS        MT_BIT(28)

/* ----------------------------------------------------------- WFDMA0 */

#define MT_WFDMA0_BASE                   0x000D4000u
#define MT_WFDMA0(ofs)                   (MT_WFDMA0_BASE + (ofs))

#define MT_WFDMA0_RST                    MT_WFDMA0(0x100u)
#define MT_WFDMA0_RST_LOGIC_RST          MT_BIT(4)
#define MT_WFDMA0_RST_DMASHDL_ALL_RST    MT_BIT(5)

#define MT_WFDMA0_MCU_CMD                MT_WFDMA0(0x1F0u)
#define MT_MCU_CMD_WAKE_RX_PCIE          MT_BIT(0)
#define MT_MCU_CMD_ERROR_MASK            MT_MASK(5, 1)

#define MT_MCU2HOST_SW_INT_ENA           MT_WFDMA0(0x1F4u)

#define MT_WFDMA0_HOST_INT_STA           MT_WFDMA0(0x200u)
#define MT_WFDMA0_HOST_INT_ENA           MT_WFDMA0(0x204u)

#define MT_INT_RX_DONE_WM                MT_BIT(0)   /* RX ring 0: pre-FW MCU events */
#define MT_INT_RX_DONE_DATA              MT_BIT(2)   /* RX ring 2: data + txfree */
#define MT_INT_TX_DONE_BAND0             MT_BIT(4)   /* TX ring 0: band0 data */
#define MT_INT_RX_DONE_WM2               MT_BIT(22)  /* RX ring 4: post-FW MCU events */
#define MT_INT_TX_DONE_FWDL              MT_BIT(26)  /* TX ring 16: firmware download */
#define MT_INT_TX_DONE_MCU_WM            MT_BIT(27)  /* TX ring 17: MCU WM commands */
#define MT_INT_MCU_CMD                   MT_BIT(29)  /* MCU->Host SW interrupt */

#define MT_INT_RX_DONE_ALL               (MT_INT_RX_DONE_DATA | MT_INT_RX_DONE_WM | MT_INT_RX_DONE_WM2)
#define MT_INT_TX_DONE_MCU               (MT_INT_TX_DONE_MCU_WM | MT_INT_TX_DONE_FWDL)
#define MT_INT_TX_DONE_ALL               (MT_INT_TX_DONE_MCU_WM | MT_INT_TX_DONE_FWDL | \
                                          MT_INT_TX_DONE_BAND0 | MT_MASK(18, 4))

#define MT_WFDMA0_GLO_CFG                MT_WFDMA0(0x208u)
#define MT_WFDMA0_GLO_CFG_TX_DMA_EN      MT_BIT(0)
#define MT_WFDMA0_GLO_CFG_TX_DMA_BUSY    MT_BIT(1)
#define MT_WFDMA0_GLO_CFG_RX_DMA_EN      MT_BIT(2)
#define MT_WFDMA0_GLO_CFG_RX_DMA_BUSY    MT_BIT(3)
#define MT_WFDMA0_GLO_CFG_DMA_SIZE_3     MT_PREP(5, 4, 3u)
#define MT_WFDMA0_GLO_CFG_TX_WB_DDONE    MT_BIT(6)
#define MT_WFDMA0_GLO_CFG_FIFO_DIS_CHECK MT_BIT(11)
#define MT_WFDMA0_GLO_CFG_FIFO_LE        MT_BIT(12)
#define MT_WFDMA0_GLO_CFG_RX_WB_DDONE    MT_BIT(13)
#define MT_WFDMA0_GLO_CFG_PTR_CHAIN_EN   MT_BIT(15)
#define MT_WFDMA0_GLO_CFG_OMIT_RX_PFET2  MT_BIT(21)
#define MT_WFDMA0_GLO_CFG_OMIT_RX_INFO   MT_BIT(27)
#define MT_WFDMA0_GLO_CFG_OMIT_TX_INFO   MT_BIT(28)
#define MT_WFDMA0_GLO_CFG_CLK_GAT_DIS    MT_BIT(30)

#define MT_WFDMA0_RST_DTX_PTR            MT_WFDMA0(0x20Cu)
#define MT_WFDMA0_GLO_CFG_EXT0           MT_WFDMA0(0x2B0u)
#define MT_WFDMA0_CSR_TX_DMASHDL_ENABLE  MT_BIT(6)
#define MT_WFDMA0_PRI_DLY_INT_CFG0       MT_WFDMA0(0x2F0u)

/* Ring register bases (each ring has 4x32-bit regs: base, cnt, cidx, didx) */
#define MT_RING_STRIDE                   0x10u
#define MT_RING_REG_BASE                 0x00u
#define MT_RING_REG_CNT                  0x04u
#define MT_RING_REG_CIDX                 0x08u
#define MT_RING_REG_DIDX                 0x0Cu
#define MT_TX_RING_BASE                  MT_WFDMA0(0x300u)
#define MT_TXQ_BAND0_HW                  0u
#define MT_TXQ_FWDL_HW                   16u
#define MT_TXQ_MCU_WM_HW                 17u

#define MT_RX_RING_MCU_BASE              MT_WFDMA0(0x500u)  /* RX ring 0 */
#define MT_RX_RING_DATA_BASE             MT_WFDMA0(0x520u)  /* RX ring 2 */
#define MT_RX_RING_MCU_WA_BASE           MT_WFDMA0(0x540u)  /* RX ring 4 */

/* Ring prefetch control registers */
#define MT_PREFETCH(base, depth)         ((((u32)(base)) << 16) | ((u32)(depth)))
#define MT_WFDMA0_TX_RING0_EXT_CTRL      MT_WFDMA0(0x600u)
#define MT_WFDMA0_TX_RING1_EXT_CTRL      MT_WFDMA0(0x604u)
#define MT_WFDMA0_TX_RING2_EXT_CTRL      MT_WFDMA0(0x608u)
#define MT_WFDMA0_TX_RING3_EXT_CTRL      MT_WFDMA0(0x60Cu)
#define MT_WFDMA0_TX_RING4_EXT_CTRL      MT_WFDMA0(0x610u)
#define MT_WFDMA0_TX_RING5_EXT_CTRL      MT_WFDMA0(0x614u)
#define MT_WFDMA0_TX_RING6_EXT_CTRL      MT_WFDMA0(0x618u)
#define MT_WFDMA0_TX_RING16_EXT_CTRL     MT_WFDMA0(0x640u)
#define MT_WFDMA0_TX_RING17_EXT_CTRL     MT_WFDMA0(0x644u)

#define MT_WFDMA0_RX_RING0_EXT_CTRL      MT_WFDMA0(0x680u)
#define MT_WFDMA0_RX_RING2_EXT_CTRL      MT_WFDMA0(0x688u)
#define MT_WFDMA0_RX_RING3_EXT_CTRL      MT_WFDMA0(0x68Cu)
#define MT_WFDMA0_RX_RING4_EXT_CTRL      MT_WFDMA0(0x690u)
#define MT_WFDMA0_RX_RING5_EXT_CTRL      MT_WFDMA0(0x694u)

/* ----------------------------------------------------------- MAC Registers */

#define MT_MDP_DCR0                      0x820CD000u
#define MT_MDP_DCR0_DAMSDU_EN            MT_BIT(15)
#define MT_MDP_DCR0_RX_HDR_TRANS_EN      MT_BIT(19)

#define MT_MDP_DCR1                      0x820CD004u
#define MT_MDP_DCR1_MAX_RX_LEN_MASK      MT_MASK(15, 3)

#define MT_WTBL_UPDATE                   0x820D4230u
#define MT_WTBL_UPDATE_WLAN_IDX_MASK     MT_MASK(9, 0)
#define MT_WTBL_UPDATE_ADM_COUNT_CLEAR   MT_BIT(12)
#define MT_WTBL_UPDATE_BUSY              MT_BIT(31)

#define MT_WF_TMAC_BASE(b)               ((b) ? 0x820F4000u : 0x820E4000u)
#define MT_TMAC_CDTR(b)                  (MT_WF_TMAC_BASE(b) + 0x090u)
#define MT_TMAC_ODTR(b)                  (MT_WF_TMAC_BASE(b) + 0x094u)
#define MT_TIMEOUT_VAL_PLCP(v)           MT_PREP(15, 0, (v))
#define MT_TIMEOUT_VAL_CCA(v)            MT_PREP(31, 16, (v))
#define MT_TMAC_ICR0(b)                  (MT_WF_TMAC_BASE(b) + 0x0A4u)
#define MT_IFS_EIFS(v)                   MT_PREP(8, 0, (v))
#define MT_IFS_RIFS(v)                   MT_PREP(14, 10, (v))
#define MT_IFS_SIFS(v)                   MT_PREP(22, 16, (v))
#define MT_IFS_SLOT(v)                   MT_PREP(30, 24, (v))
#define MT_TMAC_CTCR0(b)                 (MT_WF_TMAC_BASE(b) + 0x0F4u)
#define MT_TMAC_CTCR0_REFTIME_MASK       MT_MASK(5, 0)
#define MT_TMAC_CTCR0_INS_DDLMT_EN       MT_BIT(17)
#define MT_TMAC_CTCR0_INS_DDLMT_VHT_EN   MT_BIT(18)

#define MT_WF_AGG_BASE(b)                ((b) ? 0x820F2000u : 0x820E2000u)
#define MT_AGG_ACR0(b)                   (MT_WF_AGG_BASE(b) + 0x084u)
#define MT_AGG_ACR_CFEND_RATE_MASK       MT_MASK(13, 0)

#define MT_WF_ARB_BASE(b)                ((b) ? 0x820F3000u : 0x820E3000u)
#define MT_ARB_SCR(b)                    (MT_WF_ARB_BASE(b) + 0x080u)
#define MT_ARB_SCR_TX_DISABLE            MT_BIT(8)
#define MT_ARB_SCR_RX_DISABLE            MT_BIT(9)

#define MT_WF_RMAC_BASE(b)               ((b) ? 0x820F5000u : 0x820E5000u)
#define MT_WF_RFCR_DROP_OTHER_BEACON     MT_BIT(11)
#define MT_WF_RMAC_MIB_AIRTIME0(b)       (MT_WF_RMAC_BASE(b) + 0x380u)
#define MT_WF_RMAC_MIB_TIME0(b)          (MT_WF_RMAC_BASE(b) + 0x3C4u)
#define MT_WF_RMAC_MIB_RXTIME_EN         MT_BIT(30)
#define MT_WF_RMAC_MIB_RXTIME_CLR        MT_BIT(31)

#define MT_WF_DMA_BASE(b)                ((b) ? 0x820F7000u : 0x820E7000u)
#define MT_DMA_DCR0(b)                   (MT_WF_DMA_BASE(b) + 0x000u)
#define MT_DMA_DCR0_MAX_RX_LEN_MASK      MT_MASK(15, 3)
#define MT_DMA_DCR0_RXD_G5_EN            MT_BIT(23)

#define MT_WTBLOFF_TOP_BASE(b)           ((b) ? 0x820F9000u : 0x820E9000u)
#define MT_WTBLOFF_TOP_RSCR(b)           (MT_WTBLOFF_TOP_BASE(b) + 0x008u)
#define MT_WTBLOFF_RSCR_RCPI_MODE_MASK   MT_MASK(31, 30)
#define MT_WTBLOFF_RSCR_RCPI_PARAM_MASK  MT_MASK(25, 24)

#define MT_WF_MIB_BASE(b)                ((b) ? 0x820FD000u : 0x820ED000u)
#define MT_MIB_SCR1(b)                   (MT_WF_MIB_BASE(b) + 0x004u)
#define MT_MIB_TXDUR_EN                  MT_BIT(8)
#define MT_MIB_RXDUR_EN                  MT_BIT(9)

/* ----------------------------------------------------------- DMA Descriptor */

#define MT_DMA_CTL_SD_LEN1_MASK          MT_MASK(13, 0)
#define MT_DMA_CTL_LAST_SEC1             MT_BIT(14)
#define MT_DMA_CTL_SD_LEN0_MASK          MT_MASK(29, 16)
#define MT_DMA_CTL_LAST_SEC0             MT_BIT(30)
#define MT_DMA_CTL_DMA_DONE              MT_BIT(31)

#pragma pack(push, 1)

typedef struct MtDesc {
    u32 buf0;
    u32 ctrl;
    u32 buf1;
    u32 info;
} MtDesc;
MT_STATIC_ASSERT(MtDesc_sz, sizeof(MtDesc) == 16);

/* ----------------------------------------------------------- TXD / TXP / RXD */

#define MT_TXD_SIZE                      32u

/* TXD DW0 */
#define MT_TXD0_Q_IDX(v)                 MT_PREP(31, 25, (v))
#define MT_TXD0_PKT_FMT(v)               MT_PREP(24, 23, (v))
#define MT_TXD0_TX_BYTES(v)              MT_PREP(15, 0, (v))

#define MT_TX_TYPE_CT                    0u
#define MT_TX_TYPE_SF                    1u
#define MT_TX_TYPE_CMD                   2u
#define MT_TX_TYPE_FW                    3u

#define MT_LMAC_AC00                     0x00u
#define MT_LMAC_AC01                     0x01u
#define MT_LMAC_AC02                     0x02u
#define MT_LMAC_AC03                     0x03u
#define MT_LMAC_ALTX0                    0x10u
#define MT_TX_MCU_PORT_RX_Q0             0x20u
#define MT_TX_PORT_IDX_MCU               1u

/* TXD DW1 */
#define MT_TXD1_LONG_FORMAT              MT_BIT(31)
#define MT_TXD1_OWN_MAC(v)               MT_PREP(29, 24, (v))
#define MT_TXD1_TID(v)                   MT_PREP(22, 20, (v))
#define MT_TXD1_HDR_FORMAT(v)            MT_PREP(17, 16, (v))
#define MT_TXD1_HDR_INFO(v)              MT_PREP(15, 11, (v))
#define MT_TXD1_WLAN_IDX(v)              MT_PREP(9, 0, (v))

#define MT_HDR_FORMAT_802_3              0u
#define MT_HDR_FORMAT_CMD                1u
#define MT_HDR_FORMAT_802_11             2u

/* TXD DW2 */
#define MT_TXD2_FIX_RATE                 MT_BIT(31)
#define MT_TXD2_HTC_VLD                  MT_BIT(13)
#define MT_TXD2_MULTICAST                MT_BIT(10)
#define MT_TXD2_FRAME_TYPE(v)            MT_PREP(5, 4, (v))
#define MT_TXD2_SUB_TYPE(v)              MT_PREP(3, 0, (v))

/* TXD DW3 */
#define MT_TXD3_BA_DISABLE               MT_BIT(28)
#define MT_TXD3_REM_TX_COUNT(v)          MT_PREP(15, 11, (v))
#define MT_TXD3_PROTECT_FRAME            MT_BIT(1)
#define MT_TXD3_NO_ACK                   MT_BIT(0)

/* TXD DW6 */
#define MT_TXD6_TX_RATE(v)               MT_PREP(29, 16, (v))
#define MT_TXD6_FIXED_BW                 MT_BIT(2)

#define MT_TX_RATE_MODE(v)               MT_PREP(9, 6, (v))
#define MT_TX_RATE_IDX(v)                MT_PREP(5, 0, (v))

#define MT_PHY_TYPE_CCK                  0u
#define MT_PHY_TYPE_OFDM                 1u
#define MT_PHY_TYPE_HT                   2u
#define MT_PHY_TYPE_VHT                  4u
#define MT_PHY_TYPE_HE_SU                8u

/* TXD DW7 */
#define MT_TXD7_TYPE(v)                  MT_PREP(21, 20, (v))
#define MT_TXD7_SUB_TYPE(v)              MT_PREP(19, 16, (v))

/* Connac2 Hardware TXP */
#define MT_MSDU_ID_VALID                 MT_BIT(15)
#define MT_TXD_LEN_LAST                  MT_BIT(15)
#define MT_TXD_LEN_MASK                  0x0FFFu

typedef struct MtTxpPtr {
    u32 buf0;
    u16 len0;
    u16 len1;
    u32 buf1;
} MtTxpPtr;
MT_STATIC_ASSERT(MtTxpPtr_sz, sizeof(MtTxpPtr) == 12);

typedef struct MtHwTxp {
    u16      msdu_id[4];
    MtTxpPtr ptr[2];
} MtHwTxp;
MT_STATIC_ASSERT(MtHwTxp_sz, sizeof(MtHwTxp) == 32);

/* TX Free notification (PKT_TYPE_TXRX_NOTIFY) */
#define MT_TX_FREE_MSDU_CNT(v)           MT_GET(9, 0, (v))
#define MT_TX_FREE_MSDU_ID(v)            MT_GET(30, 16, (v))
#define MT_TX_FREE_PAIR                  MT_BIT(31)

typedef struct MtTxFreeHdr {
    u16 rx_byte_cnt;
    u16 ctrl;
    u32 txd;
} MtTxFreeHdr;
MT_STATIC_ASSERT(MtTxFreeHdr_sz, sizeof(MtTxFreeHdr) == 8);

/* RXD packet types & fields */
#define MT_RXD0_LENGTH(v)                MT_GET(15, 0, (v))
#define MT_RXD0_PKT_FLAG(v)              MT_GET(19, 16, (v))
#define MT_RXD0_PKT_TYPE(v)              MT_GET(31, 27, (v))

#define MT_PKT_TYPE_TXS                  0u
#define MT_PKT_TYPE_NORMAL               2u
#define MT_PKT_TYPE_TXRX_NOTIFY          6u
#define MT_PKT_TYPE_RX_EVENT             7u
#define MT_PKT_TYPE_NORMAL_MCU           8u

#define MT_RXD1_NORMAL_WLAN_IDX(v)       MT_GET(9, 0, (v))
#define MT_RXD1_NORMAL_GROUP_1           MT_BIT(11)
#define MT_RXD1_NORMAL_GROUP_2           MT_BIT(12)
#define MT_RXD1_NORMAL_GROUP_3           MT_BIT(13)
#define MT_RXD1_NORMAL_GROUP_4           MT_BIT(14)
#define MT_RXD1_NORMAL_GROUP_5           MT_BIT(15)
#define MT_RXD1_NORMAL_SEC_MODE(v)       MT_GET(20, 16, (v))
#define MT_RXD1_NORMAL_KEY_ID(v)         MT_GET(22, 21, (v))
#define MT_RXD1_NORMAL_CM                MT_BIT(23)
#define MT_RXD1_NORMAL_CLM               MT_BIT(24)
#define MT_RXD1_NORMAL_ICV_ERR           MT_BIT(25)
#define MT_RXD1_NORMAL_TKIP_MIC_ERR      MT_BIT(26)
#define MT_RXD1_NORMAL_FCS_ERR           MT_BIT(27)
#define MT_RXD1_NORMAL_BAND_IDX          MT_BIT(28)

#define MT_RXD2_NORMAL_HDR_TRANS         MT_BIT(13)
#define MT_RXD2_NORMAL_HDR_OFFSET(v)     MT_GET(15, 14, (v))
#define MT_RXD2_NORMAL_AMSDU_ERR         MT_BIT(23)
#define MT_RXD2_NORMAL_MAX_LEN_ERROR     MT_BIT(24)

#define MT_RXD3_NORMAL_CH_FREQ(v)        MT_GET(15, 8, (v))
#define MT_RXD4_NORMAL_PAYLOAD_FMT(v)    MT_GET(1, 0, (v))

#define MT_CIPHER_AES_CCMP               4u

/* ----------------------------------------------------------- MCU Descriptors */

#define MT_MCU_PQ_ID(p, q)               ((u16)(((u32)(p) << 15) | ((u32)(q) << 10)))
#define MT_MCU_PKT_ID                    0xA0u

#define MT_MCU_Q_QUERY                   0u
#define MT_MCU_Q_SET                     1u
#define MT_MCU_Q_NA                      3u

#define MT_MCU_S2D_H2N                   0u

#define MT_MCU_CMD_ACK                   MT_BIT(0)
#define MT_MCU_CMD_UNI                   MT_BIT(1)
#define MT_MCU_CMD_SET                   MT_BIT(2)
#define MT_MCU_CMD_UNI_EXT_ACK           (MT_MCU_CMD_ACK | MT_MCU_CMD_UNI | MT_MCU_CMD_SET)

#define MT_MCU_UNI_UNSOL_EVENT           MT_BIT(2)

/* Internal encoded command flags (matching Connac2 convention) */
#define MT_CMD_FLAG_QUERY                MT_BIT(16)
#define MT_CMD_FLAG_UNI                  MT_BIT(17)
#define MT_CMD_FLAG_CE                   MT_BIT(18)

#define MT_MCU_CMD(id)                   ((u32)(id))
#define MT_MCU_EXT_CMD(ext)              (0xEDu | (((u32)(ext)) << 8))
#define MT_MCU_EXT_QUERY(ext)            (MT_MCU_EXT_CMD(ext) | MT_CMD_FLAG_QUERY)
#define MT_MCU_UNI_CMD(id)               (MT_CMD_FLAG_UNI | ((u32)(id)))
#define MT_MCU_CE_CMD(id)                (MT_CMD_FLAG_CE | ((u32)(id)))

/* Base MCU command IDs */
#define MT_CID_TARGET_ADDR_LEN_REQ       0x01u
#define MT_CID_FW_START_REQ              0x02u
#define MT_CID_PATCH_START_REQ           0x05u
#define MT_CID_PATCH_FINISH_REQ          0x07u
#define MT_CID_PATCH_SEM_CONTROL         0x10u
#define MT_CID_EXT_CID                   0xEDu
#define MT_CID_FW_SCATTER                0xEEu

/* Extended MCU command IDs */
#define MT_EXT_EFUSE_ACCESS              0x01u
#define MT_EXT_RADIO_ON_OFF_CTRL         0x05u
#define MT_EXT_CHANNEL_SWITCH            0x08u
#define MT_EXT_EFUSE_BUFFER_MODE         0x21u
#define MT_EXT_PROTECT_CTRL              0x3Eu
#define MT_EXT_MAC_INIT_CTRL             0x46u
#define MT_EXT_SET_RX_PATH               0x4Eu

/* Unified MCU command IDs */
#define MT_UNI_DEV_INFO_UPDATE           0x01u
#define MT_UNI_BSS_INFO_UPDATE           0x02u
#define MT_UNI_STA_REC_UPDATE            0x03u

/* CE (offload) MCU command IDs */
#define MT_CE_START_HW_SCAN              0x03u
#define MT_CE_SET_PS_PROFILE             0x05u
#define MT_CE_SET_RX_FILTER              0x0Au
#define MT_CE_SET_CHAN_DOMAIN            0x0Fu
#define MT_CE_CANCEL_HW_SCAN             0x1Bu
#define MT_CE_SET_EDCA_PARMS             0x1Du
#define MT_CE_SET_CLC                    0x5Cu
#define MT_CE_GET_NIC_CAPAB              0x8Au
#define MT_CE_FWLOG_2_HOST               0xC5u
#define MT_CE_CHIP_CONFIG                0xCAu

/* MCU event IDs */
#define MT_EVT_LP_INFO                   0x07u
#define MT_EVT_SCAN_DONE                 0x0Du
#define MT_EVT_TX_DONE                   0x0Fu
#define MT_EVT_BSS_BEACON_LOSS           0x13u
#define MT_EVT_SCHED_SCAN_DONE           0x23u
#define MT_EVT_DBG_MSG                   0x27u
#define MT_EVT_RSSI_NOTIFY               0x96u
#define MT_EVT_COREDUMP                  0xF0u
#define MT_EXT_EVT_RATE_REPORT           0x87u

/* Patch semaphore states */
#define MT_PATCH_SEM_RELEASE             0u
#define MT_PATCH_SEM_GET                 1u
#define MT_PATCH_IS_DL                   1
#define MT_PATCH_NOT_DL_SEM_SUCCESS      2
#define MT_PATCH_REL_SEM_SUCCESS         3

/* Radio LED control */
#define MT_RADIO_LED_CTRL_ENABLE         0x01u
#define MT_RADIO_ON_LED                  0x02u
#define MT_RADIO_OFF_LED                 0x03u

typedef struct MtMcuTxd {
    u32 txd[8];
    u16 len;
    u16 pq_id;
    u8  cid;
    u8  pkt_type;
    u8  set_query;
    u8  seq;
    u8  uc_d2b0_rev;
    u8  ext_cid;
    u8  s2d_index;
    u8  ext_cid_ack;
    u32 rsv[5];
} MtMcuTxd;
MT_STATIC_ASSERT(MtMcuTxd_sz, sizeof(MtMcuTxd) == 64);

typedef struct MtMcuUniTxd {
    u32 txd[8];
    u16 len;
    u16 cid;
    u8  rsv;
    u8  pkt_type;
    u8  frag_n;
    u8  seq;
    u16 checksum;
    u8  s2d_index;
    u8  option;
    u8  rsv1[4];
} MtMcuUniTxd;
MT_STATIC_ASSERT(MtMcuUniTxd_sz, sizeof(MtMcuUniTxd) == 48);

typedef struct MtMcuRxd {
    u32 rxd[6];
    u16 len;
    u16 pkt_type_id;
    u8  eid;
    u8  seq;
    u8  option;
    u8  rsv;
    u8  ext_eid;
    u8  rsv1[2];
    u8  s2d_index;
} MtMcuRxd;
MT_STATIC_ASSERT(MtMcuRxd_sz, sizeof(MtMcuRxd) == 36);

typedef struct MtMcuUniEvent {
    u8  cid;
    u8  pad[3];
    u32 status;
} MtMcuUniEvent;
MT_STATIC_ASSERT(MtMcuUniEvent_sz, sizeof(MtMcuUniEvent) == 8);

/* ----------------------------------------------------------- Firmware Image */

#define MT_FW_FEATURE_SET_ENCRYPT        MT_BIT(0)
#define MT_FW_FEATURE_ENCRY_MODE         MT_BIT(4)
#define MT_FW_FEATURE_OVERRIDE_ADDR      MT_BIT(5)
#define MT_FW_FEATURE_NON_DL             MT_BIT(6)
#define MT_FW_TYPE_CLC                   2u

#define MT_DL_MODE_ENCRYPT               MT_BIT(0)
#define MT_DL_MODE_RESET_SEC_IV          MT_BIT(3)
#define MT_DL_CONFIG_ENCRY_MODE_SEL      MT_BIT(6)
#define MT_DL_MODE_NEED_RSP              MT_BIT(31)

#define MT_FW_START_OVERRIDE             MT_BIT(0)

#define MT_PATCH_SEC_NOT_SUPPORT         0xFFFFFFFFu
#define MT_PATCH_SEC_TYPE_MASK           0x0000FFFFu
#define MT_PATCH_SEC_TYPE_INFO           0x0002u
#define MT_PATCH_SEC_ENC_PLAIN           0x00u
#define MT_PATCH_SEC_ENC_AES             0x01u
#define MT_PATCH_SEC_ENC_SCRAMBLE        0x02u

typedef struct MtPatchHdr {
    char build_date[16];
    char platform[4];
    u32  hw_sw_ver;          /* big-endian */
    u32  patch_ver;          /* big-endian */
    u16  checksum;           /* big-endian */
    u16  rsv;
    u32  desc_patch_ver;     /* big-endian */
    u32  desc_subsys;        /* big-endian */
    u32  desc_feature;       /* big-endian */
    u32  desc_n_region;      /* big-endian */
    u32  desc_crc;           /* big-endian */
    u32  desc_rsv[11];
} MtPatchHdr;
MT_STATIC_ASSERT(MtPatchHdr_sz, sizeof(MtPatchHdr) == 96);

typedef struct MtPatchSec {
    u32 type;                /* big-endian */
    u32 offs;                /* big-endian */
    u32 size;                /* big-endian */
    u32 addr;                /* big-endian */
    u32 len;                 /* big-endian */
    u32 sec_key_idx;         /* big-endian */
    u32 align_len;           /* big-endian */
    u32 rsv[9];
} MtPatchSec;
MT_STATIC_ASSERT(MtPatchSec_sz, sizeof(MtPatchSec) == 64);

typedef struct MtFwTrailer {
    u8   chip_id;
    u8   eco_code;
    u8   n_region;
    u8   format_ver;
    u8   format_flag;
    u8   rsv[2];
    char fw_ver[10];
    char build_date[15];
    u32  crc;
} MtFwTrailer;
MT_STATIC_ASSERT(MtFwTrailer_sz, sizeof(MtFwTrailer) == 36);

typedef struct MtFwRegion {
    u32 decomp_crc;
    u32 decomp_len;
    u32 decomp_blk_sz;
    u8  rsv[4];
    u32 addr;
    u32 len;
    u8  feature_set;
    u8  type;
    u8  rsv1[14];
} MtFwRegion;
MT_STATIC_ASSERT(MtFwRegion_sz, sizeof(MtFwRegion) == 40);

/* CLC & eFuse structs */
#define MT_EE_HW_TYPE                    0x55Bu
#define MT_EE_HW_TYPE_ENCAP              MT_BIT(0)
#define MT_EEPROM_BLOCK_SIZE             16u

typedef struct MtEepromInfo {
    u32 addr;
    u32 valid;
    u8  data[MT_EEPROM_BLOCK_SIZE];
} MtEepromInfo;
MT_STATIC_ASSERT(MtEepromInfo_sz, sizeof(MtEepromInfo) == 24);

typedef struct MtClcHdr {
    u32 len;
    u8  idx;
    u8  ver;
    u8  nr_country;
    u8  type;
    u8  rsv[8];
} MtClcHdr;
MT_STATIC_ASSERT(MtClcHdr_sz, sizeof(MtClcHdr) == 16);

typedef struct MtClcRule {
    u8  alpha2[2];
    u8  type[2];
    u16 len;
} MtClcRule;
MT_STATIC_ASSERT(MtClcRule_sz, sizeof(MtClcRule) == 6);

typedef struct MtClcReqHdr {
    u8  ver;
    u8  pad0;
    u16 len;
    u8  idx;
    u8  env;
    u8  acpi_conf;
    u8  cap;
    u8  alpha2[2];
    u8  type[2];
    u8  env_6g;
    u8  mtcl_conf;
    u8  rsvd[62];
} MtClcReqHdr;
MT_STATIC_ASSERT(MtClcReqHdr_sz, sizeof(MtClcReqHdr) == 76);

/* ----------------------------------------------------------- NIC Capability */

#define MT_NIC_CAP_MAC_ADDR              7u
#define MT_NIC_CAP_PHY                   8u
#define MT_NIC_CAP_6G                    0x18u
#define MT_NIC_CAP_CHIP_CAP              0x20u

typedef struct MtNicCapHdr {
    u16 n_element;
    u8  rsv[2];
} MtNicCapHdr;

typedef struct MtNicCapTlv {
    u32 type;
    u32 len;
} MtNicCapTlv;

typedef struct MtPhyCap {
    u8 ht;
    u8 vht;
    u8 _5g;
    u8 max_bw;
    u8 nss;
    u8 dbdc;
    u8 tx_ldpc;
    u8 rx_ldpc;
    u8 tx_stbc;
    u8 rx_stbc;
    u8 hw_path;
    u8 he;
} MtPhyCap;
MT_STATIC_ASSERT(MtPhyCap_sz, sizeof(MtPhyCap) == 12);

/* ----------------------------------------------------------- DEV / BSS / STA / WTBL TLVs */

#define MT_DEV_INFO_ACTIVE               0u

#define MT_UNI_BSS_INFO_BASIC            0u
#define MT_UNI_BSS_INFO_RLM              2u
#define MT_UNI_BSS_INFO_QBSS             15u
#define MT_UNI_BSS_INFO_PS               21u

#define MT_STA_REC_BASIC                 0u
#define MT_STA_REC_RA                    1u
#define MT_STA_REC_STATE                 7u
#define MT_STA_REC_HT                    9u
#define MT_STA_REC_VHT                   10u
#define MT_STA_REC_WTBL                  13u
#define MT_STA_REC_KEY_V2                17u
#define MT_STA_REC_PHY                   0x15u

#define MT_WTBL_GENERIC                  0u
#define MT_WTBL_RX                       1u
#define MT_WTBL_HT                       2u
#define MT_WTBL_VHT                      3u
#define MT_WTBL_HDR_TRANS                6u
#define MT_WTBL_SMPS                     13u

#define MT_WTBL_RESET_AND_SET            1u
#define MT_WTBL_SET                      2u

#define MT_STA_TYPE_STA                  MT_BIT(0)
#define MT_STA_TYPE_AP                   MT_BIT(1)
#define MT_STA_TYPE_BC                   MT_BIT(5)
#define MT_NETWORK_INFRA                 MT_BIT(16)

#define MT_CONN_INFRA_STA                (MT_STA_TYPE_STA | MT_NETWORK_INFRA)
#define MT_CONN_INFRA_AP                 (MT_STA_TYPE_AP  | MT_NETWORK_INFRA)
#define MT_CONN_INFRA_BC                 (MT_STA_TYPE_BC  | MT_NETWORK_INFRA)

#define MT_CONN_STATE_DISCONNECT         0u
#define MT_CONN_STATE_CONNECT            1u
#define MT_CONN_STATE_PORT_SECURE        2u

#define MT_STA_INFO_STATE_NONE           0u
#define MT_STA_INFO_STATE_AUTH           1u
#define MT_STA_INFO_STATE_ASSOC          2u

#define MT_EXTRA_INFO_VER                MT_BIT(0)
#define MT_EXTRA_INFO_NEW                MT_BIT(1)

#define MT_PHY_MODE_A                    MT_BIT(0)
#define MT_PHY_MODE_B                    MT_BIT(1)
#define MT_PHY_MODE_G                    MT_BIT(2)
#define MT_PHY_MODE_GN                   MT_BIT(3)
#define MT_PHY_MODE_AN                   MT_BIT(4)
#define MT_PHY_MODE_AC                   MT_BIT(5)

#define MT_PHY_TYPE_BIT_HR_DSSS          MT_BIT(0)
#define MT_PHY_TYPE_BIT_ERP              MT_BIT(1)
#define MT_PHY_TYPE_BIT_OFDM             MT_BIT(3)
#define MT_PHY_TYPE_BIT_HT               MT_BIT(4)
#define MT_PHY_TYPE_BIT_VHT              MT_BIT(5)

#define MT_MCU_CIPHER_NONE               0u
#define MT_MCU_CIPHER_AES_CCMP           5u

#define MT_CMD_CBW_20MHZ                 0u
#define MT_CH_SWITCH_NORMAL              0u

typedef struct MtTlvHdr {
    u16 tag;
    u16 len;
} MtTlvHdr;
MT_STATIC_ASSERT(MtTlvHdr_sz, sizeof(MtTlvHdr) == 4);

typedef struct MtDevInfoReq {
    u8  omac_idx;
    u8  band_idx;
    u16 pad;
    u16 tag;
    u16 len;
    u8  active;
    u8  link_idx;
    u8  omac_addr[6];
} MtDevInfoReq;
MT_STATIC_ASSERT(MtDevInfoReq_sz, sizeof(MtDevInfoReq) == 16);

typedef struct MtBssBasicTlv {
    u16 tag;
    u16 len;
    u8  active;
    u8  omac_idx;
    u8  hw_bss_idx;
    u8  band_idx;
    u32 conn_type;
    u8  conn_state;
    u8  wmm_idx;
    u8  bssid[6];
    u16 bmc_tx_wlan_idx;
    u16 bcn_interval;
    u8  dtim_period;
    u8  phymode;
    u16 sta_idx;
    u16 nonht_basic_phy;
    u8  phymode_ext;
    u8  link_idx;
} MtBssBasicTlv;
MT_STATIC_ASSERT(MtBssBasicTlv_sz, sizeof(MtBssBasicTlv) == 32);

typedef struct MtBssQosTlv {
    u16 tag;
    u16 len;
    u8  qos;
    u8  pad[3];
} MtBssQosTlv;
MT_STATIC_ASSERT(MtBssQosTlv_sz, sizeof(MtBssQosTlv) == 8);

typedef struct MtBssRlmTlv {
    u16 tag;
    u16 len;
    u8  control_channel;
    u8  center_chan;
    u8  center_chan2;
    u8  bw;
    u8  tx_streams;
    u8  rx_streams;
    u8  short_st;
    u8  ht_op_info;
    u8  sco;
    u8  band;
    u8  pad[2];
} MtBssRlmTlv;
MT_STATIC_ASSERT(MtBssRlmTlv_sz, sizeof(MtBssRlmTlv) == 16);

typedef struct MtBssPsTlv {
    u16 tag;
    u16 len;
    u8  ps_state;            /* 0 = awake, 1 = static PS, 2 = dynamic PS */
    u8  pad[3];
} MtBssPsTlv;
MT_STATIC_ASSERT(MtBssPsTlv_sz, sizeof(MtBssPsTlv) == 8);

typedef struct MtStaReqHdr {
    u8  bss_idx;
    u8  wlan_idx_lo;
    u16 tlv_num;
    u8  is_tlv_append;
    u8  muar_idx;
    u8  wlan_idx_hi;
    u8  rsv;
} MtStaReqHdr;
MT_STATIC_ASSERT(MtStaReqHdr_sz, sizeof(MtStaReqHdr) == 8);

typedef struct MtStaRecBasic {
    u16 tag;
    u16 len;
    u32 conn_type;
    u8  conn_state;
    u8  qos;
    u16 aid;
    u8  peer_addr[6];
    u16 extra_info;
} MtStaRecBasic;
MT_STATIC_ASSERT(MtStaRecBasic_sz, sizeof(MtStaRecBasic) == 20);

typedef struct MtStaRecPhy {
    u16 tag;
    u16 len;
    u16 basic_rate;
    u8  phy_type;
    u8  ampdu;
    u8  rts_policy;
    u8  rcpi;
    u8  max_ampdu_len;
    u8  rsv;
} MtStaRecPhy;
MT_STATIC_ASSERT(MtStaRecPhy_sz, sizeof(MtStaRecPhy) == 12);

#define RA_LEGACY_CCK(v)                 MT_PREP(3, 0, (v))
#define RA_LEGACY_OFDM(v)                MT_PREP(13, 6, (v))

typedef struct MtStaRecRaInfo {
    u16 tag;
    u16 len;
    u16 legacy;
    u8  rx_mcs_bitmask[10];
} MtStaRecRaInfo;
MT_STATIC_ASSERT(MtStaRecRaInfo_sz, sizeof(MtStaRecRaInfo) == 16);

typedef struct MtStaRecState {
    u16 tag;
    u16 len;
    u32 flags;
    u8  state;
    u8  vht_opmode;
    u8  action;
    u8  rsv;
} MtStaRecState;
MT_STATIC_ASSERT(MtStaRecState_sz, sizeof(MtStaRecState) == 12);

typedef struct MtWtblReqHdr {
    u8  wlan_idx_lo;
    u8  operation;
    u16 tlv_num;
    u8  wlan_idx_hi;
    u8  rsv[3];
} MtWtblReqHdr;
MT_STATIC_ASSERT(MtWtblReqHdr_sz, sizeof(MtWtblReqHdr) == 8);

typedef struct MtWtblGeneric {
    u16 tag;
    u16 len;
    u8  peer_addr[6];
    u8  muar_idx;
    u8  skip_tx;
    u8  cf_ack;
    u8  qos;
    u8  mesh;
    u8  adm;
    u16 partial_aid;
    u8  baf_en;
    u8  aad_om;
} MtWtblGeneric;
MT_STATIC_ASSERT(MtWtblGeneric_sz, sizeof(MtWtblGeneric) == 20);

typedef struct MtWtblRx {
    u16 tag;
    u16 len;
    u8  rcid;
    u8  rca1;
    u8  rca2;
    u8  rv;
    u8  rsv[4];
} MtWtblRx;
MT_STATIC_ASSERT(MtWtblRx_sz, sizeof(MtWtblRx) == 12);

typedef struct MtWtblHdrTrans {
    u16 tag;
    u16 len;
    u8  to_ds;
    u8  from_ds;
    u8  no_rx_trans;
    u8  rsv;
} MtWtblHdrTrans;
MT_STATIC_ASSERT(MtWtblHdrTrans_sz, sizeof(MtWtblHdrTrans) == 8);

typedef struct MtWtblSmps {
    u16 tag;
    u16 len;
    u8  smps;
    u8  rsv[3];
} MtWtblSmps;
MT_STATIC_ASSERT(MtWtblSmps_sz, sizeof(MtWtblSmps) == 8);

typedef struct MtSecKey {
    u8 cipher_id;
    u8 cipher_len;
    u8 key_id;
    u8 key_len;
    u8 key[32];
} MtSecKey;
MT_STATIC_ASSERT(MtSecKey_sz, sizeof(MtSecKey) == 36);

typedef struct MtStaRecSec {
    u16      tag;
    u16      len;
    u8       add;            /* 0 = SET_KEY, 1 = DISABLE_KEY */
    u8       n_cipher;
    u8       rsv[2];
    MtSecKey key[2];
} MtStaRecSec;
MT_STATIC_ASSERT(MtStaRecSec_sz, sizeof(MtStaRecSec) == 80);

/* ----------------------------------------------------------- Channel / Scan / EDCA / Config */

#define MT_SCAN_IE_LEN                   600u
#define MT_SCAN_FUNC_SPLIT_SCAN          MT_BIT(5)

typedef struct MtScanSsid {
    u32 ssid_len;
    u8  ssid[32];
} MtScanSsid;
MT_STATIC_ASSERT(MtScanSsid_sz, sizeof(MtScanSsid) == 36);

typedef struct MtScanChan {
    u8 band;                 /* 1: 2.4GHz, 2: 5GHz, 3: 6GHz */
    u8 channel_num;
} MtScanChan;
MT_STATIC_ASSERT(MtScanChan_sz, sizeof(MtScanChan) == 2);

typedef struct MtHwScanReq {
    u8         seq_num;
    u8         bss_idx;
    u8         scan_type;
    u8         ssid_type;
    u8         ssids_num;
    u8         probe_req_num;
    u8         scan_func;
    u8         version;
    MtScanSsid ssids[4];
    u16        probe_delay_time;
    u16        channel_dwell_time;
    u16        timeout_value;
    u8         channel_type;
    u8         channels_num;
    MtScanChan channels[32];
    u16        ies_len;
    u8         ies[MT_SCAN_IE_LEN];
    u8         ext_channels_num;
    u8         ext_ssids_num;
    u16        channel_min_dwell_time;
    MtScanChan ext_channels[32];
    MtScanSsid ext_ssids[6];
    u8         bssid[6];
    u8         random_mac[6];
    u8         pad[63];
    u8         ssid_type_ext;
} MtHwScanReq;
MT_STATIC_ASSERT(MtHwScanReq_sz, sizeof(MtHwScanReq) == 1186);

typedef struct MtChanDomainHdr {
    u8 alpha2[4];
    u8 bw_2g;
    u8 bw_5g;
    u8 bw_6g;
    u8 pad;
    u8 n_2ch;
    u8 n_5ch;
    u8 n_6ch;
    u8 pad2;
} MtChanDomainHdr;
MT_STATIC_ASSERT(MtChanDomainHdr_sz, sizeof(MtChanDomainHdr) == 12);

#define MT_CHAN_FLAG_NO_IR               MT_BIT(1)
#define MT_CHAN_FLAG_RADAR               MT_BIT(3)

typedef struct MtChanDomainEntry {
    u16 hw_value;
    u16 pad;
    u32 flags;
} MtChanDomainEntry;
MT_STATIC_ASSERT(MtChanDomainEntry_sz, sizeof(MtChanDomainEntry) == 8);

typedef struct MtChanInfoReq {
    u8  control_ch;
    u8  center_ch;
    u8  bw;
    u8  tx_streams_num;
    u8  rx_streams;
    u8  switch_reason;
    u8  band_idx;
    u8  center_ch2;
    u16 cac_case;
    u8  channel_band;
    u8  rsv0;
    u32 outband_freq;
    u8  txpower_drop;
    u8  ap_bw;
    u8  ap_center_ch;
    u8  rsv1[57];
} MtChanInfoReq;
MT_STATIC_ASSERT(MtChanInfoReq_sz, sizeof(MtChanInfoReq) == 76);

typedef struct MtEdcaEntry {
    u16 cw_min;
    u16 cw_max;
    u16 txop;
    u16 aifs;
    u8  guardtime;
    u8  acm;
} MtEdcaEntry;
MT_STATIC_ASSERT(MtEdcaEntry_sz, sizeof(MtEdcaEntry) == 10);

typedef struct MtEdcaReq {
    MtEdcaEntry edca[4];
    u8          bss_idx;
    u8          qos;
    u8          wmm_idx;
    u8          pad;
} MtEdcaReq;
MT_STATIC_ASSERT(MtEdcaReq_sz, sizeof(MtEdcaReq) == 44);

typedef struct MtRxFilterReq {
    u8  rsv[4];
    u8  mode;
    u8  rsv2[3];
    u32 fif;
    u32 bit_map;
    u8  bit_op;
    u8  pad[51];
} MtRxFilterReq;
MT_STATIC_ASSERT(MtRxFilterReq_sz, sizeof(MtRxFilterReq) == 68);

typedef struct MtChipConfigReq {
    u16  id;
    u8   type;
    u8   resp_type;
    u16  data_size;
    u16  resv;
    char data[320];
} MtChipConfigReq;
MT_STATIC_ASSERT(MtChipConfigReq_sz, sizeof(MtChipConfigReq) == 328);

#pragma pack(pop)
