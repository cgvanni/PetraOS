/* amdgpu_hdmi.c -- AMD DCN 3.1.4 (Phoenix / Hawk Point) HDMI DDC/I2C EDID reader,
 * CTA-861 AVI InfoFrame programmer, DMCUB firmware mailbox runner, and HDMI 1.4/2.0
 * TMDS (<= 600 MHz, with SCDC scrambling above 340 MHz) display modesetter.
 *
 * Register offsets, bit fields, and sequences follow MIT-licensed Linux 6.12
 * drivers/gpu/drm/amd/display/:
 *   - dc/dce/dce_i2c_hw.c, dc/link/protocols/link_ddc.c
 *   - dc/dcn30/dcn30_vpg.c, dc/dio/dcn314/dcn314_dio_stream_encoder.c
 *   - dc/link/link_dpms.c, dc/dml/dcn314/display_rq_dlg_calc_314.c
 *   - dmub/src/dmub_dcn31.c, dmub_dcn314.c, dmub_srv.c
 *   - dmub/inc/dmub_cmd.h, include/atomfirmware.h, amdgpu/ObjectID.h
 *   - include/asic_reg/dcn/dcn_3_1_4_{offset,sh_mask}.h
 *
 * Known gaps:
 *   - HDMI 1.4/2.0 TMDS up to 600 MHz (covers 1080p60/120, 1440p60/144, 4K30/60);
 *     HDMI 2.1 FRL (> 18 Gbps, e.g. 2560x1440@240) is not implemented.
 *   - 8-bit sRGB output on a single active DCN 3.1.4 pipe only.
 */
#include "amdgpu_int.h"

/* ------------------------------------------- Hardware bit fields & constants */

#define DCN314_DEFAULT_REFCLK 48000u /* Phoenix XTALIN = 48 MHz */
#define DCN314_NUM_DDC_LINES  5u
#define DCN314_DIG_REG_SHIFT  1u
#define HDMI_TMDS_LANE_COUNT  4u

/* DCN 3.1.4 DC_I2C bit fields (dcn_3_1_4_sh_mask.h) */
#define DC_I2C_CONTROL_GO_MASK              (1u << 0)
#define DC_I2C_CONTROL_SOFT_RESET_MASK      (1u << 1)
#define DC_I2C_CONTROL_SEND_RESET_MASK      (1u << 2)
#define DC_I2C_CONTROL_SW_STATUS_RESET_MASK (1u << 3)
#define DC_I2C_CONTROL_DDC_SELECT_SHIFT     8u
#define DC_I2C_CONTROL_DDC_SELECT_MASK      (7u << 8)
#define DC_I2C_CONTROL_DDC_LINE_BITS        7u
#define DC_I2C_CONTROL_TX_COUNT_SHIFT       20u
#define DC_I2C_CONTROL_TX_COUNT_MASK        (3u << 20)
#define DC_I2C_CONTROL_TX_COUNT_BITS        3u

#define DC_I2C_ARB_RW_STATUS_SHIFT     2u
#define DC_I2C_ARB_RW_STATUS_MASK      (3u << 2)
#define DC_I2C_ARB_RW_STATUS_DMCU_ONLY 2u
#define DC_I2C_ARB_SW_USE_REQ_MASK     (1u << 20)
#define DC_I2C_ARB_SW_DONE_MASK        (1u << 21)

#define DC_I2C_SW_STATUS_STATE_MASK        3u
#define DC_I2C_SW_STATUS_USED_BY_SW        1u
#define DC_I2C_SW_STATUS_DONE_MASK         (1u << 2)
#define DC_I2C_SW_STATUS_ABORTED_MASK      (1u << 4)
#define DC_I2C_SW_STATUS_TIMEOUT_MASK      (1u << 5)
#define DC_I2C_SW_STATUS_STOPPED_NACK_MASK (1u << 8)

#define DC_I2C_DDC_HW_STATUS_MASK       3u
#define DC_I2C_DDC_HW_STATUS_USED_BY_HW 2u

#define DC_I2C_SPEED_THRESHOLD_SHIFT   0u
#define DC_I2C_SPEED_THRESHOLD_MASK    3u
#define DC_I2C_SPEED_THRESHOLD_DEFAULT 2u
#define DC_I2C_SPEED_START_STOP_SHIFT  8u
#define DC_I2C_SPEED_START_STOP_MASK   (3u << 8)
#define DC_I2C_SPEED_FAST_KHZ          50u
#define DC_I2C_SPEED_START_STOP_FAST   2u
#define DC_I2C_SPEED_START_STOP_SLOW   1u
#define DC_I2C_SPEED_PRESCALE_SHIFT    16u
#define DC_I2C_SPEED_PRESCALE_MASK     0xFFFF0000u
#define DC_I2C_SPEED_PRESCALE_MAX      0xFFFFu
#define DC_I2C_DEFAULT_XTAL_REF_DIV    2u
#define DC_I2C_POLL_STEP_US            50u

#define DC_I2C_SETUP_DATA_DRIVE_EN_MASK  (1u << 0)
#define DC_I2C_SETUP_DATA_DRIVE_SEL_MASK (1u << 1)
#define DC_I2C_SETUP_ENABLE_MASK         (1u << 6)
#define DC_I2C_SETUP_CLK_DRIVE_EN_MASK   (1u << 7)
#define DC_I2C_SETUP_INTRA_BYTE_MASK     (0xFFu << 8)
#define DC_I2C_SETUP_INTRA_TX_MASK       (0xFFu << 16)
#define DC_I2C_SETUP_TIME_LIMIT_SHIFT    24u
#define DC_I2C_SETUP_TIME_LIMIT_MASK     (0xFFu << 24)
#define DC_I2C_SETUP_TIME_LIMIT_DEFAULT  0x18u

#define DC_I2C_TX_RW_READ_MASK      (1u << 0)
#define DC_I2C_TX_STOP_ON_NACK_MASK (1u << 8)
#define DC_I2C_TX_START_MASK        (1u << 12)
#define DC_I2C_TX_STOP_MASK         (1u << 13)
#define DC_I2C_TX_COUNT_SHIFT       16u
#define DC_I2C_TX_COUNT_MASK        (0x3FFu << 16)

#define DC_I2C_DATA_RW_READ_MASK     (1u << 0)
#define DC_I2C_DATA_BYTE_SHIFT       8u
#define DC_I2C_DATA_BYTE_MASK        0xFFu
#define DC_I2C_DATA_INDEX_SHIFT      16u
#define DC_I2C_DATA_INDEX_MASK       (0x3FFu << 16)
#define DC_I2C_DATA_INDEX_WRITE_MASK (1u << 31)

#define MICROSECOND_TIME_BASE_DIV_MASK 0xFFu
#define MICROSECOND_XTAL_REF_DIV_SHIFT 16u
#define MICROSECOND_XTAL_REF_DIV_MASK  0xFu

#define DC_I2C_WRITE_REG_BYTES  2u
#define DDC_EDID_ADDR_WRITE     0xA0u
#define DDC_EDID_ADDR_READ      0xA1u
#define DDC_EDID_SEGMENT_WRITE  0x60u
#define DDC_SCDC_ADDR_WRITE     0xA8u /* 7-bit I2C slave 0x54 (HDMI 2.0 SCDC) */
#define SCDC_REG_SOURCE_VERSION 0x02u
#define SCDC_SOURCE_VERSION_1   1u
#define SCDC_REG_TMDS_CONFIG    0x20u
#define SCDC_TMDS_SCRAMBLE_1_4  0x03u /* Scrambling_Enable | TMDS_Bit_Clock_Ratio (1/40) */
#define DDC_EDID_MAX_BLOCK      7u
#define DDC_EDID_CHUNK_BYTES    16u
#define DDC_I2C_SPEED_KHZ       100u
#define DDC_I2C_TIMEOUT_US      50000ull

/* VPG & HDMI Generic Packet bit fields (dcn_3_1_4_sh_mask.h) */
#define VPG_GENERIC_DATA_INDEX_MASK        0xFFu
#define VPG_GENERIC_CONFLICT_CLR_MASK      (1u << 4)
#define VPG_MEM_PWR_LIGHT_SLEEP_DIS_MASK   (1u << 0)
#define VPG_MEM_PWR_LIGHT_SLEEP_FORCE_MASK (1u << 4)
#define VPG_MEM_PWR_STATE_MASK             (1u << 8)
#define VPG_GENERIC0_IMMED_UPDATE_MASK     (1u << 0)
#define HDMI_GENERIC0_SEND_MASK            (1u << 0)
#define HDMI_GENERIC0_CONT_MASK            (1u << 1)
#define HDMI_GENERIC0_LINE_MASK            0xFFFFu
#define HDMI_GENERIC0_DEFAULT_LINE         2u
#define VPG_PWR_TIMEOUT_US                 2000ull
#define VPG_PWR_POLL_STEP_US               10u
#define HDMI_INFO_PKT_DWORDS               (HDMI_INFO_PKT_SIZE / 4u)

/* CTA-861 AVI InfoFrame & extension constants (CTA-861-G section 6.4) */
#define CTA_INFOFRAME_TYPE_AVI         0x82u
#define CTA_AVI_VERSION                0x02u
#define CTA_AVI_PAYLOAD_LENGTH         0x0Du
#define CTA_AVI_RGB_ACTIVE_FMT_PRESENT 0x10u /* Y=00 (RGB), A0=1 */
#define CTA_AVI_COLORIMETRY_BT601      0x40u
#define CTA_AVI_COLORIMETRY_BT709      0x80u
#define CTA_AVI_HD_MIN_HEIGHT          720u
#define CTA_AVI_PICTURE_ASPECT_4_3     0x10u
#define CTA_AVI_PICTURE_ASPECT_16_9    0x20u
#define CTA_AVI_ACTIVE_ASPECT_SAME     0x08u
#define CTA_AVI_QUANT_FULL_RANGE       0x08u /* Q=10 (Full Range) */

#define CTA_BLOCK_TAG_SHIFT         5u
#define CTA_BLOCK_TAG_MASK          7u
#define CTA_BLOCK_LEN_MASK          0x1Fu
#define CTA_TAG_AUDIO_BLOCK         1u
#define CTA_TAG_VIDEO_BLOCK         2u
#define CTA_TAG_VENDOR_BLOCK        3u
#define CTA_AUDIO_SAD_BYTES         3u
#define CTA_AUDIO_FMT_SHIFT         3u
#define CTA_AUDIO_FMT_MASK          0x0Fu
#define CTA_AUDIO_FMT_LPCM          1u
#define CTA_AUDIO_RATE_48KHZ_BIT    (1u << 2)
#define CTA_VIC_CODE_MASK           0x7Fu
#define CTA_HF_VSDB_MIN_LEN         6u
#define CTA_HF_VSDB_OUI_0           0xD8u /* HDMI Forum IEEE OUI 0xC45DD8 (LE) */
#define CTA_HF_VSDB_OUI_1           0x5Du
#define CTA_HF_VSDB_OUI_2           0xC4u
#define CTA_HF_VSDB_MAX_TMDS_OFFSET 4u
#define CTA_HF_VSDB_FLAGS_OFFSET    5u
#define CTA_HF_VSDB_TMDS_STEP_MHZ   5u
#define CTA_HF_VSDB_MAX_TMDS_MHZ    600u
#define CTA_HF_VSDB_SCDC_PRESENT    0x80u

#define HDMI_CLOCK_SNAP_HZ_TOLERANCE 5u
#define HDMI_CLOCK_SNAP_DIVISOR      12u /* snap when measured pclk is within ~8% */
#define HDMI_AVI_FIXED_HEADER_BYTES  9u
#define DMUB_REG_FULL_MASK           0xFFFFFFFFu

/* DMCUB register bit fields & window addresses (dmub_dcn31.c / dmub_srv.h) */
#define DMCUB_CNTL_ENABLE_MASK          (1u << 16)
#define DMCUB_CNTL_TRACEPORT_EN_MASK    (1u << 19)
#define DMCUB_CNTL_PWAIT_MODE_MASK      (1u << 20)
#define DMCUB_CNTL2_SOFT_RESET_MASK     (1u << 0)
#define MMHUBBUB_DMUIF_SOFT_RESET_MASK  (1u << 8)
#define DMCUB_REGION_ENABLE_MASK        (1u << 31)
#define DMCUB_REGION_TOP_MASK           0x1FFFFFFFu
#define DMCUB_SCRATCH0_DAL_FW_MASK      (1u << 0)
#define DMCUB_SCRATCH0_MAILBOX_RDY_MASK (1u << 1)
#define DMCUB_GPINT_STOP_FW             0x0002u
#define DMCUB_GPINT_STOP_FW_RESP        0x0000DEADu
#define DMCUB_GPINT_STATUS_BIT          (1u << 31)
#define DMCUB_GPINT_CMD_SHIFT           16u
#define DMCUB_STOP_POLL_MAX             100u

#define DMCUB_CW3_INDEX         3u
#define DMCUB_CW4_INDEX         4u
#define DMCUB_CW5_INDEX         5u
#define DMCUB_CW6_INDEX         6u
#define DMCUB_CW3_BASE_ADDR     0x63000000u
#define DMCUB_CW4_BASE_ADDR     0x64000000u
#define DMCUB_CW5_BASE_ADDR     0x65000000u
#define DMCUB_CW6_BASE_ADDR     0x66000000u
#define DMCUB_REGION5_BASE_ADDR 0xA0000000u
#define DMCUB_OUTBOX0_OFFSET    0x100u

#define DMCUB_VBIOS_REGION_OFFSET    0x00000u
#define DMCUB_VBIOS_REGION_SIZE      0x10000u /* 64 KB */
#define DMCUB_MAILBOX_REGION_OFFSET  0x10000u
#define DMCUB_MAILBOX_REGION_SIZE    0x04000u /* 16 KB (8 KB inbox1 + 8 KB outbox1) */
#define DMCUB_INBOX1_SIZE            0x02000u /* 8 KB */
#define DMCUB_OUTBOX1_SIZE           0x02000u /* 8 KB */
#define DMCUB_TRACEBUF_REGION_OFFSET 0x14000u
#define DMCUB_TRACEBUF_REGION_SIZE   0x11000u /* 68 KB (covers fw meta trace_sz 0x10010) */
#define DMCUB_FW_STATE_REGION_OFFSET 0x25000u
#define DMCUB_FW_STATE_REGION_SIZE   0x10000u /* 64 KB */
#define DMCUB_VRAM_ARENA_BYTES       0x40000u /* 256 KB aligned VRAM workspace */
#define DMCUB_VRAM_ARENA_ALIGN       0x10000u
#define DMCUB_CMD_SIZE_BYTES         64u
#define DMCUB_BOOT_TIMEOUT_US        150000ull
#define DMCUB_BOOT_POLL_STEP_US      100u
#define DMCUB_CMD_TIMEOUT_US         250000ull
#define DMCUB_CMD_POLL_STEP_US       50u

/* DMUB VBIOS command IDs & AtomBIOS constants (dmub_cmd.h, atomfirmware.h, ObjectID.h) */
#define DMUB_CMD_TYPE_VBIOS                 128u
#define DMUB_CMD_VBIOS_DIGX_ENCODER_CONTROL 0u
#define DMUB_CMD_VBIOS_DIG1_TRANSMITTER_CTL 1u
#define DMUB_CMD_VBIOS_SET_PIXEL_CLOCK      2u

#define ATOM_ENCODER_MODE_HDMI          3u
#define ATOM_ENCODER_CMD_STREAM_SETUP   0x0Fu
#define ATOM_TRANSMITTER_ACTION_DISABLE 0u
#define ATOM_TRANSMITTER_ACTION_ENABLE  1u
#define ATOM_COMBOPHY_PLL0              20u
#define ATOM_PANEL_8BIT_PER_COLOR       2u
#define ATOM_CONNECTOR_HDMI_TYPE_A      0x0Cu

#define ATOM_ENCODER_UNIPHY_AB 0x1Eu /* ENCODER_OBJECT_ID_INTERNAL_UNIPHY (Links A & B) */
#define ATOM_ENCODER_UNIPHY_CD 0x20u /* ENCODER_OBJECT_ID_INTERNAL_UNIPHY1 (Links C & D) */
#define ATOM_ENCODER_UNIPHY_EF 0x21u /* ENCODER_OBJECT_ID_INTERNAL_UNIPHY2 (Links E & F) */
#define ATOM_ENCODER_UNIPHY_G  0x25u /* ENCODER_OBJECT_ID_INTERNAL_UNIPHY3 (Link G) */

