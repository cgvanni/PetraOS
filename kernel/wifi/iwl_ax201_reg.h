/* iwl_ax201_reg.h -- Hardware registers, Gen2 TFH DMA structures, and MVM API-77
 * firmware command layouts for Intel 22000-series Wi-Fi 6 adapters (AX201 / AX200).
 *
 * Layout and bitfields follow Intel's dual BSD/GPL iwlwifi / OpenBSD iwx(4) specs.
 * All packed wire structs carry compile-time sizeof() checks.
 */
#pragma once
#include "kernel.h"

/* ----------------------------------------------------------- PCI IDs & Caps */
#define PCI_VENDOR_INTEL            0x8086u
#define PCI_DEV_IWL_AX200           0x2723u
#define PCI_DEV_IWL_AX201_CML_LP    0x02F0u
#define PCI_DEV_IWL_AX201_CML_H     0x06F0u
#define PCI_DEV_IWL_AX201_ICL       0x34F0u
#define PCI_DEV_IWL_AX201_JSL       0x3DF0u
#define PCI_DEV_IWL_AX201_TGL_H     0x43F0u
#define PCI_DEV_IWL_AX201_JSL2      0x4DF0u
#define PCI_DEV_IWL_AX201_TGL_LP    0xA0F0u

#ifndef PCI_BASE_CLASS_NETWORK
#define PCI_BASE_CLASS_NETWORK      0x02
#endif
#ifndef PCI_CLASS_NETWORK_OTHER
#define PCI_CLASS_NETWORK_OTHER     0x0280
#endif
#ifndef PCI_CAP_ID_MSI
#define PCI_CAP_ID_MSI              0x05
#endif
#ifndef PCI_CAP_ID_EXP
#define PCI_CAP_ID_EXP              0x10
#endif
#ifndef PCI_CAP_ID_MSIX
#define PCI_CAP_ID_MSIX             0x11
#endif
#ifndef PCI_EXP_DEVCTL2
#define PCI_EXP_DEVCTL2             0x28u
#endif
#ifndef PCI_EXP_DEVCTL2_LTR_EN
#define PCI_EXP_DEVCTL2_LTR_EN      (1u << 10)
#endif

/* ----------------------------------------------------------- CSR Registers */
#define IWL_CSR_HW_IF_CONFIG        0x000u
#define IWL_CSR_INT_COALESCING      0x004u
#define IWL_CSR_INT_PERIODIC        0x005u
#define IWL_CSR_INT                 0x008u
#define IWL_CSR_INT_MASK            0x00Cu
#define IWL_CSR_FH_INT_STATUS       0x010u
#define IWL_CSR_RESET               0x020u
#define IWL_CSR_GP_CNTRL            0x024u
#define IWL_CSR_HW_REV              0x028u
#define IWL_CSR_GIO_REG             0x03Cu
#define IWL_CSR_CTXT_INFO_BA        0x040u
#define IWL_CSR_UCODE_DRV_GP1_CLR   0x05Cu
#define IWL_CSR_MBOX_SET_REG        0x088u
#define IWL_CSR_HW_RF_ID            0x09Cu
#define IWL_CSR_DRAM_INT_TBL        0x0A0u
#define IWL_CSR_MAC_SHADOW_CTRL     0x0A8u
#define IWL_CSR_GIO_CHICKEN_BITS    0x100u
#define IWL_CSR_DBG_HPET_MEM        0x240u
#define IWL_CSR_DBG_LINK_PWR_MGMT   0x250u
#define IWL_CSR_MAC_ADDR0_OTP       0x380u
#define IWL_CSR_MAC_ADDR1_OTP       0x384u
#define IWL_CSR_MAC_ADDR0_STRAP     0x388u
#define IWL_CSR_MAC_ADDR1_STRAP     0x38Cu

/* HBUS indirect PRPH / SRAM / doorbell registers */
#define IWL_HBUS_TARG_PRPH_WADDR    0x444u
#define IWL_HBUS_TARG_PRPH_RADDR    0x448u
#define IWL_HBUS_TARG_PRPH_WDAT     0x44Cu
#define IWL_HBUS_TARG_PRPH_RDAT     0x450u
#define IWL_HBUS_TARG_WRPTR         0x460u

/* RFH direct trigger register */
#define IWL_RFH_Q0_FRBDCB_WIDX_TRG  0x1C80u

/* MSI-X CSR registers */
#define IWL_CSR_MSIX_BASE           0x2000u
#define IWL_CSR_MSIX_FH_CAUSES      (IWL_CSR_MSIX_BASE + 0x800u)
#define IWL_CSR_MSIX_FH_MASK        (IWL_CSR_MSIX_BASE + 0x804u)
#define IWL_CSR_MSIX_HW_CAUSES      (IWL_CSR_MSIX_BASE + 0x808u)
#define IWL_CSR_MSIX_HW_MASK        (IWL_CSR_MSIX_BASE + 0x80Cu)
#define IWL_CSR_MSIX_AUTOMASK_ST    (IWL_CSR_MSIX_BASE + 0x810u)
#define IWL_CSR_MSIX_RX_IVAR(q)     (IWL_CSR_MSIX_BASE + 0x880u + (u32)(q))
#define IWL_CSR_MSIX_IVAR(c)        (IWL_CSR_MSIX_BASE + 0x890u + (u32)(c))
#define IWL_MSIX_NON_AUTO_CLEAR     (1u << 7)

/* PRPH registers (accessed via HBUS_TARG_PRPH_* with 24-bit mask) */
#define IWL_HPM_DEBUG               0xA03440u
#define IWL_HPM_HIPM_GEN_CFG        0xA03458u
#define IWL_HPM_UMAC_LTR            0xA03480u
#define IWL_HPM_MAC_LTR_CSR         0xA0348Cu
#define IWL_PREG_PRPH_WPROT_22000   0xA04D00u
#define IWL_UREG_CHICK              0xA05C00u
#define IWL_UREG_CPU_INIT_RUN       0xA05C44u
#define IWL_RFH_GEN_STATUS          0xA09808u
#define IWL_RFH_RXF_DMA_CFG         0xA09820u

/* CSR / PRPH bits */
#define IWL_CSR_HW_IF_HAP_WAKE_L1A  0x00080000u
#define IWL_CSR_HW_IF_NIC_READY     0x00400000u
#define IWL_CSR_HW_IF_PREPARE       0x08000000u
#define IWL_CSR_HW_IF_ENABLE_PME    0x10000000u
#define IWL_CSR_HW_IF_CFG_MASK      0x0000FF0Fu
#define CSR_HW_IF_CONFIG_REG_POS_MAC_STEP  2
#define CSR_HW_IF_CONFIG_REG_POS_PHY_TYPE  10
#define CSR_HW_IF_CONFIG_REG_POS_PHY_DASH  12
#define CSR_HW_IF_CONFIG_REG_POS_PHY_STEP  14

#define CSR_UCODE_SW_BIT_RFKILL            (1u << 1)
#define CSR_UCODE_DRV_GP1_BIT_CMD_BLOCKED  (1u << 2)

#define IWL_CSR_MBOX_OS_ALIVE       0x20u
#define IWL_CSR_RESET_SW_RESET      0x00000080u
#define IWL_CSR_RESET_MASTER_DIS    0x00000100u
#define IWL_CSR_RESET_STOP_MASTER   0x00000200u

#define IWL_GP_MAC_CLOCK_READY      0x00000001u
#define IWL_GP_INIT_DONE            0x00000004u
#define IWL_GP_MAC_ACCESS_REQ       0x00000008u
#define IWL_GP_GOING_TO_SLEEP       0x00000010u
#define IWL_GP_RFKILL_WAKE_L1A      0x04000000u
#define IWL_GP_HW_RF_KILL_SW        0x08000000u

#define IWL_GIO_L0S_DISABLED        0x00000002u
#define IWL_GIO_CHICKEN_L1A_NO_L0S  0x00800000u
#define IWL_DBG_HPET_VAL            0xFFFF0000u
#define IWL_DBG_LINK_PWR_DIS        0x00000080u
#define IWL_PERSISTENCE_BIT         (1u << 12)
#define IWL_PREG_WFPM_ACCESS        (1u << 12)
#define IWL_HIPM_PG_EN              (1u << 0)
#define IWL_HIPM_SLP_EN             (1u << 1)
#define IWL_HIPM_FORCE_ACTIVE       (1u << 10)
#define IWL_UREG_CHICK_MSI_EN       (1u << 24)
#define IWL_UREG_CHICK_MSIX_EN      (1u << 25)
#define IWL_RXF_DMA_IDLE            (1u << 31)
#define IWL_HOST_INT_TIMEOUT_DEF    0x40u

/* Hardware revision & RF ID decoding */
#define IWL_HW_REV_DASH(v)          ((v) & 0x3u)
#define IWL_HW_REV_STEP(v)          (((v) >> 2) & 0x3u)
#define IWL_HW_REV_TYPE(v)          (((v) >> 4) & 0xFFFu)
#define IWL_HW_REV_QU_B0            0x334u
#define IWL_HW_REV_QU_C0            0x338u
#define IWL_HW_REV_QUZ              0x354u
#define IWL_HW_RFID_TYPE(v)         (((v) >> 12) & 0xFFFu)
#define IWL_RF_TYPE_JF1             0x105u
#define IWL_RF_TYPE_JF2             0x105u
#define IWL_RF_TYPE_HR1             0x10Cu
#define IWL_RF_TYPE_HR2             0x10Au

/* Legacy INT bits (MSI fallback) */
#define IWL_INT_ALIVE               (1u << 0)
#define IWL_INT_SW_RX               (1u << 3)
#define IWL_INT_RF_KILL             (1u << 7)
#define IWL_INT_SW_ERR              (1u << 25)
#define IWL_INT_FH_TX               (1u << 27)
#define IWL_INT_RX_PERIODIC         (1u << 28)
#define IWL_INT_HW_ERR              (1u << 29)
#define IWL_INT_FH_RX               (1u << 31)
#define IWL_INT_INI_MASK            (IWL_INT_FH_RX | IWL_INT_HW_ERR | IWL_INT_FH_TX | \
                                     IWL_INT_SW_ERR | IWL_INT_RF_KILL | IWL_INT_SW_RX | IWL_INT_ALIVE)
#define IWL_FH_INT_RX_MASK          ((1u << 30) | (1u << 17) | (1u << 16))
#define IWL_FH_INT_TX_MASK          ((1u << 1) | (1u << 0))
#define IWL_INT_PERIODIC_DIS        0x00u
#define IWL_INT_PERIODIC_ENA        0xFFu