/* DCN 3.1.4 HDMI modeset bit fields & timing limits (dcn_3_1_4_sh_mask.h) */
#define HDMI_OTG_DISABLE_POINT_VBLANK     (2u << 8)
#define HDMI_OTG_CLOCK_EN_MASK            (1u << 0)
#define HDMI_OTG_CLOCK_GATE_DIS_MASK      (1u << 1)
#define HDMI_PHYPLL_RESYNC_DC_MASK        (3u << 4)
#define HDMI_OTG_H_TIMING_DIV_MODE_MASK   3u
#define HDMI_OTG_PIX_RATE_SRC_SEL_MASK    (3u << 12)
#define HDMI_DIG_FIFO_ENABLE_MASK         (1u << 0)
#define HDMI_DIG_FIFO_RESET_MASK          (1u << 1)
#define HDMI_DIG_FIFO_START_LEVEL_SHIFT   2u
#define HDMI_DIG_FIFO_START_LEVEL_MASK    (0x1Fu << 2)
#define HDMI_DIG_FIFO_START_LEVEL_DEFAULT 7u
#define HDMI_DIG_FIFO_RESET_DONE_MASK     (1u << 20)
#define HDMI_DIG_FIFO_ERROR_MASK          (3u << 28)
#define HDMI_CTL_DATA_SCRAMBLE_EN_MASK    (1u << 1)
#define HDMI_CTL_CLOCK_CHANNEL_RATE_MASK  (1u << 2)
#define HDMI_CTL_DEEP_COLOR_ENABLE_MASK   (1u << 24)
#define HDMI_CTL_DEEP_COLOR_DEPTH_MASK    (3u << 28)
#define HDMI_DIG_BE_SYMCLK_ON_MASK        (1u << 8)
#define HDMI_DIG_BE_FE_SEL_MASK           (0x7Fu << 8)
#define HDMI_DIG_BE_MODE_MASK             (7u << 16)
#define HDMI_DIG_CLOCK_PATTERN_TMDS       0x1Fu
#define HDMI_HUBP_PITCH_MASK              0xFFFFu
#define HDMI_HUBP_UNDERFLOW_STATUS_MASK   0x70000000u
#define HDMI_HZ_EXACT_TOLERANCE           1u
#define HDMI_TOTALS_HZ_TOLERANCE          3u
#define HDMI_DEFAULT_HZ                   60u
#define HDMI_DLG_REF_TO_PIX_SHIFT         19u
#define HDMI_DLG_REF_TO_PIX_ROUND         (1ull << 18)
#define HDMI_DLG_HTOTAL_FRAC_SHIFT        8u
#define HDMI_DLG_MIN_DST_Y_SHIFT          2u
#define HDMI_DLG_REF_TO_PIX_MASK          0x1FFFFFu
#define HDMI_DLG_REFCYC_HTOTAL_MASK       0x1FFFFFu
#define HDMI_DLG_HBLANK_END_MASK          0x1FFFu
#define HDMI_DLG_VBLANK_END_MASK          0x7FFFu
#define HDMI_DLG_MIN_DST_Y_MASK           0x3FFFFu
#define HDMI_DLG_LINE_DELIVERY_MASK       0x1FFFu
#define HDMI_REFCLK_MIN_KHZ               20000ull
#define HDMI_REFCLK_MAX_KHZ               120000ull
#define HDMI_MIN_ACTIVE_WIDTH             640u
#define HDMI_MIN_ACTIVE_HEIGHT            480u
#define HDMI_MIN_VBLANK_LINES             6u
#define HDMI_VSTARTUP_MARGIN_MIN          4u
#define HDMI_VSTARTUP_OFFSET              2u
#define HDMI_VSTARTUP_MAX                 60u
#define HDMI_FIFO_RESET_IDLE_US           10u
#define HDMI_FIFO_RESET_TIMEOUT_US        5000ull
#define HDMI_FIFO_RESET_POLL_STEP_US      10u
#define HDMI_MODESET_WAIT_US              50000ull
#define HDMI_MODESET_POLL_STEP_US         50u
#define HDMI_LINK_SETTLE_MS               30u

/* ------------------------------------------- Packed DMUB & CTA structs */
#pragma pack(push, 1)

typedef struct HdmiAviInfoframe {
    u8 type;
    u8 version;
    u8 length;
    u8 reserved0;
    u8 checksum;
    u8 color_and_active;
    u8 colorimetry_and_aspect;
    u8 quantization;
    u8 vic;
    u8 payload_tail[HDMI_INFO_PKT_SIZE - HDMI_AVI_FIXED_HEADER_BYTES];
} HdmiAviInfoframe;

typedef struct DmubCmdHeader {
    u8 type;
    u8 sub_type;
    u8 flags;
    u8 payload_bytes;
} DmubCmdHeader;

typedef struct DmubSetPixelClockParamV17 {
    u32 pixclk_100hz;
    u8 pll_id;
    u8 encoder_object_id;
    u8 encoder_mode;
    u8 misc_info;
    u8 crtc_id;
    u8 deep_color_ratio;
    u8 reserved1[2];
    u32 reserved2;
} DmubSetPixelClockParamV17;

typedef struct DmubCmdSetPixelClock {
    DmubCmdHeader header;
    DmubSetPixelClockParamV17 pixel_clock;
} DmubCmdSetPixelClock;

typedef struct DmubDigEncoderSetupParamV15 {
    u8 dig_id;
    u8 action;
    u8 dig_mode;
    u8 lane_num;
    u32 pclk_10khz;
    u8 bit_per_color;
    u8 dp_link_rate_270mhz;
    u8 reserved[2];
} DmubDigEncoderSetupParamV15;

typedef struct DmubCmdDigxEncoderControl {
    DmubCmdHeader header;
    DmubDigEncoderSetupParamV15 stream_param;
} DmubCmdDigxEncoderControl;

typedef struct DmubDigTransmitterControlV17 {
    u8 phy_id;
    u8 action;
    u8 dig_mode;
    u8 lane_num;
    u32 symclk_10khz;
    u8 hpd_sel;
    u8 digfe_sel;
    u8 conn_object_id;
    u8 hpo_instance;
    u8 reserved1;
    u8 reserved2[3];
    u32 reserved3[11];
} DmubDigTransmitterControlV17;

typedef struct DmubCmdDig1TransmitterControl {
    DmubCmdHeader header;
    DmubDigTransmitterControlV17 dig_v1_7;
} DmubCmdDig1TransmitterControl;

typedef union DmubRbCmd {
    DmubCmdHeader header;
    DmubCmdSetPixelClock set_pixel_clock;
    DmubCmdDigxEncoderControl digx_encoder_control;
    DmubCmdDig1TransmitterControl dig1_transmitter_control;
    u32 raw_dwords[DMCUB_CMD_SIZE_BYTES / 4u];
} DmubRbCmd;

#pragma pack(pop)

/* Compile-time layout assertions for firmware and packet wire formats. */
typedef char hdmi_avi_infoframe_size_ok[sizeof(HdmiAviInfoframe) == HDMI_INFO_PKT_SIZE ? 1 : -1];
typedef char dmub_header_size_ok[sizeof(AmdDmcubFwHdrV1) == 40u ? 1 : -1];
typedef char dmub_command_header_size_ok[sizeof(DmubCmdHeader) == 4u ? 1 : -1];
typedef char dmub_pixel_clock_command_size_ok[sizeof(DmubCmdSetPixelClock) == 20u ? 1 : -1];
typedef char dmub_encoder_command_size_ok[sizeof(DmubCmdDigxEncoderControl) == 16u ? 1 : -1];
typedef char
    dmub_transmitter_command_size_ok[sizeof(DmubCmdDig1TransmitterControl) == 64u ? 1 : -1];
typedef char dmub_ring_command_size_ok[sizeof(DmubRbCmd) == DMCUB_CMD_SIZE_BYTES ? 1 : -1];

/* ------------------------------------------- Module state */

typedef struct Dcn314DmubState {
    int ready;
    u64 vram_mc_base;
    volatile u8 *cpu_base;
    u32 inbox1_wptr;
} Dcn314DmubState;

enum {
    HDMI_BASE_REG_VUPDATE = 13,
    HDMI_BASE_REG_VREADY = 14,
    HDMI_BASE_REG_COUNT = 27,
};

typedef struct Dcn314HdmiBaseline {
    int valid;
    u32 pipe;
    u32 otg;
    u32 dig_be;
    u32 dig_fe;
    u32 hpd_select;
    u32 ddc_line;
    u32 width;
    u32 height;
    u32 pitch;
    u32 hz;
    u32 pclk_khz;
    u32 refclk_khz;
    u64 buf0_mc;
    u32 otg_pixel_rate_cntl;
    u32 vtg_control;
    u32 hdmi_control;
    u32 pipe_regs[HDMI_BASE_REG_COUNT];
} Dcn314HdmiBaseline;

static Dcn314DmubState s_dmub;
static Dcn314HdmiBaseline s_hdmi_base;
static int s_hdmi_wait_chan;
static int s_hdmi_scdc_dirty; /* 1 when scrambling may be enabled in sink (ACK'd or timed out) */

enum {
    HDMI_I2C_TIMEOUT = -1,
    HDMI_I2C_NACK = 0,
    HDMI_I2C_OK = 1,
};

/* Wait until `(reg & mask) == expected` using bounded poll_pause on HWID_DMU base 2.
 * Returns 1 when matched, 0 on timeout. */
static int dcn314_dmu_wait_reg(u32 reg_offset, u32 mask, u32 expected, u64 timeout_us,
                               u32 poll_step_us)
{
    u64 start_us = time_us();

    while ((ip_r32(HWID_DMU, 2, reg_offset) & mask) != expected) {
        if (time_us() - start_us >= timeout_us) {
            return 0;
        }

        amdgpu_poll_pause(start_us, poll_step_us, &s_hdmi_wait_chan);
    }

    return 1;
}

/* Short microsecond spin wait for DMCUB stop handshake registers.
 * Returns 1 when matched, 0 on timeout. */
static int dcn314_dmub_wait_reg(u32 reg_offset, u32 mask, u32 expected)
{
    for (u32 i = 0u; i < DMCUB_STOP_POLL_MAX; i++) {
        u32 reg_value = ip_r32(HWID_DMU, 2, reg_offset);

        if ((reg_value & mask) == expected) {
            return 1;
        }

        udelay(1u);
    }

    return 0;
}

/* ------------------------------------------- Section A: DCN 3.1.4 HDMI DDC/I2C */

static void dcn314_i2c_set_speed(u32 ddc_line, u32 speed_khz)
{
    u32 time_base = ip_r32(HWID_DMU, 1, DCN314_MICROSECOND_TIME_BASE);
    u32 ref_base_div = time_base & MICROSECOND_TIME_BASE_DIV_MASK;
    u32 xtal_ref_div =
        (time_base >> MICROSECOND_XTAL_REF_DIV_SHIFT) & MICROSECOND_XTAL_REF_DIV_MASK;

    if (xtal_ref_div == 0u) {
        xtal_ref_div = DC_I2C_DEFAULT_XTAL_REF_DIV;
    }

    u32 ref_clock_khz = (ref_base_div != 0u)
                            ? (ref_base_div * 1000u)
                            : (DCN314_DEFAULT_REFCLK * DC_I2C_DEFAULT_XTAL_REF_DIV);
    u32 prescale = (ref_clock_khz / xtal_ref_div) / speed_khz;

    if (prescale == 0u) {
        prescale = 1u;
    }

    if (prescale > DC_I2C_SPEED_PRESCALE_MAX) {
        prescale = DC_I2C_SPEED_PRESCALE_MAX;
    }

    u32 start_stop = (speed_khz > DC_I2C_SPEED_FAST_KHZ) ? DC_I2C_SPEED_START_STOP_FAST
                                                         : DC_I2C_SPEED_START_STOP_SLOW;
    u32 speed_reg = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_DDC_SPEED(ddc_line));
    speed_reg &=
        ~(DC_I2C_SPEED_PRESCALE_MASK | DC_I2C_SPEED_THRESHOLD_MASK | DC_I2C_SPEED_START_STOP_MASK);
    speed_reg |= (prescale << DC_I2C_SPEED_PRESCALE_SHIFT) |
                 (DC_I2C_SPEED_THRESHOLD_DEFAULT << DC_I2C_SPEED_THRESHOLD_SHIFT) |
                 (start_stop << DC_I2C_SPEED_START_STOP_SHIFT);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DDC_SPEED(ddc_line), speed_reg);
}

static int dcn314_i2c_acquire(u32 ddc_line)
{
    u32 hw_status =
        ip_r32(HWID_DMU, 2, DCN314_DC_I2C_DDC_HW_STATUS(ddc_line)) & DC_I2C_DDC_HW_STATUS_MASK;

    if (hw_status == DC_I2C_DDC_HW_STATUS_USED_BY_HW) {
        return 0;
    }

    u32 arbitration = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_ARBITRATION);
    u32 rw_status = (arbitration & DC_I2C_ARB_RW_STATUS_MASK) >> DC_I2C_ARB_RW_STATUS_SHIFT;

    if (rw_status == DC_I2C_ARB_RW_STATUS_DMCU_ONLY) {
        return 0;
    }

    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_ARBITRATION, arbitration | DC_I2C_ARB_SW_USE_REQ_MASK);

    dcn314_i2c_set_speed(ddc_line, DDC_I2C_SPEED_KHZ);

    u32 setup = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_DDC_SETUP(ddc_line));
    setup &= ~(DC_I2C_SETUP_TIME_LIMIT_MASK | DC_I2C_SETUP_DATA_DRIVE_EN_MASK |
               DC_I2C_SETUP_CLK_DRIVE_EN_MASK | DC_I2C_SETUP_DATA_DRIVE_SEL_MASK |
               DC_I2C_SETUP_INTRA_BYTE_MASK | DC_I2C_SETUP_INTRA_TX_MASK);
    setup |= DC_I2C_SETUP_ENABLE_MASK |
             (DC_I2C_SETUP_TIME_LIMIT_DEFAULT << DC_I2C_SETUP_TIME_LIMIT_SHIFT);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DDC_SETUP(ddc_line), setup);

    u32 control = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL);
    control &= ~(DC_I2C_CONTROL_DDC_SELECT_MASK | DC_I2C_CONTROL_GO_MASK |
                 DC_I2C_CONTROL_SOFT_RESET_MASK | DC_I2C_CONTROL_SEND_RESET_MASK);
    control |= ((ddc_line & DC_I2C_CONTROL_DDC_LINE_BITS) << DC_I2C_CONTROL_DDC_SELECT_SHIFT) |
               DC_I2C_CONTROL_SW_STATUS_RESET_MASK;
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL, control);

    return 1;
}

static void dcn314_i2c_release(u32 ddc_line, int do_soft_reset)
{
    u32 control = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL);
    control &= ~DC_I2C_CONTROL_GO_MASK;
    control |= DC_I2C_CONTROL_SW_STATUS_RESET_MASK;

    if (do_soft_reset) {
        control |= DC_I2C_CONTROL_SOFT_RESET_MASK;
    }

    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL, control);

    u32 setup = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_DDC_SETUP(ddc_line));
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DDC_SETUP(ddc_line), setup & ~DC_I2C_SETUP_ENABLE_MASK);

    u32 arbitration = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_ARBITRATION);
    arbitration = (arbitration & ~DC_I2C_ARB_SW_USE_REQ_MASK) | DC_I2C_ARB_SW_DONE_MASK;
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_ARBITRATION, arbitration);
}

static int dcn314_i2c_wait_done(void)
{
    u64 start_us = time_us();

    for (;;) {
        u32 status = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_SW_STATUS);
        u32 state = status & DC_I2C_SW_STATUS_STATE_MASK;

        if (state != DC_I2C_SW_STATUS_USED_BY_SW) {
            if (status & DC_I2C_SW_STATUS_STOPPED_NACK_MASK) {
                return HDMI_I2C_NACK;
            }

            if (status & (DC_I2C_SW_STATUS_TIMEOUT_MASK | DC_I2C_SW_STATUS_ABORTED_MASK)) {
                return HDMI_I2C_TIMEOUT;
            }

            if (status & DC_I2C_SW_STATUS_DONE_MASK) {
                return HDMI_I2C_OK;
            }
        }

        if (time_us() - start_us >= DDC_I2C_TIMEOUT_US) {
            return HDMI_I2C_TIMEOUT;
        }

        amdgpu_poll_pause(start_us, DC_I2C_POLL_STEP_US, &s_hdmi_wait_chan);
    }
}

static void dcn314_i2c_reset_status(void)
{
    u32 control = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL, control | DC_I2C_CONTROL_SW_STATUS_RESET_MASK);
}

static int dcn314_i2c_start(u32 ddc_line, u32 transaction_count)
{
    u32 control = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL);
    control &= ~(DC_I2C_CONTROL_GO_MASK | DC_I2C_CONTROL_SOFT_RESET_MASK |
                 DC_I2C_CONTROL_SEND_RESET_MASK | DC_I2C_CONTROL_SW_STATUS_RESET_MASK |
                 DC_I2C_CONTROL_DDC_SELECT_MASK | DC_I2C_CONTROL_TX_COUNT_MASK);
    control |= ((ddc_line & DC_I2C_CONTROL_DDC_LINE_BITS) << DC_I2C_CONTROL_DDC_SELECT_SHIFT) |
               (((transaction_count - 1u) & DC_I2C_CONTROL_TX_COUNT_BITS)
                << DC_I2C_CONTROL_TX_COUNT_SHIFT);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL, control);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_CONTROL, control | DC_I2C_CONTROL_GO_MASK);
    return dcn314_i2c_wait_done();
}