/* MSI-X cause bits & IVAR indices */
#define IWL_MSIX_FH_Q0              (1u << 0)
#define IWL_MSIX_FH_Q1              (1u << 1)
#define IWL_MSIX_FH_D2S_CH0         (1u << 16)
#define IWL_MSIX_FH_D2S_CH1         (1u << 17)
#define IWL_MSIX_FH_S2D             (1u << 19)
#define IWL_MSIX_FH_ERR             (1u << 21)

#define IWL_MSIX_HW_ALIVE           (1u << 0)
#define IWL_MSIX_HW_WAKEUP          (1u << 1)
#define IWL_MSIX_HW_RESET_DONE      (1u << 2)
#define IWL_MSIX_HW_TOP_FATAL       (1u << 3)
#define IWL_MSIX_HW_SW_ERR_V2       (1u << 5)
#define IWL_MSIX_HW_CT_KILL         (1u << 6)
#define IWL_MSIX_HW_RF_KILL         (1u << 7)
#define IWL_MSIX_HW_PERIODIC        (1u << 8)
#define IWL_MSIX_HW_SW_ERR          (1u << 25)
#define IWL_MSIX_HW_SCD             (1u << 26)
#define IWL_MSIX_HW_FH_TX           (1u << 27)
#define IWL_MSIX_HW_HW_ERR          (1u << 29)
#define IWL_MSIX_HW_HAP             (1u << 30)

#define IWL_IVAR_D2S_CH0            0x00u
#define IWL_IVAR_D2S_CH1            0x01u
#define IWL_IVAR_S2D                0x03u
#define IWL_IVAR_FH_ERR             0x05u
#define IWL_IVAR_ALIVE              0x10u
#define IWL_IVAR_WAKEUP             0x11u
#define IWL_IVAR_RESET_DONE         0x12u
#define IWL_IVAR_SW_ERR_V2          0x15u
#define IWL_IVAR_CT_KILL            0x16u
#define IWL_IVAR_RF_KILL            0x17u
#define IWL_IVAR_PERIODIC           0x18u
#define IWL_IVAR_SW_ERR             0x29u
#define IWL_IVAR_SCD                0x2Au
#define IWL_IVAR_FH_TX              0x2Bu
#define IWL_IVAR_HW_ERR             0x2Du
#define IWL_IVAR_HAP                0x2Eu

/* ----------------------------------------------------------- TLV Firmware */
#define IWL_TLV_UCODE_MAGIC         0x0A4C5749u
#define IWL_TLV_SEC_RT              19u
#define IWL_TLV_DEF_CALIB           22u
#define IWL_TLV_PHY_SKU             23u
#define IWL_TLV_API_CHANGES_SET     29u
#define IWL_TLV_ENABLED_CAPA        30u
#define IWL_TLV_N_SCAN_CHANNELS     31u
#define IWL_TLV_FW_VERSION          36u
#define IWL_TLV_CMD_VERSIONS        48u
#define IWL_CPU1_CPU2_SEP           0xFFFFCCCCu
#define IWL_PAGING_SEP              0xAAAABBBBu
#define IWL_MAX_DRAM_ENTRY          64
#define IWL_MAX_SECTS               69
#define IWL_FW_CMD_VER_UNKNOWN      99u

#define FW_PHY_CFG_RADIO_TYPE_POS   0
#define FW_PHY_CFG_RADIO_TYPE       0x00000003u
#define FW_PHY_CFG_RADIO_STEP_POS   2
#define FW_PHY_CFG_RADIO_STEP       0x0000000Cu
#define FW_PHY_CFG_RADIO_DASH_POS   4
#define FW_PHY_CFG_RADIO_DASH       0x00000030u
#define FW_PHY_CFG_TX_CHAIN_POS     16
#define FW_PHY_CFG_TX_CHAIN         0x000F0000u
#define FW_PHY_CFG_RX_CHAIN_POS     20
#define FW_PHY_CFG_RX_CHAIN         0x00F00000u

#define IWL_INIT_NVM                1u

#define NVM_MAC_SKU_FLAGS_BAND_2_4_ENABLED  (1u << 0)
#define NVM_MAC_SKU_FLAGS_BAND_5_2_ENABLED  (1u << 1)
#define NVM_MAC_SKU_FLAGS_802_11N_ENABLED   (1u << 2)
#define NVM_MAC_SKU_FLAGS_802_11AC_ENABLED  (1u << 3)

#define SOC_CONFIG_CMD_FLAGS_DISCRETE       1u
#define SOC_CONFIG_CMD_FLAGS_LOW_LATENCY    2u
#define LTR_CFG_FLAG_FEATURE_ENABLE         1u

#define IWL_CFG_TRANS_LTR_DELAY_2500US      2u
#define IWL_CFG_TRANS_LTR_DELAY_1820US      3u