static int dcn314_i2c_read_chunk(u32 ddc_line, u8 segment, u8 offset, u8 *dest_buf, u32 read_len)
{
    u32 transaction_index = 0u;
    u32 write_bytes = 0u;

    dcn314_i2c_reset_status();

    if (segment != 0u) {
        u32 segment_transaction =
            DC_I2C_TX_STOP_ON_NACK_MASK | DC_I2C_TX_START_MASK | (1u << DC_I2C_TX_COUNT_SHIFT);
        ip_w32(HWID_DMU, 2, DCN314_DC_I2C_TRANSACTION(transaction_index), segment_transaction);
        ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA,
               DC_I2C_DATA_INDEX_WRITE_MASK |
                   ((u32)DDC_EDID_SEGMENT_WRITE << DC_I2C_DATA_BYTE_SHIFT));
        ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA, (u32)segment << DC_I2C_DATA_BYTE_SHIFT);
        transaction_index++;
        write_bytes += 2u;
    }

    /* Transaction: write 1-byte EDID offset to 0xA0 (no STOP -> repeated START). */
    u32 offset_transaction =
        DC_I2C_TX_STOP_ON_NACK_MASK | DC_I2C_TX_START_MASK | (1u << DC_I2C_TX_COUNT_SHIFT);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_TRANSACTION(transaction_index), offset_transaction);

    if (transaction_index == 0u) {
        ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA,
               DC_I2C_DATA_INDEX_WRITE_MASK | ((u32)DDC_EDID_ADDR_WRITE << DC_I2C_DATA_BYTE_SHIFT));
    } else {
        ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA, (u32)DDC_EDID_ADDR_WRITE << DC_I2C_DATA_BYTE_SHIFT);
    }

    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA, (u32)offset << DC_I2C_DATA_BYTE_SHIFT);
    transaction_index++;
    write_bytes += 2u;

    /* Final transaction: read read_len bytes from 0xA1 with START and STOP. */
    u32 read_transaction = DC_I2C_TX_RW_READ_MASK | DC_I2C_TX_STOP_ON_NACK_MASK |
                           DC_I2C_TX_START_MASK | DC_I2C_TX_STOP_MASK |
                           ((read_len << DC_I2C_TX_COUNT_SHIFT) & DC_I2C_TX_COUNT_MASK);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_TRANSACTION(transaction_index), read_transaction);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA, (u32)DDC_EDID_ADDR_READ << DC_I2C_DATA_BYTE_SHIFT);
    transaction_index++;
    write_bytes += 1u;

    if (dcn314_i2c_start(ddc_line, transaction_index) != HDMI_I2C_OK) {
        return 0;
    }

    /* Read received bytes starting at write_bytes inside the circular hardware buffer. */
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA,
           DC_I2C_DATA_INDEX_WRITE_MASK | DC_I2C_DATA_RW_READ_MASK |
               ((write_bytes << DC_I2C_DATA_INDEX_SHIFT) & DC_I2C_DATA_INDEX_MASK));

    for (u32 i = 0u; i < read_len; i++) {
        u32 data_reg = ip_r32(HWID_DMU, 2, DCN314_DC_I2C_DATA);
        dest_buf[i] = (u8)((data_reg >> DC_I2C_DATA_BYTE_SHIFT) & DC_I2C_DATA_BYTE_MASK);
    }

    return 1;
}

int amdgpu_hdmi_edid_checksum_ok(const u8 block[DC_EDID_BLOCK_SIZE])
{
    if (!block) {
        return 0;
    }

    u8 sum = 0u;

    for (u32 i = 0u; i < DC_EDID_BLOCK_SIZE; i++) {
        sum = (u8)(sum + block[i]);
    }

    return sum == 0u;
}

int dcn314_i2c_read_edid_block(u32 ddc_line, u32 block_index, u8 out_block[DC_EDID_BLOCK_SIZE])
{
    if (ddc_line >= DCN314_NUM_DDC_LINES || !out_block || block_index > DDC_EDID_MAX_BLOCK) {
        return 0;
    }

    if (!dcn314_i2c_acquire(ddc_line)) {
        return 0;
    }

    u8 segment = (u8)(block_index >> 1);
    u8 base_offset = (u8)((block_index & 1u) * DC_EDID_BLOCK_SIZE);
    int read_ok = 1;

    for (u32 pos = 0u; pos < DC_EDID_BLOCK_SIZE; pos += DDC_EDID_CHUNK_BYTES) {
        if (!dcn314_i2c_read_chunk(ddc_line, segment, (u8)(base_offset + pos), out_block + pos,
                                   DDC_EDID_CHUNK_BYTES)) {
            read_ok = 0;
            break;
        }
    }

    dcn314_i2c_release(ddc_line, !read_ok);

    if (!read_ok) {
        return 0;
    }

    return amdgpu_hdmi_edid_checksum_ok(out_block);
}

static int edid_base_header_ok(const u8 edid[DC_EDID_BLOCK_SIZE])
{
    static const u8 k_edid_magic[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};

    return memcmp(edid, k_edid_magic, sizeof k_edid_magic) == 0;
}

int dcn314_hdmi_probe_ddc(u32 hpd_hint, u8 edid0_out[DC_EDID_BLOCK_SIZE], u32 *ddc_out)
{
    if (!edid0_out) {
        return 0;
    }

    if (hpd_hint < DCN314_NUM_DDC_LINES) {
        if (dcn314_i2c_read_edid_block(hpd_hint, 0u, edid0_out) && edid_base_header_ok(edid0_out)) {
            if (ddc_out) {
                *ddc_out = hpd_hint;
            }

            return 1;
        }
    }

    for (u32 line = 0u; line < DCN314_NUM_DDC_LINES; line++) {
        if (line == hpd_hint) {
            continue;
        }

        if (dcn314_i2c_read_edid_block(line, 0u, edid0_out) && edid_base_header_ok(edid0_out)) {
            if (ddc_out) {
                *ddc_out = line;
            }

            return 1;
        }
    }

    return 0;
}

/* Standard CTA-861 VIC timings (VIC 4..95 fit HDMI 1.4 <= 340 MHz; VIC 97 needs HDMI 2.0). */
typedef struct CtaVicEntry {
    u8 vic;
    Dcn3Timing timing;
} CtaVicEntry;

static const CtaVicEntry k_cta_vic_table[] = {
    {4u, {1280u, 1650u, 110u, 40u, 720u, 750u, 5u, 5u, 74250u, 60u, 1u, 1u, 1u, 1u}},
    {16u, {1920u, 2200u, 88u, 44u, 1080u, 1125u, 4u, 5u, 148500u, 60u, 1u, 1u, 1u, 1u}},
    {32u, {1920u, 2750u, 638u, 44u, 1080u, 1125u, 4u, 5u, 74250u, 24u, 1u, 1u, 1u, 1u}},
    {63u, {1920u, 2200u, 88u, 44u, 1080u, 1125u, 4u, 5u, 297000u, 120u, 1u, 1u, 1u, 1u}},
    {93u, {3840u, 5500u, 1276u, 88u, 2160u, 2250u, 8u, 10u, 297000u, 24u, 1u, 1u, 1u, 1u}},
    {94u, {3840u, 5280u, 1056u, 88u, 2160u, 2250u, 8u, 10u, 297000u, 25u, 1u, 1u, 1u, 1u}},
    {95u, {3840u, 4400u, 176u, 88u, 2160u, 2250u, 8u, 10u, 297000u, 30u, 1u, 1u, 1u, 1u}},
    {97u, {3840u, 4400u, 176u, 88u, 2160u, 2250u, 8u, 10u, 594000u, 60u, 1u, 1u, 1u, 0u}},
};

typedef struct CtaBlockCursor {
    const u8 *extension;
    u32 pos;
    u32 limit;
} CtaBlockCursor;

static int cta_cursor_init(const u8 ext_block[DC_EDID_BLOCK_SIZE], CtaBlockCursor *cursor_out)
{
    if (!ext_block || !cursor_out || ext_block[0] != CTA_EXT_TAG ||
        !amdgpu_hdmi_edid_checksum_ok(ext_block)) {
        return 0;
    }

    u32 dtd_offset = ext_block[2];

    if (dtd_offset < CTA_DATA_START_OFFSET || dtd_offset > CTA_DTD_OFFSET_MAX) {
        return 0;
    }

    cursor_out->extension = ext_block;
    cursor_out->pos = CTA_DATA_START_OFFSET;
    cursor_out->limit = dtd_offset;
    return 1;
}

static int cta_cursor_next(CtaBlockCursor *cursor, u32 *tag_out, const u8 **data_out, u32 *len_out)
{
    if (cursor->pos >= cursor->limit) {
        return 0;
    }

    u8 header = cursor->extension[cursor->pos++];
    u32 tag = (header >> CTA_BLOCK_TAG_SHIFT) & CTA_BLOCK_TAG_MASK;
    u32 block_len = header & CTA_BLOCK_LEN_MASK;

    if (cursor->pos + block_len > cursor->limit) {
        cursor->pos = cursor->limit;
        return 0;
    }

    *tag_out = tag;
    *data_out = cursor->extension + cursor->pos;
    *len_out = block_len;
    cursor->pos += block_len;
    return 1;
}

int amdgpu_hdmi_parse_cta_hf_vsdb(const u8 ext_block[DC_EDID_BLOCK_SIZE], u32 *max_tmds_khz_out,
                                  int *scdc_present_out)
{
    CtaBlockCursor cursor;

    if (!cta_cursor_init(ext_block, &cursor)) {
        return 0;
    }

    u32 tag = 0u;
    const u8 *data = NULL;
    u32 block_len = 0u;

    while (cta_cursor_next(&cursor, &tag, &data, &block_len)) {
        if (tag == CTA_TAG_VENDOR_BLOCK && block_len >= CTA_HF_VSDB_MIN_LEN &&
            data[0] == CTA_HF_VSDB_OUI_0 && data[1] == CTA_HF_VSDB_OUI_1 &&
            data[2] == CTA_HF_VSDB_OUI_2) {
            u32 max_mhz = (u32)data[CTA_HF_VSDB_MAX_TMDS_OFFSET] * CTA_HF_VSDB_TMDS_STEP_MHZ;
            int scdc = (data[CTA_HF_VSDB_FLAGS_OFFSET] & CTA_HF_VSDB_SCDC_PRESENT) != 0u;

            if (max_mhz > CTA_HF_VSDB_MAX_TMDS_MHZ) {
                max_mhz = CTA_HF_VSDB_MAX_TMDS_MHZ;
            }

            if (max_tmds_khz_out) {
                *max_tmds_khz_out = max_mhz * 1000u;
            }

            if (scdc_present_out) {
                *scdc_present_out = scdc;
            }

            return 1;
        }
    }

    return 0;
}

int amdgpu_hdmi_parse_cta_vics(const u8 ext_block[DC_EDID_BLOCK_SIZE], Dcn3Timing *modes_out,
                               int max_modes, int *has_audio_out)
{
    CtaBlockCursor cursor;

    if (!cta_cursor_init(ext_block, &cursor)) {
        return 0;
    }

    int count = 0;
    u32 tag = 0u;
    const u8 *data = NULL;
    u32 block_len = 0u;

    while (cta_cursor_next(&cursor, &tag, &data, &block_len)) {
        if (tag == CTA_TAG_AUDIO_BLOCK && has_audio_out) {
            for (u32 offset = 0u; offset + CTA_AUDIO_SAD_BYTES <= block_len;
                 offset += CTA_AUDIO_SAD_BYTES) {
                u8 format_code = (data[offset] >> CTA_AUDIO_FMT_SHIFT) & CTA_AUDIO_FMT_MASK;
                u8 rates = data[offset + 1u];

                if (format_code == CTA_AUDIO_FMT_LPCM && (rates & CTA_AUDIO_RATE_48KHZ_BIT)) {
                    *has_audio_out = 1;
                }
            }
        } else if (tag == CTA_TAG_VIDEO_BLOCK && modes_out && max_modes > 0) {
            for (u32 offset = 0u; offset < block_len && count < max_modes; offset++) {
                u8 vic = data[offset] & CTA_VIC_CODE_MASK;

                for (u32 i = 0u; i < ARRAY_LEN(k_cta_vic_table); i++) {
                    if (k_cta_vic_table[i].vic == vic) {
                        modes_out[count] = k_cta_vic_table[i].timing;
                        count++;
                        break;
                    }
                }
            }
        }
    }

    return count;
}

/* ------------------------------------------- Section B: Mode Matching, AVI InfoFrame & Clock */

static u32 hz_abs_diff(u32 a, u32 b) { return (a >= b) ? (a - b) : (b - a); }

/* Match a link-compatible timing by resolution and optional refresh rate.
 * When hz != 0: prefers exact match, then nearest within +-1 Hz; fails (NULL) if unavailable.
 * When hz == 0: prefers 60 Hz, otherwise the highest available refresh rate. */
const Dcn3Timing *amdgpu_hdmi_find_timing(const Dcn3Timing *modes, int count, u32 width, u32 height,
                                          u32 hz)
{
    if (!modes || count <= 0) {
        return NULL;
    }

    const Dcn3Timing *best = NULL;
    u32 best_diff = 0xFFFFFFFFu;

    for (int i = 0; i < count; i++) {
        const Dcn3Timing *entry = &modes[i];

        if (!entry->link_ok || entry->h_active != width || entry->v_active != height) {
            continue;
        }

        if (hz != 0u) {
            u32 diff = hz_abs_diff(entry->hz, hz);

            if (diff == 0u) {
                return entry;
            }

            if (diff <= HDMI_HZ_EXACT_TOLERANCE && diff < best_diff) {
                best = entry;
                best_diff = diff;
            }
        } else if (!best || (entry->hz == HDMI_DEFAULT_HZ && best->hz != HDMI_DEFAULT_HZ) ||
                   (best->hz != HDMI_DEFAULT_HZ && entry->hz > best->hz)) {
            best = entry;
        }
    }

    return best;
}

/* Match active OTG totals against parsed EDID modes, disambiguating identical totals
 * (e.g. 1080p60 vs 1080p120 or 4K30 vs 4K60) using the measured refresh rate. */
const Dcn3Timing *amdgpu_hdmi_match_mode_by_totals(const Dcn3Timing *modes, int count, u32 h_total,
                                                   u32 v_total, u32 measured_hz)
{
    if (!modes || count <= 0) {
        return NULL;
    }

    const Dcn3Timing *best = NULL;
    u32 best_diff = 0xFFFFFFFFu;
    int match_count = 0;

    for (int i = 0; i < count; i++) {
        const Dcn3Timing *entry = &modes[i];

        if (entry->h_total != h_total || entry->v_total != v_total ||
            entry->pclk_khz < HDMI_MIN_PCLK_KHZ) {
            continue;
        }

        match_count++;

        if (measured_hz != 0u) {
            u32 diff = hz_abs_diff(entry->hz, measured_hz);

            if (diff <= HDMI_TOTALS_HZ_TOLERANCE && diff < best_diff) {
                best = entry;
                best_diff = diff;
            }
        } else {
            best = entry;
        }
    }

    if (measured_hz == 0u && match_count > 1) {
        return NULL;
    }

    return best;
}

static u8 amdgpu_hdmi_lookup_cta_vic(u32 width, u32 height, u32 hz)
{
    u8 near_vic = 0u;
    u32 best_diff = 0xFFFFFFFFu;

    for (u32 i = 0u; i < ARRAY_LEN(k_cta_vic_table); i++) {
        const Dcn3Timing *entry = &k_cta_vic_table[i].timing;

        if (entry->h_active != width || entry->v_active != height) {
            continue;
        }

        u32 diff = hz_abs_diff(entry->hz, hz);

        if (diff == 0u) {
            return k_cta_vic_table[i].vic;
        }

        if (diff <= HDMI_HZ_EXACT_TOLERANCE && diff < best_diff) {
            near_vic = k_cta_vic_table[i].vic;
            best_diff = diff;
        }
    }

    return near_vic;
}

void amdgpu_hdmi_build_avi_infoframe(u32 width, u32 height, u32 hz,
                                     u8 out_packet[HDMI_INFO_PKT_SIZE])
{
    if (!out_packet) {
        return;
    }

    HdmiAviInfoframe frame;
    memset(&frame, 0, sizeof frame);

    u8 vic = amdgpu_hdmi_lookup_cta_vic(width, height, hz);
    u8 colorimetry =
        (height >= CTA_AVI_HD_MIN_HEIGHT) ? CTA_AVI_COLORIMETRY_BT709 : CTA_AVI_COLORIMETRY_BT601;
    u8 aspect = ((u64)width * 3ull == (u64)height * 4ull) ? CTA_AVI_PICTURE_ASPECT_4_3
                                                          : CTA_AVI_PICTURE_ASPECT_16_9;

    frame.type = CTA_INFOFRAME_TYPE_AVI;
    frame.version = CTA_AVI_VERSION;
    frame.length = CTA_AVI_PAYLOAD_LENGTH;
    frame.color_and_active = CTA_AVI_RGB_ACTIVE_FMT_PRESENT;
    frame.colorimetry_and_aspect = (u8)(colorimetry | aspect | CTA_AVI_ACTIVE_ASPECT_SAME);
    frame.quantization = CTA_AVI_QUANT_FULL_RANGE;
    frame.vic = vic;

    u8 *payload = &frame.checksum;
    u8 sum = (u8)(frame.type + frame.version + frame.length);

    for (u32 i = 1u; i <= CTA_AVI_PAYLOAD_LENGTH; i++) {
        sum = (u8)(sum + payload[i]);
    }

    frame.checksum = (u8)(0u - sum);
    memcpy(out_packet, &frame, sizeof frame);
}

int dcn3_hdmi_program_avi_infoframe(u32 dig_fe, u32 dig_shift, u32 width, u32 height, u32 hz)
{
    u8 packet[HDMI_INFO_PKT_SIZE];
    amdgpu_hdmi_build_avi_infoframe(width, height, hz, packet);

    /* Power on VPG generic-packet RAM before writing (dcn30_vpg.c / dcn_3_1_4_sh_mask.h). */
    u32 mem_pwr = ip_r32(HWID_DMU, 2, DCN3_VPG_MEM_PWR(dig_fe));
    mem_pwr = (mem_pwr & ~VPG_MEM_PWR_LIGHT_SLEEP_FORCE_MASK) | VPG_MEM_PWR_LIGHT_SLEEP_DIS_MASK;
    ip_w32(HWID_DMU, 2, DCN3_VPG_MEM_PWR(dig_fe), mem_pwr);

    if (!dcn314_dmu_wait_reg(DCN3_VPG_MEM_PWR(dig_fe), VPG_MEM_PWR_STATE_MASK, 0u,
                             VPG_PWR_TIMEOUT_US, VPG_PWR_POLL_STEP_US)) {
        kprintf("amdgpu: hdmi: VPG memory power-up timed out (fe=%u)\n", dig_fe);
        return 0;
    }

    /* Clear conflict flag, select generic slot 0 (index 0), write 1 header + 8 data dwords. */
    u32 status = ip_r32(HWID_DMU, 2, DCN3_VPG_GENERIC_STATUS(dig_fe));
    ip_w32(HWID_DMU, 2, DCN3_VPG_GENERIC_STATUS(dig_fe), status | VPG_GENERIC_CONFLICT_CLR_MASK);

    u32 access = ip_r32(HWID_DMU, 2, DCN3_VPG_GENERIC_ACCESS_CTRL(dig_fe));
    ip_w32(HWID_DMU, 2, DCN3_VPG_GENERIC_ACCESS_CTRL(dig_fe),
           access & ~VPG_GENERIC_DATA_INDEX_MASK);

    for (u32 word_index = 0u; word_index < HDMI_INFO_PKT_DWORDS; word_index++) {
        u32 dword = 0u;
        memcpy(&dword, packet + word_index * sizeof(u32), sizeof dword);
        ip_w32(HWID_DMU, 2, DCN3_VPG_GENERIC_PACKET_DATA(dig_fe), dword);
    }

    u32 immediate_update = ip_r32(HWID_DMU, 2, DCN3_VPG_GSP_IMMED_UPDATE(dig_fe));
    ip_w32(HWID_DMU, 2, DCN3_VPG_GSP_IMMED_UPDATE(dig_fe),
           immediate_update | VPG_GENERIC0_IMMED_UPDATE_MASK);

    /* Enable continuous transmission of Generic Packet 0 (AVI InfoFrame) on VBI line 2. */
    u32 packet_control0 = ip_r32(HWID_DMU, 2, DCN3_HDMI_GENERIC_PKT_CTL0(dig_fe, dig_shift));
    packet_control0 |= HDMI_GENERIC0_SEND_MASK | HDMI_GENERIC0_CONT_MASK;
    ip_w32(HWID_DMU, 2, DCN3_HDMI_GENERIC_PKT_CTL0(dig_fe, dig_shift), packet_control0);

    u32 packet_control1 = ip_r32(HWID_DMU, 2, DCN3_HDMI_GENERIC_PKT_CTL1(dig_fe, dig_shift));
    packet_control1 = (packet_control1 & ~HDMI_GENERIC0_LINE_MASK) | HDMI_GENERIC0_DEFAULT_LINE;
    ip_w32(HWID_DMU, 2, DCN3_HDMI_GENERIC_PKT_CTL1(dig_fe, dig_shift), packet_control1);
    return 1;
}

static int hdmi_pclk_within_snap_tolerance(u32 measured_pclk_100hz, u32 target_pclk_100hz)
{
    if (measured_pclk_100hz == 0u) {
        return 1;
    }

    u32 difference = (measured_pclk_100hz > target_pclk_100hz)
                         ? (measured_pclk_100hz - target_pclk_100hz)
                         : (target_pclk_100hz - measured_pclk_100hz);
    return difference <= target_pclk_100hz / HDMI_CLOCK_SNAP_DIVISOR;
}

u32 amdgpu_hdmi_exact_pclk_100hz(u32 width, u32 height, u32 hz, u32 measured_pclk_100hz,
                                 u32 known_edid_pclk_khz)
{
    if (known_edid_pclk_khz >= HDMI_MIN_PCLK_KHZ &&
        known_edid_pclk_khz <= HDMI_20_TMDS_MAX_PCLK_KHZ) {
        return known_edid_pclk_khz * 10u;
    }

    for (u32 i = 0u; i < ARRAY_LEN(k_cta_vic_table); i++) {
        const Dcn3Timing *entry = &k_cta_vic_table[i].timing;

        if (entry->h_active == width && entry->v_active == height &&
            hz_within_tolerance(hz, entry->hz, HDMI_CLOCK_SNAP_HZ_TOLERANCE)) {
            u32 target = entry->pclk_khz * 10u;

            if (hdmi_pclk_within_snap_tolerance(measured_pclk_100hz, target)) {
                return target;
            }
        }
    }

    /* Non-CTA CVT-RB standard mode: 2560x1440 @ 60 Hz (241.5 MHz). */
    static const struct {
        u32 width;
        u32 height;
        u32 hz;
        u32 pclk_100hz;
    } k_standard_clocks[] = {
        {2560u, 1440u, 60u, 2415000u},
    };

    for (u32 i = 0u; i < ARRAY_LEN(k_standard_clocks); i++) {
        if (k_standard_clocks[i].width == width && k_standard_clocks[i].height == height &&
            hz_within_tolerance(hz, k_standard_clocks[i].hz, HDMI_CLOCK_SNAP_HZ_TOLERANCE)) {
            u32 target = k_standard_clocks[i].pclk_100hz;

            if (hdmi_pclk_within_snap_tolerance(measured_pclk_100hz, target)) {
                return target;
            }
        }
    }

    return measured_pclk_100hz;
}

/* ------------------------------------------- Section C: DCN 3.1.4 DMCUB Runner */

static int dcn314_dmub_alloc_arena(void)
{
    if (s_dmub.cpu_base) {
        return 1;
    }

    if (!s_live_vram_vis) {
        return 0;
    }

    u64 vram_offset = 0ull;

    kmutex_lock(&s_gpu_mtx);
    int alloc_ok =
        vram_alloc(s_live_vram_vis, DMCUB_VRAM_ARENA_BYTES, DMCUB_VRAM_ARENA_ALIGN, &vram_offset);
    kmutex_unlock(&s_gpu_mtx);

    if (!alloc_ok) {
        kprintf("amdgpu: dmub: failed to allocate %u KB visible VRAM arena\n",
                DMCUB_VRAM_ARENA_BYTES >> 10);
        return 0;
    }

    volatile u8 *mapped =
        (volatile u8 *)mmio_map_wc(s_hw_info.vram_bar + vram_offset, DMCUB_VRAM_ARENA_BYTES);

    if (!mapped) {
        kmutex_lock(&s_gpu_mtx);
        vram_free(s_live_vram_vis, vram_offset, DMCUB_VRAM_ARENA_BYTES);
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    s_dmub.vram_mc_base = s_fb_start + vram_offset;
    s_dmub.cpu_base = mapped;
    return 1;
}

static void dcn314_dmub_zero_vram(u32 region_offset, u32 size_bytes)
{
    volatile u32 *dest = (volatile u32 *)(s_dmub.cpu_base + region_offset);
    u32 dword_count = size_bytes / 4u;

    for (u32 i = 0u; i < dword_count; i++) {
        dest[i] = 0u;
    }
}

static void dcn314_dmub_copy_to_vram(u32 region_offset, const void *src, u32 size_bytes)
{
    const u8 *src_bytes = (const u8 *)src;
    volatile u8 *dest_bytes = s_dmub.cpu_base + region_offset;

    for (u32 i = 0u; i < size_bytes; i++) {
        dest_bytes[i] = src_bytes[i];
    }
}

static void dcn314_dmub_reset(void)
{
    u32 in_reset = ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL2) & DMCUB_CNTL2_SOFT_RESET_MASK;

    if (in_reset == 0u) {
        u32 stop_command =
            DMCUB_GPINT_STATUS_BIT | ((u32)DMCUB_GPINT_STOP_FW << DMCUB_GPINT_CMD_SHIFT);
        ip_w32(HWID_DMU, 2, DCN314_DMCUB_GPINT_DATAIN1, stop_command);

        int ack_ok = dcn314_dmub_wait_reg(DCN314_DMCUB_GPINT_DATAIN1, DMCUB_GPINT_STATUS_BIT, 0u);
        int resp_ok = dcn314_dmub_wait_reg(DCN314_DMCUB_SCRATCH7, DMUB_REG_FULL_MASK,
                                           DMCUB_GPINT_STOP_FW_RESP);
        int idle_ok = dcn314_dmub_wait_reg(DCN314_DMCUB_CNTL, DMCUB_CNTL_PWAIT_MODE_MASK,
                                           DMCUB_CNTL_PWAIT_MODE_MASK);

        if (!ack_ok || !resp_ok || !idle_ok) {
            kprintf("amdgpu: dmub: soft-stop handshake timed out (ack=%d resp=%d idle=%d); forcing "
                    "reset\n",
                    ack_ok, resp_ok, idle_ok);
        }
    }

    u32 dmcub_control2 = ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL2);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_CNTL2, dmcub_control2 | DMCUB_CNTL2_SOFT_RESET_MASK);

    u32 dmcub_control = ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_CNTL, dmcub_control & ~DMCUB_CNTL_ENABLE_MASK);

    u32 mmhubbub = ip_r32(HWID_DMU, 2, DCN314_MMHUBBUB_SOFT_RESET);
    ip_w32(HWID_DMU, 2, DCN314_MMHUBBUB_SOFT_RESET, mmhubbub | MMHUBBUB_DMUIF_SOFT_RESET_MASK);

    ip_w32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_RPTR, 0u);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_WPTR, 0u);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX1_RPTR, 0u);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX1_WPTR, 0u);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX0_RPTR, 0u);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX0_WPTR, 0u);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_SCRATCH0, 0u);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_GPINT_DATAIN1, 0u);
}

static void dcn314_dmub_program_cw(u32 window_index, u64 mc_addr, u32 base_addr, u32 size_bytes)
{
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_CW_OFFSET(window_index), (u32)mc_addr);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_CW_OFFSET_HI(window_index), (u32)(mc_addr >> 32));
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_CW_BASE(window_index), base_addr);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_CW_TOP(window_index),
           DMCUB_REGION_ENABLE_MASK | ((base_addr + size_bytes) & DMCUB_REGION_TOP_MASK));
}

static void dcn314_dmub_setup_windows(void)
{
    u64 cw3_mc = s_dmub.vram_mc_base + DMCUB_VBIOS_REGION_OFFSET;
    u64 cw4_mc = s_dmub.vram_mc_base + DMCUB_MAILBOX_REGION_OFFSET;
    u64 cw5_mc = s_dmub.vram_mc_base + DMCUB_TRACEBUF_REGION_OFFSET;
    u64 cw6_mc = s_dmub.vram_mc_base + DMCUB_FW_STATE_REGION_OFFSET;

    dcn314_dmub_program_cw(DMCUB_CW3_INDEX, cw3_mc, DMCUB_CW3_BASE_ADDR, DMCUB_VBIOS_REGION_SIZE);
    dcn314_dmub_program_cw(DMCUB_CW4_INDEX, cw4_mc, DMCUB_CW4_BASE_ADDR, DMCUB_MAILBOX_REGION_SIZE);
    dcn314_dmub_program_cw(DMCUB_CW5_INDEX, cw5_mc, DMCUB_CW5_BASE_ADDR,
                           DMCUB_TRACEBUF_REGION_SIZE);
    dcn314_dmub_program_cw(DMCUB_CW6_INDEX, cw6_mc, DMCUB_CW6_BASE_ADDR,
                           DMCUB_FW_STATE_REGION_SIZE);

    ip_w32(HWID_DMU, 2, DCN314_DMCUB_REGION5_OFFSET, (u32)cw5_mc);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_REGION5_OFFSET_HI, (u32)(cw5_mc >> 32));
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_REGION5_TOP_ADDR,
           DMCUB_REGION_ENABLE_MASK | ((DMCUB_TRACEBUF_REGION_SIZE - 1u) & DMCUB_REGION_TOP_MASK));

    ip_w32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_BASE_ADDR, DMCUB_CW4_BASE_ADDR);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_SIZE, DMCUB_INBOX1_SIZE);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX1_BASE_ADDR, DMCUB_CW4_BASE_ADDR + DMCUB_INBOX1_SIZE);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX1_SIZE, DMCUB_OUTBOX1_SIZE);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX0_BASE_ADDR,
           DMCUB_REGION5_BASE_ADDR + DMCUB_OUTBOX0_OFFSET);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX0_SIZE,
           DMCUB_TRACEBUF_REGION_SIZE - DMCUB_OUTBOX0_OFFSET);
}

static int dcn314_dmub_is_running(void)
{
    if (!s_dmub.ready) {
        return 0;
    }

    u32 scratch0 = ip_r32(HWID_DMU, 2, DCN314_DMCUB_SCRATCH0);
    u32 dmcub_control = ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL);
    u32 ready_mask = DMCUB_SCRATCH0_DAL_FW_MASK | DMCUB_SCRATCH0_MAILBOX_RDY_MASK;

    if ((dmcub_control & DMCUB_CNTL_ENABLE_MASK) && (scratch0 & ready_mask) == ready_mask) {
        return 1;
    }

    s_dmub.ready = 0;
    return 0;
}

static void dcn314_dmub_ensure_firmware(void)
{
    /* Ensure PSP has loaded DMCUB firmware (CW0/CW1 are PSP-secured and read as 0 to CPU). */
    u32 pre_scratch0 = ip_r32(HWID_DMU, 2, DCN314_DMCUB_SCRATCH0);

    if ((pre_scratch0 & DMCUB_SCRATCH0_DAL_FW_MASK) == 0u) {
        if (!amdgpu_psp_ensure_dmub()) {
            kprintf("amdgpu: dmub: PSP DMUB load unavailable; proceeding with existing firmware "
                    "(scratch0=0x%08x)\n",
                    pre_scratch0);
        }
    }
}

static void dcn314_dmub_populate_memory(const u8 *vbios_image, u32 vbios_size)
{
    dcn314_dmub_zero_vram(DMCUB_VBIOS_REGION_OFFSET, DMCUB_VBIOS_REGION_SIZE);
    dcn314_dmub_copy_to_vram(DMCUB_VBIOS_REGION_OFFSET, vbios_image, vbios_size);
    dcn314_dmub_zero_vram(DMCUB_MAILBOX_REGION_OFFSET, DMCUB_MAILBOX_REGION_SIZE);
    dcn314_dmub_zero_vram(DMCUB_TRACEBUF_REGION_OFFSET, DMCUB_TRACEBUF_REGION_SIZE);
    dcn314_dmub_zero_vram(DMCUB_FW_STATE_REGION_OFFSET, DMCUB_FW_STATE_REGION_SIZE);
    amdgpu_hdp_flush();
}

static int dcn314_dmub_release_and_wait(u32 vbios_size)
{
    /* Release DMCUB from reset (dmub_dcn31_reset_release). */
    u32 mmhubbub = ip_r32(HWID_DMU, 2, DCN314_MMHUBBUB_SOFT_RESET);
    ip_w32(HWID_DMU, 2, DCN314_MMHUBBUB_SOFT_RESET, mmhubbub & ~MMHUBBUB_DMUIF_SOFT_RESET_MASK);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_SCRATCH15, 0u);

    u32 dmcub_control = ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_CNTL,
           dmcub_control | DMCUB_CNTL_ENABLE_MASK | DMCUB_CNTL_TRACEPORT_EN_MASK);

    u32 dmcub_control2 = ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL2);
    ip_w32(HWID_DMU, 2, DCN314_DMCUB_CNTL2, dmcub_control2 & ~DMCUB_CNTL2_SOFT_RESET_MASK);

    /* Wait for firmware to finish auto-load and mark inbox1 mailbox ready. */
    int ready = dcn314_dmu_wait_reg(DCN314_DMCUB_SCRATCH0, DMCUB_SCRATCH0_MAILBOX_RDY_MASK,
                                    DMCUB_SCRATCH0_MAILBOX_RDY_MASK, DMCUB_BOOT_TIMEOUT_US,
                                    DMCUB_BOOT_POLL_STEP_US);

    u32 boot_status = ip_r32(HWID_DMU, 2, DCN314_DMCUB_SCRATCH0);

    if (ready && (boot_status & DMCUB_SCRATCH0_MAILBOX_RDY_MASK) != 0u) {
        s_dmub.inbox1_wptr = 0u;
        s_dmub.ready = 1;
        kprintf("amdgpu: DCN 3.1.4 DMUB ready (scratch0=0x%08x vbios=%u B arena=0x%llx)\n",
                boot_status, vbios_size, s_dmub.vram_mc_base);
        return 1;
    }

    kprintf("amdgpu: DCN 3.1.4 DMUB boot timed out (scratch0=0x%08x cntl=0x%08x cntl2=0x%08x)\n",
            boot_status, ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL2));
    return 0;
}

int dcn314_dmub_init(void)
{
    if (!s_hw_info.is_phoenix) {
        return 0;
    }

    if (dcn314_dmub_is_running()) {
        return 1;
    }

    dcn314_dmub_ensure_firmware();

    const u8 *vbios_image = NULL;
    u32 vbios_size = 0u;

    if (!amdgpu_vbios_find_image(&vbios_image, &vbios_size, 0) || !vbios_image ||
        vbios_size == 0u) {
        kprintf("amdgpu: dmub: ACPI VFCT VBIOS image not available\n");
        return 0;
    }

    if (vbios_size > DMCUB_VBIOS_REGION_SIZE) {
        vbios_size = DMCUB_VBIOS_REGION_SIZE;
    }

    if (!dcn314_dmub_alloc_arena()) {
        return 0;
    }

    dcn314_dmub_reset();
    dcn314_dmub_populate_memory(vbios_image, vbios_size);
    dcn314_dmub_setup_windows();
    return dcn314_dmub_release_and_wait(vbios_size);
}