#define IWL_INVALID_STA                     0xFFu
#define IWL_SCAN_PRIORITY_EXT_6             6u
#define IWL_UMAC_SCAN_GEN_FLAGS_V2_PASS_ALL            (1u << 1)
#define IWL_UMAC_SCAN_GEN_FLAGS_V2_NTFY_ITER_COMPLETE  (1u << 2)
#define IWL_UMAC_SCAN_GEN_FLAGS_V2_ADAPTIVE_DWELL      (1u << 7)
#define IWL_UMAC_SCAN_GEN_FLAGS_V2_FORCE_PASSIVE       (1u << 11)
#define IWL_SCAN_CHANNEL_FLAG_ENABLE_CHAN_ORDER        (1u << 5)
#define IWL_SCAN_DWELL_ACTIVE               10
#define IWL_SCAN_DWELL_PASSIVE              110
#define IWL_SCAN_ADWELL_DEFAULT_LB_N_APS    2
#define IWL_SCAN_ADWELL_DEFAULT_HB_N_APS    8
#define IWL_SCAN_ADWELL_DEFAULT_N_APS_SOCIAL 10
#define IWL_SCAN_ADWELL_MAX_BUDGET_FULL_SCAN 300
#define IWL_SCAN_ADWELL_N_APS_GO_FRIENDLY   10
#define IWL_SCAN_ADWELL_N_APS_SOCIAL_CHS    2
#define SCAN_MAX_NUM_CHANS_V3               67

#define PHY_BAND_5                          0u
#define PHY_BAND_24                         1u
#define PHY_RX_CHAIN_VALID_POS              1
#define PHY_RX_CHAIN_CNT_POS                10
#define PHY_RX_CHAIN_MIMO_CNT_POS           12

#define FW_MAC_TYPE_BSS_STA                 5u
#define MAC_FLG_SHORT_SLOT                  (1u << 4)
#define MAC_FILTER_ACCEPT_GRP               (1u << 2)
#define MAC_FILTER_IN_BEACON                (1u << 6)

#define IWL_GEN2_EDCA_TX_FIFO_BK            1
#define IWL_GEN2_EDCA_TX_FIFO_BE            2
#define IWL_GEN2_EDCA_TX_FIFO_VI            3
#define IWL_GEN2_EDCA_TX_FIFO_VO            4

#define IWL_STA_LINK                        0
#define STA_FLG_MAX_AGG_SIZE_MSK            (0xFu << 19)
#define STA_FLG_MAX_AGG_SIZE_64K            (3u << 19)
#define STA_FLG_AGG_MPDU_DENS_MSK           (7u << 23)
#define STA_FLG_AGG_MPDU_DENS_8US           (6u << 23)
#define STA_FLG_FAT_EN_MSK                  (3u << 26)
#define STA_FLG_MIMO_EN_MSK                 (3u << 28)
#define IWL_ADD_STA_STATUS_MASK             0xFFu
#define TX_QUEUE_CFG_ENABLE_QUEUE           1u

#define SF_FULL_ON                          1u
#define SF_W_MARK_LEGACY                    4096u
#define IWL_MVM_DEFAULT_PS_RX_DATA_TIMEOUT  100000
#define IWL_MVM_DEFAULT_PS_TX_DATA_TIMEOUT  100000

#define IWL_TLC_MNG_MODE_NON_HT             0u
#define IWL_TLC_MNG_MODE_HT                 1u
#define IWL_TLC_MNG_CHAIN_A_MSK             1u

/* Key API / CAPA bit indices (exact OpenBSD iwx(4) / Linux iwlwifi bits) */
#define IWL_API_WIFI_MCC_UPDATE     9u
#define IWL_API_REGULATORY_NVM_V4   48u
#define IWL_API_REDUCED_SCAN_CFG    56u
#define IWL_API_SCAN_EXT_CHAN_VER   58u
#define IWL_CAPA_LAR_SUPPORT        1u
#define IWL_CAPA_DS_PARAM_IE        9u
#define IWL_CAPA_DQA_SUPPORT        12u
#define IWL_CAPA_CDB_SUPPORT        40u
#define IWL_CAPA_ULTRA_HB_CHANNELS  48u
#define IWL_CAPA_CT_KILL_BY_FW      74u
#define IWL_CAPA_MCC_11AX           89u

/* ----------------------------------------------------------- Ring Sizes */
#define IWL_RX_RING_COUNT           512u
#define IWL_RBUF_SIZE               4096u
#define IWL_TX_RING_COUNT           256u
#define IWL_TFH_NUM_TBS             25
#define IWL_FIRST_TB_SIZE           20u
#define IWL_BC_TBL_SIZE             (256 + 64)
#define IWL_DQA_CMD_Q               0
#define IWL_DQA_DATA_Q              1
#define IWL_NUM_TXQ                 2
#define IWL_STATION_ID              0u
#define IWL_MGMT_TID                15u

#define IWL_CTXT_RB_CB_SIZE_POS     4u
#define IWL_CTXT_TFD_LONG           (1u << 8)
#define IWL_CTXT_RB_SIZE_POS        9u
#define IWL_CTXT_RB_SIZE_4K         4u

/* ----------------------------------------------------------- Command IDs */
#define IWL_GRP_LEGACY              0x00u
#define IWL_GRP_LONG                0x01u
#define IWL_GRP_SYSTEM              0x02u
#define IWL_GRP_MAC_CONF            0x03u
#define IWL_GRP_PHY_OPS             0x04u
#define IWL_GRP_DATA_PATH           0x05u
#define IWL_GRP_REG_NVM             0x0Cu

#define IWL_WIDE_ID(g, op)          (((u32)(g) << 8) | (u32)(op))
#define IWL_WIDE_ID_VER(g, op, v)   (((u32)(v) << 16) | ((u32)(g) << 8) | (u32)(op))

/* Legacy / Long group opcodes */
#define IWL_CMD_ALIVE               0x01u
#define IWL_CMD_REPLY_ERROR         0x02u
#define IWL_CMD_INIT_COMPLETE       0x04u
#define IWL_CMD_PHY_CONTEXT         0x08u
#define IWL_CMD_SCAN_CFG            0x0Cu
#define IWL_CMD_SCAN_REQ_UMAC       0x0Du
#define IWL_CMD_SCAN_ABORT_UMAC     0x0Eu
#define IWL_CMD_SCAN_COMPLETE_UMAC  0x0Fu
#define IWL_CMD_ADD_STA_KEY         0x17u
#define IWL_CMD_ADD_STA             0x18u
#define IWL_CMD_REMOVE_STA          0x19u
#define IWL_CMD_TX                  0x1Cu
#define IWL_CMD_SCD_QUEUE_CFG       0x1Du
#define IWL_CMD_TXPATH_FLUSH        0x1Eu
#define IWL_CMD_MAC_CONTEXT         0x28u
#define IWL_CMD_BINDING_CONTEXT     0x2Bu
#define IWL_CMD_PHY_CFG             0x6Au
#define IWL_CMD_POWER_TABLE         0x77u
#define IWL_CMD_TX_ANT_CFG          0x98u
#define IWL_CMD_BT_CONFIG           0x9Bu
#define IWL_CMD_MAC_PM_POWER_TABLE  0xA9u
#define IWL_CMD_SCAN_ITER_COMPLETE  0xB5u
#define IWL_CMD_RX_PHY              0xC0u
#define IWL_CMD_RX_MPDU             0xC1u
#define IWL_CMD_MCC_UPDATE          0xC8u
#define IWL_CMD_MCAST_FILTER        0xD0u
#define IWL_CMD_SF_CFG              0xD1u
#define IWL_CMD_BEACON_FILTER       0xD2u
#define IWL_CMD_LTR_CONFIG          0xEEu

/* Wide-group opcodes */
#define IWL_SYS_SOC_CFG             0x01u
#define IWL_SYS_INIT_EXT_CFG        0x03u
#define IWL_MAC_SESSION_PROT        0x05u
#define IWL_MAC_SESSION_PROT_NOTIF  0xFBu
#define IWL_PHY_TEMP_THS            0x04u
#define IWL_DP_DQA_ENABLE           0x00u
#define IWL_DP_RLC_CFG              0x08u
#define IWL_DP_TLC_MNG_CFG          0x0Fu
#define IWL_DP_SCD_QUEUE_CFG        0x17u
#define IWL_DP_SEC_KEY              0x18u
#define IWL_DP_TLC_MNG_NOTIF        0xF7u

#define IWL_SCD_QUEUE_ADD           0u
#define IWL_SCD_QUEUE_REMOVE        1u

#define IWL_SEC_KEY_CCMP            0x02u
#define IWL_SEC_KEY_MCAST           0x40u
#define IWL_NVM_ACCESS_COMPLETE     0x00u
#define IWL_NVM_GET_INFO            0x02u

#define IWL_ALIVE_STATUS_OK         0xCAFEu
#define IWL_CMD_FAILED_MSK          0x40u
#define IWL_RSCSR_SIZE_MSK          0x00003FFFu
#define IWL_RSCSR_INVALID           0x55550000u
#define IWL_RSCSR_ALIGN             0x40u

/* Context / STA / TX / RX flags */
#define IWL_CTXT_ADD                1u
#define IWL_CTXT_MODIFY             2u
#define IWL_CTXT_REMOVE             3u
#define IWL_CTXT_INVALID            0xFFFFFFFFu

#define IWL_RX_ST_CRC_OK            (1u << 0)
#define IWL_RX_ST_OVERRUN_OK        (1u << 1)
#define IWL_RX_ST_MIC_OK            (1u << 6)
#define IWL_RX_ST_SEC_CCM           (2u << 8)
#define IWL_RX_ST_SEC_MSK           (7u << 8)
#define IWL_RX_ST_DEC_DONE          (1u << 11)
#define IWL_RX_MFLG2_PAD            0x20u
#define IWL_RX_MFLG2_AMSDU          0x40u
#define IWL_RX_MPDU_AMSDU_SUBFRAME_IDX_MASK 0x7Fu

#define IWL_TX_FLG_CMD_RATE         (1u << 0)
#define IWL_TX_FLG_ENCRYPT_DIS      (1u << 1)
#define IWL_TX_FLG_HIGH_PRI         (1u << 2)
#define IWL_TX_OFFLD_MH_SIZE(x)     ((u16)((x) << 8))
#define IWL_TX_OFFLD_PAD            (1u << 13)

#define IWL_RATE_ANT_A              (1u << 14)
#define IWL_RATE_CCK_V2             (0u << 8)
#define IWL_RATE_OFDM_V2            (1u << 8)
#define IWL_RATE_CCK_V1             (1u << 9)
#define IWL_RATE_6M_PLCP            0x0Du
#define IWL_RATE_1M_PLCP            10u

#define IWL_STA_KEY_CCM             (2u << 0)
#define IWL_STA_KEY_WEP_MAP         (1u << 3)
#define IWL_STA_KEY_ID_POS          8u
#define IWL_STA_KEY_MCAST           (1u << 14)
#define IWL_ADD_STA_SUCCESS         0x01u

/* ----------------------------------------------------------- Packed Structs */
#pragma pack(push, 1)