static void dcn314_rdpcstx1_dump_status(void)
{
    kprintf(
        "  RDPCSTX1: cntl=0x%08x clk=0x%08x cntl2=0x%08x uniphyb=0x%08x\n",
        ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_CNTL), ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_CLOCK_CNTL),
        ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_CNTL2), ip_r32(HWID_DMU, 2, DCN314_UNIPHYB_LINK_CNTL));
    kprintf("            phy0=0x%08x phy2=0x%08x phy3=0x%08x phy4=0x%08x phy5=0x%08x phy6=0x%08x\n",
            ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_PHY_CNTL0),
            ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_PHY_CNTL2),
            ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_PHY_CNTL3),
            ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_PHY_CNTL4),
            ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_PHY_CNTL5),
            ip_r32(HWID_DMU, 2, DCN314_RDPCSTX1_PHY_CNTL6));
}

void dcn314_dmub_dump_status(void)
{
    if (!s_hw_info.is_phoenix) {
        return;
    }

    kprintf("  DMCUB: cntl=0x%08x cntl2=0x%08x scratch0=0x%08x s14=0x%08x s15=0x%08x "
            "inbox1=%u/%u\n",
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL), ip_r32(HWID_DMU, 2, DCN314_DMCUB_CNTL2),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_SCRATCH0), ip_r32(HWID_DMU, 2, DCN314_DMCUB_SCRATCH14),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_SCRATCH15),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_RPTR),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_WPTR));
    kprintf("         faults: inst=0x%08x data=0x%08x undef=0x%08x outbox0=%u/%u\n",
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_INST_FETCH_FAULT),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_DATA_WRITE_FAULT),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_UNDEF_ADDR_FAULT),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX0_RPTR),
            ip_r32(HWID_DMU, 2, DCN314_DMCUB_OUTBOX0_WPTR));
    dcn314_rdpcstx1_dump_status();
}

static int dcn314_dmub_exec_cmd(const DmubRbCmd *command)
{
    if (!command || !dcn314_dmub_init()) {
        return 0;
    }

    u32 wptr = s_dmub.inbox1_wptr;
    u32 rptr = ip_r32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_RPTR);

    if (rptr >= DMCUB_INBOX1_SIZE) {
        kprintf("amdgpu: dmub: invalid inbox1 rptr=%u\n", rptr);
        s_dmub.ready = 0;
        return 0;
    }

    volatile u32 *slot = (volatile u32 *)(s_dmub.cpu_base + DMCUB_MAILBOX_REGION_OFFSET + wptr);

    for (u32 i = 0u; i < DMCUB_CMD_SIZE_BYTES / 4u; i++) {
        slot[i] = command->raw_dwords[i];
    }

    /* Flush WC writes and read back last dword before advancing WPTR (dmub_srv_cmd_execute). */
    amdgpu_hdp_flush();
    (void)slot[(DMCUB_CMD_SIZE_BYTES / 4u) - 1u];

    u32 next_wptr = wptr + DMCUB_CMD_SIZE_BYTES;

    if (next_wptr >= DMCUB_INBOX1_SIZE) {
        next_wptr = 0u;
    }

    ip_w32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_WPTR, next_wptr);
    s_dmub.inbox1_wptr = next_wptr;

    u64 start_us = time_us();

    for (;;) {
        u32 cur_rptr = ip_r32(HWID_DMU, 2, DCN314_DMCUB_INBOX1_RPTR);

        if (cur_rptr == next_wptr) {
            return 1;
        }

        if (cur_rptr >= DMCUB_INBOX1_SIZE) {
            kprintf("amdgpu: dmub: inbox1 rptr fault (%u)\n", cur_rptr);
            s_dmub.ready = 0;
            return 0;
        }

        if (time_us() - start_us >= DMCUB_CMD_TIMEOUT_US) {
            kprintf("amdgpu: dmub: command (type=%u sub=%u) timed out (rptr=%u wptr=%u)\n",
                    command->header.type, command->header.sub_type, cur_rptr, next_wptr);
            s_dmub.ready = 0;
            return 0;
        }

        amdgpu_poll_pause(start_us, DMCUB_CMD_POLL_STEP_US, &s_hdmi_wait_chan);
    }
}

static u8 dcn314_be_to_uniphy_encoder_id(u32 dig_be)
{
    static const u8 k_uniphy_ids[7] = {
        ATOM_ENCODER_UNIPHY_AB, ATOM_ENCODER_UNIPHY_AB, ATOM_ENCODER_UNIPHY_CD,
        ATOM_ENCODER_UNIPHY_CD, ATOM_ENCODER_UNIPHY_EF, ATOM_ENCODER_UNIPHY_EF,
        ATOM_ENCODER_UNIPHY_G,
    };

    if (dig_be < ARRAY_LEN(k_uniphy_ids)) {
        return k_uniphy_ids[dig_be];
    }

    return ATOM_ENCODER_UNIPHY_AB;
}

static int dcn314_dmub_set_pixel_clock(u32 dig_be, u32 otg, u32 pclk_khz)
{
    DmubRbCmd command;
    memset(&command, 0, sizeof command);

    command.set_pixel_clock.header.type = DMUB_CMD_TYPE_VBIOS;
    command.set_pixel_clock.header.sub_type = DMUB_CMD_VBIOS_SET_PIXEL_CLOCK;
    command.set_pixel_clock.header.payload_bytes =
        (u8)(sizeof(DmubCmdSetPixelClock) - sizeof(DmubCmdHeader));
    command.set_pixel_clock.pixel_clock.pixclk_100hz = pclk_khz * 10u;
    command.set_pixel_clock.pixel_clock.pll_id = (u8)(ATOM_COMBOPHY_PLL0 + dig_be);
    command.set_pixel_clock.pixel_clock.encoder_object_id = dcn314_be_to_uniphy_encoder_id(dig_be);
    command.set_pixel_clock.pixel_clock.encoder_mode = ATOM_ENCODER_MODE_HDMI;
    command.set_pixel_clock.pixel_clock.misc_info = 0u;
    command.set_pixel_clock.pixel_clock.crtc_id = (u8)otg;
    command.set_pixel_clock.pixel_clock.deep_color_ratio = 0u;

    if (!dcn314_dmub_exec_cmd(&command)) {
        return 0;
    }

    /* Resync deep color DTO for 24-bit RGB (dce112_program_pixel_clk_resync). */
    u32 resync = ip_r32(HWID_DMU, 1, DCN314_PHYPLL_RESYNC_CNTL(dig_be));
    ip_w32(HWID_DMU, 1, DCN314_PHYPLL_RESYNC_CNTL(dig_be), resync & ~HDMI_PHYPLL_RESYNC_DC_MASK);
    return 1;
}

static int dcn314_dmub_dig_encoder_setup(u32 dig_fe, u32 pclk_khz)
{
    DmubRbCmd command;
    memset(&command, 0, sizeof command);

    command.digx_encoder_control.header.type = DMUB_CMD_TYPE_VBIOS;
    command.digx_encoder_control.header.sub_type = DMUB_CMD_VBIOS_DIGX_ENCODER_CONTROL;
    command.digx_encoder_control.header.payload_bytes =
        (u8)(sizeof(DmubCmdDigxEncoderControl) - sizeof(DmubCmdHeader));
    command.digx_encoder_control.stream_param.dig_id = (u8)dig_fe;
    command.digx_encoder_control.stream_param.action = ATOM_ENCODER_CMD_STREAM_SETUP;
    command.digx_encoder_control.stream_param.dig_mode = ATOM_ENCODER_MODE_HDMI;
    command.digx_encoder_control.stream_param.lane_num = HDMI_TMDS_LANE_COUNT;
    command.digx_encoder_control.stream_param.pclk_10khz = pclk_khz / 10u;
    command.digx_encoder_control.stream_param.bit_per_color = ATOM_PANEL_8BIT_PER_COLOR;

    return dcn314_dmub_exec_cmd(&command);
}

static int dcn314_dmub_dig_transmitter_control(u32 dig_be, u32 hpd_select, u8 action, u32 pclk_khz)
{
    DmubRbCmd command;
    memset(&command, 0, sizeof command);

    command.dig1_transmitter_control.header.type = DMUB_CMD_TYPE_VBIOS;
    command.dig1_transmitter_control.header.sub_type = DMUB_CMD_VBIOS_DIG1_TRANSMITTER_CTL;
    command.dig1_transmitter_control.header.payload_bytes =
        (u8)(sizeof(DmubCmdDig1TransmitterControl) - sizeof(DmubCmdHeader));
    command.dig1_transmitter_control.dig_v1_7.phy_id = (u8)dig_be;
    command.dig1_transmitter_control.dig_v1_7.action = action;
    command.dig1_transmitter_control.dig_v1_7.dig_mode = ATOM_ENCODER_MODE_HDMI;
    command.dig1_transmitter_control.dig_v1_7.lane_num =
        (action == ATOM_TRANSMITTER_ACTION_DISABLE) ? 0u : HDMI_TMDS_LANE_COUNT;
    command.dig1_transmitter_control.dig_v1_7.symclk_10khz =
        (action == ATOM_TRANSMITTER_ACTION_DISABLE) ? 0u : (pclk_khz / 10u);
    command.dig1_transmitter_control.dig_v1_7.hpd_sel = (u8)(hpd_select + 1u);
    command.dig1_transmitter_control.dig_v1_7.digfe_sel = 0u;
    command.dig1_transmitter_control.dig_v1_7.conn_object_id =
        (action == ATOM_TRANSMITTER_ACTION_DISABLE) ? ATOM_CONNECTOR_HDMI_TYPE_A : 0u;

    return dcn314_dmub_exec_cmd(&command);
}

static int dcn314_i2c_write_reg(u32 ddc_line, u8 slave_write_addr, u8 reg_offset, u8 reg_value)
{
    dcn314_i2c_reset_status();

    u32 transaction = DC_I2C_TX_STOP_ON_NACK_MASK | DC_I2C_TX_START_MASK | DC_I2C_TX_STOP_MASK |
                      (DC_I2C_WRITE_REG_BYTES << DC_I2C_TX_COUNT_SHIFT);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_TRANSACTION(0u), transaction);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA,
           DC_I2C_DATA_INDEX_WRITE_MASK | ((u32)slave_write_addr << DC_I2C_DATA_BYTE_SHIFT));
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA, (u32)reg_offset << DC_I2C_DATA_BYTE_SHIFT);
    ip_w32(HWID_DMU, 2, DCN314_DC_I2C_DATA, (u32)reg_value << DC_I2C_DATA_BYTE_SHIFT);

    return dcn314_i2c_start(ddc_line, 1u);
}

static int hdmi_scdc_write_needed(u32 target_pclk_khz, u32 current_pclk_khz, int baseline_scrambled,
                                  int scdc_dirty)
{
    return target_pclk_khz > HDMI_14_TMDS_MAX_PCLK_KHZ ||
           current_pclk_khz > HDMI_14_TMDS_MAX_PCLK_KHZ || baseline_scrambled || scdc_dirty;
}

static int hdmi_scdc_next_dirty(int was_dirty, int enable_scramble, int i2c_status)
{
    if (enable_scramble) {
        if (i2c_status == HDMI_I2C_OK || i2c_status == HDMI_I2C_TIMEOUT) {
            return 1;
        }

        return was_dirty;
    }

    if (i2c_status == HDMI_I2C_OK) {
        return 0;
    }

    return was_dirty;
}

static int hdmi_scdc_write_must_succeed(int enable_scramble, int was_dirty)
{
    return enable_scramble || was_dirty;
}

/* Configure HDMI 2.0 SCDC scrambling + 1/4 clock-channel ratio (Linux write_scdc_data).
 * Returns HDMI_I2C_OK on ACK, HDMI_I2C_NACK if sink refused, or HDMI_I2C_TIMEOUT if unknown. */
static int dcn314_hdmi_scdc_configure(u32 ddc_line, int enable_scramble)
{
    if (ddc_line >= DCN314_NUM_DDC_LINES || !dcn314_i2c_acquire(ddc_line)) {
        return HDMI_I2C_TIMEOUT;
    }

    (void)dcn314_i2c_write_reg(ddc_line, DDC_SCDC_ADDR_WRITE, SCDC_REG_SOURCE_VERSION,
                               SCDC_SOURCE_VERSION_1);

    u8 tmds_config = enable_scramble ? SCDC_TMDS_SCRAMBLE_1_4 : 0u;
    int status =
        dcn314_i2c_write_reg(ddc_line, DDC_SCDC_ADDR_WRITE, SCDC_REG_TMDS_CONFIG, tmds_config);

    dcn314_i2c_release(ddc_line, status != HDMI_I2C_OK);
    s_hdmi_scdc_dirty = hdmi_scdc_next_dirty(s_hdmi_scdc_dirty, enable_scramble, status);

    const char *status_text =
        (status == HDMI_I2C_OK) ? "ok" : ((status == HDMI_I2C_NACK) ? "nack" : "timeout");
    kprintf("amdgpu: hdmi: SCDC TMDS_CONFIG=0x%02x on DDC%u -> %s\n", tmds_config, ddc_line,
            status_text);
    return status;
}

/* Program HDMI stream attributes for 8-bit TMDS (<= 600 MHz; Linux 6.12
 * enc314_stream_encoder_hdmi_set_stream_attribute). */
static void dcn314_hdmi_program_stream_attr(u32 dig_fe, u32 dig_shift, u32 pclk_khz)
{
    u32 hdmi_control = ip_r32(HWID_DMU, 2, DCN3_HDMI_CONTROL(dig_fe, dig_shift));
    hdmi_control &= ~(HDMI_CTL_DEEP_COLOR_ENABLE_MASK | HDMI_CTL_DEEP_COLOR_DEPTH_MASK |
                      HDMI_CTL_DATA_SCRAMBLE_EN_MASK | HDMI_CTL_CLOCK_CHANNEL_RATE_MASK);
    hdmi_control |= DIG0_HDMI_CONTROL__HDMI_PACKET_GEN_VERSION_MASK |
                    DIG0_HDMI_CONTROL__HDMI_KEEPOUT_MODE_MASK |
                    DIG0_HDMI_CONTROL__HDMI_NO_EXTRA_NULL_PACKET_FILLED_MASK;

    if (pclk_khz > HDMI_14_TMDS_MAX_PCLK_KHZ) {
        hdmi_control |= HDMI_CTL_DATA_SCRAMBLE_EN_MASK | HDMI_CTL_CLOCK_CHANNEL_RATE_MASK;
    }

    ip_w32(HWID_DMU, 2, DCN3_HDMI_CONTROL(dig_fe, dig_shift), hdmi_control);

    u32 vbi_control = ip_r32(HWID_DMU, 2, DCN3_HDMI_VBI_PKT_CTL(dig_fe, dig_shift));
    vbi_control &= ~DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_ACP_SEND_MASK;
    vbi_control |= DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_GC_CONT_MASK |
                   DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_GC_SEND_MASK |
                   DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_NULL_SEND_MASK;
    ip_w32(HWID_DMU, 2, DCN3_HDMI_VBI_PKT_CTL(dig_fe, dig_shift), vbi_control);

    u32 gc = ip_r32(HWID_DMU, 2, DCN3_HDMI_GC(dig_fe, dig_shift));
    ip_w32(HWID_DMU, 2, DCN3_HDMI_GC(dig_fe, dig_shift), gc & ~DIG0_HDMI_GC__HDMI_GC_AVMUTE_MASK);
}

/* ------------------------------------------- Section D: DCN 3.1.4 HDMI Modesetter */

void dcn314_hdmi_calc_dlg_regs(const Dcn3Timing *timing, u32 refclk_khz,
                               Dcn314HdmiDlgRegs *registers_out)
{
    if (!timing || !registers_out || timing->pclk_khz == 0u || timing->h_total == 0u ||
        timing->v_total == 0u) {
        return;
    }

    if (refclk_khz == 0u) {
        refclk_khz = DCN314_DEFAULT_REFCLK;
    }

    u32 h_blank_end = timing->h_total - timing->h_active - timing->h_front_porch;
    u32 v_blank_end = timing->v_total - timing->v_active - timing->v_front_porch;
    u32 v_blank_start = v_blank_end + timing->v_active;

    u64 ref_to_pix = (((u64)refclk_khz << HDMI_DLG_REF_TO_PIX_SHIFT) + (timing->pclk_khz / 2u)) /
                     timing->pclk_khz;
    u64 refcyc_htotal = ((((u64)refclk_khz * (u64)timing->h_total) << HDMI_DLG_HTOTAL_FRAC_SHIFT) +
                         (timing->pclk_khz / 2u)) /
                        timing->pclk_khz;
    u64 refcyc_hblank = ((u64)h_blank_end * (u64)refclk_khz) / timing->pclk_khz;
    u64 refcyc_line = ((u64)timing->h_total * (u64)refclk_khz) / timing->pclk_khz;
    u64 min_dst_y = (u64)v_blank_start << HDMI_DLG_MIN_DST_Y_SHIFT;

    if (ref_to_pix > HDMI_DLG_REF_TO_PIX_MASK) {
        ref_to_pix = HDMI_DLG_REF_TO_PIX_MASK;
    }

    if (refcyc_htotal > HDMI_DLG_REFCYC_HTOTAL_MASK) {
        refcyc_htotal = HDMI_DLG_REFCYC_HTOTAL_MASK;
    }

    if (refcyc_hblank > HDMI_DLG_HBLANK_END_MASK) {
        refcyc_hblank = HDMI_DLG_HBLANK_END_MASK;
    }

    if (refcyc_line > HDMI_DLG_LINE_DELIVERY_MASK) {
        refcyc_line = HDMI_DLG_LINE_DELIVERY_MASK;
    }

    if (min_dst_y > HDMI_DLG_MIN_DST_Y_MASK) {
        min_dst_y = HDMI_DLG_MIN_DST_Y_MASK;
    }

    registers_out->ref_freq_to_pix_freq = (u32)ref_to_pix;
    registers_out->refcyc_per_htotal = (u32)refcyc_htotal;
    registers_out->refcyc_h_blank_end = (u32)refcyc_hblank;
    registers_out->dlg_vblank_end = v_blank_end & HDMI_DLG_VBLANK_END_MASK;
    registers_out->min_dst_y_next_start = (u32)min_dst_y;
    registers_out->refcyc_per_line_delivery = (u32)refcyc_line;
}