typedef struct IwlContextInfo {
    /* version */
    u16 mac_id;
    u16 version;
    u16 size;
    u16 ver_rsvd;
    /* control */
    u32 control_flags;
    u32 ctrl_rsvd;
    u64 reserved0;
    /* rbd_cfg */
    u64 free_rbd_addr;
    u64 used_rbd_addr;
    u64 status_wr_ptr;
    /* hcmd_cfg */
    u64 cmd_queue_addr;
    u8  cmd_queue_size;
    u8  hcmd_rsvd[7];
    u32 reserved1[4];
    /* dump_cfg / edbg_cfg / pnvm_cfg */
    u64 core_dump_addr;
    u32 core_dump_size;
    u32 dump_rsvd;
    u64 early_debug_addr;
    u32 early_debug_size;
    u32 edbg_rsvd;
    u64 platform_nvm_addr;
    u32 platform_nvm_size;
    u32 pnvm_rsvd;
    u32 reserved2[16];
    /* dram */
    u64 umac_img[IWL_MAX_DRAM_ENTRY];
    u64 lmac_img[IWL_MAX_DRAM_ENTRY];
    u64 virtual_img[IWL_MAX_DRAM_ENTRY];
    u32 reserved3[16];
} IwlContextInfo;

typedef struct IwlTfhTb {
    u16 tb_len;
    u64 addr;
} IwlTfhTb;

typedef struct IwlTfhTfd {
    u16      num_tbs;
    IwlTfhTb tbs[IWL_TFH_NUM_TBS];
    u32      pad;
} IwlTfhTfd;

typedef struct IwlScdBcTbl {
    u16 tfd_offset[IWL_BC_TBL_SIZE];
} IwlScdBcTbl;

typedef struct IwlCmdHdr {
    u8 code;
    u8 flags;
    u8 idx;
    u8 qid;
} IwlCmdHdr;

typedef struct IwlCmdHdrWide {
    u8  opcode;
    u8  group_id;
    u8  idx;
    u8  qid;
    u16 length;
    u8  reserved;
    u8  version;
} IwlCmdHdrWide;

typedef struct IwlDeviceCmd {
    union {
        struct {
            IwlCmdHdr hdr;
            u8        data[320];
        } narrow;
        struct {
            IwlCmdHdrWide hdr;
            u8            data[316];
        } wide;
    };
} IwlDeviceCmd;

typedef struct IwlRbStatus {
    u16 closed_rb_num;
    u16 closed_fr_num;
    u16 finished_rb_num;
    u16 finished_fr_num;
    u32 unused;
} IwlRbStatus;

typedef struct IwlRxPkt {
    u32       len_n_flags;
    IwlCmdHdr hdr;
    u8        data[1];
} IwlRxPkt;

typedef struct IwlRxMpduDescV1 {
    u16 mpdu_len;
    u8  mac_flags1;
    u8  mac_flags2;
    u8  amsdu_info;
    u16 phy_info;
    u8  mac_phy_idx;
    u16 raw_csum;
    u16 l3l4_flags;
    u32 status;
    u32 reorder_data;
    /* v1 tail (28 bytes) */
    u32 rss_hash;
    u32 filter_match;
    u32 rate_n_flags;
    u8  energy_a;
    u8  energy_b;
    u8  channel;
    u8  mac_context;
    u32 gp2_on_air_rise;
    u32 tsf_lo;
    u32 tsf_hi;
} IwlRxMpduDescV1;

typedef struct IwlTxCmdGen2 {
    u16 len;
    u16 offload_assist;
    u32 flags;
    u32 pn_low;
    u16 pn_high;
    u16 aux_info;
    u32 rate_n_flags;
} IwlTxCmdGen2;

typedef struct IwlTxResp {
    u8  frame_count;
    u8  bt_kill_count;
    u8  failure_rts;
    u8  failure_frame;
    u32 initial_rate;
    u16 wireless_media_time;
    u8  pa_status;
    u8  pa_a[3], pa_b[3], pa_c[3];
    u16 meas_req_id;
    u8  reduced_tpc;
    u8  reserved;
    u32 tfd_info;
    u16 seq_ctl;
    u16 byte_cnt;
    u8  tlc_info;
    u8  ra_tid;
    u16 frame_ctrl;
    u16 tx_queue;
    u16 reserved2;
    u16 status;
    u16 sequence;
} IwlTxResp;

typedef struct IwlNvmGetInfoRsp {
    u32 gen_flags;
    u16 nvm_version;
    u8  board_type;
    u8  n_hw_addrs;
    u32 mac_sku_flags;
    u32 tx_chains;
    u32 rx_chains;
    u32 lar_enabled;
    u32 n_channels;
    u32 channel_profile[110];
} IwlNvmGetInfoRsp;

typedef struct IwlPhyCtxCmd {
    u32 id_and_color;
    u32 action;
    u8  band;
    u8  channel;
    u8  width;
    u8  ctrl_pos;
    u32 lmac_id;
    u32 rxchain_info;
    u32 dsp_cfg_flags;
    u32 reserved;
} IwlPhyCtxCmd;

typedef struct IwlPhyCtxCmdUhb {
    u32 id_and_color;
    u32 action;
    u32 channel;
    u8  band;
    u8  width;
    u8  ctrl_pos;
    u8  ci_rsvd;
    u32 lmac_id;
    u32 rxchain_info;
    u32 dsp_cfg_flags;
    u32 reserved;
} IwlPhyCtxCmdUhb;