static void dcn314_hdmi_baseline_offsets(u32 pipe, u32 otg, u32 offsets[HDMI_BASE_REG_COUNT])
{
    const u32 list[HDMI_BASE_REG_COUNT] = {
        DCN3_OTG_H_TOTAL(otg),
        DCN3_OTG_H_BLANK(otg),
        DCN3_OTG_H_SYNC_A(otg),
        DCN3_OTG_H_SYNC_A_CNTL(otg),
        DCN3_OTG_H_TIMING_CNTL(otg),
        DCN3_OTG_V_TOTAL(otg),
        DCN3_OTG_V_TOTAL_MIN(otg),
        DCN3_OTG_V_TOTAL_MAX(otg),
        DCN3_OTG_V_TOTAL_CONTROL(otg),
        DCN3_OTG_V_BLANK(otg),
        DCN3_OTG_V_SYNC_A(otg),
        DCN3_OTG_V_SYNC_A_CNTL(otg),
        DCN314_OTG_VSTARTUP_PARAM(otg),
        DCN314_OTG_VUPDATE_PARAM(otg),
        DCN314_OTG_VREADY_PARAM(otg),
        DCN3_HUBPREQ_SURFACE_PITCH(pipe),
        DCN3_HUBP_VIEWPORT_START(pipe),
        DCN3_HUBP_VIEWPORT_DIM(pipe),
        DCN3_HUBPREQ_BLANK_OFFSET_0(pipe),
        DCN3_HUBPREQ_BLANK_OFFSET_1(pipe),
        DCN3_HUBPREQ_DST_DIMENSIONS(pipe),
        DCN3_HUBPREQ_PER_LINE_DELIVERY(pipe),
        DCN3_HUBPREQ_REF_FREQ_TO_PIX(pipe),
        DCN3_DSCL_MODE(pipe),
        DCN3_DSCL_RECOUT_START(pipe),
        DCN3_DSCL_RECOUT_SIZE(pipe),
        DCN3_DSCL_MPC_SIZE(pipe),
    };

    memcpy(offsets, list, sizeof list);
}

int dcn314_hdmi_save_baseline(u32 pipe, u32 otg, u32 dig_be, u32 dig_fe, u32 width, u32 height,
                              u32 pitch, u32 hz, u32 pclk_khz, u64 buf0_mc)
{
    if (s_hdmi_base.valid) {
        return 1;
    }

    u32 dig_shift = DCN314_DIG_REG_SHIFT;
    u32 be_cntl = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(dig_be, dig_shift));
    u32 ref_to_pix =
        ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_REF_FREQ_TO_PIX(pipe)) & HDMI_DLG_REF_TO_PIX_MASK;
    u32 refclk_khz = DCN314_DEFAULT_REFCLK;

    if (ref_to_pix != 0u && pclk_khz >= HDMI_MIN_PCLK_KHZ) {
        u64 measured_ref = (((u64)ref_to_pix * (u64)pclk_khz) + HDMI_DLG_REF_TO_PIX_ROUND) >>
                           HDMI_DLG_REF_TO_PIX_SHIFT;

        if (measured_ref >= HDMI_REFCLK_MIN_KHZ && measured_ref <= HDMI_REFCLK_MAX_KHZ) {
            refclk_khz = (u32)measured_ref;
        }
    }

    memset(&s_hdmi_base, 0, sizeof s_hdmi_base);
    s_hdmi_base.valid = 1;
    s_hdmi_base.pipe = pipe;
    s_hdmi_base.otg = otg;
    s_hdmi_base.dig_be = dig_be;
    s_hdmi_base.dig_fe = dig_fe;
    s_hdmi_base.hpd_select = (be_cntl >> DIG0_DIG_BE_CNTL__DIG_HPD_SELECT__SHIFT) &
                             DIG0_DIG_BE_CNTL__DIG_HPD_SELECT_MASK;
    s_hdmi_base.ddc_line = s_hdmi_base.hpd_select;
    s_hdmi_base.width = width;
    s_hdmi_base.height = height;
    s_hdmi_base.pitch = pitch;
    s_hdmi_base.hz = hz;
    s_hdmi_base.pclk_khz = pclk_khz;
    s_hdmi_base.refclk_khz = refclk_khz;
    s_hdmi_base.buf0_mc = buf0_mc;
    s_hdmi_base.otg_pixel_rate_cntl = ip_r32(HWID_DMU, 1, DCN3_OTG_PIXEL_RATE_CNTL(otg));
    s_hdmi_base.vtg_control = ip_r32(HWID_DMU, 2, DCN314_VTG_CONTROL(otg));
    s_hdmi_base.hdmi_control = ip_r32(HWID_DMU, 2, DCN3_HDMI_CONTROL(dig_fe, dig_shift));
    s_hdmi_scdc_dirty = (pclk_khz > HDMI_14_TMDS_MAX_PCLK_KHZ ||
                         (s_hdmi_base.hdmi_control & HDMI_CTL_DATA_SCRAMBLE_EN_MASK) != 0u)
                            ? 1
                            : 0;

    u32 reg_offsets[HDMI_BASE_REG_COUNT];
    dcn314_hdmi_baseline_offsets(pipe, otg, reg_offsets);

    for (u32 i = 0u; i < HDMI_BASE_REG_COUNT; i++) {
        s_hdmi_base.pipe_regs[i] = ip_r32(HWID_DMU, 2, reg_offsets[i]);
    }

    return 1;
}

void dcn314_hdmi_set_ddc_line(u32 ddc_line)
{
    if (s_hdmi_base.valid && ddc_line < DCN314_NUM_DDC_LINES) {
        s_hdmi_base.ddc_line = ddc_line;
    }
}

int dcn314_hdmi_has_baseline(void) { return s_hdmi_base.valid; }

int amdgpu_hdmi_choose_old_alloc_action(int gpu_idle, int pipe_latched)
{
    if (!gpu_idle) {
        return HDMI_OLD_ALLOC_QUARANTINE;
    }

    return pipe_latched ? HDMI_OLD_ALLOC_FREE : HDMI_OLD_ALLOC_DEFER;
}

void dcn314_hdmi_get_baseline_mode(u32 *width_out, u32 *height_out, u32 *pitch_out, u32 *hz_out,
                                   u32 *pclk_khz_out, u64 *buf0_mc_out)
{
    if (!s_hdmi_base.valid) {
        return;
    }

    if (width_out) {
        *width_out = s_hdmi_base.width;
    }

    if (height_out) {
        *height_out = s_hdmi_base.height;
    }

    if (pitch_out) {
        *pitch_out = s_hdmi_base.pitch;
    }

    if (hz_out) {
        *hz_out = s_hdmi_base.hz;
    }

    if (pclk_khz_out) {
        *pclk_khz_out = s_hdmi_base.pclk_khz;
    }

    if (buf0_mc_out) {
        *buf0_mc_out = s_hdmi_base.buf0_mc;
    }
}

enum {
    HDMI_DISABLE_ABORT_MODIFIED = -1,
    HDMI_DISABLE_HUBP_TIMEOUT = 0,
    HDMI_DISABLE_OK = 1,
};

static int dcn314_hdmi_reset_fifo(u32 dig_fe, int assert_reset)
{
    u32 fifo = ip_r32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe));

    if (assert_reset) {
        fifo |= HDMI_DIG_FIFO_RESET_MASK;
    } else {
        fifo &= ~HDMI_DIG_FIFO_RESET_MASK;
    }

    ip_w32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe), fifo);

    if ((ip_r32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(dig_fe)) & DIG0_DIG_FE_CNTL__DIG_SYMCLK_FE_ON_MASK) ==
        0u) {
        udelay(HDMI_FIFO_RESET_IDLE_US);
        return 1;
    }

    u32 expected = assert_reset ? HDMI_DIG_FIFO_RESET_DONE_MASK : 0u;

    if (!dcn314_dmu_wait_reg(DCN314_DIG_FIFO_CTRL0(dig_fe), HDMI_DIG_FIFO_RESET_DONE_MASK, expected,
                             HDMI_FIFO_RESET_TIMEOUT_US, HDMI_FIFO_RESET_POLL_STEP_US)) {
        kprintf("amdgpu: hdmi: DIG FIFO reset %s timed out (fe=%u)\n",
                assert_reset ? "assert" : "deassert", dig_fe);
        return 0;
    }

    return 1;
}

static int dcn314_hdmi_enable_fifo(u32 dig_fe)
{
    u32 fifo = ip_r32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe));
    fifo = (fifo & ~HDMI_DIG_FIFO_START_LEVEL_MASK) |
           (HDMI_DIG_FIFO_START_LEVEL_DEFAULT << HDMI_DIG_FIFO_START_LEVEL_SHIFT);
    ip_w32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe), fifo);

    if (!dcn314_hdmi_reset_fifo(dig_fe, 1) || !dcn314_hdmi_reset_fifo(dig_fe, 0)) {
        return 0;
    }

    fifo = ip_r32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe));
    ip_w32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe), fifo | HDMI_DIG_FIFO_ENABLE_MASK);
    return 1;
}

static int dcn314_hdmi_disable_pipe(u32 pipe, u32 otg, u32 dig_be, u32 dig_fe, u32 hpd_select,
                                    u32 cur_pclk_khz, int force_continue)
{
    u32 dig_shift = DCN314_DIG_REG_SHIFT;

    /* 1. Blank HUBP and wait for outstanding memory requests to drain. */
    u32 hubp_cntl = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe));
    ip_w32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe), hubp_cntl | DCN3_HUBP_CNTL_BLANK_EN);

    if (!dcn314_dmu_wait_reg(DCN3_HUBP_CNTL(pipe), HUBP0_DCHUBP_CNTL__HUBP_NO_OUTSTANDING_REQ_MASK,
                             HUBP0_DCHUBP_CNTL__HUBP_NO_OUTSTANDING_REQ_MASK, HDMI_MODESET_WAIT_US,
                             HDMI_MODESET_POLL_STEP_US)) {
        kprintf("amdgpu: hdmi: HUBP drain timed out (pipe=%u)\n", pipe);

        if (!force_continue) {
            ip_w32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe), hubp_cntl);
            return HDMI_DISABLE_HUBP_TIMEOUT;
        }
    }

    /* 2. Disable OTG master and VTG BEFORE powering down PHY SYMCLK (dcn31_reset_back_end_for_pipe
     *    / apply_symclk_on_tx_off_wa: OTG relies on TMDS SYMCLK while active). */
    u32 otg_cntl = ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg));
    ip_w32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg), otg_cntl & ~DCN3_OTG_MASTER_EN);

    if (!dcn314_dmu_wait_reg(DCN3_OTG_CONTROL(otg),
                             OTG0_OTG_CONTROL__OTG_CURRENT_MASTER_EN_STATE_MASK, 0u,
                             HDMI_MODESET_WAIT_US, HDMI_MODESET_POLL_STEP_US)) {
        kprintf("amdgpu: hdmi: OTG disable timed out (otg=%u)\n", otg);

        if (!force_continue) {
            return HDMI_DISABLE_ABORT_MODIFIED;
        }
    }

    u32 vtg_cntl = ip_r32(HWID_DMU, 2, DCN314_VTG_CONTROL(otg));
    ip_w32(HWID_DMU, 2, DCN314_VTG_CONTROL(otg), vtg_cntl & ~VTG0_CONTROL__VTG0_ENABLE_MASK);

    u32 otg_clock_control = ip_r32(HWID_DMU, 2, DCN314_OTG_CLOCK_CTRL(otg));
    ip_w32(HWID_DMU, 2, DCN314_OTG_CLOCK_CTRL(otg), otg_clock_control & ~HDMI_OTG_CLOCK_EN_MASK);

    /* 3. Disable DCN 3.1.4 DIG FIFO, DIG front-end clock, and disconnect FE from BE
     *    (reset_dio_stream_encoder), then power down HDMI transmitter via DMUB. */
    u32 fifo = ip_r32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe));
    ip_w32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe), fifo & ~HDMI_DIG_FIFO_ENABLE_MASK);

    u32 fe_cntl = ip_r32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(dig_fe));
    ip_w32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(dig_fe),
           fe_cntl & ~DIG0_DIG_FE_CNTL__DIG_SYMCLK_FE_ON_MASK);

    u32 be_cntl = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(dig_be, dig_shift));
    ip_w32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(dig_be, dig_shift),
           be_cntl & ~((1u << dig_fe) << DIG0_DIG_BE_CNTL__DIG_FE_SOURCE_SELECT__SHIFT));

    if (!dcn314_dmub_dig_transmitter_control(dig_be, hpd_select, ATOM_TRANSMITTER_ACTION_DISABLE,
                                             cur_pclk_khz)) {
        kprintf("amdgpu: hdmi: DMUB transmitter DISABLE failed (be=%u)\n", dig_be);

        if (!force_continue) {
            return HDMI_DISABLE_ABORT_MODIFIED;
        }
    }

    return HDMI_DISABLE_OK;
}

static int dcn314_hdmi_configure_dig(u32 otg, u32 dig_be, u32 dig_fe, u32 dig_shift, u32 width,
                                     u32 height, u32 hz, int best_effort)
{
    ip_w32(HWID_DMU, 2, DCN3_DIG_CLOCK_PATTERN(dig_fe), HDMI_DIG_CLOCK_PATTERN_TMDS);

    u32 be_cntl = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(dig_be, dig_shift));
    be_cntl &= ~(HDMI_DIG_BE_MODE_MASK | HDMI_DIG_BE_FE_SEL_MASK);
    be_cntl |= (DIG_BE_TMDS_HDMI_MODE << DIG0_DIG_BE_CNTL__DIG_MODE__SHIFT) |
               ((1u << dig_fe) << DIG0_DIG_BE_CNTL__DIG_FE_SOURCE_SELECT__SHIFT);
    ip_w32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(dig_be, dig_shift), be_cntl);

    u32 fe_cntl = ip_r32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(dig_fe));
    fe_cntl = (fe_cntl & ~DIG0_DIG_FE_CNTL__DIG_SOURCE_SELECT_MASK) |
              (otg & DIG0_DIG_FE_CNTL__DIG_SOURCE_SELECT_MASK) |
              DIG0_DIG_FE_CNTL__DIG_SYMCLK_FE_ON_MASK;
    ip_w32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(dig_fe), fe_cntl);

    if (!dcn314_hdmi_enable_fifo(dig_fe)) {
        return 0;
    }

    if (!dcn3_hdmi_program_avi_infoframe(dig_fe, dig_shift, width, height, hz) && !best_effort) {
        return 0;
    }

    return 1;
}

static int dcn314_hdmi_verify_dig_readback(u32 dig_be, u32 dig_fe, u32 dig_shift)
{
    u32 readback_be = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(dig_be, dig_shift));
    u32 readback_be_en = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_EN_CNTL(dig_be, dig_shift));
    u32 readback_fifo = ip_r32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(dig_fe));
    u32 readback_mode = (readback_be & HDMI_DIG_BE_MODE_MASK) >> DIG0_DIG_BE_CNTL__DIG_MODE__SHIFT;
    u32 readback_fe_select =
        (readback_be & HDMI_DIG_BE_FE_SEL_MASK) >> DIG0_DIG_BE_CNTL__DIG_FE_SOURCE_SELECT__SHIFT;
    u32 expected_be_enable = DIG0_DIG_BE_EN_CNTL__DIG_ENABLE_MASK | HDMI_DIG_BE_SYMCLK_ON_MASK;

    if (readback_mode != DIG_BE_TMDS_HDMI_MODE || (readback_fe_select & (1u << dig_fe)) == 0u ||
        (readback_be_en & expected_be_enable) != expected_be_enable ||
        (readback_fifo & HDMI_DIG_FIFO_ENABLE_MASK) == 0u ||
        (readback_fifo & HDMI_DIG_FIFO_ERROR_MASK) != 0u) {
        kprintf("amdgpu: hdmi: post-enable DIG readback mismatch (be=0x%08x be_en=0x%08x "
                "fifo=0x%08x)\n",
                readback_be, readback_be_en, readback_fifo);
        return 0;
    }

    return 1;
}