typedef struct IwlRlcConfigCmd {
    u32 phy_id;
    u32 rx_chain_info;
    u32 rlc_rsvd;
    u32 chain_a_sad_mode;
    u32 chain_b_sad_mode;
    u32 sad_mac_id;
    u32 sad_rsvd;
    u8  flags;
    u8  reserved[3];
} IwlRlcConfigCmd;

typedef struct IwlAcQos {
    u16 cw_min;
    u16 cw_max;
    u8  aifsn;
    u8  fifos_mask;
    u16 edca_txop;
} IwlAcQos;

typedef struct IwlMacCtxCmd {
    u32      id_and_color;
    u32      action;
    u32      mac_type;
    u32      tsf_id;
    u8       node_addr[6];
    u16      rsvd_node;
    u8       bssid_addr[6];
    u16      rsvd_bssid;
    u32      cck_rates;
    u32      ofdm_rates;
    u32      protection_flags;
    u32      cck_short_preamble;
    u32      short_slot;
    u32      filter_flags;
    u32      qos_flags;
    IwlAcQos ac[5];
    /* STA union body (padded to 48 bytes to match max union member go/p2p_sta) */
    u32      is_assoc;
    u32      dtim_time;
    u64      dtim_tsf;
    u32      bi;
    u32      reserved1;
    u32      dtim_interval;
    u32      data_policy;
    u32      listen_interval;
    u32      assoc_id;
    u32      assoc_beacon_arrive_time;
    u32      union_pad;
} IwlMacCtxCmd;

typedef struct IwlBindingCmd {
    u32 id_and_color;
    u32 action;
    u32 macs[3];
    u32 phy;
    u32 lmac_id;
} IwlBindingCmd;

typedef struct IwlAddStaCmd {
    u8  add_modify;
    u8  awake_acs;
    u16 tid_disable_tx;
    u32 mac_id_n_color;
    u8  addr[6];
    u16 reserved2;
    u8  sta_id;
    u8  modify_mask;
    u16 reserved3;
    u32 station_flags;
    u32 station_flags_msk;
    u8  add_ba_tid;
    u8  rem_ba_tid;
    u16 add_ba_ssn;
    u16 sleep_tx_count;
    u8  sleep_state_flags;
    u8  station_type;
    u16 assoc_id;
    u16 beamform_flags;
    u32 tfd_queue_msk;
    u16 rx_ba_window;
    u8  sp_length;
    u8  uapsd_acs;
} IwlAddStaCmd;

typedef struct IwlTxqCfgCmd {
    u8  sta_id;
    u8  tid;
    u16 flags;
    u32 cb_size;
    u64 byte_cnt_addr;
    u64 tfdq_addr;
} IwlTxqCfgCmd;

typedef struct IwlScdQueueCfgCmd {
    u32 operation;
    union {
        struct {
            u32 sta_mask;
            u8  tid;
            u8  reserved[3];
            u32 flags;
            u32 cb_size;
            u64 bc_dram_addr;
            u64 tfdq_dram_addr;
        } add;
        struct {
            u32 sta_mask;
            u8  tid;
            u8  pad[27];
        } remove;
    } u;
} IwlScdQueueCfgCmd;

typedef struct IwlTxqCfgRsp {
    u16 queue_number;
    u16 flags;
    u16 write_pointer;
    u16 reserved;
} IwlTxqCfgRsp;

typedef struct IwlAddStaKeyCmd {
    u8  sta_id;
    u8  key_offset;
    u16 key_flags;
    u8  key[32];
    u8  rx_seq[16];
    u64 rx_mic_key;
    u64 tx_mic_key;
    u64 transmit_seq_cnt;
} IwlAddStaKeyCmd;

typedef struct IwlSecKeyCmd {
    u32 action;
    u32 sta_mask;
    u32 key_id;
    u32 key_flags;
    u8  key[32];
    u8  tkip_rx_mic[8];
    u8  tkip_tx_mic[8];
    u64 rx_seq;
    u64 tx_seq;
} IwlSecKeyCmd;

typedef struct IwlSessionProtCmd {
    u32 id_and_color;
    u32 action;
    u32 conf_id;
    u32 duration_tu;
    u32 repetition_count;
    u32 interval;
} IwlSessionProtCmd;

typedef struct IwlTlcCfgV4 {
    u8  sta_id;
    u8  rsvd[3];
    u8  max_ch_width;
    u8  mode;
    u8  chains;
    u8  sgi_ch_width_supp;
    u16 flags;
    u16 non_ht_rates;
    u16 ht_rates[2][3];
    u16 max_mpdu_len;
    u16 max_tx_op;
} IwlTlcCfgV4;

typedef struct IwlScanCfgCmd {
    u8  enable_cam;
    u8  enable_promisc;
    u8  bcast_sta_id;
    u8  reserved;
    u32 tx_chains;
    u32 rx_chains;
} IwlScanCfgCmd;

typedef struct IwlScanProbeSeg {
    u16 offset;
    u16 len;
} IwlScanProbeSeg;

typedef struct IwlScanChanCfgV2 {
    u32 flags;
    u8  channel_num;
    u8  band;
    u8  iter_count;
    u8  iter_interval;
} IwlScanChanCfgV2;