static int dcn314_hdmi_enable_pipe(u32 pipe, u32 otg, u32 dig_be, u32 dig_fe, u32 hpd_select,
                                   u32 width, u32 height, u32 hz, u32 pclk_khz, int best_effort)
{
    u32 dig_shift = DCN314_DIG_REG_SHIFT;

    /* 1. Enable OTG pixel clock, VTG, OTG master, and unblank HUBP. */
    u32 otg_clock_control = ip_r32(HWID_DMU, 2, DCN314_OTG_CLOCK_CTRL(otg));
    ip_w32(HWID_DMU, 2, DCN314_OTG_CLOCK_CTRL(otg),
           otg_clock_control | HDMI_OTG_CLOCK_EN_MASK | HDMI_OTG_CLOCK_GATE_DIS_MASK);

    u32 vtg_cntl = ip_r32(HWID_DMU, 2, DCN314_VTG_CONTROL(otg));
    ip_w32(HWID_DMU, 2, DCN314_VTG_CONTROL(otg), vtg_cntl | VTG0_CONTROL__VTG0_ENABLE_MASK);

    u32 otg_cntl = ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg));
    ip_w32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg),
           otg_cntl | HDMI_OTG_DISABLE_POINT_VBLANK | DCN3_OTG_MASTER_EN);

    u32 hubp_cntl = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe));
    hubp_cntl = (hubp_cntl & ~DCN3_HUBP_CNTL_BLANK_EN) |
                HUBP0_DCHUBP_CNTL__HUBP_TIMEOUT_STATUS_CLEAR_MASK |
                HUBP0_DCHUBP_CNTL__HUBP_UNDERFLOW_CLEAR_MASK;
    ip_w32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe), hubp_cntl);

    /* 2. Connect DIG_BE -> DIG_FE -> OTG, reset/enable DCN 3.1.4 DIG_FIFO_CTRL0, and send AVI
     *    InfoFrame (matches Linux enable_link_hdmi -> setup_dio_stream_encoder order). */
    if (!dcn314_hdmi_configure_dig(otg, dig_be, dig_fe, dig_shift, width, height, hz,
                                   best_effort)) {
        return 0;
    }

    /* 3. Enable ComboPHY HDMI TMDS transmitter output via DMUB (enable_link_hdmi). */
    int transmitter_ok = dcn314_dmub_dig_transmitter_control(
        dig_be, hpd_select, ATOM_TRANSMITTER_ACTION_ENABLE, pclk_khz);

    if (!transmitter_ok) {
        kprintf("amdgpu: hdmi: DMUB transmitter ENABLE failed (be=%u pclk=%u kHz)\n", dig_be,
                pclk_khz);
        return 0;
    }

    /* 4. Reconfigure DIG_MODE=HDMI, reconnect BE->FE, reset/enable DIG FIFO, and resend AVI
     *    InfoFrame (Linux 6.12 link_set_dpms_on() second link_enc->funcs->setup + enable_stream
     *    workaround after transmitter control). */
    if (!dcn314_hdmi_configure_dig(otg, dig_be, dig_fe, dig_shift, width, height, hz,
                                   best_effort)) {
        return 0;
    }

    amdgpu_sleep_ms(HDMI_LINK_SETTLE_MS, &s_hdmi_wait_chan);

    u32 underflow_status =
        ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe)) & HDMI_HUBP_UNDERFLOW_STATUS_MASK;

    if (underflow_status != 0u) {
        kprintf("amdgpu: hdmi: warning: HUBP underflow status=0x%08x after %ux%u@%u enable\n",
                underflow_status, width, height, hz);
    }

    return dcn314_hdmi_verify_dig_readback(dig_be, dig_fe, dig_shift);
}

static void dcn314_hdmi_program_otg(u32 otg, const Dcn3Timing *timing, u32 h_blank_start,
                                    u32 h_blank_end, u32 v_blank_start, u32 v_blank_end)
{
    u32 v_blank_lines = timing->v_total - timing->v_active;

    ip_w32(HWID_DMU, 2, DCN3_OTG_H_TOTAL(otg), (timing->h_total - 1u) & DCN3_OTG_TOTAL_MASK);
    ip_w32(HWID_DMU, 2, DCN3_OTG_H_BLANK(otg),
           (h_blank_start & DCN3_OTG_TOTAL_MASK) |
               ((h_blank_end & DCN3_OTG_TOTAL_MASK) << DCN3_REG_HI16_SHIFT));
    ip_w32(HWID_DMU, 2, DCN3_OTG_H_SYNC_A(otg),
           (timing->h_sync_width & DCN3_OTG_TOTAL_MASK) << DCN3_REG_HI16_SHIFT);
    ip_w32(HWID_DMU, 2, DCN3_OTG_H_SYNC_A_CNTL(otg),
           timing->h_sync_positive ? 0u : OTG0_OTG_H_SYNC_A_CNTL__OTG_H_SYNC_A_POL_MASK);

    u32 h_timing_cntl = ip_r32(HWID_DMU, 2, DCN3_OTG_H_TIMING_CNTL(otg));
    ip_w32(HWID_DMU, 2, DCN3_OTG_H_TIMING_CNTL(otg),
           h_timing_cntl & ~HDMI_OTG_H_TIMING_DIV_MODE_MASK);

    u32 v_total_reg = (timing->v_total - 1u) & DCN3_OTG_TOTAL_MASK;
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_TOTAL(otg), v_total_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_MIN(otg), v_total_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_MAX(otg), v_total_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_BLANK(otg),
           (v_blank_start & DCN3_OTG_TOTAL_MASK) |
               ((v_blank_end & DCN3_OTG_TOTAL_MASK) << DCN3_REG_HI16_SHIFT));
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_SYNC_A(otg),
           (timing->v_sync_width & DCN3_OTG_TOTAL_MASK) << DCN3_REG_HI16_SHIFT);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_SYNC_A_CNTL(otg),
           timing->v_sync_positive ? 0u : OTG0_OTG_V_SYNC_A_CNTL__OTG_V_SYNC_A_POL_MASK);

    u32 vstartup = (v_blank_lines > HDMI_VSTARTUP_MARGIN_MIN)
                       ? (v_blank_lines - HDMI_VSTARTUP_OFFSET)
                       : v_blank_lines;

    if (vstartup > HDMI_VSTARTUP_MAX) {
        vstartup = HDMI_VSTARTUP_MAX;
    }

    ip_w32(HWID_DMU, 2, DCN314_OTG_VSTARTUP_PARAM(otg),
           vstartup & OTG0_OTG_VSTARTUP_PARAM__VSTARTUP_START_MASK);

    /* Preserve UEFI VUPDATE_WIDTH / VREADY_OFFSET so double-buffered registers latch cleanly. */
    if (s_hdmi_base.valid) {
        ip_w32(HWID_DMU, 2, DCN314_OTG_VUPDATE_PARAM(otg),
               s_hdmi_base.pipe_regs[HDMI_BASE_REG_VUPDATE]);
        ip_w32(HWID_DMU, 2, DCN314_OTG_VREADY_PARAM(otg),
               s_hdmi_base.pipe_regs[HDMI_BASE_REG_VREADY]);
    }

    /* Update VTG VINIT = V_BLANK_START and FP2 offset (optc1_set_vtg_params). */
    u32 v_fp2 = 0u;

    if (vstartup > v_blank_end + 1u) {
        v_fp2 = vstartup - (v_blank_end + 1u);
    }

    u32 vtg_param = ((v_blank_start & DCN3_OTG_TOTAL_MASK) << DCN3_REG_HI16_SHIFT) |
                    (v_fp2 & DCN3_OTG_TOTAL_MASK);
    ip_w32(HWID_DMU, 2, DCN314_VTG_CONTROL(otg), vtg_param);
}

static void dcn314_hdmi_program_hubp_dscl(u32 pipe, const Dcn3Timing *timing,
                                          const Dcn314HdmiDlgRegs *dlg, u32 new_pitch,
                                          u64 new_buf_mc)
{
    u32 pitch_reg = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_SURFACE_PITCH(pipe));
    pitch_reg = (pitch_reg & ~HDMI_HUBP_PITCH_MASK) | ((new_pitch - 1u) & HDMI_HUBP_PITCH_MASK);
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_SURFACE_PITCH(pipe), pitch_reg);

    u32 dimensions_reg = (timing->h_active & DCN3_HUBP_VP_WIDTH_MASK) |
                         ((timing->v_active & DCN3_HUBP_VP_HEIGHT_MASK) << DCN3_REG_HI16_SHIFT);
    ip_w32(HWID_DMU, 2, DCN3_HUBP_VIEWPORT_START(pipe), 0u);
    ip_w32(HWID_DMU, 2, DCN3_HUBP_VIEWPORT_DIM(pipe), dimensions_reg);

    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_HI(pipe),
           (u32)(new_buf_mc >> 32) & DCN3_HUBPREQ_ADDR_HI_MASK);
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_LO(pipe), (u32)new_buf_mc);

    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_REF_FREQ_TO_PIX(pipe), dlg->ref_freq_to_pix_freq);
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_DST_DIMENSIONS(pipe), dlg->refcyc_per_htotal);
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_BLANK_OFFSET_0(pipe),
           (dlg->refcyc_h_blank_end & HDMI_DLG_HBLANK_END_MASK) |
               ((dlg->dlg_vblank_end & HDMI_DLG_VBLANK_END_MASK) << DCN3_REG_HI16_SHIFT));
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_BLANK_OFFSET_1(pipe), dlg->min_dst_y_next_start);
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_PER_LINE_DELIVERY(pipe),
           dlg->refcyc_per_line_delivery & HDMI_DLG_LINE_DELIVERY_MASK);

    /* Configure DPP/DSCL bypass (1:1) and MPC output size to match new active dimensions. */
    ip_w32(HWID_DMU, 2, DCN3_DSCL_MODE(pipe), 0u);
    ip_w32(HWID_DMU, 2, DCN3_DSCL_RECOUT_START(pipe), 0u);
    ip_w32(HWID_DMU, 2, DCN3_DSCL_RECOUT_SIZE(pipe), dimensions_reg);
    ip_w32(HWID_DMU, 2, DCN3_DSCL_MPC_SIZE(pipe), dimensions_reg);
}

static int dcn314_hdmi_setup_clocks_and_link(u32 otg, u32 dig_be, u32 dig_fe, u32 hpd_select,
                                             u32 target_pclk_khz, u32 current_pclk_khz)
{
    int target_over_340 = (target_pclk_khz > HDMI_14_TMDS_MAX_PCLK_KHZ);
    int baseline_scrambled =
        s_hdmi_base.valid && (s_hdmi_base.pclk_khz > HDMI_14_TMDS_MAX_PCLK_KHZ ||
                              (s_hdmi_base.hdmi_control & HDMI_CTL_DATA_SCRAMBLE_EN_MASK) != 0u);
    int was_dirty = s_hdmi_scdc_dirty;
    int need_scdc =
        hdmi_scdc_write_needed(target_pclk_khz, current_pclk_khz, baseline_scrambled, was_dirty);

    /* HDMI uses ComboPHY PLL directly; keep DP DTO disabled on this OTG. */
    u32 pixel_rate_control = ip_r32(HWID_DMU, 1, DCN3_OTG_PIXEL_RATE_CNTL(otg));
    pixel_rate_control &=
        ~(OTG0_PIXEL_RATE_CNTL__DP_DTO0_ENABLE_MASK | HDMI_OTG_PIX_RATE_SRC_SEL_MASK);
    ip_w32(HWID_DMU, 1, DCN3_OTG_PIXEL_RATE_CNTL(otg), pixel_rate_control);

    if (!dcn314_dmub_set_pixel_clock(dig_be, otg, target_pclk_khz) ||
        !dcn314_dmub_dig_encoder_setup(dig_fe, target_pclk_khz)) {
        return 0;
    }

    dcn314_hdmi_program_stream_attr(dig_fe, DCN314_DIG_REG_SHIFT, target_pclk_khz);

    if (need_scdc) {
        u32 ddc_line = s_hdmi_base.valid ? s_hdmi_base.ddc_line : hpd_select;
        int scdc_status = dcn314_hdmi_scdc_configure(ddc_line, target_over_340);

        if (scdc_status != HDMI_I2C_OK &&
            hdmi_scdc_write_must_succeed(target_over_340, was_dirty)) {
            return 0;
        }
    }

    return 1;
}

static int dcn314_hdmi_rollback_to_baseline(u32 restore_pclk_khz)
{
    int restore = dcn314_hdmi_restore_baseline(restore_pclk_khz);

    if (restore == HDMI_RESTORE_OK) {
        return HDMI_APPLY_REVERTED_BASELINE;
    }

    if (restore == HDMI_RESTORE_PIPE_ONLY) {
        kprintf("amdgpu: hdmi: rollback restored baseline pipe, but SCDC clear failed\n");
        return HDMI_APPLY_RESTORE_PIPE_ONLY;
    }

    kprintf("amdgpu: hdmi: baseline restore failed during modeset rollback\n");
    return HDMI_APPLY_RESTORE_FAILED;
}

int dcn314_hdmi_apply_timing(u32 pipe, u32 otg, u32 dig_be, u32 dig_fe, u32 hpd_select,
                             const Dcn3Timing *timing, u32 new_pitch, u64 new_buf_mc,
                             u32 current_pclk_khz)
{
    if (!timing || !s_hw_info.is_phoenix || timing->h_active < HDMI_MIN_ACTIVE_WIDTH ||
        timing->v_active < HDMI_MIN_ACTIVE_HEIGHT || timing->pclk_khz < HDMI_MIN_PCLK_KHZ ||
        timing->pclk_khz > HDMI_20_TMDS_MAX_PCLK_KHZ || new_pitch < timing->h_active ||
        new_buf_mc == 0ull) {
        return HDMI_APPLY_NO_CHANGE;
    }

    if (!dcn314_dmub_init()) {
        return HDMI_APPLY_NO_CHANGE;
    }

    u32 h_blank_end = timing->h_total - timing->h_active - timing->h_front_porch;
    u32 h_blank_start = h_blank_end + timing->h_active;
    u32 v_blank_end = timing->v_total - timing->v_active - timing->v_front_porch;
    u32 v_blank_start = v_blank_end + timing->v_active;
    u32 v_blank_lines = timing->v_total - timing->v_active;

    if (h_blank_end == 0u || v_blank_end == 0u || timing->h_sync_width == 0u ||
        timing->v_sync_width == 0u || v_blank_lines < HDMI_MIN_VBLANK_LINES) {
        return HDMI_APPLY_NO_CHANGE;
    }

    Dcn314HdmiDlgRegs dlg;
    memset(&dlg, 0, sizeof dlg);
    u32 refclk_khz = s_hdmi_base.valid ? s_hdmi_base.refclk_khz : DCN314_DEFAULT_REFCLK;
    dcn314_hdmi_calc_dlg_regs(timing, refclk_khz, &dlg);

    /* Ensure DISPCLK & DPPCLK cover the new pixel clock before programming PLL/OTG. */
    if (!smu13_ensure_disp_clocks(timing->pclk_khz)) {
        return HDMI_APPLY_NO_CHANGE;
    }

    int disable_result =
        dcn314_hdmi_disable_pipe(pipe, otg, dig_be, dig_fe, hpd_select, current_pclk_khz, 0);

    if (disable_result == HDMI_DISABLE_HUBP_TIMEOUT) {
        (void)smu13_lower_disp_clocks(current_pclk_khz);
        return HDMI_APPLY_NO_CHANGE;
    }

    if (disable_result != HDMI_DISABLE_OK) {
        return dcn314_hdmi_rollback_to_baseline(current_pclk_khz);
    }

    u32 max_attempt_pclk_khz =
        (timing->pclk_khz > current_pclk_khz) ? timing->pclk_khz : current_pclk_khz;

    if (!dcn314_hdmi_setup_clocks_and_link(otg, dig_be, dig_fe, hpd_select, timing->pclk_khz,
                                           current_pclk_khz)) {
        return dcn314_hdmi_rollback_to_baseline(max_attempt_pclk_khz);
    }

    /* Program OTG, HUBP surface + DLG, and DPP/DSCL/MPC atomically under OTG update lock. */
    ip_w32(HWID_DMU, 2, DCN314_OTG_MASTER_LOCK(otg),
           OTG0_OTG_MASTER_UPDATE_LOCK__OTG_MASTER_UPDATE_LOCK_MASK);
    dcn314_hdmi_program_otg(otg, timing, h_blank_start, h_blank_end, v_blank_start, v_blank_end);
    dcn314_hdmi_program_hubp_dscl(pipe, timing, &dlg, new_pitch, new_buf_mc);
    ip_w32(HWID_DMU, 2, DCN314_OTG_MASTER_LOCK(otg), 0u);

    if (!dcn314_hdmi_enable_pipe(pipe, otg, dig_be, dig_fe, hpd_select, timing->h_active,
                                 timing->v_active, timing->hz, timing->pclk_khz, 0)) {
        return dcn314_hdmi_rollback_to_baseline(max_attempt_pclk_khz);
    }

    return HDMI_APPLY_OK;
}

/* Panic-safe atomic GOP surface restore: register writes only (no locks, sleeps, or DMUB).
 * Restores UEFI GOP pitch and safe viewport/MPC bounds so kernel panic text stays visible. */
void dcn314_hdmi_restore_gop_surface_atomic(u32 pipe)
{
    if (!s_hdmi_base.valid) {
        return;
    }

    u32 otg = s_hdmi_base.otg;
    u32 h_blank = ip_r32(HWID_DMU, 2, DCN3_OTG_H_BLANK(otg));
    u32 v_blank = ip_r32(HWID_DMU, 2, DCN3_OTG_V_BLANK(otg));
    u32 h_blank_start = h_blank & DCN3_OTG_TOTAL_MASK;
    u32 h_blank_end = (h_blank >> DCN3_REG_HI16_SHIFT) & DCN3_OTG_TOTAL_MASK;
    u32 v_blank_start = v_blank & DCN3_OTG_TOTAL_MASK;
    u32 v_blank_end = (v_blank >> DCN3_REG_HI16_SHIFT) & DCN3_OTG_TOTAL_MASK;

    u32 live_width = (h_blank_start > h_blank_end) ? (h_blank_start - h_blank_end) : 0u;
    u32 live_height = (v_blank_start > v_blank_end) ? (v_blank_start - v_blank_end) : 0u;
    u32 view_width =
        (live_width && live_width < s_hdmi_base.width) ? live_width : s_hdmi_base.width;
    u32 view_height =
        (live_height && live_height < s_hdmi_base.height) ? live_height : s_hdmi_base.height;

    u32 pitch_reg = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_SURFACE_PITCH(pipe));
    pitch_reg =
        (pitch_reg & ~HDMI_HUBP_PITCH_MASK) | ((s_hdmi_base.pitch - 1u) & HDMI_HUBP_PITCH_MASK);
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_SURFACE_PITCH(pipe), pitch_reg);

    u32 dimensions_reg = (view_width & DCN3_HUBP_VP_WIDTH_MASK) |
                         ((view_height & DCN3_HUBP_VP_HEIGHT_MASK) << DCN3_REG_HI16_SHIFT);
    ip_w32(HWID_DMU, 2, DCN3_HUBP_VIEWPORT_START(pipe), 0u);
    ip_w32(HWID_DMU, 2, DCN3_HUBP_VIEWPORT_DIM(pipe), dimensions_reg);
    ip_w32(HWID_DMU, 2, DCN3_DSCL_MODE(pipe), 0u);
    ip_w32(HWID_DMU, 2, DCN3_DSCL_RECOUT_START(pipe), 0u);
    ip_w32(HWID_DMU, 2, DCN3_DSCL_RECOUT_SIZE(pipe), dimensions_reg);
    ip_w32(HWID_DMU, 2, DCN3_DSCL_MPC_SIZE(pipe), dimensions_reg);

    u32 hubp_cntl = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe));
    ip_w32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe), hubp_cntl & ~DCN3_HUBP_CNTL_BLANK_EN);
}

int dcn314_hdmi_restore_baseline(u32 cur_pclk_khz)
{
    if (!s_hdmi_base.valid) {
        return HDMI_RESTORE_FAILED;
    }

    u32 pipe = s_hdmi_base.pipe;
    u32 otg = s_hdmi_base.otg;
    u32 dig_be = s_hdmi_base.dig_be;
    u32 dig_fe = s_hdmi_base.dig_fe;

    (void)smu13_ensure_disp_clocks(s_hdmi_base.pclk_khz);
    (void)dcn314_hdmi_disable_pipe(pipe, otg, dig_be, dig_fe, s_hdmi_base.hpd_select, cur_pclk_khz,
                                   1);

    ip_w32(HWID_DMU, 1, DCN3_OTG_PIXEL_RATE_CNTL(otg), s_hdmi_base.otg_pixel_rate_cntl);

    int clock_ok = dcn314_dmub_set_pixel_clock(dig_be, otg, s_hdmi_base.pclk_khz);
    int encoder_ok = dcn314_dmub_dig_encoder_setup(dig_fe, s_hdmi_base.pclk_khz);
    dcn314_hdmi_program_stream_attr(dig_fe, DCN314_DIG_REG_SHIFT, s_hdmi_base.pclk_khz);

    int scdc_ok = 1;
    int baseline_over_340 = (s_hdmi_base.pclk_khz > HDMI_14_TMDS_MAX_PCLK_KHZ);

    if (baseline_over_340 || s_hdmi_scdc_dirty) {
        int scdc_status = dcn314_hdmi_scdc_configure(s_hdmi_base.ddc_line, baseline_over_340);
        scdc_ok = (scdc_status == HDMI_I2C_OK);
    }

    ip_w32(HWID_DMU, 2, DCN314_OTG_MASTER_LOCK(otg),
           OTG0_OTG_MASTER_UPDATE_LOCK__OTG_MASTER_UPDATE_LOCK_MASK);

    u32 reg_offsets[HDMI_BASE_REG_COUNT];
    dcn314_hdmi_baseline_offsets(pipe, otg, reg_offsets);

    for (u32 i = 0u; i < HDMI_BASE_REG_COUNT; i++) {
        ip_w32(HWID_DMU, 2, reg_offsets[i], s_hdmi_base.pipe_regs[i]);
    }

    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_HI(pipe),
           (u32)(s_hdmi_base.buf0_mc >> 32) & DCN3_HUBPREQ_ADDR_HI_MASK);
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_LO(pipe), (u32)s_hdmi_base.buf0_mc);

    ip_w32(HWID_DMU, 2, DCN314_OTG_MASTER_LOCK(otg), 0u);

    ip_w32(HWID_DMU, 2, DCN314_VTG_CONTROL(otg), s_hdmi_base.vtg_control);

    int enabled = dcn314_hdmi_enable_pipe(pipe, otg, dig_be, dig_fe, s_hdmi_base.hpd_select,
                                          s_hdmi_base.width, s_hdmi_base.height, s_hdmi_base.hz,
                                          s_hdmi_base.pclk_khz, 1);

    if (!clock_ok || !encoder_ok || !enabled) {
        kprintf("amdgpu: hdmi: baseline restore incomplete (clk=%d enc=%d scdc=%d en=%d)\n",
                clock_ok, encoder_ok, scdc_ok, enabled);
        return HDMI_RESTORE_FAILED;
    }

    (void)smu13_lower_disp_clocks(s_hdmi_base.pclk_khz);

    if (!scdc_ok) {
        kprintf("amdgpu: hdmi: baseline pipe restored, but SCDC update failed\n");
        return HDMI_RESTORE_PIPE_ONLY;
    }

    return HDMI_RESTORE_OK;
}

/* ------------------------------------------- Unit tests (run in QEMU via gputest) */

static int hdmi_selftest_avi_infoframe(void)
{
    /* CTA-861 AVI InfoFrame builder: 1280x720@60 (VIC 4), 2560x1440@60 (VIC 0), 3840x2160@60 (VIC
     * 97). */
    u8 packet[HDMI_INFO_PKT_SIZE];
    amdgpu_hdmi_build_avi_infoframe(1280u, 720u, 60u, packet);

    u8 sum = (u8)(packet[0] + packet[1] + packet[2]);

    for (u32 i = 0u; i <= CTA_AVI_PAYLOAD_LENGTH; i++) {
        sum = (u8)(sum + packet[4u + i]);
    }

    if (packet[0] != CTA_INFOFRAME_TYPE_AVI || packet[1] != CTA_AVI_VERSION ||
        packet[2] != CTA_AVI_PAYLOAD_LENGTH || packet[8] != 4u || sum != 0u) {
        return 0;
    }

    amdgpu_hdmi_build_avi_infoframe(2560u, 1440u, 60u, packet);

    if (packet[8] != 0u || (packet[6] & CTA_AVI_COLORIMETRY_BT709) == 0u) {
        return 0;
    }

    amdgpu_hdmi_build_avi_infoframe(3840u, 2160u, 60u, packet);
    HdmiAviInfoframe frame_4k;
    memcpy(&frame_4k, packet, sizeof frame_4k);
    return frame_4k.vic == 97u;
}

static int hdmi_selftest_cta_parser(void)
{
    /* CTA-861 extension parser: VDB (VIC 16 & 95), LPCM 48 kHz ADB, and HDMI 2.0 HF-VSDB. */
    u8 cta[DC_EDID_BLOCK_SIZE];
    memset(cta, 0, sizeof cta);
    cta[0] = CTA_EXT_TAG;
    cta[1] = 0x03u;
    cta[2] = 19u; /* DTD offset */
    cta[4] = (u8)((CTA_TAG_VIDEO_BLOCK << CTA_BLOCK_TAG_SHIFT) | 2u);
    cta[5] = 0x80u | 16u; /* native VIC 16 */
    cta[6] = 95u;
    cta[7] = (u8)((CTA_TAG_AUDIO_BLOCK << CTA_BLOCK_TAG_SHIFT) | 3u);
    cta[8] = (u8)((CTA_AUDIO_FMT_LPCM << CTA_AUDIO_FMT_SHIFT) | 1u);
    cta[9] = CTA_AUDIO_RATE_48KHZ_BIT;
    cta[10] = 0x01u;
    cta[11] = (u8)((CTA_TAG_VENDOR_BLOCK << CTA_BLOCK_TAG_SHIFT) | 7u);
    cta[12] = CTA_HF_VSDB_OUI_0;
    cta[13] = CTA_HF_VSDB_OUI_1;
    cta[14] = CTA_HF_VSDB_OUI_2;
    cta[15] = 0x01u; /* HF-VSDB version 1 */
    cta[16] = 120u;  /* 120 * 5 MHz = 600 MHz max TMDS */
    cta[17] = CTA_HF_VSDB_SCDC_PRESENT;

    u8 cta_sum = 0u;

    for (u32 i = 0u; i < DC_EDID_BLOCK_SIZE - 1u; i++) {
        cta_sum = (u8)(cta_sum + cta[i]);
    }

    cta[DC_EDID_BLOCK_SIZE - 1u] = (u8)(0u - cta_sum);

    Dcn3Timing parsed[4];
    int has_audio = 0;
    u32 max_tmds_khz = 0u;
    int scdc_present = 0;
    int parsed_count = amdgpu_hdmi_parse_cta_vics(cta, parsed, 4, &has_audio);

    return parsed_count == 2 && has_audio && parsed[0].h_active == 1920u &&
           parsed[0].v_active == 1080u && parsed[0].pclk_khz == 148500u &&
           parsed[1].h_active == 3840u && parsed[1].v_active == 2160u && parsed[1].hz == 30u &&
           amdgpu_hdmi_parse_cta_hf_vsdb(cta, &max_tmds_khz, &scdc_present) &&
           max_tmds_khz == HDMI_20_TMDS_MAX_PCLK_KHZ && scdc_present;
}

static int hdmi_selftest_clock_snapping(void)
{
    return amdgpu_hdmi_exact_pclk_100hz(1280u, 720u, 60u, 743154u, 0u) == 742500u &&
           amdgpu_hdmi_exact_pclk_100hz(2560u, 1440u, 60u, 2419000u, 241500u) == 2415000u;
}

static int hdmi_selftest_dlg_math(void)
{
    /* DCN 3.1.4 HUBP DLG calculation for 2560x1440@60 (241.5 MHz, 48 MHz refclk). */
    Dcn3Timing timing_1440p = {2560u, 2720u,   48u, 32u, 1440u, 1481u, 3u,
                               5u,    241500u, 60u, 1u,  0u,    1u,    1u};
    Dcn314HdmiDlgRegs dlg;
    memset(&dlg, 0, sizeof dlg);
    dcn314_hdmi_calc_dlg_regs(&timing_1440p, DCN314_DEFAULT_REFCLK, &dlg);

    return dlg.ref_freq_to_pix_freq >= 104000u && dlg.ref_freq_to_pix_freq <= 104500u &&
           dlg.refcyc_per_htotal >= 138000u && dlg.refcyc_per_htotal <= 139000u &&
           dlg.dlg_vblank_end == 38u && dlg.refcyc_per_line_delivery >= 530u &&
           dlg.refcyc_per_line_delivery <= 550u;
}

static int hdmi_selftest_mode_matching(void)
{
    /* Verify totals disambiguation (1080p120 vs 1080p60, 4K60 vs 4K30), exact-Hz matching
     * (4K24 vs 4K25, unavailable 50 Hz fails), and exact-Hz VIC lookup (VIC 93 vs 94). */
    Dcn3Timing modes[6] = {
        {1920u, 2200u, 88u, 44u, 1080u, 1125u, 4u, 5u, 297000u, 120u, 1u, 1u, 1u, 1u},
        {1920u, 2200u, 88u, 44u, 1080u, 1125u, 4u, 5u, 148500u, 60u, 1u, 1u, 1u, 1u},
        {3840u, 4400u, 176u, 88u, 2160u, 2250u, 8u, 10u, 594000u, 60u, 1u, 1u, 1u, 1u},
        {3840u, 4400u, 176u, 88u, 2160u, 2250u, 8u, 10u, 297000u, 30u, 1u, 1u, 1u, 1u},
        {3840u, 5500u, 1276u, 88u, 2160u, 2250u, 8u, 10u, 297000u, 24u, 1u, 1u, 1u, 1u},
        {3840u, 5280u, 1056u, 88u, 2160u, 2250u, 8u, 10u, 297000u, 25u, 1u, 1u, 1u, 1u},
    };

    const Dcn3Timing *match_1080p60 = amdgpu_hdmi_match_mode_by_totals(modes, 6, 2200u, 1125u, 60u);
    const Dcn3Timing *match_1080p120 =
        amdgpu_hdmi_match_mode_by_totals(modes, 6, 2200u, 1125u, 120u);
    const Dcn3Timing *match_ambiguous =
        amdgpu_hdmi_match_mode_by_totals(modes, 6, 2200u, 1125u, 0u);
    const Dcn3Timing *match_4k30 = amdgpu_hdmi_match_mode_by_totals(modes, 6, 4400u, 2250u, 30u);

    if (!match_1080p60 || match_1080p60->pclk_khz != 148500u || !match_1080p120 ||
        match_1080p120->pclk_khz != 297000u || match_ambiguous != NULL || !match_4k30 ||
        match_4k30->pclk_khz != 297000u) {
        return 0;
    }

    const Dcn3Timing *find_4k24 = amdgpu_hdmi_find_timing(modes, 6, 3840u, 2160u, 24u);
    const Dcn3Timing *find_4k25 = amdgpu_hdmi_find_timing(modes, 6, 3840u, 2160u, 25u);
    const Dcn3Timing *find_missing = amdgpu_hdmi_find_timing(modes, 6, 1920u, 1080u, 50u);
    const Dcn3Timing *find_default = amdgpu_hdmi_find_timing(modes, 6, 3840u, 2160u, 0u);

    /* Resolution-only request (hz=0) on a 4K30-only subset selects 30 Hz cleanly. */
    const Dcn3Timing *find_4k30_only = amdgpu_hdmi_find_timing(&modes[3], 3, 3840u, 2160u, 0u);
    const Dcn3Timing *match_unique_zero_hz =
        amdgpu_hdmi_match_mode_by_totals(&modes[1], 1, 2200u, 1125u, 0u);

    if (!find_4k24 || find_4k24->hz != 24u || !find_4k25 || find_4k25->hz != 25u ||
        find_missing != NULL || !find_default || find_default->hz != 60u || !find_4k30_only ||
        find_4k30_only->hz != 30u || !match_unique_zero_hz ||
        match_unique_zero_hz->pclk_khz != 148500u) {
        return 0;
    }

    u8 packet_24[HDMI_INFO_PKT_SIZE];
    u8 packet_25[HDMI_INFO_PKT_SIZE];
    u8 packet_23[HDMI_INFO_PKT_SIZE];
    amdgpu_hdmi_build_avi_infoframe(3840u, 2160u, 24u, packet_24);
    amdgpu_hdmi_build_avi_infoframe(3840u, 2160u, 25u, packet_25);
    amdgpu_hdmi_build_avi_infoframe(3840u, 2160u, 23u, packet_23);

    HdmiAviInfoframe avi_24;
    HdmiAviInfoframe avi_25;
    HdmiAviInfoframe avi_23;
    memcpy(&avi_24, packet_24, sizeof avi_24);
    memcpy(&avi_25, packet_25, sizeof avi_25);
    memcpy(&avi_23, packet_23, sizeof avi_23);
    return avi_24.vic == 93u && avi_25.vic == 94u && avi_23.vic == 93u;
}

static int hdmi_selftest_scdc_state(void)
{
    /* Enable ACK marks sink dirty; disable ACK clears it. */
    if (hdmi_scdc_next_dirty(0, 1, HDMI_I2C_OK) != 1 ||
        hdmi_scdc_next_dirty(1, 0, HDMI_I2C_OK) != 0) {
        return 0;
    }

    /* Enable NACK leaves a clean sink clean; enable timeout conservatively marks it dirty. */
    if (hdmi_scdc_next_dirty(0, 1, HDMI_I2C_NACK) != 0 ||
        hdmi_scdc_next_dirty(0, 1, HDMI_I2C_TIMEOUT) != 1) {
        return 0;
    }

    /* Failed disable (NACK or timeout) preserves dirty state so later switches still clear it. */
    if (hdmi_scdc_next_dirty(1, 0, HDMI_I2C_NACK) != 1 ||
        hdmi_scdc_next_dirty(1, 0, HDMI_I2C_TIMEOUT) != 1) {
        return 0;
    }

    /* Dirty sink switching from baseline 1080p60 (148.5 MHz) to 720p60 (74.25 MHz) must send
     * and require an SCDC clear; a clean sink switching between those modes does not. */
    if (!hdmi_scdc_write_needed(74250u, 148500u, 0, 1) || !hdmi_scdc_write_must_succeed(0, 1) ||
        hdmi_scdc_write_needed(74250u, 148500u, 0, 0) || hdmi_scdc_write_must_succeed(0, 0)) {
        return 0;
    }

    return hdmi_scdc_write_needed(594000u, 148500u, 0, 0) && hdmi_scdc_write_must_succeed(1, 0) &&
           amdgpu_hdmi_choose_old_alloc_action(0, 1) == HDMI_OLD_ALLOC_QUARANTINE &&
           amdgpu_hdmi_choose_old_alloc_action(1, 1) == HDMI_OLD_ALLOC_FREE &&
           amdgpu_hdmi_choose_old_alloc_action(1, 0) == HDMI_OLD_ALLOC_DEFER;
}

int amdgpu_hdmi_selftest(void)
{
    return hdmi_selftest_avi_infoframe() && hdmi_selftest_cta_parser() &&
           hdmi_selftest_clock_snapping() && hdmi_selftest_dlg_math() &&
           hdmi_selftest_mode_matching() && hdmi_selftest_scdc_state();
}