typedef struct IwlScanSchedPlan {
    u16 interval;
    u8  iter_count;
    u8  reserved;
} IwlScanSchedPlan;

typedef struct IwlScanReqUmacV14 {
    u32 uid;
    u32 ooc_priority;
    /* general_params_v10 (36 bytes) */
    u16 gen_flags;
    u8  gen_rsvd;
    u8  scan_start_mac_id;
    u8  active_dwell[2];
    u8  adwell_default_2g;
    u8  adwell_default_5g;
    u8  adwell_default_social;
    u8  gen_rsvd1;
    u16 adwell_max_budget;
    u32 max_out_of_time[2];
    u32 suspend_time[2];
    u32 scan_priority;
    u8  passive_dwell[2];
    u8  num_of_fragments[2];
    /* channel_params_v6 (4 + 67*8 = 540 bytes) */
    u8  ch_flags;
    u8  ch_count;
    u8  n_aps_override[2];
    IwlScanChanCfgV2 channels[67];
    /* periodic_params_v1 (12 bytes) */
    IwlScanSchedPlan sched[2];
    u16 sched_delay;
    u16 sched_rsvd2;
    /* probe_params_v4 */
    IwlScanProbeSeg preq_mac_hdr;
    IwlScanProbeSeg preq_band[3];
    IwlScanProbeSeg preq_common;
    u8  preq_buf[512];
    u8  short_ssid_num;
    u8  bssid_num;
    u16 probe_rsvd;
    struct { u8 id; u8 len; u8 ssid[32]; } direct_scan[20];
    u32 short_ssid[8];
    u8  bssid_array[16][6];
} IwlScanReqUmacV14;

typedef struct IwlSfCfgCmd {
    u32 state;
    u32 watermark[2];
    u32 long_delay_timeouts[5][2];
    u32 full_on_timeouts[5][2];
} IwlSfCfgCmd;

typedef struct IwlMcastFilterCmd {
    u8 filter_own;
    u8 port_id;
    u8 count;
    u8 pass_all;
    u8 bssid[6];
    u8 reserved[2];
} IwlMcastFilterCmd;

typedef struct IwlMacPowerCmd {
    u32 id_and_color;
    u16 flags;
    u16 keep_alive_seconds;
    u32 rx_data_timeout;
    u32 tx_data_timeout;
    u32 rx_data_timeout_uapsd;
    u32 tx_data_timeout_uapsd;
    u8  lprx_rssi_threshold;
    u8  skip_dtim_periods;
    u16 snooze_interval;
    u16 snooze_window;
    u8  snooze_step;
    u8  qndp_tid;
    u8  uapsd_ac_flags;
    u8  uapsd_max_sp;
    u8  heavy_tx_pkts;
    u8  heavy_rx_pkts;
    u8  heavy_tx_pct;
    u8  heavy_rx_pct;
    u8  limited_ps_thld;
    u8  reserved;
} IwlMacPowerCmd;

typedef struct IwlMccUpdateCmd {
    u16 mcc;
    u8  source_id;
    u8  reserved;
    u32 key;
    u32 reserved2[5];
} IwlMccUpdateCmd;

typedef struct IwlMccUpdateRespV4 {
    u32 status;
    u16 mcc;
    u16 cap;
    u16 time;
    u16 geo_info;
    u8  source_id;
    u8  reserved[3];
    u32 n_channels;
    u32 channels[1];
} IwlMccUpdateRespV4;

#pragma pack(pop)

/* Compile-time layout assertions against OpenBSD iwx(4) / Linux iwlwifi */
typedef char iwl_assert_tfd[(sizeof(IwlTfhTfd) == 256) ? 1 : -1];
typedef char iwl_assert_mpdu_v1[(sizeof(IwlRxMpduDescV1) == 48) ? 1 : -1];
typedef char iwl_assert_txcmd2[(sizeof(IwlTxCmdGen2) == 20) ? 1 : -1];
typedef char iwl_assert_phyctx[(sizeof(IwlPhyCtxCmd) == 28) ? 1 : -1];
typedef char iwl_assert_phyctx_uhb[(sizeof(IwlPhyCtxCmdUhb) == 32) ? 1 : -1];
typedef char iwl_assert_rlc[(sizeof(IwlRlcConfigCmd) == 32) ? 1 : -1];
typedef char iwl_assert_macctx[(sizeof(IwlMacCtxCmd) == 148) ? 1 : -1];
typedef char iwl_assert_bind[(sizeof(IwlBindingCmd) == 28) ? 1 : -1];
typedef char iwl_assert_sta[(sizeof(IwlAddStaCmd) == 48) ? 1 : -1];
typedef char iwl_assert_txqcfg[(sizeof(IwlTxqCfgCmd) == 24) ? 1 : -1];
typedef char iwl_assert_scdqcfg[(sizeof(IwlScdQueueCfgCmd) == 36) ? 1 : -1];
typedef char iwl_assert_stakey[(sizeof(IwlAddStaKeyCmd) == 76) ? 1 : -1];
typedef char iwl_assert_seckey[(sizeof(IwlSecKeyCmd) == 80) ? 1 : -1];
typedef char iwl_assert_tlcv4[(sizeof(IwlTlcCfgV4) == 28) ? 1 : -1];
typedef char iwl_assert_scan14[(sizeof(IwlScanReqUmacV14) == 1940) ? 1 : -1];
