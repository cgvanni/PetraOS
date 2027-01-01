/* amdgpu_display.c -- DCN 3.0 VSync double-buffered page flip + MEC0 Wave32 GPU
 * desktop compositor + SDMA0 window mirror uploads & screenshot readback.
 *
 * Strictly touches only HUBPREQ surface address and flip-control registers on
 * the single active UEFI-configured DCN 3.0 pipe. Never modifies SMU clocks,
 * PLLs, watermarks, DisplayPort link training, or mode timing registers.
 */
#include "amdgpu_int.h"
#include "amdgpu_comp_shader.h"
#include "audio.h"

#define WM_GART_OFF       (8ull << 20) /* 8..32 MB reserved in VMID0 GART */
#define WM_GART_MAX_BYTES (24ull << 20)
#define DISP_VRAM_LIMIT   (60ull << 20) /* stay strictly inside 0..64 MB GOP zone */

/* DCN 3.0 HUBP / HUBPREQ / OTG register bit fields (dcn_3_0_0_sh_mask.h).
 * Shared DCN 3.0 / 3.1.4 bit fields live in amdgpu_int.h. */
#define DCN3_HUBP_CNTL_DISABLE      (1u << 2)
#define DCN3_HUBP_CNTL_VTG_SHIFT    4u
#define DCN3_HUBP_CNTL_VTG_MASK     0xFu
#define DCN3_HUBP_VP_HEIGHT_SHIFT   16u
#define DCN3_HUBPREQ_FLIP_IMMEDIATE (1u << 1)
#define DCN3_HUBPREQ_FLIP_PENDING   (1u << 8)
#define DCN3_OTG_POS_X_SHIFT        16u
#define DCN3_OTG_POS_MASK           0x7FFFu

/* EDID, mode selection, and display modeset constants */
#define EDID_DESCRIPTOR_COUNT       4u
#define EDID_DESCRIPTOR_BYTES       18u
#define EDID_NAME_TEXT_MAX          13u
#define EDID_DESCRIPTOR_TAG_NAME    0xFCu
#define EDID_DESCRIPTOR_TAG_RANGE   0xFDu
#define EDID_RANGE_VMIN_OFFSET_BIT  1u
#define EDID_RANGE_VMAX_OFFSET_BIT  2u
#define EDID_RANGE_HMAX_OFFSET_BIT  8u
#define EDID_RANGE_EXTENDED_OFFSET  255u
#define EDID_RANGE_PCLK_UNSPECIFIED 0xFFu
#define EDID_RANGE_PCLK_STEP_MHZ    10u
#define EDID_MFG_CHAR0_SHIFT        10u
#define EDID_MFG_CHAR1_SHIFT        5u
#define EDID_MFG_CHAR_MASK          0x1Fu
#define EDID_MFG_STR_SIZE           4u
#define EDID_DISPLAYID_TAG          0x70u
#define EDID_MAX_EXTENSION_BLOCKS   3u
#define CTA_MODES_BATCH_MAX         8
#define DCN3_HPD_NONE               0xFFu
#define DCN3_HPD_MAX                6u
#define DCN314_DIG_COUNT            5u
#define DCN3_DIG_MODE_MASK          7u
#define DCN3_DIG_FE_SEL_MASK        0x7Fu
#define DCN3_MIN_VBLANK_POST_FP     3u
#define DISP_DEFAULT_HZ             60u
#define DISP_PREFERRED_MIN_HZ       50u
#define DISP_HZ_MATCH_TOLERANCE     1u
#define DISP_HZ_VERIFY_TOLERANCE    3u
#define DISP_AUDIO_HZ_TOLERANCE     5u
#define DISP_FRAME_US_MIN           2000ull
#define DISP_FRAME_US_MAX           100000ull
#define HDMI_DEFAULT_PCLK_KHZ       74250u
#define DISP_PITCH_ALIGN            64u
#define DISP_SCANOUT_MAX_BYTES      (128ull << 20)
#define DISP_BYTES_PER_PIXEL        4ull
#define DISP_READBACK_WAIT_US       2000000ull
#define DISP_FLIP_WAIT_MS           100u
#define DISP_COMP_WAIT_MS           500u
#define AZ_SPEAKER_DP_ALT_MASK      (1u << 18)
#define AZ_SPEAKER_STEREO_FL_FR     0x01u

#pragma pack(push, 1)

typedef struct EdidRangeLimits {
    u8 v_min_hz;
    u8 v_max_hz;
    u8 h_min_khz;
    u8 h_max_khz;
    u8 max_pclk_10mhz;
    u8 padding[EDID_NAME_TEXT_MAX - 5u];
} EdidRangeLimits;

typedef struct EdidDetailedTiming {
    u8 pixel_clock_low;
    u8 pixel_clock_high;
    u8 h_active_low;
    u8 h_blank_low;
    u8 h_high;
    u8 v_active_low;
    u8 v_blank_low;
    u8 v_high;
    u8 h_front_porch_low;
    u8 h_sync_width_low;
    u8 v_sync_low;
    u8 sync_high;
    u8 h_image_mm_low;
    u8 v_image_mm_low;
    u8 image_mm_high;
    u8 h_border;
    u8 v_border;
    u8 flags;
} EdidDetailedTiming;

typedef struct DisplayIdTimingEntry {
    u8 pixel_clock[3];
    u8 options;
    u8 h_active_low;
    u8 h_active_high;
    u8 h_blank_low;
    u8 h_blank_high;
    u8 h_front_porch_low;
    u8 h_front_porch_high_and_pol;
    u8 h_sync_width_low;
    u8 h_sync_width_high;
    u8 v_active_low;
    u8 v_active_high;
    u8 v_blank_low;
    u8 v_blank_high;
    u8 v_front_porch_low;
    u8 v_front_porch_high_and_pol;
    u8 v_sync_width_low;
    u8 v_sync_width_high;
} DisplayIdTimingEntry;

typedef struct EdidDescriptor {
    u8 pixel_clock_low;
    u8 pixel_clock_high;
    u8 reserved0;
    u8 tag;
    u8 flags;
    u8 data[EDID_NAME_TEXT_MAX];
} EdidDescriptor;

typedef struct EdidBaseBlock {
    u8 header[8];
    u8 manufacturer_be[2];
    u16 product_code;
    u32 serial_number;
    u8 manufacture_week;
    u8 manufacture_year;
    u8 version;
    u8 revision;
    u8 basic_params[5];
    u8 chromaticity[10];
    u8 established_timings[3];
    u8 standard_timings[16];
    EdidDescriptor descriptors[EDID_DESCRIPTOR_COUNT];
    u8 extension_count;
    u8 checksum;
} EdidBaseBlock;

typedef struct CtaExtensionHeader {
    u8 tag;
    u8 revision;
    u8 dtd_offset;
    u8 flags;
} CtaExtensionHeader;

#pragma pack(pop)

typedef char edid_range_limits_size_ok[sizeof(EdidRangeLimits) == EDID_NAME_TEXT_MAX ? 1 : -1];
typedef char
    edid_detailed_timing_size_ok[sizeof(EdidDetailedTiming) == EDID_DESCRIPTOR_BYTES ? 1 : -1];
typedef char displayid_timing_size_ok[sizeof(DisplayIdTimingEntry) == 20u ? 1 : -1];
typedef char edid_descriptor_size_ok[sizeof(EdidDescriptor) == EDID_DESCRIPTOR_BYTES ? 1 : -1];
typedef char edid_base_block_size_ok[sizeof(EdidBaseBlock) == DC_EDID_BLOCK_SIZE ? 1 : -1];
typedef char cta_extension_header_size_ok[sizeof(CtaExtensionHeader) == 4u ? 1 : -1];

/* DCN 3.0 / 3.1.4 AUX, DP, DIG, HDMI, AFMT, Azalia, DENTIST, HUBP, OTG, and VTG bit fields */
#define PSP_1_MEG 0x100000ull

#define DP_AUX0_AUX_CONTROL__AUX_EN_MASK                        1u
#define DP_AUX0_AUX_ARB_CONTROL__AUX_REG_RW_CNTL_STATUS__SHIFT  2u
#define DP_AUX0_AUX_ARB_CONTROL__AUX_SW_USE_AUX_REG_REQ_MASK    (1u << 16)
#define DP_AUX0_AUX_ARB_CONTROL__AUX_SW_DONE_USING_AUX_REG_MASK (1u << 17)
#define DP_AUX0_AUX_INTERRUPT_CONTROL__AUX_SW_DONE_ACK_MASK     (1u << 1)
#define DP_AUX0_AUX_SW_DATA__AUX_SW_DATA_RW_MASK                1u
#define DP_AUX0_AUX_SW_DATA__AUX_SW_DATA__SHIFT                 8u
#define DP_AUX0_AUX_SW_DATA__AUX_SW_INDEX__SHIFT                16u
#define DP_AUX0_AUX_SW_DATA__AUX_SW_AUTOINCREMENT_DISABLE_MASK  (1u << 31)
#define DP_AUX0_AUX_SW_CONTROL__AUX_SW_GO_MASK                  1u
#define DP_AUX0_AUX_SW_CONTROL__AUX_SW_WR_BYTES__SHIFT          16u
#define DP_AUX0_AUX_SW_STATUS__AUX_SW_DONE_MASK                 1u
#define DP_AUX0_AUX_SW_STATUS__AUX_SW_RX_TIMEOUT_MASK           (1u << 7)
#define DP_AUX0_AUX_SW_STATUS__AUX_SW_HPD_DISCON_MASK           (1u << 9)
#define DP_AUX0_AUX_SW_STATUS__AUX_SW_RX_RECV_NO_DET_MASK       (1u << 20)
#define DP_AUX0_AUX_SW_STATUS__AUX_SW_REPLY_BYTE_COUNT__SHIFT   24u

#define I2CAUX_TRANSACTION_ACTION_DP_READ        0x90u
#define I2CAUX_TRANSACTION_ACTION_I2C_READ       0x10u
#define I2CAUX_TRANSACTION_ACTION_I2C_WRITE_MOT  0x40u
#define I2CAUX_TRANSACTION_ACTION_I2C_READ_MOT   0x50u
#define AUX_TRANSACTION_REPLY_AUX_DEFER          0x02u
#define AUX_TRANSACTION_REPLY_I2C_OVER_AUX_DEFER 0x08u

#define DPCD_REG_REV                      0x0000
#define DPCD_REG_TRAINING_AUX_RD_INTERVAL 0x0E
#define DPCD_REG_LINK_BW_SET              0x0100
#define DPCD_REG_LANE0_1_STATUS           0x0202
#define DPCD_REG_EXT_CAP_REV              0x2200

#define VTG0_CONTROL__VTG0_FP2_MASK                       0x7FFFu
#define VTG0_CONTROL__VTG0_ENABLE__SHIFT                  31u
#define OTG0_OTG_VREADY_PARAM__VREADY_OFFSET_MASK         0xFFFFu
#define OTG0_PIXEL_RATE_CNTL__OTG0_PIXEL_RATE_SOURCE_MASK 3u
#define OTG0_PIXEL_RATE_CNTL__DP_DTO0_ENABLE__SHIFT       4u
#define OTG0_OTG_CONTROL__OTG_DISABLE_POINT_CNTL_MASK     (3u << 8)
#define OTG0_OTG_CLOCK_CONTROL__OTG_BUSY_MASK             (1u << 16)

#define DSCL0_RECOUT_START__RECOUT_START_X_MASK  0x1FFFu
#define HUBP0_DCHUBP_CNTL__HUBP_TTU_DISABLE_MASK (1u << 12)

#define PHYASYMCLK_CNTL__PHYASYMCLK_FORCE_EN_MASK 1u
#define DIG_BE_DP_SST_MODE                        0u
#define DIG_BE_TMDS_DVI_MODE                      2u
#define DIG0_DIG_FE_CNTL__DIG_START_MASK          (1u << 10)

#define DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_ENABLE_MASK      1u
#define DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_DIS_DEFER__SHIFT 8u
#define DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_DIS_DEFER_MASK   (3u << 8)
#define DP_VID_STREAM_DIS_DEFER_TO_VBLANK                      2u
#define DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_STATUS_MASK      (1u << 16)
#define DP0_DP_STEER_FIFO__DP_STEER_FIFO_RESET_MASK            1u
#define DP0_DP_STEER_FIFO__DP_STEER_OVERFLOW_ACK_MASK          (1u << 6)
#define DP0_DP_STEER_FIFO__DP_TU_OVERFLOW_ACK_MASK             (1u << 12)
#define DP0_DP_VID_TIMING__DP_VID_M_N_GEN_EN_MASK              (1u << 8)
#define DP0_DP_VID_M__DP_VID_M_MASK                            0xFFFFFFu
#define DP0_DP_VID_N__DP_VID_N_MASK                            0xFFFFFFu
#define DP0_DP_MSA_TIMING_PARAM3__DP_MSA_VSYNCWIDTH_MASK       0x7FFFu
#define DP0_DP_MSA_TIMING_PARAM3__DP_MSA_VSYNCPOLARITY__SHIFT  15u
#define DP0_DP_MSA_TIMING_PARAM3__DP_MSA_HSYNCPOLARITY__SHIFT  31u

#define DCCG_AUDIO_DTO_SOURCE__DCCG_AUDIO_DTO0_SOURCE_SEL_MASK                       7u
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX__AZALIA_ENDPOINT_REG_INDEX_MASK 0x3FFFu
#define AFMT0_AFMT_MEM_PWR__AFMT_MEM_PWR_DIS_MASK                                    1u
#define AFMT0_AFMT_MEM_PWR__AFMT_MEM_PWR_FORCE_MASK                                  (3u << 4)
#define DIG0_AFMT_CNTL__AFMT_AUDIO_CLOCK_EN_MASK                                     1u
#define DIG0_HDMI_AUDIO_PACKET_CONTROL__HDMI_AUDIO_DELAY_EN__SHIFT                   4u
#define DIG0_HDMI_AUDIO_PACKET_CONTROL__HDMI_AUDIO_DELAY_EN_MASK                     (3u << 4)
#define DIG0_HDMI_ACR_PACKET_CONTROL__HDMI_ACR_SOURCE_MASK                           (1u << 8)
#define DIG0_HDMI_ACR_PACKET_CONTROL__HDMI_ACR_AUTO_SEND_MASK                        (1u << 12)
#define DIG0_HDMI_ACR_PACKET_CONTROL__HDMI_ACR_AUDIO_PRIORITY_MASK                   (1u << 31)
#define DIG0_HDMI_ACR_48_0__HDMI_ACR_CTS_48__SHIFT                                   12u
#define DIG0_HDMI_ACR_48_1__HDMI_ACR_N_48_MASK                                       0xFFFFFu
#define DIG0_HDMI_INFOFRAME_CONTROL0__HDMI_AUDIO_INFO_SEND_MASK                      (1u << 4)
#define DIG0_HDMI_INFOFRAME_CONTROL0__HDMI_AUDIO_INFO_CONT_MASK                      (1u << 5)
#define DIG0_HDMI_INFOFRAME_CONTROL1__HDMI_AUDIO_INFO_LINE__SHIFT                    8u
#define DIG0_HDMI_INFOFRAME_CONTROL1__HDMI_AUDIO_INFO_LINE_MASK                      (0x3Fu << 8)
#define AFMT0_AFMT_AUDIO_SRC_CONTROL__AFMT_AUDIO_SRC_SELECT_MASK                     7u
#define AFMT0_AFMT_AUDIO_PACKET_CONTROL2__AFMT_AUDIO_LAYOUT_OVRD_MASK                (1u << 0)
#define AFMT0_AFMT_AUDIO_PACKET_CONTROL2__AFMT_AUDIO_CHANNEL_ENABLE__SHIFT           8u
#define AFMT0_AFMT_AUDIO_PACKET_CONTROL2__AFMT_AUDIO_CHANNEL_ENABLE_MASK             (0xFFu << 8)
#define AFMT0_AFMT_AUDIO_PACKET_CONTROL2__AFMT_60958_OSF_OVRD_MASK                   (1u << 28)
#define AFMT0_AFMT_60958_0__AFMT_60958_CS_CHANNEL_NUMBER_L__SHIFT                    20u
#define AFMT0_AFMT_60958_0__AFMT_60958_CS_CHANNEL_NUMBER_L_MASK                      (0xFu << 20)
#define AFMT0_AFMT_60958_0__AFMT_60958_CS_CLOCK_ACCURACY_MASK                        (3u << 28)
#define AFMT0_AFMT_60958_1__AFMT_60958_CS_CHANNEL_NUMBER_R__SHIFT                    20u
#define AFMT0_AFMT_60958_1__AFMT_60958_CS_CHANNEL_NUMBER_R_MASK                      (0xFu << 20)
#define AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_3__SHIFT                    4u
#define AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_4__SHIFT                    8u
#define AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_5__SHIFT                    12u
#define AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_6__SHIFT                    16u
#define AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_7__SHIFT                    20u
#define AFMT0_AFMT_INFOFRAME_CONTROL0__AFMT_AUDIO_INFO_SOURCE_MASK                   (1u << 6)
#define AFMT0_AFMT_INFOFRAME_CONTROL0__AFMT_AUDIO_INFO_UPDATE_MASK                   (1u << 7)
#define AFMT0_AFMT_AUDIO_PACKET_CONTROL__AFMT_AUDIO_SAMPLE_SEND_MASK                 (1u << 0)
#define AFMT0_AFMT_AUDIO_PACKET_CONTROL__AFMT_60958_CS_UPDATE_MASK                   (1u << 26)
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_HOT_PLUG_CONTROL__CLOCK_GATING_DISABLE_MASK 1u
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_HOT_PLUG_CONTROL__AUDIO_ENABLED_MASK (1u << 31)
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_CHANNEL_SPEAKER__SPEAKER_ALLOCATION_MASK 0x7Fu
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_CHANNEL_SPEAKER__HDMI_CONNECTION_MASK (1u << 16)
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_CHANNEL_SPEAKER__DP_CONNECTION_MASK   (1u << 17)
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_AUDIO_DESCRIPTOR0__SUPPORTED_FREQUENCIES__SHIFT 8u
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_AUDIO_DESCRIPTOR0__DESCRIPTOR_BYTE_2__SHIFT 16u
#define AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_AUDIO_DESCRIPTOR0__SUPPORTED_FREQUENCIES_STEREO__SHIFT \
    24u

#define DENTIST_DIVIDER_RANGE_SCALE_FACTOR                   4u
#define DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_CHG_DONE_MASK  (1u << 19)
#define DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_CHG_DONE_MASK   (1u << 20)
#define DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT 24u

/* Compositor shader slots inside STAGE_COMP_CODE_OFF (16 KB, generated by tools/rdna2_asm.py). */
#define COMP_SH_BLIT_OFF    (STAGE_COMP_CODE_OFF + COMP_SHADER_WM_BLIT_RECT_OFF)
#define COMP_SH_SHADOW_OFF  (STAGE_COMP_CODE_OFF + COMP_SHADER_WM_SHADOW_RECT_OFF)
#define COMP_SH_ROUNDED_OFF (STAGE_COMP_CODE_OFF + COMP_SHADER_WM_ROUNDED_EDGE_OFF)
#define COMP_SH_ALPHA_OFF   (STAGE_COMP_CODE_OFF + COMP_SHADER_WM_ALPHA_RECT_OFF)
#define COMP_SH_CURSOR_OFF  (STAGE_COMP_CODE_OFF + COMP_SHADER_WM_CURSOR_BLEND_OFF)
#define COMP_SH_CAP_Y_OFF   (STAGE_COMP_CODE_OFF + COMP_SHADER_WM_CAPTURE_Y_OFF)
#define COMP_SH_CAP_UV_OFF  (STAGE_COMP_CODE_OFF + COMP_SHADER_WM_CAPTURE_UV_OFF)
#define COMP_SH_SCALE_OFF   (STAGE_COMP_CODE_OFF + COMP_SHADER_WM_SCALE_BLIT_OFF)
typedef char comp_shader_region_fits
    [(COMP_SHADER_TOTAL_BYTES <= (STAGE_COMP_LUT_OFF - STAGE_COMP_CODE_OFF)) ? 1 : -1];

/* Compositor LUT slots inside STAGE_COMP_LUT_OFF (32 KB). */
#define COMP_LUT_SH_HI_OFF  (STAGE_COMP_LUT_OFF + 0x0000ull) /* 38*38 u32 = 5776 B */
#define COMP_LUT_SH_LO_OFF  (STAGE_COMP_LUT_OFF + 0x1800ull) /* 38*38 u32 = 5776 B */
#define COMP_LUT_CORNER_OFF (STAGE_COMP_LUT_OFF + 0x3000ull) /* 121 u32 +512 ring  */
#define COMP_LUT_CURSOR_OFF (STAGE_COMP_LUT_OFF + 0x3400ull) /* 5*24*24 u32 = 11520 B */

#define COMP_ROUNDED_SWAP_RB_BIT (1u << 31)

#define RSRC1_BASE \
    (COMPUTE_PGM_RSRC1_WGP_MODE | COMPUTE_PGM_RSRC1_MEM_ORDERED | COMPUTE_PGM_RSRC1_FWD_PROGRESS)
#define RSRC1_MAKE(v, s) (RSRC1_BASE | ((u32)(s) << COMPUTE_PGM_RSRC1_SGPRS_SHIFT) | (u32)(v))
#define RSRC1_BLIT       RSRC1_MAKE(COMP_SHADER_WM_BLIT_RECT_VGPRS, COMP_SHADER_WM_BLIT_RECT_SGPRS)
#define RSRC1_SHADOW RSRC1_MAKE(COMP_SHADER_WM_SHADOW_RECT_VGPRS, COMP_SHADER_WM_SHADOW_RECT_SGPRS)
#define RSRC1_ROUNDED \
    RSRC1_MAKE(COMP_SHADER_WM_ROUNDED_EDGE_VGPRS, COMP_SHADER_WM_ROUNDED_EDGE_SGPRS)
#define RSRC1_ALPHA RSRC1_MAKE(COMP_SHADER_WM_ALPHA_RECT_VGPRS, COMP_SHADER_WM_ALPHA_RECT_SGPRS)
#define RSRC1_CURSOR \
    RSRC1_MAKE(COMP_SHADER_WM_CURSOR_BLEND_VGPRS, COMP_SHADER_WM_CURSOR_BLEND_SGPRS)
#define RSRC1_CAP_Y  RSRC1_MAKE(COMP_SHADER_WM_CAPTURE_Y_VGPRS, COMP_SHADER_WM_CAPTURE_Y_SGPRS)
#define RSRC1_CAP_UV RSRC1_MAKE(COMP_SHADER_WM_CAPTURE_UV_VGPRS, COMP_SHADER_WM_CAPTURE_UV_SGPRS)
#define RSRC1_SCALE  RSRC1_MAKE(COMP_SHADER_WM_SCALE_BLIT_VGPRS, COMP_SHADER_WM_SCALE_BLIT_SGPRS)
#define RSRC2_2D(usgpr)                                                                  \
    (((u32)(usgpr) << COMPUTE_PGM_RSRC2_USER_SGPR_SHIFT) | COMPUTE_PGM_RSRC2_TGID_X_EN | \
     COMPUTE_PGM_RSRC2_TGID_Y_EN)

static int s_disp_active;
static u32 s_disp_pipe; /* active DCN 3.0 HUBP pipe (0..5) */
static u32 s_disp_otg;  /* active DCN 3.0 OTG (0..5) */
static u32 s_disp_w, s_disp_h, s_disp_pitch;
static u32 s_native_w, s_native_h; /* native panel/UEFI GOP resolution */
static int s_disp_scaled;          /* 1 when logical (s_disp_w x s_disp_h) != native */
static u32 s_disp_rec_x, s_disp_rec_y, s_disp_rec_w, s_disp_rec_h;
static u64 s_disp_row_bytes;
static u64 s_disp_fb_bytes;
static u64 s_native_fb_bytes;
static u64 s_disp_buf_mc[2];     /* GPU MC addresses for double-buffered native scanout */
static u64 s_disp_buf1_alloc_mc; /* High-VRAM buf1 alloc when fb exceeds 60 MB GOP zone */
static u64 s_disp_buf1_alloc_bytes;
static u64 s_disp_log_mc; /* VRAM MC address of logical compositor surface (scaled modes) */
static u64 s_disp_log_bytes;
static u64 s_disp_wp_mc; /* VRAM MC address of resident wallpaper */
static u64 s_disp_wp_bytes;
static u64 s_cap_vram_mc; /* Dedicated VRAM I420 staging buffer for video capture */
static u64 s_cap_vram_bytes;
static u64 s_cap_mec_fence;   /* Last MEC0 fence that wrote s_cap_vram_mc */
static u32 s_cap_release_gen; /* Incremented on every capture release/abort */
static int s_disp_front;      /* 0 or 1: buffer currently scanned out */
static int s_disp_flip_pending;
static int s_disp_readback_busy; /* 1 while front-buffer screenshot readback holds s_disp_front */
static int s_disp_modeset_busy;  /* 1 while DCN 3.0 timing/refresh switch is in progress */
static u32 s_disp_vtotal;
static u32 s_disp_hz;       /* measured refresh rate (Hz), 0 if unknown */
static u32 s_disp_boot_hz;  /* initial UEFI boot refresh rate (Hz) */
static u64 s_disp_frame_us; /* measured exact frame period in microseconds (0 if unknown) */

/* DCN 3.0 / 3.1.4 display mode table & saved UEFI baseline for instant rollback */
typedef struct Dcn3SavedRegs {
    int valid;
    u32 otg, fe;
    u32 dentist;
    u32 otg_cntl, vtg_cntl;
    u32 h_total, h_blank, h_sync_a, h_sync_cntl;
    u32 v_total, v_total_min, v_total_max, v_total_ctrl;
    u32 v_blank, v_sync_a, v_sync_cntl;
    u32 vstartup, vupdate, vready;
    u32 pix_rate_cntl, dto_phase, dto_modulo;
    u32 msa1, msa2, msa3, msa4;
    u32 vid_timing, vid_m, vid_n;
    u32 vtotal_lines, hz;
} Dcn3SavedRegs;

static Dcn3SavedRegs s_orig_regs;
static Dcn3Timing s_modes[DCN3_MAX_MODES];
static int s_num_modes;
static int s_modes_overflow_logged;
static int s_modes_probed;
static u32 s_dp_fe;
static u32 s_dp_aux;
static u32 s_dp_link_rate_khz; /* e.g. 540000 for HBR2 */
static u32 s_dp_lanes;         /* e.g. 4 */
static u32 s_dispclk_hz;       /* e.g. 730000000 */
static u32 s_dp_max_pclk_khz;  /* max safe pclk on active link + DISPCLK */
static char s_mon_name[16];
static u32 s_mon_vmin, s_mon_vmax, s_mon_hmax_khz, s_mon_max_pclk_mhz;
static int s_timing_modified;      /* 1 once DCN3 OTG/DTO/DENTIST deviated from UEFI baseline */
static int s_disp_restore_pending; /* 1 after a baseline hardware restore failed/was incomplete */
static int s_hdmi_active;
static u32 s_hdmi_be;
static u32 s_hdmi_fe;
static u32 s_hdmi_hpd;
static int s_hdmi_has_audio;
static u32 s_hdmi_current_pclk_khz;
static u32 s_hdmi_max_attempted_pclk_khz;
static u32 s_hdmi_edid_width;
static u32 s_hdmi_edid_height;
static u32 s_hdmi_edid_hz;
static u64 s_hdmi_buf_alloc_mc[2];
static u64 s_hdmi_buf_alloc_bytes[2];
static u64 s_base_buf_mc[2];

#define HDMI_DEFERRED_FREE_SLOTS 8

typedef struct HdmiDeferredBuf {
    u64 mc;
    u64 bytes;
} HdmiDeferredBuf;

static HdmiDeferredBuf s_hdmi_deferred_free[HDMI_DEFERRED_FREE_SLOTS];
static void dcn3_discover_modes(void);
static int dcn3_hdmi_audio_init(void);
static int dcn3_revert_timing_locked(int force, int free_old_allocs);
static int s_disp_atomic_ctx; /* 1 during panic/reboot GOP restore: never drop BKL or enable IRQs */
static u64 s_disp_flips;
static u64 s_disp_geom_gen; /* bumped whenever window/WSI VRAM backing changes */
static u64 s_disp_dma_us_total;
static u64 s_disp_dma_us_max;
static u64 s_disp_comp_us_total;
static u64 s_disp_comp_us_max;
static u64 s_disp_comp_fence;
static u64 s_comp_ib_fence[2]; /* Last MEC0 fence reading STAGE_COMP_IB0/1_OFF */
static u64 s_cap_ib_fence;     /* Last MEC0 fence reading STAGE_CAP_IB_OFF */

void amdgpu_disp_on_mec_reset(void)
{
    s_comp_ib_fence[0] = 0;
    s_comp_ib_fence[1] = 0;
    s_cap_ib_fence = 0;
}
static int s_disp_sdma_pending;     /* 1 while a timed-out WM SDMA0 copy is still incomplete */
static u32 s_disp_sdma_pending_seq; /* SDMA0 host fence sequence of the timed-out copy */
static int s_disp_wait_chan;
static KMutex s_disp_gart_mtx; /* serializes WM_GART_OFF scratch window */
static KMutex s_disp_mtx;      /* serializes refresh/viewport/revert/restore_gop */
static KMutex s_aux_mtx;       /* serializes DP AUX/EDID probes across BKL yields */

static void dcn3_poll_delay(u64 us)
{
    if (!s_disp_atomic_ctx && bkl_held()) {
        bkl_unlock();
        _enable();
        udelay(us);
        _disable();
        bkl_lock();
    } else {
        udelay(us);
    }
}

static u32 dcn3_calc_hz(u32 pclk_khz, u32 htot, u32 vtot)
{
    u64 denom = (u64)htot * (u64)vtot;
    if (!pclk_khz || !denom) {
        return 0;
    }

    return (u32)(((u64)pclk_khz * 1000ull + denom / 2ull) / denom);
}

static int dcn3_probe_active_pipe(u32 expect_w, u32 expect_h, u32 *out_pipe, u32 *out_otg,
                                  u64 *out_base_mc, u32 *out_vtotal)
{
    if (!amdgpu_find_ip(HWID_DMU, 0)) {
        return 0;
    }

    int matches = 0;
    u32 best_pipe = 0, best_otg = 0, best_vtot = 0;
    u64 best_addr = 0;

    u32 npipes = s_regs.dcn_num_pipes ? (u32)s_regs.dcn_num_pipes : DCN3_NUM_PIPES;
    if (npipes > DCN3_NUM_PIPES) {
        npipes = DCN3_NUM_PIPES;
    }

    for (u32 p = 0; p < npipes; p++) {
        u32 cntl = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(p));
        if (cntl == 0xFFFFFFFFu) {
            continue;
        }

        if (cntl & (DCN3_HUBP_CNTL_BLANK_EN | DCN3_HUBP_CNTL_DISABLE)) {
            continue;
        }

        u32 vp = ip_r32(HWID_DMU, 2, DCN3_HUBP_VIEWPORT_DIM(p));
        u32 vw = vp & DCN3_HUBP_VP_WIDTH_MASK;
        u32 vh = (vp >> DCN3_HUBP_VP_HEIGHT_SHIFT) & DCN3_HUBP_VP_HEIGHT_MASK;

        u32 otg = (cntl >> DCN3_HUBP_CNTL_VTG_SHIFT) & DCN3_HUBP_CNTL_VTG_MASK;
        if (otg >= npipes) {
            continue;
        }

        u32 otg_ctl = ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg));
        if (!(otg_ctl & DCN3_OTG_MASTER_EN)) {
            continue;
        }

        u32 lo = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_LO(p));
        u32 hi = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_HI(p));
        u64 addr = ((u64)(hi & DCN3_HUBPREQ_ADDR_HI_MASK) << 32) | (u64)lo;
        u32 vtot = (ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL(otg)) & DCN3_OTG_TOTAL_MASK) + 1u;

        int addr_ok = (addr >= s_fb_start && addr < s_fb_start + (32ull << 20));
        if (!addr_ok) {
            continue;
        }

        if (expect_w && expect_h && vw != 0 && vh != 0 && (vw != expect_w || vh != expect_h)) {
            continue;
        }

        matches++;
        best_pipe = p;
        best_otg = otg;
        best_addr = addr;
        best_vtot = vtot;
    }

    if (matches != 1) {
        return 0;
    }

    *out_pipe = best_pipe;
    *out_otg = best_otg;
    *out_base_mc = best_addr;
    *out_vtotal = best_vtot;
    return 1;
}

static u32 dcn3_dig_shift(void)
{
    const AmdDiscIp *dmu = amdgpu_find_ip(HWID_DMU, 0);
    return (dmu && dmu->major == 3u && dmu->minor >= 1u) ? 1u : 0u;
}

#define DCN3_HZ_CLEAN_EDGE_US   500ull
#define DCN3_HZ_EDGE_TIMEOUT_US 200000ull
#define DCN3_HZ_MIN_FRAMES      3u
#define DCN3_HZ_MAX_FRAME_JUMP  16u
#define DCN3_HZ_MIN_SAMPLE_US   2000ull
#define DCN3_HZ_MAX_SAMPLE_US   600000ull
#define DCN3_HZ_POLL_STEP_US    50u

static int dcn3_wait_clean_frame_edge(u32 otg, u32 *frame_count_io, u64 *edge_us_out,
                                      u32 *elapsed_frames_out)
{
    u32 start_frame = *frame_count_io;
    u32 prev_frame = start_frame;
    u64 wait_start = time_us();
    u64 prev_poll_us = wait_start;

    for (;;) {
        u32 cur_frame = ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(otg));
        u64 now_us = time_us();

        if (cur_frame != prev_frame) {
            u32 jump = cur_frame - prev_frame;

            if (jump == 0u || jump > DCN3_HZ_MAX_FRAME_JUMP) {
                return 0;
            }

            prev_frame = cur_frame;

            if (now_us - prev_poll_us <= DCN3_HZ_CLEAN_EDGE_US) {
                *frame_count_io = cur_frame;
                *edge_us_out = now_us;

                if (elapsed_frames_out) {
                    *elapsed_frames_out = cur_frame - start_frame;
                }

                return 1;
            }
        }

        if (now_us - wait_start > DCN3_HZ_EDGE_TIMEOUT_US) {
            return 0;
        }

        prev_poll_us = now_us;
        dcn3_poll_delay(DCN3_HZ_POLL_STEP_US);
    }
}

static u32 dcn3_measure_hz_ex(u32 otg, u64 *frame_us_out)
{
    if (frame_us_out) {
        *frame_us_out = 0;
    }

    u32 frame_count = ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(otg));
    u64 t_start = 0ull;

    if (!dcn3_wait_clean_frame_edge(otg, &frame_count, &t_start, NULL)) {
        return 0;
    }

    u32 frames = 0u;
    u64 t_end = t_start;

    while (frames < DCN3_HZ_MIN_FRAMES) {
        u32 delta = 0u;

        if (!dcn3_wait_clean_frame_edge(otg, &frame_count, &t_end, &delta) || delta == 0u) {
            return 0;
        }

        frames += delta;
    }

    u64 dt = t_end - t_start;

    if (dt < DCN3_HZ_MIN_SAMPLE_US || dt > DCN3_HZ_MAX_SAMPLE_US || frames == 0u) {
        return 0;
    }

    if (frame_us_out) {
        *frame_us_out = (dt + frames / 2u) / frames;
    }

    return (u32)(((u64)frames * 1000000ull + dt / 2ull) / dt);
}

static u32 dcn3_measure_hz(u32 otg) { return dcn3_measure_hz_ex(otg, NULL); }

static void dcn3_program_flip(u32 pipe, u64 mc, int immediate)
{
    u32 fc = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_FLIP_CNTL(pipe));

    if (immediate) {
        fc |= DCN3_HUBPREQ_FLIP_IMMEDIATE;
    } else {
        fc &= ~DCN3_HUBPREQ_FLIP_IMMEDIATE;
    }

    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_FLIP_CNTL(pipe), fc);
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_HI(pipe), (u32)(mc >> 32));
    ip_w32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_LO(pipe), (u32)mc);
}

static int dcn3_flip_reached(u32 pipe, u64 target_mc)
{
    u32 fc = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_FLIP_CNTL(pipe));
    if (!(fc & DCN3_HUBPREQ_FLIP_PENDING)) {
        u32 elo = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_EARLIEST_LO(pipe));
        u32 ehi = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_EARLIEST_HI(pipe));

        u64 cur = ((u64)(ehi & DCN3_HUBPREQ_ADDR_HI_MASK) << 32) | (u64)elo;
        if (cur == target_mc) {
            return 1;
        }
    }

    return 0;
}

static int dcn3_wait_flip_target(u32 pipe, u32 otg, u32 vtotal, u32 hz, u64 target_mc,
                                 u32 timeout_ms)
{
    if (dcn3_flip_reached(pipe, target_mc)) {
        return 1;
    }

    u64 t0 = time_us();
    u64 lim = (u64)timeout_ms * 1000ull;
    u32 eff_hz = hz ? hz : 60u;
    /* Sleep in 1 ms ticks until ~1.1 ms before VBLANK (was 2+ ms), then poll
       with interrupts enabled and BKL released once so CPU 0 ticks stay on time. */
    u32 sleep_lines = (u32)(((u64)vtotal * eff_hz * 11ull) / 10000ull) + 24u;

    for (;;) {
        if (dcn3_flip_reached(pipe, target_mc)) {
            return 1;
        }

        if (time_us() - t0 >= lim) {
            return 0;
        }

        u32 pos = ip_r32(HWID_DMU, 2, DCN3_OTG_STATUS_POS(otg));
        u32 vpos = pos & DCN3_OTG_POS_MASK;

        u32 rem = (vtotal > vpos) ? (vtotal - vpos) : 0u;
        if (rem > sleep_lines && !sched_is_idle()) {
            sched_sleep(&s_disp_wait_chan, 1);
            continue;
        }

        /* Final sub-millisecond window (or idle CPU): release BKL once with IF=1
           and poll adaptively until the flip lands, timeout expires, or frame wraps. */
        int held = bkl_held();
        int done = 0;

        if (held) {
            bkl_unlock();
            _enable();
        }

        for (;;) {
            if (dcn3_flip_reached(pipe, target_mc)) {
                done = 1;
                break;
            }

            if (time_us() - t0 >= lim) {
                break;
            }

            pos = ip_r32(HWID_DMU, 2, DCN3_OTG_STATUS_POS(otg));
            vpos = pos & DCN3_OTG_POS_MASK;

            rem = (vtotal > vpos) ? (vtotal - vpos) : 0u;
            if (rem > sleep_lines && !sched_is_idle()) {
                break;
            }

            udelay(rem > 120u ? 150u : (rem > 40u ? 60u : 25u));
        }

        if (held) {
            _disable();
            bkl_lock();
        }

        if (done) {
            return 1;
        }
    }
}

static void comp_upload_u8_lut_as_u32(u64 stage_off, const u8 *src, usize count)
{
    volatile u32 *dst = (volatile u32 *)(s_stage_cpu + stage_off);
    for (usize i = 0; i < count; i++) {
        dst[i] = (u32)src[i];
    }
}

static void comp_upload_shaders_and_luts(const GpuDispLuts *luts)
{
    stage_zero_vram(STAGE_COMP_CODE_OFF, COMP_SHADER_TOTAL_BYTES);

    if (s_regs.is_gfx11) {
        stage_memcpy_to_vram(COMP_SH_BLIT_OFF, k_gfx1103_wm_blit_rect,
                             sizeof k_gfx1103_wm_blit_rect);
        stage_memcpy_to_vram(COMP_SH_SHADOW_OFF, k_gfx1103_wm_shadow_rect,
                             sizeof k_gfx1103_wm_shadow_rect);
        stage_memcpy_to_vram(COMP_SH_ROUNDED_OFF, k_gfx1103_wm_rounded_edge,
                             sizeof k_gfx1103_wm_rounded_edge);
        stage_memcpy_to_vram(COMP_SH_ALPHA_OFF, k_gfx1103_wm_alpha_rect,
                             sizeof k_gfx1103_wm_alpha_rect);
        stage_memcpy_to_vram(COMP_SH_CURSOR_OFF, k_gfx1103_wm_cursor_blend,
                             sizeof k_gfx1103_wm_cursor_blend);
        stage_memcpy_to_vram(COMP_SH_CAP_Y_OFF, k_gfx1103_wm_capture_y,
                             sizeof k_gfx1103_wm_capture_y);
        stage_memcpy_to_vram(COMP_SH_CAP_UV_OFF, k_gfx1103_wm_capture_uv,
                             sizeof k_gfx1103_wm_capture_uv);
        stage_memcpy_to_vram(COMP_SH_SCALE_OFF, k_gfx1103_wm_scale_blit,
                             sizeof k_gfx1103_wm_scale_blit);
    } else {
        stage_memcpy_to_vram(COMP_SH_BLIT_OFF, k_gfx1030_wm_blit_rect,
                             sizeof k_gfx1030_wm_blit_rect);
        stage_memcpy_to_vram(COMP_SH_SHADOW_OFF, k_gfx1030_wm_shadow_rect,
                             sizeof k_gfx1030_wm_shadow_rect);
        stage_memcpy_to_vram(COMP_SH_ROUNDED_OFF, k_gfx1030_wm_rounded_edge,
                             sizeof k_gfx1030_wm_rounded_edge);
        stage_memcpy_to_vram(COMP_SH_ALPHA_OFF, k_gfx1030_wm_alpha_rect,
                             sizeof k_gfx1030_wm_alpha_rect);
        stage_memcpy_to_vram(COMP_SH_CURSOR_OFF, k_gfx1030_wm_cursor_blend,
                             sizeof k_gfx1030_wm_cursor_blend);
        stage_memcpy_to_vram(COMP_SH_CAP_Y_OFF, k_gfx1030_wm_capture_y,
                             sizeof k_gfx1030_wm_capture_y);
        stage_memcpy_to_vram(COMP_SH_CAP_UV_OFF, k_gfx1030_wm_capture_uv,
                             sizeof k_gfx1030_wm_capture_uv);
        stage_memcpy_to_vram(COMP_SH_SCALE_OFF, k_gfx1030_wm_scale_blit,
                             sizeof k_gfx1030_wm_scale_blit);
    }

    stage_zero_vram(STAGE_COMP_LUT_OFF, 0x6400);

    if (luts) {
        if (luts->shadow_hi) {
            comp_upload_u8_lut_as_u32(COMP_LUT_SH_HI_OFF, luts->shadow_hi, 38u * 38u);
        }

        if (luts->shadow_lo) {
            comp_upload_u8_lut_as_u32(COMP_LUT_SH_LO_OFF, luts->shadow_lo, 38u * 38u);
        }

        if (luts->corner) {
            comp_upload_u8_lut_as_u32(COMP_LUT_CORNER_OFF, luts->corner, 11u * 11u);
        }

        if (luts->ring) {
            comp_upload_u8_lut_as_u32(COMP_LUT_CORNER_OFF + 512ull, luts->ring, 11u * 11u);
        }

        if (luts->cursor) {
            stage_memcpy_to_vram(COMP_LUT_CURSOR_OFF, luts->cursor, 5u * 24u * 24u * 4u);
        }
    }

    amdgpu_hdp_flush();
}

static int disp_sdma_pending_complete(void)
{
    if (!s_disp_sdma_pending) {
        return 1;
    }

    if (!s_sdma_ready) {
        return 0;
    }

    if (sdma0_wait_host_fence_ex(s_disp_sdma_pending_seq, 0u, 1, 0)) {
        s_disp_sdma_pending = 0;
        s_disp_sdma_pending_seq = 0;
        return 1;
    }

    return 0;
}

static int disp_sdma_h2d_locked_gart(u64 dst_mc, const void *src_host, u64 bytes)
{
    if (!disp_sdma_pending_complete()) {
        return 0;
    }

    u64 off = 0;
    const u64 max_chunk = 16ull << 20;
    while (off < bytes) {
        u64 n = bytes - off;
        if (n > max_chunk) {
            n = max_chunk;
        }

        u64 addr = (u64)src_host + off;
        u64 pa_start = addr & ~4095ull;
        u64 sub_off = addr & 4095ull;
        u64 npages = (sub_off + n + 4095ull) / 4096ull;

        kmutex_lock(&s_gpu_mtx);

        if (s_sdma_failed) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        amdgpu_gart_map_dma(WM_GART_OFF, pa_start, npages, 0);
        u32 seq =
            sdma0_submit_copy_host_fence(dst_mc + off, s_gart_start + WM_GART_OFF + sub_off, n);
        kmutex_unlock(&s_gpu_mtx);

        if (!seq) {
            return 0;
        }

        if (!sdma0_wait_host_fence_ex(seq, 2000, 1, 0)) {
            s_disp_sdma_pending = 1;
            s_disp_sdma_pending_seq = seq;
            return 0;
        }

        off += n;
    }
    return 1;
}

u64 amdgpu_disp_vram_mc(u64 vram_off) { return s_fb_start + vram_off; }

u64 amdgpu_disp_wallpaper_mc(void) { return s_disp_wp_mc; }

u64 amdgpu_disp_geom_gen(void) { return s_disp_geom_gen; }

void amdgpu_disp_bump_geom_gen(void) { s_disp_geom_gen++; }

int amdgpu_disp_gfx_fence_done(u64 fence)
{
    if (!fence) {
        return 1;
    }

    if (s_gfx_failed) {
        return -1;
    }

    if (!s_gfx_ready) {
        return 1;
    }

    u64 gseq = fence & ~(PETRAGPU_FENCE_GFX_FLAG | PETRAGPU_FENCE_MEC_FLAG);
    if (gseq == 0) {
        return 1;
    }

    if (gseq > s_gfx_fence_seq) {
        return -1;
    }

    return gfx0_wait_fence_ex(gseq, 0u, 1, 0) ? 1 : 0;
}

int amdgpu_disp_gfx_fence_wait_us(u64 fence, u32 max_us)
{
    int st = amdgpu_disp_gfx_fence_done(fence);
    if (st != 0 || max_us == 0u) {
        return st;
    }

    u64 t0 = time_us();
    while (time_us() - t0 < (u64)max_us) {
        dcn3_poll_delay(25u);

        st = amdgpu_disp_gfx_fence_done(fence);
        if (st != 0) {
            return st;
        }
    }
    return 0;
}

u64 amdgpu_disp_win_alloc(u64 bytes)
{
    if (!s_disp_active || !bytes) {
        return 0;
    }

    u64 aligned = (bytes + 4095ull) & ~4095ull;
    u64 off = 0;
    kmutex_lock(&s_gpu_mtx);
    int ok = (s_live_vram_hi && vram_alloc(s_live_vram_hi, aligned, 4096ull, &off)) ||
             (s_live_vram_vis && vram_alloc(s_live_vram_vis, aligned, 4096ull, &off));
    kmutex_unlock(&s_gpu_mtx);
    return ok ? (s_fb_start + off) : 0;
}

static void disp_vram_free_locked(u64 vram_mc, u64 bytes)
{
    if (!vram_mc || !bytes || vram_mc < s_fb_start) {
        return;
    }

    u64 aligned = (bytes + 4095ull) & ~4095ull;

    u64 off = vram_mc - s_fb_start;
    if (s_live_vram_hi && off >= s_live_vram_hi->base &&
        off + aligned <= s_live_vram_hi->base + s_live_vram_hi->total) {
        vram_free(s_live_vram_hi, off, aligned);
    } else if (s_live_vram_vis && off >= s_live_vram_vis->base &&
               off + aligned <= s_live_vram_vis->base + s_live_vram_vis->total) {
        vram_free(s_live_vram_vis, off, aligned);
    }
}

void amdgpu_disp_win_free(u64 vram_mc, u64 bytes)
{
    static int s_warned_comp_busy;

    if (!vram_mc || !bytes || vram_mc < s_fb_start) {
        return;
    }

    /* Ensure any in-flight GPU compositor pass finished reading this mirror.
       If the compositor fence did not complete, retain VRAM rather than risking UAF. */
    if (!amdgpu_disp_wait_comp(500)) {
        if (!s_warned_comp_busy) {
            s_warned_comp_busy = 1;
            kprintf("amdgpu: disp_win_free: compositor fence %llu not complete; retaining VRAM "
                    "0x%llx (%llu B)\n",
                    s_disp_comp_fence, vram_mc, bytes);
        }

        return;
    }

    kmutex_lock(&s_gpu_mtx);
    disp_vram_free_locked(vram_mc, bytes);
    kmutex_unlock(&s_gpu_mtx);
}

int amdgpu_disp_win_upload(u64 dst_mc, const u32 *src_px, u32 pitch_px, u32 y0, u32 y1)
{
    if (s_sdma_failed) {
        return -1;
    }

    if (!s_disp_active || !dst_mc || !src_px || !pitch_px || y0 >= y1) {
        return 0;
    }

    u64 row_bytes = (u64)pitch_px * 4ull;
    u64 byte_off = (u64)y0 * row_bytes;
    u64 byte_len = (u64)(y1 - y0) * row_bytes;

    u64 t0 = time_us();
    kmutex_lock(&s_disp_gart_mtx);
    int ok = disp_sdma_h2d_locked_gart(dst_mc + byte_off, (const u8 *)src_px + byte_off, byte_len);
    kmutex_unlock(&s_disp_gart_mtx);

    if (ok) {
        u64 dt = time_us() - t0;
        s_disp_dma_us_total += dt;

        if (dt > s_disp_dma_us_max) {
            s_disp_dma_us_max = dt;
        }

        return 1;
    }

    return s_sdma_failed ? -1 : 0;
}

int amdgpu_disp_readback_front(u32 *dst_px, u64 dst_bytes)
{
    u64 wait_t0 = time_us();
    while (s_disp_readback_busy || s_disp_modeset_busy) {
        if (time_us() - wait_t0 >= 2000000ull) {
            return 0;
        }

        sched_sleep(&s_disp_readback_busy, 1);
    }

    if (!s_disp_active || s_sdma_failed || !dst_px || !s_disp_fb_bytes ||
        dst_bytes < s_disp_fb_bytes) {
        return 0;
    }

    /* Hold s_disp_readback_busy across the entire readback so amdgpu_disp_flip()
       and scaled amdgpu_disp_compose() cannot overwrite our source buffer mid-copy. */
    s_disp_readback_busy = 1;

    if (!amdgpu_disp_wait_flip(100) || !amdgpu_disp_wait_comp(500) || !s_disp_active ||
        s_sdma_failed) {
        s_disp_readback_busy = 0;
        sched_wake(&s_disp_readback_busy);
        return 0;
    }

    kmutex_lock(&s_disp_gart_mtx);

    if (!disp_sdma_pending_complete()) {
        kmutex_unlock(&s_disp_gart_mtx);
        s_disp_readback_busy = 0;
        sched_wake(&s_disp_readback_busy);
        return 0;
    }

    u64 off = 0;
    const u64 max_chunk = 16ull << 20;
    int ok = 1;
    u64 src_mc = (s_disp_scaled && s_disp_log_mc) ? s_disp_log_mc : s_disp_buf_mc[s_disp_front];
    u64 fb_bytes = s_disp_fb_bytes;
    while (off < fb_bytes) {
        u64 n = fb_bytes - off;
        if (n > max_chunk) {
            n = max_chunk;
        }

        u64 addr = (u64)dst_px + off;
        u64 pa_start = addr & ~4095ull;
        u64 sub_off = addr & 4095ull;
        u64 npages = (sub_off + n + 4095ull) / 4096ull;

        kmutex_lock(&s_gpu_mtx);

        if (!s_disp_active || s_sdma_failed) {
            kmutex_unlock(&s_gpu_mtx);
            ok = 0;
            break;
        }

        amdgpu_gart_map_dma(WM_GART_OFF, pa_start, npages, 1);
        u32 seq =
            sdma0_submit_copy_host_fence(s_gart_start + WM_GART_OFF + sub_off, src_mc + off, n);
        kmutex_unlock(&s_gpu_mtx);

        if (!seq) {
            ok = 0;
            break;
        }

        if (!sdma0_wait_host_fence_ex(seq, 2000, 1, 0)) {
            s_disp_sdma_pending = 1;
            s_disp_sdma_pending_seq = seq;
            ok = 0;
            break;
        }

        off += n;
    }
    kmutex_unlock(&s_disp_gart_mtx);

    s_disp_readback_busy = 0;
    sched_wake(&s_disp_readback_busy);
    return ok;
}

int amdgpu_disp_readback_pending(void) { return s_disp_sdma_pending || s_disp_readback_busy; }

int amdgpu_disp_capture_release(void)
{
    /* CAPGPU-6: take s_gpu_mtx before reading s_cap_mec_fence and bumping
       s_cap_release_gen so a concurrent capture_i420 sleeping in mec0_ensure_space
       cannot submit a new dispatch into VRAM right before we free it. */
    int mec_idle = 1;
    kmutex_lock(&s_gpu_mtx);
    s_cap_release_gen++;
    for (int tries = 0; tries < 2 && s_cap_vram_mc; tries++) {
        u64 fseq = s_cap_mec_fence;
        if (!fseq) {
            break;
        }

        if (!s_mec_ready) {
            mec_idle = 0;
            break;
        }

        if (mec0_wait_fence_ex(fseq, 0u, 1, 0)) {
            break;
        }

        u32 t = s_mec_failed ? 0u : 500u;
        kmutex_unlock(&s_gpu_mtx);
        int done = mec0_wait_fence_ex(fseq, t, 1, 0);
        kmutex_lock(&s_gpu_mtx);

        if (!done) {
            mec_idle = 0;
            break;
        }

        if (s_cap_mec_fence == fseq) {
            break;
        }
    }

    if (s_cap_vram_mc && s_cap_vram_bytes) {
        if (s_cap_mec_fence && (!s_mec_ready || !mec0_wait_fence_ex(s_cap_mec_fence, 0u, 1, 0))) {
            mec_idle = 0;
        }

        if (mec_idle) {
            disp_vram_free_locked(s_cap_vram_mc, s_cap_vram_bytes);
        } else {
            /* RECK-5: MEC0 fence timed out — quarantine VRAM instead of returning
               it to the live allocator while the capture shader may still write. */
            static int s_cap_vram_leak_logged;

            if (!s_cap_vram_leak_logged) {
                s_cap_vram_leak_logged = 1;
                kprintf("amdgpu: capture_release: MEC0 fence %llu timed out; quarantining VRAM "
                        "0x%llx (%llu B)\n",
                        s_cap_mec_fence, s_cap_vram_mc, s_cap_vram_bytes);
            }
        }

        s_cap_vram_mc = 0;
        s_cap_vram_bytes = 0;
        s_cap_mec_fence = 0;
    }

    kmutex_unlock(&s_gpu_mtx);

    int sdma_idle = 1;

    if (s_disp_sdma_pending) {
        if (!s_sdma_ready) {
            sdma_idle = 0;
        } else {
            u32 t = s_sdma_failed ? 0u : 500u;
            if (sdma0_wait_host_fence_ex(s_disp_sdma_pending_seq, t, 1, 0)) {
                s_disp_sdma_pending = 0;
                s_disp_sdma_pending_seq = 0;
            } else {
                sdma_idle = 0;
            }
        }
    }

    return (mec_idle && sdma_idle) ? 1 : 0;
}

/* Returns: 1 = captured via GPU, 0 = GPU display inactive (CPU fallback OK),
           -1 = GPU capture failed/aborted/released (do NOT fall through to CPU). */
int amdgpu_disp_capture_i420(u8 *dst_contig, u32 max_bytes, u32 scale_shift, u32 *out_w, u32 *out_h)
{
    if (!s_disp_active) {
        return 0;
    }

    if (s_mec_failed || s_sdma_failed || s_disp_modeset_busy || !dst_contig) {
        return -1;
    }

    if (scale_shift > 1u) {
        scale_shift = 1u;
    }

    u64 fseq = 0;
    u64 cap_mc = 0;
    u32 cap_rel_gen = s_cap_release_gen;

    kmutex_lock(&s_gpu_mtx);

    if (!s_disp_active || s_mec_failed || !s_mec_ready || s_sdma_failed || s_disp_modeset_busy ||
        s_cap_release_gen != cap_rel_gen) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    u64 geom_gen = s_disp_geom_gen;
    u32 ow = (s_disp_w >> scale_shift) & ~7u;

    u32 oh = (s_disp_h >> scale_shift) & ~1u;
    if (ow < 16u || oh < 16u) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    u64 y_bytes = (u64)ow * (u64)oh;
    u64 uv_bytes = (u64)(ow >> 1) * (u64)(oh >> 1);

    u64 total = y_bytes + 2ull * uv_bytes;
    if (total > (u64)max_bytes) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    if (!s_cap_vram_mc || s_cap_vram_bytes < total) {
        if (s_cap_vram_mc && s_cap_vram_bytes) {
            if (!s_cap_mec_fence || mec0_wait_fence_ex(s_cap_mec_fence, 0u, 1, 0)) {
                disp_vram_free_locked(s_cap_vram_mc, s_cap_vram_bytes);
            }

            s_cap_vram_mc = 0;
            s_cap_vram_bytes = 0;
            s_cap_mec_fence = 0;
        }

        u64 need = (u64)s_native_w * (u64)s_native_h * 3ull / 2ull;
        if (need < total) {
            need = total;
        }

        need = (need + 4095ull) & ~4095ull;

        u64 off = 0;
        if ((s_live_vram_hi && vram_alloc(s_live_vram_hi, need, 4096ull, &off)) ||
            (s_live_vram_vis && vram_alloc(s_live_vram_vis, need, 4096ull, &off))) {
            s_cap_vram_mc = s_fb_start + off;
            s_cap_vram_bytes = need;
        } else {
            kmutex_unlock(&s_gpu_mtx);
            return -1;
        }
    }

    cap_mc = s_cap_vram_mc;
    u64 dst_u_mc = cap_mc + y_bytes;
    u64 dst_v_mc = dst_u_mc + uv_bytes;

    if (!mec0_ensure_space(48u)) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    /* CAPGPU-6: re-validate after mec0_ensure_space (which may sleep). */
    if (!s_disp_active || s_mec_failed || !s_mec_ready || s_sdma_failed || s_disp_modeset_busy ||
        s_disp_geom_gen != geom_gen || s_cap_release_gen != cap_rel_gen ||
        s_cap_vram_mc != cap_mc) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    u64 src_mc = (s_disp_scaled && s_disp_log_mc) ? s_disp_log_mc : s_disp_buf_mc[s_disp_front];
    mec0_acquire_mem_all();

    PetraGpuDispatchAbi dy;
    memset(&dy, 0, sizeof dy);
    dy.shader_va = stage_mc_addr(COMP_SH_CAP_Y_OFF);
    dy.rsrc1 = RSRC1_CAP_Y;
    dy.rsrc2 = RSRC2_2D(COMP_SHADER_WM_CAPTURE_Y_USER_SGPRS);
    /* In scaled mode capture reads s_disp_log_mc, which compose writes on the same MEC0
       ring: emit CS_PARTIAL_FLUSH before dy so prior compose shader waves have drained. */
    dy.num_user_sgprs =
        COMP_SHADER_WM_CAPTURE_Y_USER_SGPRS | (s_disp_scaled ? PETRAGPU_DISPATCH_BARRIER : 0u);
    dy.grid_x = ((ow >> 2) + 31u) / 32u;
    dy.grid_y = oh;
    dy.grid_z = 1u;
    dy.local_x = 32u;
    dy.local_y = 1u;
    dy.local_z = 1u;
    dy.user_sgprs[0] = (u32)cap_mc;
    dy.user_sgprs[1] = (u32)(cap_mc >> 32);
    dy.user_sgprs[2] = (u32)src_mc;
    dy.user_sgprs[3] = (u32)(src_mc >> 32);
    dy.user_sgprs[4] = ow;
    dy.user_sgprs[5] = (u32)(s_disp_row_bytes << scale_shift);
    dy.user_sgprs[6] = ow >> 2;
    dy.user_sgprs[7] = 4u << scale_shift;

    PetraGpuDispatchAbi duv;
    memset(&duv, 0, sizeof duv);
    duv.shader_va = stage_mc_addr(COMP_SH_CAP_UV_OFF);
    duv.rsrc1 = RSRC1_CAP_UV;
    duv.rsrc2 = RSRC2_2D(COMP_SHADER_WM_CAPTURE_UV_USER_SGPRS);
    duv.num_user_sgprs = COMP_SHADER_WM_CAPTURE_UV_USER_SGPRS;
    duv.grid_x = ((ow >> 3) + 31u) / 32u;
    duv.grid_y = oh >> 1;
    duv.grid_z = 1u;
    duv.local_x = 32u;
    duv.local_y = 1u;
    duv.local_z = 1u;
    duv.user_sgprs[0] = (u32)dst_u_mc;
    duv.user_sgprs[1] = (u32)(dst_u_mc >> 32);
    duv.user_sgprs[2] = (u32)dst_v_mc;
    duv.user_sgprs[3] = (u32)(dst_v_mc >> 32);
    duv.user_sgprs[4] = (u32)src_mc;
    duv.user_sgprs[5] = (u32)(src_mc >> 32);
    duv.user_sgprs[6] = ow >> 1;
    duv.user_sgprs[7] = (u32)(s_disp_row_bytes << (1u + scale_shift));
    duv.user_sgprs[8] = ow >> 3;
    duv.user_sgprs[9] = 8u << scale_shift;

    if (s_cap_ib_fence && !mec0_wait_fence_ex(s_cap_ib_fence, 0u, 1, 0)) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    PetraGpuDispatchAbi cap_descs[2] = {dy, duv};

    u32 cap_dw = mec0_compile_ib(cap_descs, 2u, (volatile u32 *)(s_stage_cpu + STAGE_CAP_IB_OFF),
                                 STAGE_CAP_IB_DW);
    if (!cap_dw) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    amdgpu_hdp_flush();

    if (!mec0_submit_vmid0_ib(stage_mc_addr(STAGE_CAP_IB_OFF), cap_dw, &fseq)) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    s_cap_ib_fence = fseq;
    s_cap_mec_fence = fseq;
    kmutex_unlock(&s_gpu_mtx);

    if (!mec0_wait_fence_ex(fseq, 500, 1, 0)) {
        return -1;
    }

    /* Copy compact I420 buffer via SDMA0 without holding s_disp_readback_busy,
       so DCN3 keeps flipping at 100 Hz with zero compositor stutter. */
    kmutex_lock(&s_disp_gart_mtx);

    if (!disp_sdma_pending_complete()) {
        kmutex_unlock(&s_disp_gart_mtx);
        return -1;
    }

    u64 off = 0;
    const u64 max_chunk = 16ull << 20;
    int ok = 1;
    while (off < total) {
        u64 n = total - off;
        if (n > max_chunk) {
            n = max_chunk;
        }

        u64 addr = (u64)dst_contig + off;
        u64 pa_start = addr & ~4095ull;
        u64 sub_off = addr & 4095ull;
        u64 npages = (sub_off + n + 4095ull) / 4096ull;

        kmutex_lock(&s_gpu_mtx);

        if (!s_disp_active || s_sdma_failed || cap_mc != s_cap_vram_mc ||
            s_cap_release_gen != cap_rel_gen) {
            kmutex_unlock(&s_gpu_mtx);
            ok = 0;
            break;
        }

        amdgpu_gart_map_dma(WM_GART_OFF, pa_start, npages, 1);
        u32 seq =
            sdma0_submit_copy_host_fence(s_gart_start + WM_GART_OFF + sub_off, cap_mc + off, n);
        kmutex_unlock(&s_gpu_mtx);

        if (!seq) {
            ok = 0;
            break;
        }

        if (!sdma0_wait_host_fence_ex(seq, 1000, 1, 0)) {
            s_disp_sdma_pending = 1;
            s_disp_sdma_pending_seq = seq;
            ok = 0;
            break;
        }

        off += n;
    }
    kmutex_unlock(&s_disp_gart_mtx);

    if (ok) {
        if (out_w) {
            *out_w = ow;
        }

        if (out_h) {
            *out_h = oh;
        }

        return 1;
    }

    return -1;
}

int amdgpu_disp_init(u32 *back_px, u32 width, u32 height, u32 pitch, const GpuDispLuts *luts)
{
    if (s_disp_active) {
        return 1;
    }

    if (!back_px || !width || !height || pitch < width) {
        return 0;
    }

    if (!g_boot.fb_bgr) {
        return 0;
    }

    if (!amdgpu_hw_probe()) {
        return 0;
    }

    if (!s_hw_info.is_supported) {
        return 0;
    }

    if (g_boot.fb_base != s_hw_info.vram_bar) {
        return 0;
    }

    u64 row_bytes = (u64)pitch * 4ull;
    u64 fb_bytes = row_bytes * (u64)height;
    u64 buf1_off = (fb_bytes + (PSP_1_MEG - 1ull)) & ~(PSP_1_MEG - 1ull); /* 1 MB aligned */

    if (fb_bytes == 0 || fb_bytes > (128ull << 20)) {
        return 0;
    }

    kmutex_lock(&s_gpu_mtx);

    if (s_disp_active) {
        kmutex_unlock(&s_gpu_mtx);
        return 1;
    }

    if (!amdgpu_stage_init() || !amdgpu_doorbell_init()) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    u32 pipe = 0, otg = 0, vtot = 0;

    u64 buf0_mc = 0;
    if (!dcn3_probe_active_pipe(width, height, &pipe, &otg, &buf0_mc, &vtot)) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    if (buf0_mc < s_fb_start || (buf0_mc - s_fb_start) + fb_bytes > DISP_VRAM_LIMIT) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    /* Bring up PSP + GART + GC common + SDMA0 + MEC0 + live VRAM allocators (handles
       both Navi 21 GART-first and Phoenix PSP+SMU-first bring-up order). */
    if (!amdgpu_live_ensure(0)) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    comp_upload_shaders_and_luts(luts);

    /* Allocate resident VRAM wallpaper buffer (required for GPU compositing). */
    u64 wp_bytes = (luts && luts->wallpaper && luts->wp_pitch)
                       ? ((u64)luts->wp_pitch * (u64)height * 4ull)
                       : 0ull;
    if (!wp_bytes) {
        kmutex_unlock(&s_gpu_mtx);
        kprintf("amdgpu: disp_init: missing wallpaper buffer; staying on CPU framebuffer\n");
        return 0;
    }

    int wp_fresh = 0;

    if (!s_disp_wp_mc) {
        u64 wp_aligned = (wp_bytes + 4095ull) & ~4095ull;

        u64 wp_off = 0;
        if ((s_live_vram_hi && vram_alloc(s_live_vram_hi, wp_aligned, 4096ull, &wp_off)) ||
            (s_live_vram_vis && vram_alloc(s_live_vram_vis, wp_aligned, 4096ull, &wp_off))) {
            s_disp_wp_mc = s_fb_start + wp_off;
            s_disp_wp_bytes = wp_aligned;
            wp_fresh = 1;
        } else {
            kmutex_unlock(&s_gpu_mtx);
            kprintf("amdgpu: disp_init: wallpaper VRAM alloc failed (%llu B); staying on CPU "
                    "framebuffer\n",
                    wp_aligned);
            return 0;
        }
    }

    u64 wp_mc = s_disp_wp_mc;

    /* Place backbuffer buf1 in the 0..60 MB GOP zone when it fits (1440p/UWQHD);
       for 4K+ framebuffers, allocate a 1 MB-aligned scanout buffer in high VRAM
       while keeping buf0 untouched at UEFI GOP so restore_gop stays instant. */
    int buf1_fresh = 0;
    u64 buf1_mc = 0;

    if ((buf0_mc - s_fb_start) + buf1_off + fb_bytes <= DISP_VRAM_LIMIT) {
        buf1_mc = buf0_mc + buf1_off;
    } else {
        if (s_disp_buf1_alloc_mc && s_disp_buf1_alloc_bytes < buf1_off) {
            disp_vram_free_locked(s_disp_buf1_alloc_mc, s_disp_buf1_alloc_bytes);
            s_disp_buf1_alloc_mc = 0;
            s_disp_buf1_alloc_bytes = 0;
        }

        if (!s_disp_buf1_alloc_mc) {
            u64 b1_off = 0;
            if ((s_live_vram_hi && vram_alloc(s_live_vram_hi, buf1_off, 1ull << 20, &b1_off)) ||
                (s_live_vram_vis && vram_alloc(s_live_vram_vis, buf1_off, 1ull << 20, &b1_off))) {
                s_disp_buf1_alloc_mc = s_fb_start + b1_off;
                s_disp_buf1_alloc_bytes = buf1_off;
                buf1_fresh = 1;
            } else {
                if (wp_fresh) {
                    disp_vram_free_locked(s_disp_wp_mc, s_disp_wp_bytes);
                    s_disp_wp_mc = 0;
                    s_disp_wp_bytes = 0;
                }

                kmutex_unlock(&s_gpu_mtx);
                kprintf("amdgpu: disp_init: buf1 VRAM alloc failed (%llu B); staying on CPU "
                        "framebuffer\n",
                        buf1_off);
                return 0;
            }
        }

        buf1_mc = s_disp_buf1_alloc_mc;
    }

    kmutex_unlock(&s_gpu_mtx);

    /* Upload wallpaper once to VRAM and prime buf1 from back_px via SDMA0. */
    kmutex_lock(&s_disp_gart_mtx);

    int ok = disp_sdma_h2d_locked_gart(wp_mc, luts->wallpaper, wp_bytes);
    if (ok) {
        ok = disp_sdma_h2d_locked_gart(buf1_mc, back_px, fb_bytes);
    }

    kmutex_unlock(&s_disp_gart_mtx);

    int free_buf1_on_fail = buf1_fresh;

    if (!ok) {
        if (s_disp_sdma_pending) {
            return 0;
        }

        goto fail_cleanup;
    }

    u64 frame_us = 0;
    u32 hz = dcn3_measure_hz_ex(otg, &frame_us);

    /* Verify one real VSync flip (buf0 -> buf1 -> buf0) before committing to GPU mode. */
    dcn3_program_flip(pipe, buf1_mc, 0);

    if (!dcn3_wait_flip_target(pipe, otg, vtot, hz, buf1_mc, 150)) {
        dcn3_program_flip(pipe, buf0_mc, 1);
        free_buf1_on_fail = buf1_fresh && dcn3_wait_flip_target(pipe, otg, vtot, hz, buf0_mc, 50);
        kprintf("amdgpu: DCN3 test flip to buf1 timed out; staying on CPU framebuffer\n");
        goto fail_cleanup;
    }

    dcn3_program_flip(pipe, buf0_mc, 0);

    if (!dcn3_wait_flip_target(pipe, otg, vtot, hz, buf0_mc, 150)) {
        dcn3_program_flip(pipe, buf0_mc, 1);
        free_buf1_on_fail = buf1_fresh && dcn3_wait_flip_target(pipe, otg, vtot, hz, buf0_mc, 50);
        kprintf("amdgpu: DCN3 test flip back to buf0 timed out; staying on CPU framebuffer\n");
        goto fail_cleanup;
    }

    s_disp_pipe = pipe;
    s_disp_otg = otg;
    s_disp_w = width;
    s_disp_h = height;
    s_native_w = width;
    s_native_h = height;
    s_disp_scaled = 0;
    s_disp_rec_x = 0;
    s_disp_rec_y = 0;
    s_disp_rec_w = width;
    s_disp_rec_h = height;
    s_disp_pitch = pitch;
    s_disp_row_bytes = row_bytes;
    s_disp_fb_bytes = fb_bytes;
    s_native_fb_bytes = fb_bytes;
    s_disp_buf_mc[0] = buf0_mc;
    s_disp_buf_mc[1] = buf1_mc;
    s_base_buf_mc[0] = buf0_mc;
    s_base_buf_mc[1] = buf1_mc;
    s_disp_front = 0;
    s_disp_flip_pending = 0;
    s_disp_readback_busy = 0;
    s_disp_vtotal = vtot;
    s_disp_hz = hz;

    if (!s_disp_boot_hz && hz) {
        s_disp_boot_hz = hz;
    }

    s_disp_frame_us = frame_us;
    s_disp_flips = 0;
    s_disp_dma_us_total = 0;
    s_disp_dma_us_max = 0;
    s_disp_comp_us_total = 0;
    s_disp_comp_us_max = 0;
    s_disp_comp_fence = 0;
    s_disp_active = 1;

    kprintf("amdgpu: GPU compositor active (DCN3 pipe=%u otg=%u %ux%u pitch=%u %u Hz, MEC0 "
            "shaders, buf0=0x%llx buf1=0x%llx)\n",
            pipe, otg, width, height, pitch, hz, buf0_mc, buf1_mc);
    dcn3_discover_modes();

    if (dcn3_hdmi_audio_init()) {
        audio_notify_hdmi_ready();
    }

    return 1;

fail_cleanup:
    if (wp_fresh || free_buf1_on_fail) {
        kmutex_lock(&s_gpu_mtx);

        if (wp_fresh) {
            disp_vram_free_locked(s_disp_wp_mc, s_disp_wp_bytes);
            s_disp_wp_mc = 0;
            s_disp_wp_bytes = 0;
        }

        if (free_buf1_on_fail) {
            disp_vram_free_locked(s_disp_buf1_alloc_mc, s_disp_buf1_alloc_bytes);
            s_disp_buf1_alloc_mc = 0;
            s_disp_buf1_alloc_bytes = 0;
        }

        kmutex_unlock(&s_gpu_mtx);
    }

    return 0;
}

int amdgpu_disp_is_active(void) { return s_disp_active; }

u32 amdgpu_disp_hz(void) { return s_disp_hz ? s_disp_hz : 60u; }

static int comp_build_dispatch(const GpuCompOp *op, u64 dst_buf_mc, PetraGpuDispatchAbi *d)
{
    if (!op || op->w <= 0 || op->h <= 0) {
        return 0;
    }

    if (op->dx < 0 || op->dy < 0 || (u32)(op->dx + op->w) > s_disp_w ||
        (u32)(op->dy + op->h) > s_disp_h) {
        return 0;
    }

    memset(d, 0, sizeof *d);
    u64 dst_base = dst_buf_mc + ((u64)op->dy * s_disp_pitch + (u64)op->dx) * 4ull;
    d->local_x = 32u;
    d->local_y = 1u;
    d->local_z = 1u;
    d->grid_x = ((u32)op->w + 31u) / 32u;
    d->grid_y = (u32)op->h;
    d->grid_z = 1u;

    switch (op->kind) {
    case WM_COMP_BLIT: {
        if (!op->src_mc || !op->src_pitch || op->sx < 0 || op->sy < 0) {
            return 0;
        }

        u64 src_base = op->src_mc + ((u64)op->sy * op->src_pitch + (u64)op->sx) * 4ull;
        d->shader_va = stage_mc_addr(COMP_SH_BLIT_OFF);
        d->rsrc1 = RSRC1_BLIT;
        d->rsrc2 = RSRC2_2D(COMP_SHADER_WM_BLIT_RECT_USER_SGPRS);
        d->num_user_sgprs = COMP_SHADER_WM_BLIT_RECT_USER_SGPRS;
        d->user_sgprs[0] = (u32)dst_base;
        d->user_sgprs[1] = (u32)(dst_base >> 32);
        d->user_sgprs[2] = (u32)src_base;
        d->user_sgprs[3] = (u32)(src_base >> 32);
        d->user_sgprs[4] = (u32)s_disp_row_bytes;
        d->user_sgprs[5] = op->src_pitch * 4u;
        d->user_sgprs[6] = (u32)op->w;
        d->user_sgprs[7] = op->flags & 1u;
        return 1;
    }
    case WM_COMP_SHADOW: {
        u64 lut_mc = stage_mc_addr((op->flags & 1u) ? COMP_LUT_SH_HI_OFF : COMP_LUT_SH_LO_OFF);
        d->shader_va = stage_mc_addr(COMP_SH_SHADOW_OFF);
        d->rsrc1 = RSRC1_SHADOW;
        d->rsrc2 = RSRC2_2D(COMP_SHADER_WM_SHADOW_RECT_USER_SGPRS);
        d->num_user_sgprs = COMP_SHADER_WM_SHADOW_RECT_USER_SGPRS;
        d->user_sgprs[0] = (u32)dst_base;
        d->user_sgprs[1] = (u32)(dst_base >> 32);
        d->user_sgprs[2] = (u32)lut_mc;
        d->user_sgprs[3] = (u32)(lut_mc >> 32);
        d->user_sgprs[4] = (u32)s_disp_row_bytes;
        d->user_sgprs[5] = (u32)op->w;
        d->user_sgprs[6] = (u32)(op->dx + 4096);
        d->user_sgprs[7] = (u32)(op->dy + 4096);
        d->user_sgprs[8] = (u32)(op->p0 + 4096);
        d->user_sgprs[9] = (u32)(op->p1 + 4096);
        d->user_sgprs[10] = (u32)(op->p2 + 4096);
        d->user_sgprs[11] = (u32)(op->p3 + 4096);
        d->user_sgprs[12] = (u32)(op->p4 + 4096);
        d->user_sgprs[13] = (u32)(op->p5 + 4096);
        return 1;
    }
    case WM_COMP_ROUNDED: {
        if (!op->src_mc || !op->src_pitch || op->sx < 0 || op->sy < 0) {
            return 0;
        }

        i32 src_sx = op->p2 >= 0 ? op->p2 : op->sx;
        i32 src_sy = op->p3 >= 0 ? op->p3 : op->sy;
        u64 src_base = op->src_mc + ((u64)src_sy * op->src_pitch + (u64)src_sx) * 4ull;
        u64 lut_mc = stage_mc_addr(COMP_LUT_CORNER_OFF);
        d->shader_va = stage_mc_addr(COMP_SH_ROUNDED_OFF);
        d->rsrc1 = RSRC1_ROUNDED;
        d->rsrc2 = RSRC2_2D(COMP_SHADER_WM_ROUNDED_EDGE_USER_SGPRS);
        d->num_user_sgprs = COMP_SHADER_WM_ROUNDED_EDGE_USER_SGPRS;
        d->user_sgprs[0] = (u32)dst_base;
        d->user_sgprs[1] = (u32)(dst_base >> 32);
        d->user_sgprs[2] = (u32)src_base;
        d->user_sgprs[3] = (u32)(src_base >> 32);
        d->user_sgprs[4] = (u32)lut_mc;
        d->user_sgprs[5] = (u32)(lut_mc >> 32);
        d->user_sgprs[6] = (u32)s_disp_row_bytes;
        d->user_sgprs[7] =
            (op->src_pitch * 4u) | ((op->flags & 1u) ? COMP_ROUNDED_SWAP_RB_BIT : 0u);
        d->user_sgprs[8] = (u32)op->w;
        d->user_sgprs[9] = (u32)op->sx;
        d->user_sgprs[10] = (u32)op->sy;
        d->user_sgprs[11] = (u32)op->p0;
        d->user_sgprs[12] = (u32)op->p1;
        d->user_sgprs[13] = op->u0;
        return 1;
    }
    case WM_COMP_ALPHA: {
        if (!op->src_mc || !op->src_pitch || op->sx < 0 || op->sy < 0) {
            return 0;
        }

        u64 src_base = op->src_mc + ((u64)op->sy * op->src_pitch + (u64)op->sx) * 4ull;
        d->shader_va = stage_mc_addr(COMP_SH_ALPHA_OFF);
        d->rsrc1 = RSRC1_ALPHA;
        d->rsrc2 = RSRC2_2D(COMP_SHADER_WM_ALPHA_RECT_USER_SGPRS);
        d->num_user_sgprs = COMP_SHADER_WM_ALPHA_RECT_USER_SGPRS;
        d->user_sgprs[0] = (u32)dst_base;
        d->user_sgprs[1] = (u32)(dst_base >> 32);
        d->user_sgprs[2] = (u32)src_base;
        d->user_sgprs[3] = (u32)(src_base >> 32);
        d->user_sgprs[4] = (u32)s_disp_row_bytes;
        d->user_sgprs[5] = op->src_pitch * 4u;
        d->user_sgprs[6] = (u32)op->w;
        d->user_sgprs[7] = op->flags;
        d->user_sgprs[8] = op->u0;
        d->user_sgprs[9] = op->u1;
        return 1;
    }
    case WM_COMP_CURSOR: {
        if (op->p0 < 0 || op->p0 >= 5 || op->sx < 0 || op->sy < 0) {
            return 0;
        }

        u64 cur_base = stage_mc_addr(COMP_LUT_CURSOR_OFF) +
                       ((u64)op->p0 * 24ull * 24ull + (u64)op->sy * 24ull + (u64)op->sx) * 4ull;
        d->shader_va = stage_mc_addr(COMP_SH_CURSOR_OFF);
        d->rsrc1 = RSRC1_CURSOR;
        d->rsrc2 = RSRC2_2D(COMP_SHADER_WM_CURSOR_BLEND_USER_SGPRS);
        d->num_user_sgprs = COMP_SHADER_WM_CURSOR_BLEND_USER_SGPRS;
        d->user_sgprs[0] = (u32)dst_base;
        d->user_sgprs[1] = (u32)(dst_base >> 32);
        d->user_sgprs[2] = (u32)cur_base;
        d->user_sgprs[3] = (u32)(cur_base >> 32);
        d->user_sgprs[4] = (u32)s_disp_row_bytes;
        d->user_sgprs[5] = 24u * 4u;
        d->user_sgprs[6] = (u32)op->w;
        d->user_sgprs[7] = 0u;
        return 1;
    }
    default: return 0;
    }
}

/* Worst-case compiled IB size: 8 (init ACQUIRE_MEM) + 31 (initial SH regs) +
   (GPU_COMP_MAX_OPS + 1) * 49 (barrier 10 + pgm/rsrc/nt 16 + 16 user SGPRs 18 + DISPATCH 5) + 7
   pad. */
typedef char
    chk_comp_ib_dw[(39u + ((u32)GPU_COMP_MAX_OPS + 1u) * 49u + 7u <= STAGE_COMP_IB_DW) ? 1 : -1];
static PetraGpuDispatchAbi s_comp_descs[GPU_COMP_MAX_OPS + 1];

static void comp_build_present_scale(u64 scan_buf_mc, PetraGpuDispatchAbi *d)
{
    memset(d, 0, sizeof *d);
    u64 dst_base = scan_buf_mc + ((u64)s_disp_rec_y * s_disp_pitch + (u64)s_disp_rec_x) * 4ull;
    d->local_x = 32u;
    d->local_y = 1u;
    d->local_z = 1u;
    d->grid_x = (s_disp_rec_w + 31u) / 32u;
    d->grid_y = s_disp_rec_h;
    d->grid_z = 1u;

    if (s_disp_rec_w == s_disp_w && s_disp_rec_h == s_disp_h) {
        d->shader_va = stage_mc_addr(COMP_SH_BLIT_OFF);
        d->rsrc1 = RSRC1_BLIT;
        d->rsrc2 = RSRC2_2D(COMP_SHADER_WM_BLIT_RECT_USER_SGPRS);
        d->num_user_sgprs = COMP_SHADER_WM_BLIT_RECT_USER_SGPRS | PETRAGPU_DISPATCH_BARRIER;
        d->user_sgprs[0] = (u32)dst_base;
        d->user_sgprs[1] = (u32)(dst_base >> 32);
        d->user_sgprs[2] = (u32)s_disp_log_mc;
        d->user_sgprs[3] = (u32)(s_disp_log_mc >> 32);
        d->user_sgprs[4] = (u32)s_disp_row_bytes;
        d->user_sgprs[5] = (u32)s_disp_row_bytes;
        d->user_sgprs[6] = s_disp_rec_w;
        d->user_sgprs[7] = 0u;
    } else {
        u32 step_x = (s_disp_rec_w > 1u)
                         ? (u32)((((u64)(s_disp_w - 1u) << 16) + ((u64)(s_disp_rec_w - 1u) >> 1)) /
                                 (u64)(s_disp_rec_w - 1u))
                         : 0x10000u;
        u32 step_y = (s_disp_rec_h > 1u)
                         ? (u32)((((u64)(s_disp_h - 1u) << 16) + ((u64)(s_disp_rec_h - 1u) >> 1)) /
                                 (u64)(s_disp_rec_h - 1u))
                         : 0x10000u;
        d->shader_va = stage_mc_addr(COMP_SH_SCALE_OFF);
        d->rsrc1 = RSRC1_SCALE;
        d->rsrc2 = RSRC2_2D(COMP_SHADER_WM_SCALE_BLIT_USER_SGPRS);
        d->num_user_sgprs = COMP_SHADER_WM_SCALE_BLIT_USER_SGPRS | PETRAGPU_DISPATCH_BARRIER;
        d->user_sgprs[0] = (u32)dst_base;
        d->user_sgprs[1] = (u32)(dst_base >> 32);
        d->user_sgprs[2] = (u32)s_disp_log_mc;
        d->user_sgprs[3] = (u32)(s_disp_log_mc >> 32);
        d->user_sgprs[4] = (u32)s_disp_row_bytes;
        d->user_sgprs[5] = (u32)s_disp_row_bytes;
        d->user_sgprs[6] = s_disp_rec_w;
        d->user_sgprs[7] = s_disp_w - 1u;
        d->user_sgprs[8] = s_disp_h - 1u;
        d->user_sgprs[9] = 0u;
        d->user_sgprs[10] = 0u;
        d->user_sgprs[11] = step_x;
        d->user_sgprs[12] = step_y;
    }
}

int amdgpu_disp_compose(const GpuCompOp *ops, int nops, u64 expected_geom_gen)
{
    if (!s_disp_active || s_mec_failed) {
        return 0;
    }

    if (s_disp_modeset_busy) {
        return -1;
    }

    if (nops <= 0) {
        return 1;
    }

    /* In scaled mode, ops write into the shared logical buffer s_disp_log_mc.
       Wait for any active screenshot readback of s_disp_log_mc before writing it. */
    if (s_disp_scaled && s_disp_readback_busy) {
        u64 wt0 = time_us();
        while (s_disp_scaled && s_disp_readback_busy) {
            if (time_us() - wt0 >= 2000000ull) {
                return -1;
            }

            sched_sleep(&s_disp_readback_busy, 1);
        }
    }

    u64 t0 = time_us();
    u64 fseq = 0;

    kmutex_lock(&s_gpu_mtx);

    if (!s_disp_active || s_mec_failed || !s_mec_ready) {
        kmutex_unlock(&s_gpu_mtx);
        return 0;
    }

    /* M1: reject op list if modeset or swapchain VRAM backing changed while waiting on s_gpu_mtx.
     */
    if (s_disp_modeset_busy || expected_geom_gen != s_disp_geom_gen ||
        (s_disp_scaled && (s_disp_readback_busy || !s_disp_log_mc))) {
        kmutex_unlock(&s_gpu_mtx);
        return -1;
    }

    int back_idx = s_disp_front ^ 1;
    u64 dst_mc = s_disp_scaled ? s_disp_log_mc : s_disp_buf_mc[back_idx];

    u32 emitted = 0;
    for (int i = 0; i < nops && emitted < GPU_COMP_MAX_OPS; i++) {
        if (!comp_build_dispatch(&ops[i], dst_mc, &s_comp_descs[emitted])) {
            continue;
        }

        if (emitted > 0 || s_disp_scaled) {
            s_comp_descs[emitted].num_user_sgprs |= PETRAGPU_DISPATCH_BARRIER;
        }

        emitted++;
    }

    if (emitted > 0 && s_disp_scaled) {
        comp_build_present_scale(s_disp_buf_mc[back_idx], &s_comp_descs[emitted++]);
    }

    if (emitted > 0) {
        if (s_comp_ib_fence[back_idx] && !mec0_wait_fence_ex(s_comp_ib_fence[back_idx], 0u, 1, 0)) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        u64 ib_off = back_idx ? STAGE_COMP_IB1_OFF : STAGE_COMP_IB0_OFF;

        u32 ib_dw = mec0_compile_ib(s_comp_descs, emitted, (volatile u32 *)(s_stage_cpu + ib_off),
                                    STAGE_COMP_IB_DW);
        if (!ib_dw) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        amdgpu_hdp_flush();

        if (!mec0_ensure_space_ex(40u, 0)) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        if (!s_disp_active || s_mec_failed || !s_mec_ready) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        if (s_disp_modeset_busy || expected_geom_gen != s_disp_geom_gen ||
            (s_disp_scaled && s_disp_readback_busy)) {
            kmutex_unlock(&s_gpu_mtx);
            return -1;
        }

        /* Invalidate GL2/GL1/L0/I$ so MEC0 sees fresh GFX0 swapchain & SDMA0 mirror writes,
           then run the compositor batch inside an explicit VMID-0 INDIRECT_BUFFER so it
           can never inherit a user process's VMID latched by mec0_submit_ibs(). */
        mec0_acquire_mem_all();

        if (!mec0_submit_vmid0_ib(stage_mc_addr(ib_off), ib_dw, &fseq)) {
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        s_comp_ib_fence[back_idx] = fseq;
        s_disp_comp_fence = fseq;
    }

    kmutex_unlock(&s_gpu_mtx);

    if (fseq && !mec0_wait_fence_ex(fseq, 1000, 1, 0)) {
        /* M3: retry fence wait once before falling back to CPU compositor. */
        if (!mec0_wait_fence_ex(fseq, 1000, 1, 0)) {
            /* M4: do not poison shared s_mec_failed (petrallm/Vulkan share MEC0).
               Keep s_disp_comp_fence = fseq so amdgpu_disp_win_free() retains VRAM
               while fseq is still in flight, restore GOP scanout, and return 0. */
            AmdVmFault vf;
            amdgpu_read_vm_fault_raw(&vf);
            kprintf("amdgpu: compositor MEC0 fence %llu timed out (2000 ms) "
                    "LAST_FAULT=0x%08x(vmid=%u addr=0x%llx) GRBM=0x%08x/%08x; restoring GOP\n",
                    fseq, vf.status, vf.vmid, vf.fault_addr, ip_r32(HWID_GC, 0, GC_GRBM_STATUS),
                    ip_r32(HWID_GC, 0, GC_GRBM_STATUS2));
            amdgpu_disp_restore_gop_sync();
            return 0;
        }
    }

    u64 dt = time_us() - t0;
    s_disp_comp_us_total += dt;

    if (dt > s_disp_comp_us_max) {
        s_disp_comp_us_max = dt;
    }

    return 1;
}

int amdgpu_disp_wait_comp(u32 timeout_ms)
{
    if (s_disp_sdma_pending) {
        if (!s_sdma_ready) {
            return 0;
        }

        u32 t = s_sdma_failed ? 0u : timeout_ms;
        if (!sdma0_wait_host_fence_ex(s_disp_sdma_pending_seq, t, 1, 0)) {
            return 0;
        }

        s_disp_sdma_pending = 0;
        s_disp_sdma_pending_seq = 0;
    }

    u64 fseq = s_disp_comp_fence;
    if (!fseq || !s_mec_ready) {
        return 1;
    }

    if (s_mec_failed) {
        return mec0_wait_fence_ex(fseq, 0u, 1, 0);
    }

    return mec0_wait_fence_ex(fseq, timeout_ms, 1, 0);
}

int amdgpu_disp_flip(void)
{
    /* Wait for any active front-buffer screenshot readback before toggling s_disp_front.
       If readback is still busy past the wait, return -1 (skipped) so the WM retains
       damage and retries on the next frame instead of disabling GPU compositing. */
    u64 t0 = time_us();
    while (s_disp_readback_busy || s_disp_modeset_busy) {
        if (time_us() - t0 >= 2000000ull) {
            return -1;
        }

        sched_sleep(&s_disp_readback_busy, 1);
    }

    if (!s_disp_active) {
        return 0;
    }

    int next = s_disp_front ^ 1;
    dcn3_program_flip(s_disp_pipe, s_disp_buf_mc[next], 0);
    s_disp_front = next;
    s_disp_flip_pending = 1;
    s_disp_flips++;
    return 1;
}

int amdgpu_disp_flip_pending(void) { return s_disp_active && s_disp_flip_pending; }

int amdgpu_disp_wait_flip(u32 timeout_ms)
{
    if (!s_disp_active || !s_disp_flip_pending) {
        return 1;
    }

    int ok = dcn3_wait_flip_target(s_disp_pipe, s_disp_otg, s_disp_vtotal, s_disp_hz,
                                   s_disp_buf_mc[s_disp_front], timeout_ms);
    if (ok) {
        s_disp_flip_pending = 0;
    }

    return ok;
}

static void dcn3_restore_gop_regs(void)
{
    /* Flip back to the saved UEFI GOP framebuffer; when HDMI timing was changed,
     * also restore baseline pitch and safe viewport/MPC bounds using register writes only. */
    u64 gop_mc = s_base_buf_mc[0] ? s_base_buf_mc[0] : s_disp_buf_mc[0];

    if (s_hw_info.is_phoenix && dcn314_hdmi_has_baseline() && s_timing_modified) {
        dcn314_hdmi_restore_gop_surface_atomic(s_disp_pipe);
    }

    dcn3_program_flip(s_disp_pipe, gop_mc, 1);

    s_disp_w = (u32)g_boot.fb_width;
    s_disp_h = (u32)g_boot.fb_height;
    s_disp_front = 0;
    s_disp_flip_pending = 0;
    s_disp_scaled = 0;
    s_disp_active = 0;
}

/* Panic/reboot-safe atomic GOP restore (RECK-6 / FIXDISP-6 / OPTGPU-3):
   NEVER sleeps, NEVER drops the BKL, NEVER enables interrupts, NEVER waits on
   s_disp_mtx or s_gpu_mtx, and forgets s_cap_vram_mc without waiting on GPU fences. */
void amdgpu_disp_restore_gop(void)
{
    if (!s_disp_active) {
        return;
    }

    s_disp_atomic_ctx = 1;
    dcn3_restore_gop_regs();
    s_cap_release_gen++;
    s_cap_vram_mc = 0;
    s_cap_vram_bytes = 0;
    s_cap_mec_fence = 0;
    s_disp_atomic_ctx = 0;
}

static int disp_modeset_wait_readback(u64 timeout_us)
{
    u64 wait_start_us = time_us();

    while (s_disp_readback_busy) {
        if (time_us() - wait_start_us >= timeout_us) {
            return 0;
        }

        sched_sleep(&s_disp_readback_busy, 1);
    }

    return 1;
}

static int disp_wait_gpu_idle_for_revert(u32 flip_ms, u32 comp_ms)
{
    int flip_ok = amdgpu_disp_wait_flip(flip_ms);
    int comp_ok = amdgpu_disp_wait_comp(comp_ms);
    int cap_ok = !s_cap_mec_fence || mec0_wait_fence_ex(s_cap_mec_fence, comp_ms, 1, 0);
    int ib0_ok = !s_comp_ib_fence[0] || mec0_wait_fence_ex(s_comp_ib_fence[0], comp_ms, 1, 0);
    int ib1_ok = !s_comp_ib_fence[1] || mec0_wait_fence_ex(s_comp_ib_fence[1], comp_ms, 1, 0);
    return flip_ok && comp_ok && cap_ok && ib0_ok && ib1_ok;
}

/* Normal (non-panic) GOP restore: takes s_disp_mtx cleanly, waits for readback and
   checks GPU fences before reverting timing back to UEFI baseline (quarantining old
   scanout VRAM if a fence timed out), restores GOP scanout, and releases capture VRAM. */
void amdgpu_disp_restore_gop_sync(void)
{
    if (!s_disp_active) {
        return;
    }

    /* DISP-3: global lock order is always smu_enter() BEFORE s_disp_mtx. */
    smu_enter();
    kmutex_lock(&s_disp_mtx);

    if (!s_disp_active) {
        kmutex_unlock(&s_disp_mtx);
        smu_leave();
        return;
    }

    int readback_idle = disp_modeset_wait_readback(DISP_READBACK_WAIT_US);
    s_disp_modeset_busy = 1;

    u32 fence_wait_ms = s_mec_failed ? 0u : DISP_COMP_WAIT_MS;
    int gpu_idle = readback_idle && disp_wait_gpu_idle_for_revert(DISP_FLIP_WAIT_MS, fence_wait_ms);

    if ((s_orig_regs.valid || dcn314_hdmi_has_baseline()) && s_timing_modified) {
        (void)dcn3_revert_timing_locked(0, gpu_idle);
    }

    dcn3_restore_gop_regs();
    s_disp_modeset_busy = 0;
    sched_wake(&s_disp_readback_busy);
    kmutex_unlock(&s_disp_mtx);
    smu_leave();
    (void)amdgpu_disp_capture_release();
}

void amdgpu_disp_status(char *out, usize cap)
{
    if (!out || !cap) {
        return;
    }

    if (!s_disp_active) {
        kstrlcpy(out, "CPU framebuffer", cap);
        return;
    }

    u64 cavg = s_disp_flips ? (s_disp_comp_us_total / s_disp_flips) : 0;
    u64 davg = s_disp_flips ? (s_disp_dma_us_total / s_disp_flips) : 0;
    ksnprintf(out, cap,
              "GPU DCN3+MEC0 pipe=%u otg=%u %uHz (flips=%llu comp avg %llu.%02llu ms max "
              "%llu.%02llu ms, up avg %llu.%02llu ms)",
              s_disp_pipe, s_disp_otg, s_disp_hz, s_disp_flips, cavg / 1000, (cavg % 1000) / 10,
              s_disp_comp_us_max / 1000, (s_disp_comp_us_max % 1000) / 10, davg / 1000,
              (davg % 1000) / 10);
}

void amdgpu_disp_cmd_info(void)
{
    if (!amdgpu_hw_probe()) {
        kprintf("  No AMD GPU found.\n");
        return;
    }

    const AmdDiscIp *dmu = amdgpu_find_ip(HWID_DMU, 0);
    if (!dmu) {
        kprintf("  DCN(DMU) IP not found in IP Discovery.\n");
        return;
    }

    kprintf("  DCN(DMU) v%u.%u.%u  bases(%u):", dmu->major, dmu->minor, dmu->revision,
            dmu->num_bases);
    for (u8 i = 0; i < dmu->num_bases; i++) {
        kprintf(" 0x%x", dmu->base[i]);
    }
    kprintf("\n");

    u32 npipes = s_regs.dcn_num_pipes ? (u32)s_regs.dcn_num_pipes : DCN3_NUM_PIPES;
    if (npipes > DCN3_NUM_PIPES) {
        npipes = DCN3_NUM_PIPES;
    }

    for (u32 p = 0; p < npipes; p++) {
        u32 cntl = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(p));
        u32 vp = ip_r32(HWID_DMU, 2, DCN3_HUBP_VIEWPORT_DIM(p));
        u32 lo = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_LO(p));
        u32 hi = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_PRI_ADDR_HI(p));
        u32 fc = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_FLIP_CNTL(p));
        u32 elo = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_EARLIEST_LO(p));
        u32 ehi = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_EARLIEST_HI(p));
        u64 addr = ((u64)(hi & DCN3_HUBPREQ_ADDR_HI_MASK) << 32) | (u64)lo;
        u64 inuse = ((u64)(ehi & DCN3_HUBPREQ_ADDR_HI_MASK) << 32) | (u64)elo;

        if (!(cntl & DCN3_HUBP_CNTL_DISABLE) || addr != 0) {
            kprintf("  HUBP%u: cntl=0x%08x (blank=%u dis=%u vtg=%u) vp=%ux%u addr=0x%llx "
                    "inuse=0x%llx flip=0x%08x\n",
                    p, cntl, cntl & DCN3_HUBP_CNTL_BLANK_EN,
                    (cntl & DCN3_HUBP_CNTL_DISABLE) ? 1u : 0u,
                    (cntl >> DCN3_HUBP_CNTL_VTG_SHIFT) & DCN3_HUBP_CNTL_VTG_MASK,
                    vp & DCN3_HUBP_VP_WIDTH_MASK,
                    (vp >> DCN3_HUBP_VP_HEIGHT_SHIFT) & DCN3_HUBP_VP_HEIGHT_MASK, addr, inuse, fc);
        }
    }
    for (u32 o = 0; o < npipes; o++) {
        u32 ctl = ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(o));
        if (!(ctl & DCN3_OTG_MASTER_EN)) {
            continue;
        }

        u32 htot = (ip_r32(HWID_DMU, 2, DCN3_OTG_H_TOTAL(o)) & DCN3_OTG_TOTAL_MASK) + 1u;
        u32 vtot = (ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL(o)) & DCN3_OTG_TOTAL_MASK) + 1u;
        u32 pos = ip_r32(HWID_DMU, 2, DCN3_OTG_STATUS_POS(o));
        u32 fc = ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(o));
        u32 hz = dcn3_measure_hz(o);
        kprintf("  OTG%u:  en=1 total=%ux%u pos=%u,%u frame=%u meas=%u Hz\n", o, htot, vtot,
                (pos >> DCN3_OTG_POS_X_SHIFT) & DCN3_OTG_POS_MASK, pos & DCN3_OTG_POS_MASK, fc, hz);
    }
    char st[200];
    amdgpu_disp_status(st, sizeof st);
    kprintf("  Active backend: %s\n", st);
}

/* ------------------------------------------- Read-only DP AUX, DPCD & EDID probe */

static int dcn3_aux_xfer(u32 aux, const u8 *tx, u32 tx_len, u8 *rx, u32 rx_cap, u32 *rx_len_out)
{
    if (aux >= DCN3_NUM_PIPES || tx_len == 0 || tx_len > 20) {
        return -1;
    }

    /* Ensure AUX engine is enabled */
    u32 ctl = ip_r32(HWID_DMU, 2, DCN3_AUX_CONTROL(aux));
    if (!(ctl & DP_AUX0_AUX_CONTROL__AUX_EN_MASK)) {
        ip_w32(HWID_DMU, 2, DCN3_AUX_CONTROL(aux), ctl | DP_AUX0_AUX_CONTROL__AUX_EN_MASK);
    }

    /* Acquire SW semaphore on AUX_ARB_CONTROL (bit 16 = SW_USE_AUX_REG_REQ) */
    u32 arb = ip_r32(HWID_DMU, 2, DCN3_AUX_ARB_CONTROL(aux));
    ip_w32(HWID_DMU, 2, DCN3_AUX_ARB_CONTROL(aux),
           arb | DP_AUX0_AUX_ARB_CONTROL__AUX_SW_USE_AUX_REG_REQ_MASK);
    int owned = 0;
    for (int i = 0; i < 200; i++) {
        u32 st = (ip_r32(HWID_DMU, 2, DCN3_AUX_ARB_CONTROL(aux)) >>
                  DP_AUX0_AUX_ARB_CONTROL__AUX_REG_RW_CNTL_STATUS__SHIFT) &
                 3u;
        if (st == 1u) {
            owned = 1;
            break;
        }

        dcn3_poll_delay(50);
    }

    if (!owned) {
        ip_w32(HWID_DMU, 2, DCN3_AUX_ARB_CONTROL(aux),
               arb | DP_AUX0_AUX_ARB_CONTROL__AUX_SW_DONE_USING_AUX_REG_MASK);
        return -2;
    }

    /* Clear any prior SW_DONE interrupt flag */
    u32 ic = ip_r32(HWID_DMU, 2, DCN3_AUX_INT_CONTROL(aux));
    ip_w32(HWID_DMU, 2, DCN3_AUX_INT_CONTROL(aux),
           ic | DP_AUX0_AUX_INTERRUPT_CONTROL__AUX_SW_DONE_ACK_MASK);

    /* Load TX bytes into AUX_SW_DATA (explicit index per byte with autoincrement disabled) */
    for (u32 i = 0; i < tx_len; i++) {
        u32 v = DP_AUX0_AUX_SW_DATA__AUX_SW_AUTOINCREMENT_DISABLE_MASK |
                (i << DP_AUX0_AUX_SW_DATA__AUX_SW_INDEX__SHIFT) |
                ((u32)tx[i] << DP_AUX0_AUX_SW_DATA__AUX_SW_DATA__SHIFT);
        ip_w32(HWID_DMU, 2, DCN3_AUX_SW_DATA(aux), v);
    }

    /* Trigger SW transaction: AUX_SW_WR_BYTES = tx_len, AUX_SW_GO = 1 */
    ip_w32(HWID_DMU, 2, DCN3_AUX_SW_CONTROL(aux),
           (tx_len << DP_AUX0_AUX_SW_CONTROL__AUX_SW_WR_BYTES__SHIFT) |
               DP_AUX0_AUX_SW_CONTROL__AUX_SW_GO_MASK);

    u32 swst = 0;
    int done = 0;
    for (int i = 0; i < 400; i++) {
        swst = ip_r32(HWID_DMU, 2, DCN3_AUX_SW_STATUS(aux));
        if (swst & DP_AUX0_AUX_SW_STATUS__AUX_SW_DONE_MASK) {
            done = 1;
            break;
        }

        dcn3_poll_delay(50);
    }

    int rc = -3;

    if (done) {
        if (swst & (DP_AUX0_AUX_SW_STATUS__AUX_SW_RX_TIMEOUT_MASK |
                    DP_AUX0_AUX_SW_STATUS__AUX_SW_HPD_DISCON_MASK |
                    DP_AUX0_AUX_SW_STATUS__AUX_SW_RX_RECV_NO_DET_MASK)) {
            rc = -4; /* timeout / HPD disconnect / no reply */
        } else {
            u32 rcnt = (swst >> DP_AUX0_AUX_SW_STATUS__AUX_SW_REPLY_BYTE_COUNT__SHIFT) & 0x1Fu;
            if (rcnt > 0) {
                /* Read RX bytes using explicit index per byte (RW=1, AUTOINCREMENT_DISABLE=1) */
                u32 got = 0;
                for (u32 i = 0; i < rcnt; i++) {
                    ip_w32(HWID_DMU, 2, DCN3_AUX_SW_DATA(aux),
                           DP_AUX0_AUX_SW_DATA__AUX_SW_AUTOINCREMENT_DISABLE_MASK |
                               (i << DP_AUX0_AUX_SW_DATA__AUX_SW_INDEX__SHIFT) |
                               DP_AUX0_AUX_SW_DATA__AUX_SW_DATA_RW_MASK);
                    u32 d = ip_r32(HWID_DMU, 2, DCN3_AUX_SW_DATA(aux));

                    if (rx && i < rx_cap) {
                        rx[i] = (u8)((d >> DP_AUX0_AUX_SW_DATA__AUX_SW_DATA__SHIFT) & 0xFFu);
                        got++;
                    }
                }

                if (rx_len_out) {
                    *rx_len_out = got;
                }

                rc = 0;
            }
        }
    }

    /* Acknowledge SW_DONE and release SW semaphore (bit 17 = SW_DONE_USING_AUX_REG) */
    ic = ip_r32(HWID_DMU, 2, DCN3_AUX_INT_CONTROL(aux));
    ip_w32(HWID_DMU, 2, DCN3_AUX_INT_CONTROL(aux),
           ic | DP_AUX0_AUX_INTERRUPT_CONTROL__AUX_SW_DONE_ACK_MASK);
    arb = ip_r32(HWID_DMU, 2, DCN3_AUX_ARB_CONTROL(aux));
    ip_w32(HWID_DMU, 2, DCN3_AUX_ARB_CONTROL(aux),
           arb | DP_AUX0_AUX_ARB_CONTROL__AUX_SW_DONE_USING_AUX_REG_MASK);
    return rc;
}

static int dcn3_dpcd_read(u32 aux, u32 addr, u8 *buf, u32 len)
{
    u32 off = 0;
    while (off < len) {
        u32 chunk = len - off;
        if (chunk > 16u) {
            chunk = 16u;
        }

        u32 a = addr + off;
        u8 tx[4] = {(u8)(I2CAUX_TRANSACTION_ACTION_DP_READ | ((a >> 16) & 0x0Fu)),
                    (u8)((a >> 8) & 0xFFu), (u8)(a & 0xFFu), (u8)(chunk - 1u)};
        int ok = 0;
        for (int tries = 0; tries < 10; tries++) {
            u8 rx[20];

            u32 rlen = 0;
            if (dcn3_aux_xfer(aux, tx, 4, rx, sizeof rx, &rlen) == 0 && rlen >= 1) {
                u8 ack = rx[0] & 0xF0u;
                if (ack == 0x00u && rlen >= 1u + chunk) {
                    memcpy(buf + off, rx + 1, chunk);
                    ok = 1;
                    break;
                }

                if (ack == (AUX_TRANSACTION_REPLY_AUX_DEFER << 4)) {
                    dcn3_poll_delay(600);
                    continue;
                } /* AUX_DEFER */
            }

            dcn3_poll_delay(600);
        }

        if (!ok) {
            return 0;
        }

        off += chunk;
    }
    return 1;
}

static int dcn3_i2c_aux_cmd(u32 aux, u8 cmd4, u16 i2c_addr, const u8 *wdata, u32 wlen, u8 *rdata,
                            u32 rlen)
{
    u8 tx[20];
    u32 tx_len = 3;
    tx[0] = (u8)((cmd4 << 4) | (((u32)i2c_addr >> 16) & 0x0Fu));
    tx[1] = (u8)((i2c_addr >> 8) & 0xFFu);
    tx[2] = (u8)(i2c_addr & 0xFFu);

    if (wlen > 0) {
        tx[3] = (u8)(wlen - 1u);
        for (u32 i = 0; i < wlen; i++) {
            tx[4 + i] = wdata[i];
        }
        tx_len = 4 + wlen;
    } else if (rlen > 0) {
        tx[3] = (u8)(rlen - 1u);
        tx_len = 4;
    }

    for (int tries = 0; tries < 16; tries++) {
        u8 rx[20];

        u32 got = 0;
        if (dcn3_aux_xfer(aux, tx, tx_len, rx, sizeof rx, &got) == 0 && got >= 1) {
            u8 reply = rx[0];
            if (reply == 0x00u) {
                if (rlen > 0) {
                    if (got >= 1u + rlen) {
                        memcpy(rdata, rx + 1, rlen);
                        return 1;
                    }

                    dcn3_poll_delay(600);
                    continue;
                }

                return 1;
            }

            /* AUX_DEFER (0x20) or I2C_DEFER (0x80) */
            if ((reply & 0xF0u) == (AUX_TRANSACTION_REPLY_AUX_DEFER << 4) ||
                (reply & 0xF0u) == (AUX_TRANSACTION_REPLY_I2C_OVER_AUX_DEFER << 4)) {
                dcn3_poll_delay(800);
                continue;
            }

            return 0;
        }

        dcn3_poll_delay(800);
    }
    return 0;
}

static int dcn3_read_edid_block(u32 aux, u32 block, u8 out128[DC_EDID_BLOCK_SIZE])
{
    u8 seg = (u8)(block >> 1);
    u8 off = (u8)((block & 1u) * DC_EDID_BLOCK_SIZE);

    if (seg > 0) {
        dcn3_i2c_aux_cmd(aux, I2CAUX_TRANSACTION_ACTION_I2C_WRITE_MOT >> 4, 0x30u, &seg, 1, NULL,
                         0);
    }

    if (!dcn3_i2c_aux_cmd(aux, I2CAUX_TRANSACTION_ACTION_I2C_WRITE_MOT >> 4, 0x50u, &off, 1, NULL,
                          0)) {
        return 0;
    }

    for (u32 i = 0; i < DC_EDID_BLOCK_SIZE; i += 16) {
        if (!dcn3_i2c_aux_cmd(aux, I2CAUX_TRANSACTION_ACTION_I2C_READ_MOT >> 4, 0x50u, NULL, 0,
                              out128 + i, 16)) {
            dcn3_i2c_aux_cmd(aux, I2CAUX_TRANSACTION_ACTION_I2C_READ >> 4, 0x50u, NULL, 0, NULL, 0);
            return 0;
        }
    }
    /* I2C STOP (MOT=0, address-only read) */
    dcn3_i2c_aux_cmd(aux, I2CAUX_TRANSACTION_ACTION_I2C_READ >> 4, 0x50u, NULL, 0, NULL, 0);

    /* Verify 128-byte EDID block checksum (sum of all 128 bytes mod 256 == 0). */
    if (!amdgpu_hdmi_edid_checksum_ok(out128)) {
        kprintf("amdgpu: EDID block %u checksum error; rejecting\n", block);
        return 0;
    }

    return 1;
}

static void edid_dump_dtd(const u8 *d, const char *src)
{
    u32 pclk_khz = ((u32)d[0] | ((u32)d[1] << 8)) * 10u;
    if (pclk_khz == 0) {
        return;
    }

    u32 hact = (u32)d[2] | (((u32)(d[4] >> 4) & 0xFu) << 8);
    u32 hblank = (u32)d[3] | (((u32)(d[4] & 0xFu)) << 8);
    u32 vact = (u32)d[5] | (((u32)(d[7] >> 4) & 0xFu) << 8);
    u32 vblank = (u32)d[6] | (((u32)(d[7] & 0xFu)) << 8);
    u32 hso = (u32)d[8] | (((u32)(d[11] >> 6) & 3u) << 8);
    u32 hsw = (u32)d[9] | (((u32)(d[11] >> 4) & 3u) << 8);
    u32 vso = ((u32)(d[10] >> 4) & 0xFu) | (((u32)(d[11] >> 2) & 3u) << 4);
    u32 vsw = ((u32)(d[10] & 0xFu)) | (((u32)(d[11] & 3u)) << 4);
    u32 htot = hact + hblank;

    u32 vtot = vact + vblank;
    if (htot == 0 || vtot == 0) {
        return;
    }

    u32 hz100 = (u32)(((u64)pclk_khz * 100000ull + ((u64)htot * vtot) / 2ull) / ((u64)htot * vtot));
    kprintf("    [%s] %ux%u @ %u.%02u Hz  pclk=%u.%02u MHz  tot=%ux%u  sync=(+%u,%u / +%u,%u) "
            "fl=0x%02x\n",
            src, hact, vact, hz100 / 100, hz100 % 100, pclk_khz / 1000, (pclk_khz % 1000) / 10,
            htot, vtot, hso, hsw, vso, vsw, d[17]);
}

static void edid_dump_displayid(const u8 *blk)
{
    /* DisplayID v1.x/v2.0 extension block (tag 0x70) */
    u32 payload_len = blk[2];
    if (payload_len > 121) {
        payload_len = 121;
    }

    u32 off = 5;
    while (off + 3 <= 5 + payload_len) {
        u8 tag = blk[off];

        u8 blen = blk[off + 2];
        if (off + 3 + blen > 127) {
            break;
        }

        /* Type I (0x03) or Type VII (0x22) Detailed Timing blocks (20 bytes per entry) */
        if (tag == 0x03 || tag == 0x22) {
            for (u32 e = 0; e + 20 <= blen; e += 20) {
                const u8 *t = blk + off + 3 + e;
                u32 pclk_raw = (u32)t[0] | ((u32)t[1] << 8) | ((u32)t[2] << 16);
                u32 pclk_khz = (tag == 0x22) ? (pclk_raw + 1u) : ((pclk_raw + 1u) * 10u);
                u32 hact = ((u32)t[4] | ((u32)t[5] << 8)) + 1u;
                u32 hblank = ((u32)t[6] | ((u32)t[7] << 8)) + 1u;
                u32 hso = (((u32)t[8] | ((u32)(t[9] & 0x7Fu) << 8))) + 1u;
                u32 hsw = ((u32)t[10] | ((u32)t[11] << 8)) + 1u;
                u32 vact = ((u32)t[12] | ((u32)t[13] << 8)) + 1u;
                u32 vblank = ((u32)t[14] | ((u32)t[15] << 8)) + 1u;
                u32 vso = (((u32)t[16] | ((u32)(t[17] & 0x7Fu) << 8))) + 1u;
                u32 vsw = ((u32)t[18] | ((u32)t[19] << 8)) + 1u;

                u32 htot = hact + hblank, vtot = vact + vblank;
                if (htot && vtot) {
                    u32 hz100 = (u32)(((u64)pclk_khz * 100000ull + ((u64)htot * vtot) / 2ull) /
                                      ((u64)htot * vtot));
                    kprintf("    [DID-%02x] %ux%u @ %u.%02u Hz  pclk=%u.%02u MHz  tot=%ux%u  "
                            "sync=(+%u,%u / +%u,%u)\n",
                            tag, hact, vact, hz100 / 100, hz100 % 100, pclk_khz / 1000,
                            (pclk_khz % 1000) / 10, htot, vtot, hso, hsw, vso, vsw);
                }
            }
        }

        off += 3u + blen;
    }
}

static const char *dp_rate_str(u8 bw)
{
    if (bw == 0x06) {
        return "RBR (1.62 Gbps)";
    }

    if (bw == 0x0A) {
        return "HBR (2.70 Gbps)";
    }

    if (bw == 0x14) {
        return "HBR2 (5.40 Gbps)";
    }

    if (bw == 0x1E) {
        return "HBR3 (8.10 Gbps)";
    }

    return "other";
}

typedef int (*EdidBlockReader)(u32 channel, u32 block_index, u8 out_block[DC_EDID_BLOCK_SIZE]);

static void dcn3_extract_edid_name(const EdidDescriptor *descriptor, char *name_out, usize name_cap)
{
    usize name_len = 0u;

    for (; name_len < EDID_NAME_TEXT_MAX && name_len + 1u < name_cap &&
           descriptor->data[name_len] && descriptor->data[name_len] != '\n';
         name_len++) {
        name_out[name_len] = (char)descriptor->data[name_len];
    }

    while (name_len > 0u && name_out[name_len - 1u] == ' ') {
        name_len--;
    }

    name_out[name_len] = 0;
}

typedef void (*EdidDtdVisitor)(const u8 *dtd_bytes);

static void dcn3_walk_cta_dtds(const u8 extension[DC_EDID_BLOCK_SIZE], u8 dtd_offset,
                               EdidDtdVisitor visit)
{
    for (u32 offset = dtd_offset;
         offset >= CTA_DATA_START_OFFSET && offset + EDID_DESCRIPTOR_BYTES <= CTA_DTD_OFFSET_MAX;
         offset += EDID_DESCRIPTOR_BYTES) {
        if (extension[offset] == 0u && extension[offset + 1u] == 0u) {
            break;
        }

        visit(extension + offset);
    }
}

static void edid_dump_cea_dtd(const u8 *dtd_bytes) { edid_dump_dtd(dtd_bytes, "CEA"); }

static void dcn3_dump_edid_extension(u32 block_index, const u8 extension[DC_EDID_BLOCK_SIZE],
                                     int include_cta_summary)
{
    CtaExtensionHeader header;
    memcpy(&header, extension, sizeof header);

    if (header.tag == CTA_EXT_TAG) {
        if (include_cta_summary) {
            Dcn3Timing cta_modes[CTA_MODES_BATCH_MAX];
            int cta_audio = 0;
            u32 hf_tmds_khz = 0u;
            int hf_scdc = 0;

            int cta_count =
                amdgpu_hdmi_parse_cta_vics(extension, cta_modes, CTA_MODES_BATCH_MAX, &cta_audio);
            int has_hf_vsdb = amdgpu_hdmi_parse_cta_hf_vsdb(extension, &hf_tmds_khz, &hf_scdc);

            kprintf("    [EXT %u] CEA-861 rev=%u dtd_off=%u audio_lpcm48=%d vics=%d", block_index,
                    header.revision, header.dtd_offset, cta_audio, cta_count);

            if (has_hf_vsdb) {
                kprintf(" hf_vsdb(max=%u MHz scdc=%d)", hf_tmds_khz / 1000u, hf_scdc);
            }

            kprintf("\n");

            for (int mode_index = 0; mode_index < cta_count; mode_index++) {
                kprintf("      VIC: %ux%u @ %u Hz (pclk %u.%02u MHz)\n",
                        cta_modes[mode_index].h_active, cta_modes[mode_index].v_active,
                        cta_modes[mode_index].hz, cta_modes[mode_index].pclk_khz / 1000u,
                        (cta_modes[mode_index].pclk_khz % 1000u) / 10u);
            }
        } else {
            kprintf("    [EXT %u] CEA-861 rev=%u dtd_off=%u\n", block_index, header.revision,
                    header.dtd_offset);
        }

        dcn3_walk_cta_dtds(extension, header.dtd_offset, edid_dump_cea_dtd);
    } else if (header.tag == EDID_DISPLAYID_TAG) {
        kprintf("    [EXT %u] DisplayID ver=0x%02x\n", block_index, header.revision);
        edid_dump_displayid(extension);
    } else {
        kprintf("    [EXT %u] tag=0x%02x\n", block_index, header.tag);
    }
}

static void dcn3_dump_edid_blocks(const char *label, u32 channel,
                                  const u8 base_bytes[DC_EDID_BLOCK_SIZE],
                                  EdidBlockReader read_block, int include_cta_summary)
{
    EdidBaseBlock base;
    memcpy(&base, base_bytes, sizeof base);

    u16 manufacturer_id = (u16)(((u16)base.manufacturer_be[0] << 8) | base.manufacturer_be[1]);
    char manufacturer[EDID_MFG_STR_SIZE];
    manufacturer[0] =
        (char)('@' + ((manufacturer_id >> EDID_MFG_CHAR0_SHIFT) & EDID_MFG_CHAR_MASK));
    manufacturer[1] =
        (char)('@' + ((manufacturer_id >> EDID_MFG_CHAR1_SHIFT) & EDID_MFG_CHAR_MASK));
    manufacturer[2] = (char)('@' + (manufacturer_id & EDID_MFG_CHAR_MASK));
    manufacturer[3] = 0;

    u8 extension_count = base.extension_count;

    kprintf("  %s%u EDID: mfg=%s prod=0x%04x rev=%u.%u ext_blocks=%u\n", label, channel,
            manufacturer, base.product_code, base.version, base.revision, extension_count);

    for (u32 descriptor_index = 0u; descriptor_index < EDID_DESCRIPTOR_COUNT; descriptor_index++) {
        const EdidDescriptor *descriptor = &base.descriptors[descriptor_index];

        if (descriptor->pixel_clock_low == 0u && descriptor->pixel_clock_high == 0u) {
            if (descriptor->tag == EDID_DESCRIPTOR_TAG_NAME) {
                char monitor_name[EDID_NAME_TEXT_MAX + 1u];

                dcn3_extract_edid_name(descriptor, monitor_name, sizeof monitor_name);
                kprintf("    Monitor: \"%s\"\n", monitor_name);
            } else if (descriptor->tag == EDID_DESCRIPTOR_TAG_RANGE) {
                EdidRangeLimits range;
                memcpy(&range, descriptor->data, sizeof range);

                kprintf("    Range: V=%u..%u Hz, H=%u..%u kHz, max_pclk=%u MHz\n", range.v_min_hz,
                        range.v_max_hz, range.h_min_khz, range.h_max_khz,
                        (u32)range.max_pclk_10mhz * EDID_RANGE_PCLK_STEP_MHZ);
            }
        } else {
            edid_dump_dtd((const u8 *)descriptor, "BASE");
        }
    }

    for (u32 block_index = 1u;
         block_index <= extension_count && block_index <= EDID_MAX_EXTENSION_BLOCKS;
         block_index++) {
        u8 extension[DC_EDID_BLOCK_SIZE];

        if (read_block(channel, block_index, extension)) {
            dcn3_dump_edid_extension(block_index, extension, include_cta_summary);
        }
    }
}

static void dcn314_dump_hdmi_edid(void)
{
    dcn314_dmub_dump_status();

    u32 ddc_line = 0u;
    u8 edid[DC_EDID_BLOCK_SIZE];
    u32 hpd_hint = s_hdmi_active ? s_hdmi_hpd : DCN3_HPD_NONE;

    kmutex_lock(&s_aux_mtx);

    if (!dcn314_hdmi_probe_ddc(hpd_hint, edid, &ddc_line)) {
        kprintf("  HDMI DDC I2C: no EDID response on DDC0..4\n");
    } else {
        dcn3_dump_edid_blocks("HDMI DDC", ddc_line, edid, dcn314_i2c_read_edid_block, 1);
    }

    kmutex_unlock(&s_aux_mtx);
}

void amdgpu_disp_cmd_edid(void)
{
    if (!amdgpu_hw_probe() || !amdgpu_find_ip(HWID_DMU, 0)) {
        kprintf("  No AMD DCN3 display hardware found.\n");
        return;
    }

    /* 1. Dump active OTG timing + DCCG pixel clock / DTO registers */
    u32 dentist = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
    u32 dpp_ctl = ip_r32(HWID_DMU, 1, DCN3_DPPCLK_DTO_CTRL);
    u32 dpp0 = ip_r32(HWID_DMU, 1, DCN3_DPPCLK0_DTO_PARAM);
    kprintf("  DCCG: DENTIST_DISPCLK=0x%08x DPPCLK_CTRL=0x%08x DPP0=0x%08x\n", dentist, dpp_ctl,
            dpp0);

    for (u32 o = 0; o < DCN3_NUM_PIPES; o++) {
        if (!(ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(o)) & DCN3_OTG_MASTER_EN)) {
            continue;
        }

        u32 htot = (ip_r32(HWID_DMU, 2, DCN3_OTG_H_TOTAL(o)) & DCN3_OTG_TOTAL_MASK) + 1u;
        u32 hblk = ip_r32(HWID_DMU, 2, DCN3_OTG_H_BLANK(o));
        u32 hsyn = ip_r32(HWID_DMU, 2, DCN3_OTG_H_SYNC_A(o));
        u32 vtot = (ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL(o)) & DCN3_OTG_TOTAL_MASK) + 1u;
        u32 vblk = ip_r32(HWID_DMU, 2, DCN3_OTG_V_BLANK(o));
        u32 vsyn = ip_r32(HWID_DMU, 2, DCN3_OTG_V_SYNC_A(o));
        u32 prc = ip_r32(HWID_DMU, 1, DCN3_OTG_PIXEL_RATE_CNTL(o));
        u32 ph = ip_r32(HWID_DMU, 1, DCN3_DP_DTO_PHASE(o));
        u32 mod = ip_r32(HWID_DMU, 1, DCN3_DP_DTO_MODULO(o));
        u32 vmin = ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_MIN(o));
        u32 vmax = ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_MAX(o));
        u32 vctl = ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_CONTROL(o));
        u32 vstartup = ip_r32(HWID_DMU, 2,
                              s_hw_info.is_phoenix ? DCN314_OTG_VSTARTUP_PARAM(o)
                                                   : DCN3_OTG_VSTARTUP_PARAM(o));
        u32 vupdate =
            ip_r32(HWID_DMU, 2,
                   s_hw_info.is_phoenix ? DCN314_OTG_VUPDATE_PARAM(o) : DCN3_OTG_VUPDATE_PARAM(o));
        u32 vready =
            ip_r32(HWID_DMU, 2,
                   s_hw_info.is_phoenix ? DCN314_OTG_VREADY_PARAM(o) : DCN3_OTG_VREADY_PARAM(o));
        u32 vtg_control =
            ip_r32(HWID_DMU, 2, s_hw_info.is_phoenix ? DCN314_VTG_CONTROL(o) : DCN3_VTG_CONTROL(o));
        u32 octl = ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(o));
        kprintf("  OTG%u: H_TOT=%u H_BLK=[%u..%u] H_SYN=[%u..%u] octl=0x%x\n", o, htot,
                hblk & DCN3_OTG_TOTAL_MASK, (hblk >> 16) & DCN3_OTG_TOTAL_MASK,
                hsyn & DCN3_OTG_TOTAL_MASK, (hsyn >> 16) & DCN3_OTG_TOTAL_MASK, octl);
        kprintf("        V_TOT=%u V_BLK=[%u..%u] V_SYN=[%u..%u] vmin=%u vmax=%u vctl=0x%x\n", vtot,
                vblk & DCN3_OTG_TOTAL_MASK, (vblk >> 16) & DCN3_OTG_TOTAL_MASK,
                vsyn & DCN3_OTG_TOTAL_MASK, (vsyn >> 16) & DCN3_OTG_TOTAL_MASK,
                vmin & DCN3_OTG_TOTAL_MASK, vmax & DCN3_OTG_TOTAL_MASK, vctl);
        kprintf("        VTG=0x%08x (en=%u vinit=%u fp2=%u) VSTARTUP=%u VUPDATE=0x%x VREADY=%u\n",
                vtg_control, (vtg_control >> VTG0_CONTROL__VTG0_ENABLE__SHIFT) & 1u,
                (vtg_control >> DCN3_REG_HI16_SHIFT) & DCN3_OTG_TOTAL_MASK,
                vtg_control & DCN3_OTG_TOTAL_MASK,
                vstartup & OTG0_OTG_VSTARTUP_PARAM__VSTARTUP_START_MASK, vupdate,
                vready & OTG0_OTG_VREADY_PARAM__VREADY_OFFSET_MASK);
        kprintf("        PIX_RATE=0x%08x (src=%u dto=%u) DP_DTO=%u/%u\n", prc,
                prc & OTG0_PIXEL_RATE_CNTL__OTG0_PIXEL_RATE_SOURCE_MASK,
                (prc >> OTG0_PIXEL_RATE_CNTL__DP_DTO0_ENABLE__SHIFT) & 1u, ph, mod);
    }

    if (s_disp_active) {
        u32 p = s_disp_pipe;
        u32 pitch = ip_r32(HWID_DMU, 2, DCN3_HUBPREQ_SURFACE_PITCH(p));
        u32 vp_st = ip_r32(HWID_DMU, 2, DCN3_HUBP_VIEWPORT_START(p));
        u32 vp_dm = ip_r32(HWID_DMU, 2, DCN3_HUBP_VIEWPORT_DIM(p));
        u32 sclm = ip_r32(HWID_DMU, 2, DCN3_DSCL_MODE(p));
        u32 recst = ip_r32(HWID_DMU, 2, DCN3_DSCL_RECOUT_START(p));
        u32 recsz = ip_r32(HWID_DMU, 2, DCN3_DSCL_RECOUT_SIZE(p));
        u32 mpcsz = ip_r32(HWID_DMU, 2, DCN3_DSCL_MPC_SIZE(p));
        kprintf(
            "  PIPE%u: pitch=%u vp=(%u,%u %ux%u) dscl_mode=0x%x recout=(%u,%u %ux%u) mpc=%ux%u\n",
            p, pitch & 0xFFFFu, vp_st & DCN3_HUBP_VP_WIDTH_MASK,
            (vp_st >> 16) & DCN3_HUBP_VP_WIDTH_MASK, vp_dm & DCN3_HUBP_VP_WIDTH_MASK,
            (vp_dm >> 16) & DCN3_HUBP_VP_WIDTH_MASK, sclm,
            recst & DSCL0_RECOUT_START__RECOUT_START_X_MASK,
            (recst >> 16) & DSCL0_RECOUT_START__RECOUT_START_X_MASK,
            recsz & DCN3_HUBP_VP_WIDTH_MASK, (recsz >> 16) & DCN3_HUBP_VP_WIDTH_MASK,
            mpcsz & DCN3_HUBP_VP_WIDTH_MASK, (mpcsz >> 16) & DCN3_HUBP_VP_WIDTH_MASK);
    }

    /* 2. Dump active DIG / DP / HDMI encoders, AFMT & Azalia audio state */
    u32 sh = dcn3_dig_shift();
    u32 dig_count = sh ? DCN314_DIG_COUNT : DCN3_NUM_PIPES;
    for (u32 i = 0; i < dig_count; i++) {
        u32 be_en = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_EN_CNTL(i, sh));
        u32 be = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(i, sh));
        u32 fe = ip_r32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(i));
        u32 vs = ip_r32(HWID_DMU, 2, DCN3_DP_VID_STREAM_CNTL(i));

        u32 psym = ip_r32(HWID_DMU, 2, DCN3_PHYSYMCLK_CNTL(i));
        if ((be_en & DIG0_DIG_BE_EN_CNTL__DIG_ENABLE_MASK) ||
            (vs & DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_ENABLE_MASK) ||
            (psym & PHYASYMCLK_CNTL__PHYASYMCLK_FORCE_EN_MASK)) {
            u32 mode = (be >> DIG0_DIG_BE_CNTL__DIG_MODE__SHIFT) & DCN3_DIG_MODE_MASK;
            kprintf("  DIG%u: be_en=0x%x be=0x%08x (mode=%u fe_sel=0x%x hpd=%u) fe=0x%08x "
                    "physym=0x%x\n",
                    i, be_en, be, mode,
                    (be >> DIG0_DIG_BE_CNTL__DIG_FE_SOURCE_SELECT__SHIFT) & DCN3_DIG_FE_SEL_MASK,
                    (be >> DIG0_DIG_BE_CNTL__DIG_HPD_SELECT__SHIFT) &
                        DIG0_DIG_BE_CNTL__DIG_HPD_SELECT_MASK,
                    fe, psym);

            if (mode == DIG_BE_TMDS_DVI_MODE || mode == DIG_BE_TMDS_HDMI_MODE) {
                kprintf("        HDMI%u: ctl=0x%08x vbi=0x%08x apkt=0x%08x acr=0x%08x acr48=%u/%u "
                        "if0=0x%08x gc=0x%08x\n",
                        i, ip_r32(HWID_DMU, 2, DCN3_HDMI_CONTROL(i, sh)),
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_VBI_PKT_CTL(i, sh)),
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_AUDIO_PKT_CTL(i, sh)),
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_ACR_PKT_CTL(i, sh)),
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_ACR_48_0(i, sh)) >>
                            DIG0_HDMI_ACR_48_0__HDMI_ACR_CTS_48__SHIFT,
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_ACR_48_1(i, sh)) &
                            DIG0_HDMI_ACR_48_1__HDMI_ACR_N_48_MASK,
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_INFOFRAME_CTL0(i, sh)),
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_GC(i, sh)));
                kprintf("        VPG%u:  gen0=0x%08x gen1=0x%08x fifo=0x%08x\n", i,
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_GENERIC_PKT_CTL0(i, sh)),
                        ip_r32(HWID_DMU, 2, DCN3_HDMI_GENERIC_PKT_CTL1(i, sh)),
                        ip_r32(HWID_DMU, 2, DCN314_DIG_FIFO_CTRL0(i)));

                if (s_hw_info.is_phoenix) {
                    u64 live_us = 0ull;
                    u32 live_hz = dcn3_measure_hz_ex(s_disp_otg, &live_us);
                    kprintf("        PHY%u:  resync=0x%08x pixdiv=0x%08x dio=0x%08x tmds=0x%08x "
                            "live=%u Hz (%llu us)\n",
                            i, ip_r32(HWID_DMU, 1, DCN314_PHYPLL_RESYNC_CNTL(i)),
                            ip_r32(HWID_DMU, 1, DCN314_OTG_PIXEL_RATE_DIV),
                            ip_r32(HWID_DMU, 2, DCN314_DIO_LINK_CNTL(i)),
                            ip_r32(HWID_DMU, 2, DCN314_DIG_TMDS_CTL_BITS(i)), live_hz, live_us);
                }

                kprintf(
                    "        AFMT%u: ctl=0x%x pwr=0x%x src=0x%x pkt=0x%08x pkt2=0x%08x if0=0x%x\n",
                    i, ip_r32(HWID_DMU, 2, DCN3_AFMT_CNTL(i, sh)),
                    ip_r32(HWID_DMU, 2, DCN3_AFMT_MEM_PWR(i)),
                    ip_r32(HWID_DMU, 2, DCN3_AFMT_AUDIO_SRC_CTL(i)),
                    ip_r32(HWID_DMU, 2, DCN3_AFMT_AUDIO_PKT_CTL(i)),
                    ip_r32(HWID_DMU, 2, DCN3_AFMT_AUDIO_PKT_CTL2(i)),
                    ip_r32(HWID_DMU, 2, DCN3_AFMT_INFOFRAME_CTL0(i)));
            } else {
                u32 vid_m = ip_r32(HWID_DMU, 2, DCN3_DP_VID_M(i)) & DP0_DP_VID_M__DP_VID_M_MASK;
                u32 vid_n = ip_r32(HWID_DMU, 2, DCN3_DP_VID_N(i)) & DP0_DP_VID_N__DP_VID_N_MASK;
                u32 pfmt = ip_r32(HWID_DMU, 2, DCN3_DP_PIXEL_FORMAT(i));
                u32 msa1 = ip_r32(HWID_DMU, 2, DCN3_DP_MSA_TIMING1(i));
                u32 msa2 = ip_r32(HWID_DMU, 2, DCN3_DP_MSA_TIMING2(i));
                u32 msa3 = ip_r32(HWID_DMU, 2, DCN3_DP_MSA_TIMING3(i));
                u32 msa4 = ip_r32(HWID_DMU, 2, DCN3_DP_MSA_TIMING4(i));
                kprintf("        DP%u: vid_en=0x%x steer=0x%x pfmt=0x%x link=0x%x vtim=0x%x M=%u "
                        "N=%u MSA=[%08x %08x %08x %08x]\n",
                        i, vs, ip_r32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(i)), pfmt,
                        ip_r32(HWID_DMU, 2, DCN3_DP_LINK_CNTL(i)),
                        ip_r32(HWID_DMU, 2, DCN3_DP_VID_TIMING(i)), vid_m, vid_n, msa1, msa2, msa3,
                        msa4);
            }
        }
    }
    kprintf("  AUDIO_DTO: src=0x%08x phase=%u mod=%u\n",
            ip_r32(HWID_DMU, 1, DCN3_DCCG_AUDIO_DTO_SOURCE),
            ip_r32(HWID_DMU, 1, DCN3_DCCG_AUDIO_DTO0_PHASE),
            ip_r32(HWID_DMU, 1, DCN3_DCCG_AUDIO_DTO0_MODULE));

    /* 3. Probe DP AUX0..5 for live DPCD & EDID */
    kmutex_lock(&s_aux_mtx);
    for (u32 aux = 0; aux < DCN3_NUM_PIPES; aux++) {
        u32 actl = ip_r32(HWID_DMU, 2, DCN3_AUX_CONTROL(aux));
        u32 aarb = ip_r32(HWID_DMU, 2, DCN3_AUX_ARB_CONTROL(aux));
        u8 dpcd[16], cfg[4], lstat[6];
        memset(dpcd, 0, sizeof dpcd);

        if (!dcn3_dpcd_read(aux, DPCD_REG_REV, dpcd, 16)) {
            u32 ast = ip_r32(HWID_DMU, 2, DCN3_AUX_SW_STATUS(aux));
            kprintf("  AUX%u: no reply (ctl=0x%08x arb=0x%08x swst=0x%08x)\n", aux, actl, aarb,
                    ast);
            continue;
        }

        kprintf("  AUX%u raw DPCD[0..7]: %02x %02x %02x %02x %02x %02x %02x %02x (swst=0x%08x)\n",
                aux, dpcd[0], dpcd[1], dpcd[2], dpcd[3], dpcd[4], dpcd[5], dpcd[6], dpcd[7],
                ip_r32(HWID_DMU, 2, DCN3_AUX_SW_STATUS(aux)));
        memset(cfg, 0, sizeof cfg);
        memset(lstat, 0, sizeof lstat);
        dcn3_dpcd_read(aux, DPCD_REG_LINK_BW_SET, cfg, 4);
        dcn3_dpcd_read(aux, DPCD_REG_LANE0_1_STATUS, lstat, 6);
        kprintf("  AUX%u DPCD v%u.%u: max=%s x%u (ext_cap=%u) | ACTIVE=%s x%u (enh=%u) | "
                "lane_st=%02x %02x align=%02x\n",
                aux, dpcd[0] >> 4, dpcd[0] & 0xFu, dp_rate_str(dpcd[1]), dpcd[2] & 0x1Fu,
                (dpcd[DPCD_REG_TRAINING_AUX_RD_INTERVAL] >> 7) & 1u, dp_rate_str(cfg[0]),
                cfg[1] & 0x1Fu, (cfg[1] >> 7) & 1u, lstat[0], lstat[1], lstat[2]);

        if (dpcd[DPCD_REG_TRAINING_AUX_RD_INTERVAL] & 0x80u) {
            u8 ext_cap[4];
            memset(ext_cap, 0, sizeof ext_cap);

            if (dcn3_dpcd_read(aux, DPCD_REG_EXT_CAP_REV, ext_cap, 4)) {
                kprintf("  AUX%u DPCD-EXT v%u.%u: max=%s x%u (raw=%02x %02x %02x %02x)\n", aux,
                        ext_cap[0] >> 4, ext_cap[0] & 0xFu, dp_rate_str(ext_cap[1]),
                        ext_cap[2] & 0x1Fu, ext_cap[0], ext_cap[1], ext_cap[2], ext_cap[3]);
            }
        }

        u8 edid[DC_EDID_BLOCK_SIZE];

        if (!dcn3_read_edid_block(aux, 0, edid)) {
            kprintf("  AUX%u: EDID read failed\n", aux);
            continue;
        }

        if (edid[0] != 0x00 || edid[1] != 0xFF || edid[7] != 0x00) {
            kprintf("  AUX%u: invalid EDID header (%02x %02x ... %02x)\n", aux, edid[0], edid[1],
                    edid[7]);
            continue;
        }

        dcn3_dump_edid_blocks("AUX", aux, edid, dcn3_read_edid_block, 0);
    }
    kmutex_unlock(&s_aux_mtx);

    /* 4. On Phoenix DCN 3.1.4, also dump DMCUB status and probe HDMI DDC/I2C EDID. */
    if (s_hw_info.is_phoenix) {
        dcn314_dump_hdmi_edid();
    }
}

/* ------------------------------------------- DCN 3.0 Refresh-Rate Modesetting */

static u32 dp_bw_code_to_khz(u8 bw)
{
    if (bw == 0x06) {
        return 162000u; /* RBR  */
    }

    if (bw == 0x0A) {
        return 270000u; /* HBR  */
    }

    if (bw == 0x14) {
        return 540000u; /* HBR2 */
    }

    if (bw == 0x1E) {
        return 810000u; /* HBR3 */
    }

    return (u32)bw * 27000u;
}

static void dcn3_mode_add(const Dcn3Timing *t)
{
    if (t->h_active == 0 || t->v_active == 0 || t->h_total <= t->h_active ||
        t->v_total <= t->v_active) {
        return;
    }

    if (t->h_total > DCN3_OTG_TOTAL_MASK || t->v_total > DCN3_OTG_TOTAL_MASK) {
        return;
    }

    if (t->h_sync_width == 0 || t->v_sync_width == 0 || t->pclk_khz == 0) {
        return;
    }

    u32 h_blank = t->h_total - t->h_active;
    u32 v_blank = t->v_total - t->v_active;

    if (t->h_front_porch >= h_blank || t->h_sync_width >= h_blank ||
        t->h_front_porch + t->h_sync_width >= h_blank) {
        return;
    }

    if (t->v_front_porch >= v_blank || t->v_sync_width >= v_blank ||
        t->v_front_porch + t->v_sync_width >= v_blank) {
        return;
    }

    if (v_blank - t->v_front_porch < DCN3_MIN_VBLANK_POST_FP) {
        return;
    }

    if (t->hz < 24 || t->hz > 360) {
        return;
    }

    /* Deduplicate modes with identical resolution and Hz (prefer EDID over synthesized). */
    for (int i = 0; i < s_num_modes; i++) {
        if (s_modes[i].h_active == t->h_active && s_modes[i].v_active == t->v_active &&
            s_modes[i].hz == t->hz) {
            if (t->from_edid && !s_modes[i].from_edid) {
                s_modes[i] = *t;
            }

            return;
        }
    }

    if (s_num_modes < DCN3_MAX_MODES) {
        s_modes[s_num_modes++] = *t;
    } else if (!s_modes_overflow_logged) {
        s_modes_overflow_logged = 1;
        kprintf("amdgpu: mode table full (%d modes); ignoring additional EDID modes (e.g. "
                "%ux%u@%u)\n",
                DCN3_MAX_MODES, t->h_active, t->v_active, t->hz);
    }
}

static void dcn3_parse_edid_dtd(const u8 *d)
{
    u32 pclk_khz = ((u32)d[0] | ((u32)d[1] << 8)) * 10u;
    if (pclk_khz == 0) {
        return;
    }

    u32 hact = (u32)d[2] | (((u32)(d[4] >> 4) & 0xFu) << 8);
    u32 hblank = (u32)d[3] | (((u32)(d[4] & 0xFu)) << 8);
    u32 vact = (u32)d[5] | (((u32)(d[7] >> 4) & 0xFu) << 8);
    u32 vblank = (u32)d[6] | (((u32)(d[7] & 0xFu)) << 8);
    u32 hso = (u32)d[8] | (((u32)(d[11] >> 6) & 3u) << 8);
    u32 hsw = (u32)d[9] | (((u32)(d[11] >> 4) & 3u) << 8);
    u32 vso = ((u32)(d[10] >> 4) & 0xFu) | (((u32)(d[11] >> 2) & 3u) << 4);
    u32 vsw = ((u32)(d[10] & 0xFu)) | (((u32)(d[11] & 3u)) << 4);
    u32 htot = hact + hblank;

    u32 vtot = vact + vblank;
    if (!htot || !vtot) {
        return;
    }

    u32 hz = (u32)(((u64)pclk_khz * 1000ull + ((u64)htot * vtot) / 2ull) / ((u64)htot * vtot));
    Dcn3Timing t;
    memset(&t, 0, sizeof t);
    EdidDetailedTiming dtd;
    memcpy(&dtd, d, sizeof dtd);
    t.h_active = hact;
    t.h_total = htot;
    t.h_front_porch = hso;
    t.h_sync_width = hsw;
    t.v_active = vact;
    t.v_total = vtot;
    t.v_front_porch = vso;
    t.v_sync_width = vsw;
    t.pclk_khz = pclk_khz;
    t.hz = hz;
    t.h_sync_positive = (u8)((dtd.flags >> 1) & 1u);
    t.v_sync_positive = (u8)((dtd.flags >> 2) & 1u);
    t.from_edid = 1;
    t.link_ok = (pclk_khz <= s_dp_max_pclk_khz) ? 1 : 0;
    dcn3_mode_add(&t);
}

static void dcn3_parse_displayid(const u8 *blk)
{
    u32 payload_len = blk[2];
    if (payload_len > 121) {
        payload_len = 121;
    }

    u32 off = 5;
    while (off + 3 <= 5 + payload_len) {
        u8 tag = blk[off];

        u8 blen = blk[off + 2];
        if (off + 3 + blen > 127) {
            break;
        }

        if (tag == 0x03 || tag == 0x22) {
            for (u32 e = 0; e + 20 <= blen; e += 20) {
                const u8 *p = blk + off + 3 + e;
                u32 pclk_raw = (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16);
                u32 pclk_khz = (tag == 0x22) ? (pclk_raw + 1u) : ((pclk_raw + 1u) * 10u);
                u32 hact = ((u32)p[4] | ((u32)p[5] << 8)) + 1u;
                u32 hblank = ((u32)p[6] | ((u32)p[7] << 8)) + 1u;
                u32 hso = (((u32)p[8] | ((u32)(p[9] & 0x7Fu) << 8))) + 1u;
                u32 hsw = ((u32)p[10] | ((u32)p[11] << 8)) + 1u;
                u32 vact = ((u32)p[12] | ((u32)p[13] << 8)) + 1u;
                u32 vblank = ((u32)p[14] | ((u32)p[15] << 8)) + 1u;
                u32 vso = (((u32)p[16] | ((u32)(p[17] & 0x7Fu) << 8))) + 1u;
                u32 vsw = ((u32)p[18] | ((u32)p[19] << 8)) + 1u;

                u32 htot = hact + hblank, vtot = vact + vblank;
                if (!htot || !vtot) {
                    continue;
                }

                u32 hz = (u32)(((u64)pclk_khz * 1000ull + ((u64)htot * vtot) / 2ull) /
                               ((u64)htot * vtot));
                Dcn3Timing t;
                memset(&t, 0, sizeof t);
                DisplayIdTimingEntry entry;
                memcpy(&entry, p, sizeof entry);
                t.h_active = hact;
                t.h_total = htot;
                t.h_front_porch = hso;
                t.h_sync_width = hsw;
                t.v_active = vact;
                t.v_total = vtot;
                t.v_front_porch = vso;
                t.v_sync_width = vsw;
                t.pclk_khz = pclk_khz;
                t.hz = hz;
                t.h_sync_positive = (u8)((entry.h_front_porch_high_and_pol >> 7) & 1u);
                t.v_sync_positive = (u8)((entry.v_front_porch_high_and_pol >> 7) & 1u);
                t.from_edid = 1;
                t.link_ok = (pclk_khz <= s_dp_max_pclk_khz) ? 1 : 0;
                dcn3_mode_add(&t);
            }
        }

        off += 3u + blen;
    }
}

static void dcn3_capture_regs(u32 otg, u32 fe, Dcn3SavedRegs *r)
{
    r->valid = 1;
    r->otg = otg;
    r->fe = fe;
    r->dentist = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
    r->otg_cntl = ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg));
    r->vtg_cntl = ip_r32(HWID_DMU, 2, DCN3_VTG_CONTROL(otg));
    r->h_total = ip_r32(HWID_DMU, 2, DCN3_OTG_H_TOTAL(otg));
    r->h_blank = ip_r32(HWID_DMU, 2, DCN3_OTG_H_BLANK(otg));
    r->h_sync_a = ip_r32(HWID_DMU, 2, DCN3_OTG_H_SYNC_A(otg));
    r->h_sync_cntl = ip_r32(HWID_DMU, 2, DCN3_OTG_H_SYNC_A_CNTL(otg));
    r->v_total = ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL(otg));
    r->v_total_min = ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_MIN(otg));
    r->v_total_max = ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_MAX(otg));
    r->v_total_ctrl = ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_CONTROL(otg));
    r->v_blank = ip_r32(HWID_DMU, 2, DCN3_OTG_V_BLANK(otg));
    r->v_sync_a = ip_r32(HWID_DMU, 2, DCN3_OTG_V_SYNC_A(otg));
    r->v_sync_cntl = ip_r32(HWID_DMU, 2, DCN3_OTG_V_SYNC_A_CNTL(otg));
    r->vstartup = ip_r32(HWID_DMU, 2, DCN3_OTG_VSTARTUP_PARAM(otg));
    r->vupdate = ip_r32(HWID_DMU, 2, DCN3_OTG_VUPDATE_PARAM(otg));
    r->vready = ip_r32(HWID_DMU, 2, DCN3_OTG_VREADY_PARAM(otg));
    r->pix_rate_cntl = ip_r32(HWID_DMU, 1, DCN3_OTG_PIXEL_RATE_CNTL(otg));
    r->dto_phase = ip_r32(HWID_DMU, 1, DCN3_DP_DTO_PHASE(otg));
    r->dto_modulo = ip_r32(HWID_DMU, 1, DCN3_DP_DTO_MODULO(otg));
    r->msa1 = ip_r32(HWID_DMU, 2, DCN3_DP_MSA_TIMING1(fe));
    r->msa2 = ip_r32(HWID_DMU, 2, DCN3_DP_MSA_TIMING2(fe));
    r->msa3 = ip_r32(HWID_DMU, 2, DCN3_DP_MSA_TIMING3(fe));
    r->msa4 = ip_r32(HWID_DMU, 2, DCN3_DP_MSA_TIMING4(fe));
    r->vid_timing = ip_r32(HWID_DMU, 2, DCN3_DP_VID_TIMING(fe));
    r->vid_m = ip_r32(HWID_DMU, 2, DCN3_DP_VID_M(fe));
    r->vid_n = ip_r32(HWID_DMU, 2, DCN3_DP_VID_N(fe));
    r->vtotal_lines = (r->v_total & DCN3_OTG_TOTAL_MASK) + 1u;
    r->hz = s_disp_hz;
}

static void dcn3_save_orig_regs(u32 otg, u32 fe)
{
    if (s_orig_regs.valid) {
        return;
    }

    dcn3_capture_regs(otg, fe, &s_orig_regs);
    u32 orig_htot = (s_orig_regs.h_total & DCN3_OTG_TOTAL_MASK) + 1u;
    u32 orig_vtot = s_orig_regs.vtotal_lines;
    u32 orig_hz = 0;

    if ((s_orig_regs.pix_rate_cntl & OTG0_PIXEL_RATE_CNTL__DP_DTO0_ENABLE_MASK) &&
        s_orig_regs.dto_phase >= 10000000u && s_orig_regs.dto_modulo >= 100000000u) {
        orig_hz = dcn3_calc_hz(s_orig_regs.dto_phase / 1000u, orig_htot, orig_vtot);
    }

    if (orig_hz >= 24u && orig_hz <= 360u &&
        (!s_disp_hz || (orig_hz + 3u >= s_disp_hz && s_disp_hz + 3u >= orig_hz))) {
        s_orig_regs.hz = orig_hz;
        s_disp_hz = orig_hz;
    } else {
        s_orig_regs.hz = s_disp_hz ? s_disp_hz : 60u;
    }
}

static int dcn3_find_hdmi_link(u32 otg, u32 dig_shift, u32 *be_out, u32 *fe_out, u32 *hpd_out,
                               u32 *mode_out)
{
    u32 dig_count = dig_shift ? DCN314_DIG_COUNT : DCN3_NUM_PIPES;

    for (u32 i = 0u; i < dig_count; i++) {
        u32 be_en = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_EN_CNTL(i, dig_shift));

        if (!(be_en & DIG0_DIG_BE_EN_CNTL__DIG_ENABLE_MASK)) {
            continue;
        }

        u32 be = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(i, dig_shift));
        u32 mode = (be >> DIG0_DIG_BE_CNTL__DIG_MODE__SHIFT) & DCN3_DIG_MODE_MASK;

        if (mode != DIG_BE_TMDS_DVI_MODE && mode != DIG_BE_TMDS_HDMI_MODE) {
            continue;
        }

        u32 fe_mask = (be >> DIG0_DIG_BE_CNTL__DIG_FE_SOURCE_SELECT__SHIFT) & DCN3_DIG_FE_SEL_MASK;

        for (u32 fe_index = 0u; fe_index < dig_count; fe_index++) {
            if (!(fe_mask & (1u << fe_index))) {
                continue;
            }

            u32 fe_control = ip_r32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(fe_index));

            if ((fe_control & DIG0_DIG_FE_CNTL__DIG_SOURCE_SELECT_MASK) == otg) {
                if (be_out) {
                    *be_out = i;
                }

                if (fe_out) {
                    *fe_out = fe_index;
                }

                if (hpd_out) {
                    *hpd_out = (be >> DIG0_DIG_BE_CNTL__DIG_HPD_SELECT__SHIFT) &
                               DIG0_DIG_BE_CNTL__DIG_HPD_SELECT_MASK;
                }

                if (mode_out) {
                    *mode_out = mode;
                }

                return 1;
            }
        }
    }

    return 0;
}

static u32 dcn3_measured_pclk_100hz(u32 otg, u32 *h_total_out, u32 *v_total_out, u32 *hz_out)
{
    u32 h_total = (ip_r32(HWID_DMU, 2, DCN3_OTG_H_TOTAL(otg)) & DCN3_OTG_TOTAL_MASK) + 1u;
    u32 v_total = (ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL(otg)) & DCN3_OTG_TOTAL_MASK) + 1u;
    u64 pixels = (u64)h_total * (u64)v_total;
    u32 hz = s_disp_hz ? s_disp_hz : DISP_DEFAULT_HZ;

    if (h_total_out) {
        *h_total_out = h_total;
    }

    if (v_total_out) {
        *v_total_out = v_total;
    }

    if (hz_out) {
        *hz_out = hz;
    }

    if (s_disp_frame_us >= DISP_FRAME_US_MIN && s_disp_frame_us <= DISP_FRAME_US_MAX) {
        return (u32)((pixels * 10000ull + s_disp_frame_us / 2ull) / s_disp_frame_us);
    }

    return (u32)((pixels * (u64)hz + 50ull) / 100ull);
}

static void dcn3_parse_edid_descriptors(const u8 base_bytes[DC_EDID_BLOCK_SIZE])
{
    EdidBaseBlock base;
    memcpy(&base, base_bytes, sizeof base);

    for (u32 descriptor_index = 0u; descriptor_index < EDID_DESCRIPTOR_COUNT; descriptor_index++) {
        const EdidDescriptor *descriptor = &base.descriptors[descriptor_index];

        if (descriptor->pixel_clock_low == 0u && descriptor->pixel_clock_high == 0u) {
            if (descriptor->tag == EDID_DESCRIPTOR_TAG_NAME) {
                dcn3_extract_edid_name(descriptor, s_mon_name, sizeof s_mon_name);
            } else if (descriptor->tag == EDID_DESCRIPTOR_TAG_RANGE) {
                EdidRangeLimits range;
                memcpy(&range, descriptor->data, sizeof range);

                u32 vmin_offset = (descriptor->flags & EDID_RANGE_VMIN_OFFSET_BIT)
                                      ? EDID_RANGE_EXTENDED_OFFSET
                                      : 0u;
                u32 vmax_offset = (descriptor->flags & EDID_RANGE_VMAX_OFFSET_BIT)
                                      ? EDID_RANGE_EXTENDED_OFFSET
                                      : 0u;
                u32 hmax_offset = (descriptor->flags & EDID_RANGE_HMAX_OFFSET_BIT)
                                      ? EDID_RANGE_EXTENDED_OFFSET
                                      : 0u;

                s_mon_vmin = (u32)range.v_min_hz + vmin_offset;
                s_mon_vmax = (u32)range.v_max_hz + vmax_offset;

                if (range.h_max_khz != 0u) {
                    s_mon_hmax_khz = (u32)range.h_max_khz + hmax_offset;
                } else {
                    s_mon_hmax_khz = 0u;
                }

                if (range.max_pclk_10mhz != 0u &&
                    range.max_pclk_10mhz != EDID_RANGE_PCLK_UNSPECIFIED) {
                    s_mon_max_pclk_mhz = (u32)range.max_pclk_10mhz * EDID_RANGE_PCLK_STEP_MHZ;
                } else {
                    s_mon_max_pclk_mhz = 0u;
                }
            }
        } else {
            dcn3_parse_edid_dtd((const u8 *)descriptor);
        }
    }
}

static void dcn3_parse_edid_extension(const u8 extension[DC_EDID_BLOCK_SIZE], int parse_hdmi_cta)
{
    CtaExtensionHeader header;
    memcpy(&header, extension, sizeof header);

    if (header.tag == CTA_EXT_TAG) {
        if (parse_hdmi_cta) {
            u32 hf_tmds_khz = 0u;
            int hf_scdc = 0;

            if (amdgpu_hdmi_parse_cta_hf_vsdb(extension, &hf_tmds_khz, &hf_scdc) && hf_scdc &&
                hf_tmds_khz > s_dp_max_pclk_khz) {
                s_dp_max_pclk_khz = (hf_tmds_khz <= HDMI_20_TMDS_MAX_PCLK_KHZ)
                                        ? hf_tmds_khz
                                        : HDMI_20_TMDS_MAX_PCLK_KHZ;

                for (int mode_index = 0; mode_index < s_num_modes; mode_index++) {
                    s_modes[mode_index].link_ok =
                        (s_modes[mode_index].pclk_khz <= s_dp_max_pclk_khz) ? 1u : 0u;
                }
            }

            Dcn3Timing cta_modes[CTA_MODES_BATCH_MAX];
            int cta_count = amdgpu_hdmi_parse_cta_vics(extension, cta_modes, CTA_MODES_BATCH_MAX,
                                                       &s_hdmi_has_audio);

            for (int mode_index = 0; mode_index < cta_count; mode_index++) {
                cta_modes[mode_index].link_ok =
                    (cta_modes[mode_index].pclk_khz <= s_dp_max_pclk_khz) ? 1u : 0u;
                dcn3_mode_add(&cta_modes[mode_index]);
            }
        }

        dcn3_walk_cta_dtds(extension, header.dtd_offset, dcn3_parse_edid_dtd);
    } else if (header.tag == EDID_DISPLAYID_TAG) {
        dcn3_parse_displayid(extension);
    }
}

static void dcn3_parse_edid_extensions(u32 channel, const u8 base_bytes[DC_EDID_BLOCK_SIZE],
                                       EdidBlockReader read_block, int parse_hdmi_cta)
{
    EdidBaseBlock base;
    memcpy(&base, base_bytes, sizeof base);

    u8 extension_count = base.extension_count;

    for (u32 block_index = 1u;
         block_index <= extension_count && block_index <= EDID_MAX_EXTENSION_BLOCKS;
         block_index++) {
        u8 extension[DC_EDID_BLOCK_SIZE];

        if (read_block(channel, block_index, extension)) {
            dcn3_parse_edid_extension(extension, parse_hdmi_cta);
        }
    }
}

static void dcn3_choose_hdmi_preferred_mode(void)
{
    /* Prefer EDID Base DTD #0 (monitor Preferred Timing Mode) when it fits the active HDMI link
       limit at >= 50 Hz; otherwise pick the highest-resolution >= 50 Hz mode (falling back to any
       link_ok mode). */
    if (s_num_modes > 0 && s_modes[0].link_ok && s_modes[0].hz >= DISP_PREFERRED_MIN_HZ) {
        s_hdmi_edid_width = s_modes[0].h_active;
        s_hdmi_edid_height = s_modes[0].v_active;
        s_hdmi_edid_hz = s_modes[0].hz;
        return;
    }

    u64 best_area = 0ull;
    u32 best_hz = 0u;

    for (int i = 0; i < s_num_modes; i++) {
        if (!s_modes[i].link_ok) {
            continue;
        }

        u64 area = (u64)s_modes[i].h_active * (u64)s_modes[i].v_active;
        int is_high_hz = (s_modes[i].hz >= DISP_PREFERRED_MIN_HZ);
        int best_high_hz = (best_hz >= DISP_PREFERRED_MIN_HZ);
        int prefer = 0;

        if (is_high_hz && !best_high_hz) {
            prefer = 1;
        } else if (is_high_hz == best_high_hz) {
            if (area > best_area) {
                prefer = 1;
            } else if (area == best_area && s_modes[i].hz == DISP_DEFAULT_HZ &&
                       best_hz != DISP_DEFAULT_HZ) {
                prefer = 1;
            }
        }

        if (prefer) {
            best_area = area;
            best_hz = s_modes[i].hz;
            s_hdmi_edid_width = s_modes[i].h_active;
            s_hdmi_edid_height = s_modes[i].v_active;
            s_hdmi_edid_hz = s_modes[i].hz;
        }
    }
}

static void dcn3_discover_hdmi_modes_locked(void)
{
    u32 dig_shift = dcn3_dig_shift();
    u32 otg = s_disp_otg;
    u32 be_found = 0u;
    u32 fe_found = 0u;
    u32 hpd_hint = DCN3_HPD_NONE;

    if (!dcn3_find_hdmi_link(otg, dig_shift, &be_found, &fe_found, &hpd_hint, NULL)) {
        return;
    }

    u32 h_total = 0u;
    u32 v_total = 0u;
    u32 raw_hz = s_disp_hz;

    for (int attempt = 0; attempt < 2 && raw_hz == 0u; attempt++) {
        u64 retry_frame_us = 0ull;
        raw_hz = dcn3_measure_hz_ex(otg, &retry_frame_us);

        if (raw_hz != 0u) {
            s_disp_hz = raw_hz;
            s_disp_boot_hz = raw_hz;
            s_disp_frame_us = retry_frame_us;
        }
    }

    u32 hz = raw_hz ? raw_hz : DISP_DEFAULT_HZ;
    u32 measured_100hz = dcn3_measured_pclk_100hz(otg, &h_total, &v_total, NULL);
    u32 exact_pclk_khz =
        amdgpu_hdmi_exact_pclk_100hz(s_native_w, s_native_h, hz, measured_100hz, 0u) / 10u;

    s_hdmi_active = 1;
    s_hdmi_be = be_found;
    s_hdmi_fe = fe_found;
    s_hdmi_hpd = (hpd_hint < DCN3_HPD_MAX) ? hpd_hint : 0u;
    s_hdmi_current_pclk_khz = exact_pclk_khz;
    s_dp_max_pclk_khz = HDMI_14_TMDS_MAX_PCLK_KHZ;

    u8 edid[DC_EDID_BLOCK_SIZE];
    u32 ddc_line = 0u;

    if (!dcn314_hdmi_probe_ddc(s_hdmi_hpd, edid, &ddc_line)) {
        if (raw_hz != 0u) {
            (void)dcn314_hdmi_save_baseline(s_disp_pipe, otg, s_hdmi_be, s_hdmi_fe, s_native_w,
                                            s_native_h, s_disp_pitch, raw_hz, exact_pclk_khz,
                                            s_disp_buf_mc[0]);
        }

        kprintf("amdgpu: DCN 3.1.4 HDMI DDC probe found no EDID (be=%u fe=%u hpd=%u)\n", s_hdmi_be,
                s_hdmi_fe, s_hdmi_hpd);
        return;
    }

    s_num_modes = 0;
    s_modes_overflow_logged = 0;
    dcn3_parse_edid_descriptors(edid);
    dcn3_parse_edid_extensions(ddc_line, edid, dcn314_i2c_read_edid_block, 1);

    /* Match active UEFI OTG totals and real measured Hz (including 0 on measurement failure)
     * against parsed EDID modes so identical-total modes (1080p60/120, 4K30/60) never collide. */
    const Dcn3Timing *boot_mode =
        amdgpu_hdmi_match_mode_by_totals(s_modes, s_num_modes, h_total, v_total, raw_hz);

    if (boot_mode) {
        exact_pclk_khz = boot_mode->pclk_khz;
        hz = boot_mode->hz;
        s_disp_hz = hz;
        s_disp_boot_hz = hz;
        s_disp_frame_us = hz ? (1000000ull / (u64)hz) : s_disp_frame_us;
        s_hdmi_current_pclk_khz = exact_pclk_khz;
    } else if (raw_hz == 0u) {
        kprintf("amdgpu: DCN 3.1.4 HDMI boot refresh unknown and totals %ux%u ambiguous; hardware "
                "modesets disabled\n",
                h_total, v_total);
        dcn3_choose_hdmi_preferred_mode();
        return;
    }

    (void)dcn314_hdmi_save_baseline(s_disp_pipe, otg, s_hdmi_be, s_hdmi_fe, s_native_w, s_native_h,
                                    s_disp_pitch, hz, exact_pclk_khz, s_disp_buf_mc[0]);
    dcn314_hdmi_set_ddc_line(ddc_line);
    dcn3_choose_hdmi_preferred_mode();

    kprintf("amdgpu: DCN 3.1.4 HDMI DDC%u EDID \"%s\": %d mode(s), audio=%d, best=%ux%u @ %u Hz\n",
            ddc_line, s_mon_name[0] ? s_mon_name : "HDMI Monitor", s_num_modes, s_hdmi_has_audio,
            s_hdmi_edid_width, s_hdmi_edid_height, s_hdmi_edid_hz);
}

static void dcn3_discover_modes(void)
{
    if (s_modes_probed || !s_disp_active) {
        return;
    }

    if (!s_hw_info.is_navi21 && !s_hw_info.is_phoenix) {
        s_modes_probed = 1;
        return;
    }

    kmutex_lock(&s_aux_mtx);

    if (s_modes_probed || !s_disp_active) {
        kmutex_unlock(&s_aux_mtx);
        return;
    }

    if (s_hw_info.is_phoenix) {
        dcn3_discover_hdmi_modes_locked();
        s_modes_probed = 1;
        kmutex_unlock(&s_aux_mtx);
        return;
    }

    s_num_modes = 0;

    u32 otg = s_disp_otg;
    int fe_found = -1;
    for (u32 i = 0; i < DCN3_NUM_PIPES; i++) {
        u32 fe = ip_r32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(i));

        u32 vs = ip_r32(HWID_DMU, 2, DCN3_DP_VID_STREAM_CNTL(i));
        if ((fe & DIG0_DIG_FE_CNTL__DIG_SYMCLK_FE_ON_MASK) &&
            (fe & DIG0_DIG_FE_CNTL__DIG_SOURCE_SELECT_MASK) == otg &&
            (vs & DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_ENABLE_MASK)) {
            fe_found = (int)i;
            break;
        }
    }

    if (fe_found < 0) {
        goto out_done;
    }

    s_dp_fe = (u32)fe_found;
    dcn3_save_orig_regs(otg, s_dp_fe);

    /* Find matching DIG_BE and HPD/AUX channel. */
    u32 hpd_hint = 0xFFu;
    u32 sh = dcn3_dig_shift();
    for (u32 i = 0; i < DCN3_NUM_PIPES; i++) {
        u32 be_en = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_EN_CNTL(i, sh));

        u32 be = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(i, sh));
        if ((be_en & DIG0_DIG_BE_EN_CNTL__DIG_ENABLE_MASK) &&
            (((be >> DIG0_DIG_BE_CNTL__DIG_MODE__SHIFT) & 7u) == DIG_BE_DP_SST_MODE) &&
            (((be >> DIG0_DIG_BE_CNTL__DIG_FE_SOURCE_SELECT__SHIFT) & 0x7Fu) & (1u << s_dp_fe))) {
            hpd_hint = (be >> DIG0_DIG_BE_CNTL__DIG_HPD_SELECT__SHIFT) & 7u;
            break;
        }
    }

    u8 dpcd[16], cfg[4];
    int aux_found = -1;

    if (hpd_hint < DCN3_NUM_PIPES && dcn3_dpcd_read(hpd_hint, DPCD_REG_REV, dpcd, 16)) {
        aux_found = (int)hpd_hint;
    }

    if (aux_found < 0) {
        for (u32 a = 0; a < DCN3_NUM_PIPES; a++) {
            if (dcn3_dpcd_read(a, DPCD_REG_REV, dpcd, 16)) {
                aux_found = (int)a;
                break;
            }
        }
    }

    if (aux_found < 0) {
        goto out_done;
    }

    s_dp_aux = (u32)aux_found;

    memset(cfg, 0, sizeof cfg);

    if (!dcn3_dpcd_read(s_dp_aux, DPCD_REG_LINK_BW_SET, cfg, 4)) {
        goto out_done;
    }

    s_dp_link_rate_khz = dp_bw_code_to_khz(cfg[0]);
    s_dp_lanes = cfg[1] & 0x1Fu;

    s_dispclk_hz = ip_r32(HWID_DMU, 1, DCN3_DP_DTO_MODULO(otg));
    if (!s_dp_link_rate_khz || !s_dp_lanes || s_dispclk_hz < 100000000u) {
        goto out_done;
    }

    /* Max safe 24-bpp RGB single-pipe pixel clock (non-ODM DIO steer FIFO stays
       overflow-free up to ~1.05x SYMCLK = ~567 MHz on HBR2x4, and <= DPREFCLK - 5 MHz). */
    u32 link_max_khz = (u32)(((u64)s_dp_lanes * (u64)s_dp_link_rate_khz * 98ull) / 300ull);
    u32 sym_max_khz = (u32)(((u64)s_dp_link_rate_khz * 105ull) / 100ull);
    u32 clk_max_khz = (s_dispclk_hz / 1000u) - 5000u;

    s_dp_max_pclk_khz = link_max_khz;
    if (sym_max_khz < s_dp_max_pclk_khz) {
        s_dp_max_pclk_khz = sym_max_khz;
    }

    if (clk_max_khz < s_dp_max_pclk_khz) {
        s_dp_max_pclk_khz = clk_max_khz;
    }

    /* Parse EDID base + extension blocks for exact monitor timings. */
    u8 edid[DC_EDID_BLOCK_SIZE];

    if (dcn3_read_edid_block(s_dp_aux, 0, edid) && edid[0] == 0x00 && edid[1] == 0xFF &&
        edid[7] == 0x00) {
        dcn3_parse_edid_descriptors(edid);
        dcn3_parse_edid_extensions(s_dp_aux, edid, dcn3_read_edid_block, 0);
    }

    /* Synthesize intermediate native-res refresh rates (75 / 100 / 120 Hz) if monitor
       supports >= target Hz (per EDID higher DTD or range limits) and it fits active DP link
       AND stays within the monitor's declared max pixel clock and max H-frequency! */
    const Dcn3Timing *tmpl = NULL;
    u32 max_edid_hz = s_mon_vmax;
    for (int i = 0; i < s_num_modes; i++) {
        if (s_modes[i].h_active == s_native_w && s_modes[i].v_active == s_native_h) {
            if (s_modes[i].hz > max_edid_hz) {
                max_edid_hz = s_modes[i].hz;
            }

            if (!tmpl || (s_modes[i].link_ok && s_modes[i].hz > tmpl->hz)) {
                tmpl = &s_modes[i];
            }
        }
    }

    if (tmpl && max_edid_hz >= 75u) {
        static const u32 k_synth_hz[] = {75u, 100u, 120u};
        for (int k = 0; k < 3; k++) {
            u32 target = k_synth_hz[k];
            if (target > max_edid_hz) {
                continue;
            }

            /* Reuse the monitor's exact native H timing, sync widths, and polarities
               (e.g. LG Ultrawide uses 3616 / +48,32 / +3,10 across 60/100/144/160 Hz). */
            Dcn3Timing t = *tmpl;

            u32 vb = tmpl->v_total - tmpl->v_active;
            if (vb < 40u) {
                vb = 40u;
            }

            t.v_total = t.v_active + vb;
            t.pclk_khz = (u32)(((u64)t.h_total * (u64)t.v_total * (u64)target + 500ull) / 1000ull);
            u32 hfreq_khz = (u32)(((u64)t.pclk_khz + (u64)t.h_total - 1ull) / (u64)t.h_total);

            if (s_mon_max_pclk_mhz && t.pclk_khz > s_mon_max_pclk_mhz * 1000u) {
                continue;
            }

            if (s_mon_hmax_khz && hfreq_khz > s_mon_hmax_khz) {
                continue;
            }

            t.hz = target;
            t.from_edid = 0;

            t.link_ok = (t.pclk_khz <= s_dp_max_pclk_khz) ? 1 : 0;
            if (t.link_ok) {
                dcn3_mode_add(&t);
            }
        }
    }

    /* Sort native modes ascending by Hz. */
    for (int i = 0; i < s_num_modes; i++) {
        for (int j = i + 1; j < s_num_modes; j++) {
            if (s_modes[j].hz < s_modes[i].hz) {
                Dcn3Timing tmp = s_modes[i];
                s_modes[i] = s_modes[j];
                s_modes[j] = tmp;
            }
        }
    }
out_done:
    s_modes_probed = 1;
    kmutex_unlock(&s_aux_mtx);
}

/* ------------------------------------------- DCN 3.0 / 3.1.4 HDMI Audio
 * Derived from MIT-licensed Linux drivers/gpu/drm/amd/display/dc/
 * (dce_audio.c, dcn30_afmt.c, dcn31_afmt.c, dcn10_stream_encoder.c,
 * dcn10_link_encoder.c, dcn30_dio_stream_encoder.c, dcn314_dio_stream_encoder.c,
 * dcn_3_0_0_offset.h, dcn_3_1_4_{offset,sh_mask}.h).
 * Configures HDMI Data Islands / ACR / AFMT / Azalia / DCCG audio DTO and
 * switches UEFI TMDS-DVI mode (2) to TMDS-HDMI mode (3) when active; never
 * modifies video timing, OTG, PLLs, or link training. */

static u32 dcn3_az_read(u32 az, u32 idx)
{
    ip_w32(HWID_DMU, 2, DCN3_AZ_ENDPOINT_INDEX(az),
           idx & AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX__AZALIA_ENDPOINT_REG_INDEX_MASK);
    return ip_r32(HWID_DMU, 2, DCN3_AZ_ENDPOINT_DATA(az));
}

static void dcn3_az_write(u32 az, u32 idx, u32 val)
{
    ip_w32(HWID_DMU, 2, DCN3_AZ_ENDPOINT_INDEX(az),
           idx & AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX__AZALIA_ENDPOINT_REG_INDEX_MASK);
    ip_w32(HWID_DMU, 2, DCN3_AZ_ENDPOINT_DATA(az), val);
}

static u32 dcn3_resolve_audio_pclk_100hz(u32 otg, u32 *hz_out)
{
    u32 h_total = 0u;
    u32 v_total = 0u;
    u32 hz = DISP_DEFAULT_HZ;
    u32 measured_pclk_100hz = dcn3_measured_pclk_100hz(otg, &h_total, &v_total, &hz);
    u32 known_edid_pclk_khz = s_hdmi_current_pclk_khz;

    if (known_edid_pclk_khz == 0u) {
        const Dcn3Timing *total_match =
            amdgpu_hdmi_match_mode_by_totals(s_modes, s_num_modes, h_total, v_total, hz);

        if (total_match) {
            known_edid_pclk_khz = total_match->pclk_khz;
        }
    }

    if (known_edid_pclk_khz == 0u) {
        for (int i = 0; i < s_num_modes; i++) {
            if (s_modes[i].h_active == s_native_w && s_modes[i].v_active == s_native_h &&
                hz_within_tolerance(hz, s_modes[i].hz, DISP_AUDIO_HZ_TOLERANCE)) {
                known_edid_pclk_khz = s_modes[i].pclk_khz;
                break;
            }
        }
    }

    if (hz_out) {
        *hz_out = hz;
    }

    return amdgpu_hdmi_exact_pclk_100hz(s_native_w, s_native_h, hz, measured_pclk_100hz,
                                        known_edid_pclk_khz);
}

static int dcn3_hdmi_audio_init(void)
{
    const AmdDiscIp *dmu = amdgpu_find_ip(HWID_DMU, 0);
    if (!s_disp_active || !dmu || dmu->major != 3u || (dmu->minor != 0u && dmu->minor != 1u)) {
        return 0;
    }

    u32 sh = (dmu->minor >= 1u) ? 1u : 0u;
    u32 otg = s_disp_otg;
    u32 be = 0u;
    u32 fe = 0u;
    u32 be_mode = 0u;

    if (!dcn3_find_hdmi_link(otg, sh, &be, &fe, NULL, &be_mode)) {
        return 0;
    }

    u32 az = fe; /* AZF0ENDPOINT{fe} maps to HDA codec pin 0x03 + 2*fe */
    u32 hz = DISP_DEFAULT_HZ;
    u32 pclk_100hz = dcn3_resolve_audio_pclk_100hz(otg, &hz);
    u32 pclk_khz = (pclk_100hz + 5u) / 10u;

    if (pclk_khz < HDMI_MIN_PCLK_KHZ || pclk_khz > HDMI_20_TMDS_MAX_PCLK_KHZ) {
        return 0;
    }

    u32 pre_hdmi = ip_r32(HWID_DMU, 2, DCN3_HDMI_CONTROL(fe, sh));
    u32 pre_afmt = ip_r32(HWID_DMU, 2, DCN3_AFMT_AUDIO_PKT_CTL(fe));
    u32 pre_azhp = dcn3_az_read(az, DCN3_AZ_IX_HOT_PLUG_CONTROL);

    /* 1. Program DCCG Azalia wall-clock DTO0 (source select MUST precede module/phase). */
    u32 dto_src = ip_r32(HWID_DMU, 1, DCN3_DCCG_AUDIO_DTO_SOURCE);
    dto_src = (dto_src & ~0x77u) |
              (otg & DCCG_AUDIO_DTO_SOURCE__DCCG_AUDIO_DTO0_SOURCE_SEL_MASK); /* DTO0_SOURCE_SEL =
                                                                                 otg, DTO_SEL = 0 */
    ip_w32(HWID_DMU, 1, DCN3_DCCG_AUDIO_DTO_SOURCE, dto_src);
    ip_w32(HWID_DMU, 1, DCN3_DCCG_AUDIO_DTO0_MODULE, pclk_100hz);
    ip_w32(HWID_DMU, 1, DCN3_DCCG_AUDIO_DTO0_PHASE, 240000u); /* 24 MHz in 100 Hz units */

    /* 2. Power on AFMT memory (DCN 3.1.4) and enable AFMT audio clock. */
    u32 pwr = ip_r32(HWID_DMU, 2, DCN3_AFMT_MEM_PWR(fe));
    pwr = (pwr & ~AFMT0_AFMT_MEM_PWR__AFMT_MEM_PWR_FORCE_MASK) |
          AFMT0_AFMT_MEM_PWR__AFMT_MEM_PWR_DIS_MASK; /* AFMT_MEM_PWR_DIS = 1, AFMT_MEM_PWR_FORCE = 0
                                                      */
    ip_w32(HWID_DMU, 2, DCN3_AFMT_MEM_PWR(fe), pwr);

    u32 actl = ip_r32(HWID_DMU, 2, DCN3_AFMT_CNTL(fe, sh));
    ip_w32(HWID_DMU, 2, DCN3_AFMT_CNTL(fe, sh),
           actl | DIG0_AFMT_CNTL__AFMT_AUDIO_CLOCK_EN_MASK); /* AFMT_AUDIO_CLOCK_EN = 1 */

    /* 3. Configure HDMI packet engine, VBI/GC, ACR (32/44.1/48 kHz), and Audio InfoFrame
     *    before enabling HDMI framing on DIG_BE_CNTL. */
    u32 hctl = pre_hdmi;
    /* Keep existing scramble / clock-rate / deep-color bits from UEFI GOP intact. */
    hctl |= DIG0_HDMI_CONTROL__HDMI_KEEPOUT_MODE_MASK |
            DIG0_HDMI_CONTROL__HDMI_NO_EXTRA_NULL_PACKET_FILLED_MASK |
            DIG0_HDMI_CONTROL__HDMI_PACKET_GEN_VERSION_MASK; /* KEEPOUT_MODE | NO_EXTRA_NULL |
                                                                PKT_GEN_VER=1 */
    ip_w32(HWID_DMU, 2, DCN3_HDMI_CONTROL(fe, sh), hctl);

    u32 vbi = ip_r32(HWID_DMU, 2, DCN3_HDMI_VBI_PKT_CTL(fe, sh));
    vbi = (vbi & ~DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_ACP_SEND_MASK) |
          DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_NULL_SEND_MASK |
          DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_GC_SEND_MASK |
          DIG0_HDMI_VBI_PACKET_CONTROL__HDMI_GC_CONT_MASK; /* NULL|GC_SEND|GC_CONT, !ACP */
    ip_w32(HWID_DMU, 2, DCN3_HDMI_VBI_PKT_CTL(fe, sh), vbi);

    u32 gc = ip_r32(HWID_DMU, 2, DCN3_HDMI_GC(fe, sh));
    ip_w32(HWID_DMU, 2, DCN3_HDMI_GC(fe, sh),
           gc & ~DIG0_HDMI_GC__HDMI_GC_AVMUTE_MASK); /* HDMI_GC_AVMUTE = 0 */

    u32 hap = ip_r32(HWID_DMU, 2, DCN3_HDMI_AUDIO_PKT_CTL(fe, sh));
    hap = (hap & ~DIG0_HDMI_AUDIO_PACKET_CONTROL__HDMI_AUDIO_DELAY_EN_MASK) |
          (1u << DIG0_HDMI_AUDIO_PACKET_CONTROL__HDMI_AUDIO_DELAY_EN__SHIFT); /* HDMI_AUDIO_DELAY_EN
                                                                                 = 1 */
    ip_w32(HWID_DMU, 2, DCN3_HDMI_AUDIO_PKT_CTL(fe, sh), hap);

    u32 acr = ip_r32(HWID_DMU, 2, DCN3_HDMI_ACR_PKT_CTL(fe, sh));
    acr = (acr & ~(DIG0_HDMI_ACR_PACKET_CONTROL__HDMI_ACR_SOURCE_MASK |
                   DIG0_HDMI_ACR_PACKET_CONTROL__HDMI_ACR_AUDIO_PRIORITY_MASK)) |
          DIG0_HDMI_ACR_PACKET_CONTROL__HDMI_ACR_AUTO_SEND_MASK; /* AUTO_SEND=1, SOURCE=0(HW),
                                                                    PRIO=0 */
    ip_w32(HWID_DMU, 2, DCN3_HDMI_ACR_PKT_CTL(fe, sh), acr);

    u32 cts48 = (pclk_khz & DIG0_HDMI_ACR_48_1__HDMI_ACR_N_48_MASK)
                << DIG0_HDMI_ACR_48_0__HDMI_ACR_CTS_48__SHIFT;
    u32 cts44 =
        ((u32)(((u64)pclk_khz * 10ull + 4ull) / 9ull) & DIG0_HDMI_ACR_48_1__HDMI_ACR_N_48_MASK)
        << DIG0_HDMI_ACR_48_0__HDMI_ACR_CTS_48__SHIFT;
    ip_w32(HWID_DMU, 2, DCN3_HDMI_ACR_32_0(fe, sh), cts48);
    ip_w32(HWID_DMU, 2, DCN3_HDMI_ACR_32_1(fe, sh), 4096u);
    ip_w32(HWID_DMU, 2, DCN3_HDMI_ACR_44_0(fe, sh), cts44);
    ip_w32(HWID_DMU, 2, DCN3_HDMI_ACR_44_1(fe, sh), 6272u);
    ip_w32(HWID_DMU, 2, DCN3_HDMI_ACR_48_0(fe, sh), cts48);
    ip_w32(HWID_DMU, 2, DCN3_HDMI_ACR_48_1(fe, sh), 6144u);

    u32 if0 = ip_r32(HWID_DMU, 2, DCN3_HDMI_INFOFRAME_CTL0(fe, sh));
    ip_w32(HWID_DMU, 2, DCN3_HDMI_INFOFRAME_CTL0(fe, sh),
           if0 | DIG0_HDMI_INFOFRAME_CONTROL0__HDMI_AUDIO_INFO_SEND_MASK |
               DIG0_HDMI_INFOFRAME_CONTROL0__HDMI_AUDIO_INFO_CONT_MASK); /* SEND|CONT */
    u32 if1 = ip_r32(HWID_DMU, 2, DCN3_HDMI_INFOFRAME_CTL1(fe, sh));
    ip_w32(HWID_DMU, 2, DCN3_HDMI_INFOFRAME_CTL1(fe, sh),
           (if1 & ~DIG0_HDMI_INFOFRAME_CONTROL1__HDMI_AUDIO_INFO_LINE_MASK) |
               (2u << DIG0_HDMI_INFOFRAME_CONTROL1__HDMI_AUDIO_INFO_LINE__SHIFT)); /* LINE=2 */

    /* 4. Wire AFMT{fe} to Azalia endpoint `az` and set stereo IEC60958 channel status. */
    ip_w32(HWID_DMU, 2, DCN3_AFMT_AUDIO_SRC_CTL(fe),
           az & AFMT0_AFMT_AUDIO_SRC_CONTROL__AFMT_AUDIO_SRC_SELECT_MASK);

    u32 ap2 = ip_r32(HWID_DMU, 2, DCN3_AFMT_AUDIO_PKT_CTL2(fe));
    ap2 &= ~(AFMT0_AFMT_AUDIO_PACKET_CONTROL2__AFMT_AUDIO_LAYOUT_OVRD_MASK |
             AFMT0_AFMT_AUDIO_PACKET_CONTROL2__AFMT_60958_OSF_OVRD_MASK |
             AFMT0_AFMT_AUDIO_PACKET_CONTROL2__AFMT_AUDIO_CHANNEL_ENABLE_MASK); /* LAYOUT_OVRD=0,
                                                                                   OSF_OVRD=0 */
    ap2 |=
        (0x03u
         << AFMT0_AFMT_AUDIO_PACKET_CONTROL2__AFMT_AUDIO_CHANNEL_ENABLE__SHIFT); /* AFMT_AUDIO_CHANNEL_ENABLE
                                                                                    = FL | FR */
    ip_w32(HWID_DMU, 2, DCN3_AFMT_AUDIO_PKT_CTL2(fe), ap2);

    u32 cs0 = ip_r32(HWID_DMU, 2, DCN3_AFMT_60958_0(fe));
    cs0 = (cs0 & ~(AFMT0_AFMT_60958_0__AFMT_60958_CS_CHANNEL_NUMBER_L_MASK |
                   AFMT0_AFMT_60958_0__AFMT_60958_CS_CLOCK_ACCURACY_MASK)) |
          (1u << AFMT0_AFMT_60958_0__AFMT_60958_CS_CHANNEL_NUMBER_L__SHIFT); /* CH_L=1, CLK_ACC=0 */
    ip_w32(HWID_DMU, 2, DCN3_AFMT_60958_0(fe), cs0);

    u32 cs1 = ip_r32(HWID_DMU, 2, DCN3_AFMT_60958_1(fe));
    cs1 = (cs1 & ~AFMT0_AFMT_60958_1__AFMT_60958_CS_CHANNEL_NUMBER_R_MASK) |
          (2u << AFMT0_AFMT_60958_1__AFMT_60958_CS_CHANNEL_NUMBER_R__SHIFT); /* CH_R=2 */
    ip_w32(HWID_DMU, 2, DCN3_AFMT_60958_1(fe), cs1);

    u32 cs2 = ip_r32(HWID_DMU, 2, DCN3_AFMT_60958_2(fe));
    cs2 = (cs2 & ~0x00FFFFFFu) | 3u |
          (4u << AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_3__SHIFT) |
          (5u << AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_4__SHIFT) |
          (6u << AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_5__SHIFT) |
          (7u << AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_6__SHIFT) |
          (8u << AFMT0_AFMT_60958_2__AFMT_60958_CS_CHANNEL_NUMBER_7__SHIFT);
    ip_w32(HWID_DMU, 2, DCN3_AFMT_60958_2(fe), cs2);

    /* 4b. On Phoenix (DCN 3.1.4), program CTA-861 AVI InfoFrame on VPG generic slot 0 before
     *     enabling HDMI framing. */
    if (s_hw_info.is_phoenix &&
        !dcn3_hdmi_program_avi_infoframe(fe, sh, s_native_w, s_native_h, hz)) {
        kprintf("amdgpu: DCN 3.1.4 HDMI audio init: AVI InfoFrame update timed out\n");
    }

    /* 5. Switch TMDS-DVI (2) to TMDS-HDMI (3) now that packets are configured, then unmute AFMT. */
    if (be_mode == DIG_BE_TMDS_DVI_MODE) {
        u32 be_ctl = ip_r32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(be, sh));
        be_ctl = (be_ctl & ~(7u << DIG0_DIG_BE_CNTL__DIG_MODE__SHIFT)) |
                 (DIG_BE_TMDS_HDMI_MODE << DIG0_DIG_BE_CNTL__DIG_MODE__SHIFT);
        ip_w32(HWID_DMU, 2, DCN3_DIG_BE_CNTL(be, sh), be_ctl);
    }

    u32 ap1 = ip_r32(HWID_DMU, 2, DCN3_AFMT_AUDIO_PKT_CTL(fe));
    ap1 |= AFMT0_AFMT_AUDIO_PACKET_CONTROL__AFMT_60958_CS_UPDATE_MASK |
           AFMT0_AFMT_AUDIO_PACKET_CONTROL__AFMT_AUDIO_SAMPLE_SEND_MASK;
    ip_w32(HWID_DMU, 2, DCN3_AFMT_AUDIO_PKT_CTL(fe), ap1);

    /* 6. Configure Azalia endpoint (stereo 48 kHz 16-bit LPCM, HDMI) and assert AUDIO_ENABLED. */
    u32 hp = dcn3_az_read(az, DCN3_AZ_IX_HOT_PLUG_CONTROL);
    hp |= AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_HOT_PLUG_CONTROL__CLOCK_GATING_DISABLE_MASK;
    dcn3_az_write(az, DCN3_AZ_IX_HOT_PLUG_CONTROL, hp);

    u32 spk = dcn3_az_read(az, DCN3_AZ_IX_CHANNEL_SPEAKER);
    spk = (spk &
           ~(AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_CHANNEL_SPEAKER__SPEAKER_ALLOCATION_MASK |
             AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_CHANNEL_SPEAKER__HDMI_CONNECTION_MASK |
             AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_CHANNEL_SPEAKER__DP_CONNECTION_MASK |
             AZ_SPEAKER_DP_ALT_MASK)) |
          AZ_SPEAKER_STEREO_FL_FR |
          AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_CHANNEL_SPEAKER__HDMI_CONNECTION_MASK;
    dcn3_az_write(az, DCN3_AZ_IX_CHANNEL_SPEAKER, spk);

    /* LPCM descriptor: max_ch=1 (2ch), freqs=0x04 (48 kHz), 16-bit=0x01, stereo_freqs=0x04 */
    u32 desc0 =
        1u |
        (0x04u
         << AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_AUDIO_DESCRIPTOR0__SUPPORTED_FREQUENCIES__SHIFT) |
        (0x01u
         << AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_AUDIO_DESCRIPTOR0__DESCRIPTOR_BYTE_2__SHIFT) |
        (0x04u
         << AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_AUDIO_DESCRIPTOR0__SUPPORTED_FREQUENCIES_STEREO__SHIFT);
    dcn3_az_write(az, DCN3_AZ_IX_AUDIO_DESC0, desc0);
    for (u32 d = 1u; d < 14u; d++) {
        dcn3_az_write(az, DCN3_AZ_IX_AUDIO_DESC0 + d, 0u);
    }
    dcn3_az_write(az, DCN3_AZ_IX_SINK_INFO0, 0x00010001u);
    dcn3_az_write(az, DCN3_AZ_IX_SINK_INFO1, 4u);
    dcn3_az_write(az, DCN3_AZ_IX_SINK_INFO4,
                  (u32)'H' | ((u32)'D' << 8) | ((u32)'M' << 16) | ((u32)'I' << 24));

    hp |= AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_HOT_PLUG_CONTROL__AUDIO_ENABLED_MASK;
    dcn3_az_write(az, DCN3_AZ_IX_HOT_PLUG_CONTROL, hp);
    hp &= ~AZF0ENDPOINT0_AZALIA_F0_CODEC_PIN_CONTROL_HOT_PLUG_CONTROL__CLOCK_GATING_DISABLE_MASK;
    dcn3_az_write(az, DCN3_AZ_IX_HOT_PLUG_CONTROL, hp);

    /* 7. Pulse AFMT_AUDIO_INFO_UPDATE AFTER Azalia speaker/descriptor setup so AFMT latches
     *    the live channel allocation and audio InfoFrame payload. */
    u32 aif = ip_r32(HWID_DMU, 2, DCN3_AFMT_INFOFRAME_CTL0(fe));
    aif = (aif & ~AFMT0_AFMT_INFOFRAME_CONTROL0__AFMT_AUDIO_INFO_SOURCE_MASK) |
          AFMT0_AFMT_INFOFRAME_CONTROL0__AFMT_AUDIO_INFO_UPDATE_MASK;
    ip_w32(HWID_DMU, 2, DCN3_AFMT_INFOFRAME_CTL0(fe), aif);

    kprintf(
        "amdgpu: DCN3.%u HDMI audio enabled (be=%u fe=%u az=%u otg=%u mode=%u->3 pclk=%u.%u kHz, "
        "pre hdmi=0x%08x afmt=0x%08x azhp=0x%08x)\n",
        dmu->minor, be, fe, az, otg, be_mode, pclk_100hz / 10u, pclk_100hz % 10u, pre_hdmi,
        pre_afmt, pre_azhp);

    /* Yield BKL briefly so HDA codec 1002:aa01 latches PD/ELD before refreshing audio routing. */
    amdgpu_sleep_ms(5u, &s_disp_wait_chan);
    return 1;
}

/* DCN 3.0 DAL SMU mailbox (display clocks ONLY: DCEFCLK/DISPCLK/PIXCLK — never touches GFXCLK). */
#define DAL_MSG_REG_OFF  0x028Au /* relative to HWID_MP1 base[0] = 0x16000 -> 0x1628A */
#define DAL_ARG_REG_OFF  0x0273u /* 0x16273 */
#define DAL_RESP_REG_OFF 0x0274u /* 0x16274 */
#define DALSMC_RESULT_OK 0x1u
#define DALSMC_RESULT_REJECTED_PREREQ 0xFDu
#define DALSMC_MSG_TEST               0x1u
#define DALSMC_MSG_SET_HARD_MIN_FREQ  0x9u
#define DALSMC_MSG_GET_DPM_FREQ_IDX   0xBu
#define DAL_PPCLK_DCEFCLK             8u
#define DAL_PPCLK_DISPCLK             9u
#define DAL_PPCLK_PIXCLK              10u

static int dcn3_dalsmc_send(u32 msg, u32 param, u32 *out_arg, u32 *out_resp)
{
    if (out_resp) {
        *out_resp = 0u;
    }

    if (!amdgpu_find_ip(HWID_MP1, 0)) {
        return 0;
    }

    /* Wait briefly for any previous DAL message to settle; do NOT abort on 0 (reset state). */
    if (ip_r32(HWID_MP1, 0, MP1_C2PMSG_90) == 0u) {
        return 0;
    }

    ip_w32(HWID_MP1, 0, DAL_RESP_REG_OFF, 0u);
    ip_w32(HWID_MP1, 0, DAL_ARG_REG_OFF, param);
    ip_w32(HWID_MP1, 0, DAL_MSG_REG_OFF, msg);
    u64 t0 = time_us();
    u32 resp = 0;
    while (time_us() - t0 < 50000ull) {
        resp = ip_r32(HWID_MP1, 0, DAL_RESP_REG_OFF);
        if (resp != 0u) {
            break;
        }

        dcn3_poll_delay(25);
    }

    if (out_resp) {
        *out_resp = resp;
    }

    if (resp == DALSMC_RESULT_OK) {
        if (out_arg) {
            *out_arg = ip_r32(HWID_MP1, 0, DAL_ARG_REG_OFF);
        }

        return 1;
    }

    return 0;
}

static u32 dcn3_dentist_did_for_khz(u32 req_khz)
{
    /* Navi 21 DCN 3.0 DENTIST VCO = 3,650,000 kHz (dcn30_clk_mgr.c).
       Range 1 (DID 8..63): actual_div = DID / 4.0, so clock = 3,650,000 * 4 / DID.
       Floor DID so actual clock >= req_khz. */
    if (req_khz < 240000u) {
        req_khz = 240000u;
    }

    if (req_khz > 1200000u) {
        req_khz = 1200000u;
    }

    u32 did = (3650000u * DENTIST_DIVIDER_RANGE_SCALE_FACTOR) / req_khz;
    if (did < 12u) {
        did = 12u; /* cap at 1216 MHz */
    }

    if (did > (DENTIST_BASE_DID_2 - 1u)) {
        did = (DENTIST_BASE_DID_2 - 1u);
    }

    return did;
}

typedef struct Dcn3ClkPlan {
    u32 cur_disp_did;
    u32 cur_dpp_did;
    u32 target_disp_did;
    u32 target_dpp_did;
    u32 req_mhz;
    u32 dcef_mhz;
    int raising;
    int lowering;
    int smu_acked;
    int stock_rail;
    u32 r_dcef, r_pix, r_disp;
} Dcn3ClkPlan;

static void dcn3_write_dentist(u32 target_disp_did, u32 target_dpp_did)
{
    u32 cur = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
    u32 cur_disp_did = cur & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK;
    u32 cur_dpp_did = (cur >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
                      DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK;

    if (target_disp_did != cur_disp_did) {
        u32 v = (cur & ~DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) |
                (target_disp_did & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK);
        ip_w32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL, v);
        u64 t0 = time_us();
        while (time_us() - t0 < 50000ull) {
            u32 r = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
            if (((r >> DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_RDIVIDER__SHIFT) &
                 DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) == target_disp_did &&
                (r & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_CHG_DONE_MASK)) {
                break;
            }

            dcn3_poll_delay(25);
        }
    }

    if (target_dpp_did != cur_dpp_did) {
        u32 v = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
        v = (v & ~(DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK
                   << DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT)) |
            ((target_dpp_did & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK)
             << DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT);
        ip_w32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL, v);
        u64 t0 = time_us();
        while (time_us() - t0 < 50000ull) {
            if (ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL) &
                DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_CHG_DONE_MASK) {
                break;
            }

            dcn3_poll_delay(25);
        }
    }
}

/* Pre-flight DISPCLK/DPPCLK plan BEFORE stopping the display pipe.
   If raising clocks (lower DID), requests SMU hard-min floor raise while the
   display is still live and untouched; returns -1 on rejection.
   Never touches GFXCLK, UCLK boost, or power limits. */
/* Returns 1 if SMU DPM is active, 0 if SMU explicitly confirmed DPM inactive
   (stock UEFI rails), or -1 if the probe failed/timed out (FIXDISP-5: fail closed).
   Caller holds smu_enter(). */
static int dcn3_smu_dpm_active_locked(void)
{
    if (!amdgpu_find_ip(HWID_MP1, 0) || ip_r32(HWID_MP1, 0, MP1_C2PMSG_90) == 0u) {
        return -1;
    }

    u32 fl = 0, fh = 0;
    if (!smu_send_msg(0x0Cu /* GET_RUNNING_LO */, 0u, &fl) ||
        !smu_send_msg(0x0Du /* GET_RUNNING_HI */, 0u, &fh)) {
        return -1;
    }

    return (fl != 0u || fh != 0u) ? 1 : 0;
}

static int dcn3_preflight_disp_clocks(u32 req_pclk_khz, u32 exact_dentist_reg, Dcn3ClkPlan *p)
{
    memset(p, 0, sizeof *p);
    u32 cur = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
    p->cur_disp_did = cur & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK;
    p->cur_dpp_did = (cur >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
                     DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK;

    if (exact_dentist_reg != 0u) {
        p->target_disp_did =
            exact_dentist_reg & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK;
        p->target_dpp_did =
            (exact_dentist_reg >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
            DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK;

        if (!p->target_disp_did) {
            p->target_disp_did = p->cur_disp_did;
        }

        if (!p->target_dpp_did) {
            p->target_dpp_did = p->cur_dpp_did;
        }

        p->req_mhz =
            p->target_disp_did
                ? ((3650000u * DENTIST_DIVIDER_RANGE_SCALE_FACTOR) / (p->target_disp_did * 1000u))
                : 365u;
    } else {
        u32 req_khz = req_pclk_khz + (req_pclk_khz / 10u) + 20000u;
        if (req_khz < 365000u) {
            req_khz = 365000u;
        }

        p->target_disp_did = dcn3_dentist_did_for_khz(req_khz);
        p->target_dpp_did = p->target_disp_did;
        p->req_mhz = (3650000u * DENTIST_DIVIDER_RANGE_SCALE_FACTOR) / (p->target_disp_did * 1000u);
    }

    p->dcef_mhz = (p->req_mhz > 500u) ? 600u : 417u;
    p->raising = (p->target_disp_did < p->cur_disp_did) || (p->target_dpp_did < p->cur_dpp_did);
    p->lowering = !p->raising &&
                  ((p->target_disp_did > p->cur_disp_did) || (p->target_dpp_did > p->cur_dpp_did));

    if (p->raising) {
        u32 stock_cap_mhz = s_dispclk_hz ? (s_dispclk_hz / 1000000u) : 730u;
        smu_enter();

        int dpm = dcn3_smu_dpm_active_locked();
        if (dpm < 0) {
            smu_leave();
            kprintf("amdgpu: DCN3 SMU DPM probe failed; refusing clock raise (~%u MHz)\n",
                    p->req_mhz);
            return -1;
        }

        if (dpm == 0) {
            /* UEFI fixed stock rails (SMU DPM features == 0, no boost): DAL SetHardMinByFreq
               returns 0xFF when DPM is disabled. Allow DENTIST scaling strictly within UEFI's
               stock DPREFCLK ceiling (730 MHz), and reject anything above it. */
            smu_leave();

            if (p->req_mhz <= stock_cap_mhz) {
                p->stock_rail = 1;
                kprintf("amdgpu: DCN3 SMU DPM inactive (stock UEFI rails); allowing DENTIST (~%u "
                        "MHz <= %u MHz)\n",
                        p->req_mhz, stock_cap_mhz);
            } else {
                kprintf("amdgpu: DCN3 SMU DPM inactive; rejecting clock raise above stock ceiling "
                        "(~%u MHz > %u MHz)\n",
                        p->req_mhz, stock_cap_mhz);
                return -1;
            }
        } else {
            u32 resp = 0;
            int ok_dcef =
                dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                 (DAL_PPCLK_DCEFCLK << 16) | p->dcef_mhz, &p->r_dcef, &resp);
            int ok_pix = ok_dcef &&
                         dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                          (DAL_PPCLK_PIXCLK << 16) | p->req_mhz, &p->r_pix, &resp);

            int ok_disp = ok_pix && dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                                     (DAL_PPCLK_DISPCLK << 16) | p->req_mhz,
                                                     &p->r_disp, &resp);
            if (!ok_disp) {
                /* DISP-5: undo any floors already raised before returning -1. */
                u32 cur_mhz = p->cur_disp_did ? ((3650000u * DENTIST_DIVIDER_RANGE_SCALE_FACTOR) /
                                                 (p->cur_disp_did * 1000u))
                                              : 365u;
                u32 cur_dcef = (cur_mhz > 500u) ? 600u : 417u;
                u32 dummy = 0, r2 = 0;

                if (ok_pix) {
                    dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                     (DAL_PPCLK_PIXCLK << 16) | cur_mhz, &dummy, &r2);
                }

                if (ok_dcef) {
                    dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                     (DAL_PPCLK_DCEFCLK << 16) | cur_dcef, &dummy, &r2);
                }

                smu_leave();
                kprintf("amdgpu: DCN3 DAL SMU rejected clock floor raise (~%u MHz, dcef=%u, "
                        "resp=0x%x); rolled back partial floors\n",
                        p->req_mhz, p->dcef_mhz, resp);
                return -1;
            }

            smu_leave();
            p->smu_acked = 1;
        }
    }

    return 0;
}

/* Apply DISPCLK/DPPCLK DENTIST dividers while OTG is stopped. */
static int dcn3_apply_disp_clocks(Dcn3ClkPlan *p)
{
    if (!p->raising && !p->lowering) {
        return 0;
    }

    if (p->raising) {
        if (!p->smu_acked && !p->stock_rail) {
            return -1;
        }

        dcn3_write_dentist(p->target_disp_did, p->target_dpp_did);
        kprintf("amdgpu: DCN3 DISPCLK/DPPCLK raised did=%u/%u->%u/%u (~%u MHz, DENTIST=0x%08x, %s "
                "disp=%u pix=%u dcef=%u)\n",
                p->cur_disp_did, p->cur_dpp_did, p->target_disp_did, p->target_dpp_did, p->req_mhz,
                ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL), p->smu_acked ? "SMU" : "stock",
                p->r_disp, p->r_pix, p->r_dcef);
        return 0;
    }

    /* Lowering clocks (higher DID): serialize SMU probe + DALSMC under smu_enter(). */
    smu_enter();

    int dpm = dcn3_smu_dpm_active_locked();
    if (dpm <= 0) {
        smu_leave();

        if (dpm == 0) {
            p->stock_rail = 1;
        }

        dcn3_write_dentist(p->target_disp_did, p->target_dpp_did);
        kprintf(
            "amdgpu: DCN3 DISPCLK/DPPCLK lowered (%s) did=%u/%u->%u/%u (~%u MHz, DENTIST=0x%08x)\n",
            dpm == 0 ? "UEFI stock rail" : "SMU probe failed, keeping floors", p->cur_disp_did,
            p->cur_dpp_did, p->target_disp_did, p->target_dpp_did, p->req_mhz,
            ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL));
        return 0;
    }

    /* Lowering clocks with SMU DPM active: lower DENTIST first at existing safe voltage, then relax
     * SMU floor. */
    dcn3_write_dentist(p->target_disp_did, p->target_dpp_did);
    u32 resp = 0;
    int ok_disp = dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                   (DAL_PPCLK_DISPCLK << 16) | p->req_mhz, &p->r_disp, &resp);
    int ok_pix =
        ok_disp && dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                    (DAL_PPCLK_PIXCLK << 16) | p->req_mhz, &p->r_pix, &resp);

    int ok_dcef =
        ok_pix && dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                   (DAL_PPCLK_DCEFCLK << 16) | p->dcef_mhz, &p->r_dcef, &resp);
    if (!ok_dcef) {
        u32 cur_mhz =
            p->cur_disp_did
                ? ((3650000u * DENTIST_DIVIDER_RANGE_SCALE_FACTOR) / (p->cur_disp_did * 1000u))
                : 365u;
        u32 cur_dcef = (cur_mhz > 500u) ? 600u : 417u;
        int safe_to_restore = !ok_disp;

        if (ok_disp) {
            u32 dummy = 0, r2 = 0;
            safe_to_restore = dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                               (DAL_PPCLK_DCEFCLK << 16) | cur_dcef, &dummy, &r2) &&
                              dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                               (DAL_PPCLK_PIXCLK << 16) | cur_mhz, &dummy, &r2) &&
                              dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                               (DAL_PPCLK_DISPCLK << 16) | cur_mhz, &dummy, &r2);
        }

        smu_leave();

        if (safe_to_restore) {
            dcn3_write_dentist(p->cur_disp_did, p->cur_dpp_did);
        }

        kprintf("amdgpu: DCN3 DAL SMU did not ack clock lower (disp=%d pix=%d dcef=%d resp=0x%x); "
                "keeping safe clocks (DENTIST=0x%08x)\n",
                ok_disp, ok_pix, ok_dcef, resp, ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL));
        return 0;
    }

    smu_leave();

    kprintf("amdgpu: DCN3 DISPCLK/DPPCLK lowered did=%u/%u->%u/%u (~%u MHz, DENTIST=0x%08x, SMU "
            "disp=%u pix=%u dcef=%u)\n",
            p->cur_disp_did, p->cur_dpp_did, p->target_disp_did, p->target_dpp_did, p->req_mhz,
            ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL), p->r_disp, p->r_pix, p->r_dcef);
    return 0;
}

static void dcn3_stop_pipe(u32 otg, u32 fe, u32 pipe, u32 octl_base)
{
    /* 1. Blank DP video stream cleanly at VBLANK (exact enc1_stream_encoder_dp_blank). */
    u32 vs = ip_r32(HWID_DMU, 2, DCN3_DP_VID_STREAM_CNTL(fe));
    vs = (vs & ~DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_DIS_DEFER_MASK) |
         (DP_VID_STREAM_DIS_DEFER_TO_VBLANK
          << DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_DIS_DEFER__SHIFT); /* DP_VID_STREAM_DIS_DEFER = 2
                                                                         (VBLANK) */
    vs &= ~DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_ENABLE_MASK;         /* DP_VID_STREAM_ENABLE = 0 */
    ip_w32(HWID_DMU, 2, DCN3_DP_VID_STREAM_CNTL(fe), vs);

    u64 t0 = time_us();
    while (ip_r32(HWID_DMU, 2, DCN3_DP_VID_STREAM_CNTL(fe)) &
           DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_STATUS_MASK) {
        if (time_us() - t0 > 120000ull) {
            break;
        }

        dcn3_poll_delay(50);
    }

    /* Hold DP steer FIFO in reset while OTG switches. */
    u32 sf = ip_r32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(fe));
    ip_w32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(fe), sf | DP0_DP_STEER_FIFO__DP_STEER_FIFO_RESET_MASK);

    /* 2. Blank HUBP and cleanly STOP OTG + VTG (exact hubp1_set_blank + optc1_disable_crtc). */
    u32 hc = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe));
    ip_w32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe),
           hc | DCN3_HUBP_CNTL_BLANK_EN | HUBP0_DCHUBP_CNTL__HUBP_TTU_DISABLE_MASK);
    t0 = time_us();
    while (!(ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe)) &
             HUBP0_DCHUBP_CNTL__HUBP_NO_OUTSTANDING_REQ_MASK)) {
        if (time_us() - t0 > 30000ull) {
            break;
        }

        dcn3_poll_delay(50);
    }

    ip_w32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg),
           (octl_base & ~OTG0_OTG_CONTROL__OTG_DISABLE_POINT_CNTL_MASK & ~DCN3_OTG_MASTER_EN) |
               OTG0_OTG_CONTROL__OTG_DISABLE_POINT_CNTL_MASK);
    u32 vtg_cur = ip_r32(HWID_DMU, 2, DCN3_VTG_CONTROL(otg));
    ip_w32(HWID_DMU, 2, DCN3_VTG_CONTROL(otg), vtg_cur & ~VTG0_CONTROL__VTG0_ENABLE_MASK);

    /* Wait for OTG to finish current frame and stop (OTG_BUSY == 0). */
    t0 = time_us();
    while (
        (ip_r32(HWID_DMU, 2, DCN3_OTG_CLOCK_CTRL(otg)) & OTG0_OTG_CLOCK_CONTROL__OTG_BUSY_MASK) ||
        (ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg)) &
         OTG0_OTG_CONTROL__OTG_CURRENT_MASTER_EN_STATE_MASK)) {
        if (time_us() - t0 > 60000ull) {
            break;
        }

        dcn3_poll_delay(50);
    }

    /* Clear any sticky HUBP timeout/underflow status while stopped. */
    hc = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe));
    ip_w32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe),
           hc | HUBP0_DCHUBP_CNTL__HUBP_TIMEOUT_STATUS_CLEAR_MASK |
               HUBP0_DCHUBP_CNTL__HUBP_UNDERFLOW_CLEAR_MASK);
    ip_w32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe),
           hc & ~(HUBP0_DCHUBP_CNTL__HUBP_TIMEOUT_STATUS_CLEAR_MASK |
                  HUBP0_DCHUBP_CNTL__HUBP_UNDERFLOW_CLEAR_MASK));
}

static int dcn3_write_and_enable_timing(u32 otg, u32 fe, u32 pipe, u32 octl_base, u32 h_total_reg,
                                        u32 h_blank_reg, u32 h_sync_reg, u32 h_sync_cntl_reg,
                                        u32 v_total_reg, u32 v_total_min_reg, u32 v_total_max_reg,
                                        u32 v_total_ctrl_reg, u32 v_blank_reg, u32 v_sync_reg,
                                        u32 v_sync_cntl_reg, u32 vstartup_reg, u32 vtg_base_reg,
                                        u32 pix_rate_cntl_reg, u32 dto_phase, u32 dto_modulo,
                                        u32 msa1, u32 msa2, u32 msa3, u32 msa4, u32 vid_m,
                                        u32 vid_n, u32 vid_timing_base)
{
    u64 t0;

    /* 4. Program DP pixel-clock fractional DTO while OTG is stopped (and restore pix_rate_cntl on
     * revert). */
    ip_w32(HWID_DMU, 1, DCN3_DP_DTO_PHASE(otg), dto_phase);
    ip_w32(HWID_DMU, 1, DCN3_DP_DTO_MODULO(otg), dto_modulo);
    ip_w32(HWID_DMU, 1, DCN3_OTG_PIXEL_RATE_CNTL(otg), pix_rate_cntl_reg);

    /* 5. Program OTG timing & VTG0_VCOUNT_INIT while OTG is stopped (exact optc1_program_timing).
     */
    ip_w32(HWID_DMU, 2, DCN3_OTG_H_TOTAL(otg), h_total_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_H_SYNC_A(otg), h_sync_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_H_BLANK(otg), h_blank_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_H_SYNC_A_CNTL(otg), h_sync_cntl_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_TOTAL(otg), v_total_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_MIN(otg), v_total_min_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_MAX(otg), v_total_max_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_TOTAL_CONTROL(otg), v_total_ctrl_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_SYNC_A(otg), v_sync_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_BLANK(otg), v_blank_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_V_SYNC_A_CNTL(otg), v_sync_cntl_reg);
    ip_w32(HWID_DMU, 2, DCN3_OTG_VSTARTUP_PARAM(otg), vstartup_reg);
    ip_w32(HWID_DMU, 2, DCN3_VTG_CONTROL(otg), vtg_base_reg & ~VTG0_CONTROL__VTG0_ENABLE_MASK);

    /* 6. Re-enable VTG FIRST, then OTG (exact optc1_enable_crtc HW workaround!). */
    ip_w32(HWID_DMU, 2, DCN3_VTG_CONTROL(otg), vtg_base_reg | VTG0_CONTROL__VTG0_ENABLE_MASK);
    ip_w32(HWID_DMU, 2, DCN3_OTG_CONTROL(otg),
           (octl_base & ~OTG0_OTG_CONTROL__OTG_DISABLE_POINT_CNTL_MASK) |
               OTG0_OTG_CONTROL__OTG_DISABLE_POINT_CNTL_MASK | DCN3_OTG_MASTER_EN);

    /* Wait 1 OTG frame so VTG and OTG lock cleanly, then unblank HUBP! */
    u32 fc0 = ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(otg));
    t0 = time_us();
    while (ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(otg)) == fc0) {
        if (time_us() - t0 > 60000ull) {
            break;
        }

        dcn3_poll_delay(50);
    }

    ip_w32(HWID_DMU, 2, DCN3_OTG_MASTER_LOCK(otg),
           OTG0_OTG_MASTER_UPDATE_LOCK__OTG_MASTER_UPDATE_LOCK_MASK);
    u32 hc = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe));
    hc &= ~(DCN3_HUBP_CNTL_BLANK_EN | HUBP0_DCHUBP_CNTL__HUBP_TTU_DISABLE_MASK);
    ip_w32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe), hc);
    ip_w32(HWID_DMU, 2, DCN3_OTG_MASTER_LOCK(otg), 0u);

    /* Wait 1 frame for HUBP to begin actively scanning out VRAM. */
    fc0 = ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(otg));
    t0 = time_us();
    while (ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(otg)) == fc0) {
        if (time_us() - t0 > 60000ull) {
            break;
        }

        dcn3_poll_delay(50);
    }

    /* 7. Program DP MSA timing attributes. */
    ip_w32(HWID_DMU, 2, DCN3_DP_MSA_TIMING1(fe), msa1);
    ip_w32(HWID_DMU, 2, DCN3_DP_MSA_TIMING2(fe), msa2);
    ip_w32(HWID_DMU, 2, DCN3_DP_MSA_TIMING3(fe), msa3);
    ip_w32(HWID_DMU, 2, DCN3_DP_MSA_TIMING4(fe), msa4);

    /* 8. Unblank DP video stream (exact enc2_stream_encoder_dp_unblank sequence). */
    ip_w32(HWID_DMU, 2, DCN3_DP_VID_TIMING(fe),
           vid_timing_base & ~DP0_DP_VID_TIMING__DP_VID_M_N_GEN_EN_MASK);
    ip_w32(HWID_DMU, 2, DCN3_DP_VID_N(fe), vid_n);
    ip_w32(HWID_DMU, 2, DCN3_DP_VID_M(fe), vid_m);
    ip_w32(HWID_DMU, 2, DCN3_DP_VID_TIMING(fe),
           vid_timing_base | DP0_DP_VID_TIMING__DP_VID_M_N_GEN_EN_MASK);

    /* Pulse DIG_START (bit 10) to resync DIG front-end FIFO. */
    u32 fe_ctl = ip_r32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(fe));
    ip_w32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(fe), fe_ctl | DIG0_DIG_FE_CNTL__DIG_START_MASK);
    udelay(2);
    ip_w32(HWID_DMU, 2, DCN3_DIG_FE_CNTL(fe), fe_ctl & ~DIG0_DIG_FE_CNTL__DIG_START_MASK);

    /* Pulse DP_STEER_FIFO_RESET and clear sticky overflow flags (bits 6 & 12). */
    u32 sf = ip_r32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(fe));
    ip_w32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(fe), (sf | DP0_DP_STEER_FIFO__DP_STEER_FIFO_RESET_MASK));
    udelay(10);
    ip_w32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(fe),
           (sf & ~DP0_DP_STEER_FIFO__DP_STEER_FIFO_RESET_MASK) |
               DP0_DP_STEER_FIFO__DP_STEER_OVERFLOW_ACK_MASK |
               DP0_DP_STEER_FIFO__DP_TU_OVERFLOW_ACK_MASK);
    udelay(100);

    /* Enable DP video stream (HW latches cleanly on next rising VBLANK edge). */
    u32 vs = ip_r32(HWID_DMU, 2, DCN3_DP_VID_STREAM_CNTL(fe));
    ip_w32(HWID_DMU, 2, DCN3_DP_VID_STREAM_CNTL(fe),
           vs | DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_ENABLE_MASK);

    t0 = time_us();
    int stream_up = 0;
    while (time_us() - t0 < 120000ull) {
        if (ip_r32(HWID_DMU, 2, DCN3_DP_VID_STREAM_CNTL(fe)) &
            DP0_DP_VID_STREAM_CNTL__DP_VID_STREAM_STATUS_MASK) {
            stream_up = 1;
            break;
        }

        dcn3_poll_delay(50);
    }

    /* Wait 1 frame for DP stream to latch at VBLANK, then clear any transient
       unblank-window overflow bits before checking steady-state FIFO health! */
    for (int f = 0; f < 3; f++) {
        u32 fc = ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(otg));
        t0 = time_us();
        while (ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(otg)) == fc) {
            if (time_us() - t0 > 60000ull) {
                break;
            }

            dcn3_poll_delay(50);
        }

        if (f == 0) {
            u32 sfa = ip_r32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(fe));
            ip_w32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(fe),
                   (sfa & ~DP0_DP_STEER_FIFO__DP_STEER_FIFO_RESET_MASK) |
                       DP0_DP_STEER_FIFO__DP_STEER_OVERFLOW_ACK_MASK |
                       DP0_DP_STEER_FIFO__DP_TU_OVERFLOW_ACK_MASK);
        }
    }
    return stream_up;
}

/* Returns: 1 = success, -1 = pre-flight rejected (display untouched),
            0 = failed after stopping pipe (previous timing restored),
           -2 = failed after stopping pipe and previous-timing restore did not lock. */
static int dcn3_program_raw_timing(u32 otg, u32 fe, u32 req_pclk_khz, u32 exact_dentist_reg,
                                   u32 h_total_reg, u32 h_blank_reg, u32 h_sync_reg,
                                   u32 h_sync_cntl_reg, u32 v_total_reg, u32 v_total_min_reg,
                                   u32 v_total_max_reg, u32 v_total_ctrl_reg, u32 v_blank_reg,
                                   u32 v_sync_reg, u32 v_sync_cntl_reg, u32 vstartup_reg,
                                   u32 vtg_base_reg, u32 pix_rate_cntl_reg, u32 dto_phase,
                                   u32 dto_modulo, u32 msa1, u32 msa2, u32 msa3, u32 msa4,
                                   u32 vid_m, u32 vid_n, u32 vid_timing_base)
{
    /* 0. Pre-flight SMU clock raise BEFORE touching any display pipe register!
          If SMU rejects a clock raise, abort immediately while the display is still live. */
    Dcn3ClkPlan clk_plan;

    if (dcn3_preflight_disp_clocks(req_pclk_khz, exact_dentist_reg, &clk_plan) < 0) {
        return -1;
    }

    u32 pipe = s_disp_pipe;
    /* Wait for any pending page flip and compositor pass before altering OTG. */
    s_disp_modeset_busy = 1;
    amdgpu_disp_wait_flip(100);
    amdgpu_disp_wait_comp(500);

    /* Snapshot live timing registers before stopping OTG so any failure after Step 1
       can defensively restore them and leave the display lit. */
    Dcn3SavedRegs prev;
    dcn3_capture_regs(otg, fe, &prev);
    u32 octl_base = s_orig_regs.valid ? s_orig_regs.otg_cntl : prev.otg_cntl;

    /* 1 & 2. Blank DP stream, reset steer FIFO, blank HUBP, and stop OTG + VTG. */
    dcn3_stop_pipe(otg, fe, pipe, octl_base);
    int pipe_stopped = 1;

    /* 3. Update DISPCLK/DPPCLK via DENTIST while OTG is completely stopped (zero DIO FIFO glitch!).
     */
    if (dcn3_apply_disp_clocks(&clk_plan) < 0) {
        goto restore_prev;
    }

    /* 4..8. Program DTO, OTG/VTG timing, re-enable VTG/OTG/HUBP, and unblank DP stream. */
    int stream_up = dcn3_write_and_enable_timing(
        otg, fe, pipe, octl_base, h_total_reg, h_blank_reg, h_sync_reg, h_sync_cntl_reg,
        v_total_reg, v_total_min_reg, v_total_max_reg, v_total_ctrl_reg, v_blank_reg, v_sync_reg,
        v_sync_cntl_reg, vstartup_reg, vtg_base_reg, pix_rate_cntl_reg, dto_phase, dto_modulo, msa1,
        msa2, msa3, msa4, vid_m, vid_n, vid_timing_base);
    pipe_stopped = 0;

    u32 htot = (h_total_reg & DCN3_OTG_TOTAL_MASK) + 1u;
    u32 vtot = (v_total_reg & DCN3_OTG_TOTAL_MASK) + 1u;
    u32 calc_hz = req_pclk_khz ? dcn3_calc_hz(req_pclk_khz, htot, vtot) : s_orig_regs.hz;
    u32 meas = dcn3_measure_hz(otg);
    u32 steer_post = ip_r32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(fe));
    u32 hubp_post = ip_r32(HWID_DMU, 2, DCN3_HUBP_CNTL(pipe));

    u32 tol = calc_hz ? (calc_hz / 10u + 5u) : 0u;

    int hz_bad = (meas < 20u) || (calc_hz && (meas + tol < calc_hz || meas > calc_hz + tol));
    if (!stream_up || hz_bad || (steer_post & 0x110u)) {
        kprintf("amdgpu: DCN3 modeset check FAILED (stream_up=%d calc=%uHz meas=%uHz steer=0x%x "
                "hubp=0x%08x)\n",
                stream_up, calc_hz, meas, steer_post, hubp_post);
        goto restore_prev;
    }

    s_disp_vtotal = vtot;
    s_disp_hz = calc_hz ? calc_hz : meas;
    s_disp_modeset_busy = 0;
    sched_wake(&s_disp_readback_busy);
    return 1;

restore_prev:
    /* Defensive fallback (FIXDISP-3): NEVER return with OTG stopped — undo BOTH
       lowering AND raising clock plans, restore saved previous timing registers,
       and re-enable VTG/OTG/HUBP/DP stream so the display always stays lit! */
    if (!pipe_stopped) {
        dcn3_stop_pipe(otg, fe, pipe, octl_base);
    }

    int clk_restore_fail = 0;

    if (clk_plan.lowering) {
        u32 live = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
        if ((live & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) != clk_plan.cur_disp_did ||
            ((live >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
             DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) != clk_plan.cur_dpp_did) {
            u32 cur_mhz = clk_plan.cur_disp_did ? ((3650000u * DENTIST_DIVIDER_RANGE_SCALE_FACTOR) /
                                                   (clk_plan.cur_disp_did * 1000u))
                                                : 365u;
            u32 cur_dcef = (cur_mhz > 500u) ? 600u : 417u;
            u32 dummy = 0, r2 = 0;
            smu_enter();
            int ok_smu = clk_plan.stock_rail ||
                         (dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                           (DAL_PPCLK_DCEFCLK << 16) | cur_dcef, &dummy, &r2) &&
                          dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                           (DAL_PPCLK_PIXCLK << 16) | cur_mhz, &dummy, &r2) &&
                          dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                           (DAL_PPCLK_DISPCLK << 16) | cur_mhz, &dummy, &r2));
            smu_leave();

            if (ok_smu) {
                dcn3_write_dentist(clk_plan.cur_disp_did, clk_plan.cur_dpp_did);
            } else {
                clk_restore_fail = 1;
                kprintf("amdgpu: DCN3 restore_prev SMU clock restore failed (~%u MHz, resp=0x%x)\n",
                        cur_mhz, r2);
            }
        }
    } else if (clk_plan.raising) {
        /* Undo clock raise: restore DENTIST (higher DID = lower clock) FIRST while
           voltage is still elevated, then relax SMU hard-min floors if raised. */
        u32 live = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
        if ((live & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) != clk_plan.cur_disp_did ||
            ((live >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
             DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) != clk_plan.cur_dpp_did) {
            dcn3_write_dentist(clk_plan.cur_disp_did, clk_plan.cur_dpp_did);
        }

        if (clk_plan.smu_acked) {
            u32 cur_mhz = clk_plan.cur_disp_did ? ((3650000u * DENTIST_DIVIDER_RANGE_SCALE_FACTOR) /
                                                   (clk_plan.cur_disp_did * 1000u))
                                                : 365u;
            u32 cur_dcef = (cur_mhz > 500u) ? 600u : 417u;
            u32 dummy = 0, r2 = 0;
            smu_enter();
            int ok_smu = dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                          (DAL_PPCLK_DISPCLK << 16) | cur_mhz, &dummy, &r2) &&
                         dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                          (DAL_PPCLK_PIXCLK << 16) | cur_mhz, &dummy, &r2) &&
                         dcn3_dalsmc_send(DALSMC_MSG_SET_HARD_MIN_FREQ,
                                          (DAL_PPCLK_DCEFCLK << 16) | cur_dcef, &dummy, &r2);
            smu_leave();

            if (!ok_smu) {
                kprintf("amdgpu: DCN3 restore_prev SMU floor relax failed (~%u MHz, resp=0x%x)\n",
                        cur_mhz, r2);
            }
        }
    }

    /* FIXDISP-3: if lowering failed and SMU refused to re-raise DISPCLK for the old
       higher-pclk mode, fall back directly to UEFI baseline timing (which fits within
       the lowered DISPCLK without requiring an SMU raise) instead of lighting up the
       old high-pclk mode at an insufficient DISPCLK. */
    const Dcn3SavedRegs *fb = &prev;

    if (clk_restore_fail && s_orig_regs.valid) {
        u32 live_d = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
        if ((s_orig_regs.dentist & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) >=
            (live_d & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK)) {
            fb = &s_orig_regs;
            kprintf("amdgpu: DCN3 restore_prev falling back to UEFI baseline timing (%u Hz) to fit "
                    "lowered DISPCLK\n",
                    s_orig_regs.hz);
        }
    }

    int prev_up = dcn3_write_and_enable_timing(
        otg, fe, pipe, octl_base, fb->h_total, fb->h_blank, fb->h_sync_a, fb->h_sync_cntl,
        fb->v_total, fb->v_total_min, fb->v_total_max, fb->v_total_ctrl, fb->v_blank, fb->v_sync_a,
        fb->v_sync_cntl, fb->vstartup, fb->vtg_cntl, fb->pix_rate_cntl, fb->dto_phase,
        fb->dto_modulo, fb->msa1, fb->msa2, fb->msa3, fb->msa4,
        fb->vid_m & DP0_DP_VID_M__DP_VID_M_MASK, fb->vid_n & DP0_DP_VID_N__DP_VID_N_MASK,
        fb->vid_timing);

    if (s_orig_regs.valid) {
        u32 live_d = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
        if ((live_d & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) !=
                (s_orig_regs.dentist & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) ||
            ((live_d >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
             DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) !=
                ((s_orig_regs.dentist >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
                 DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK)) {
            s_timing_modified = 1;
            s_disp_restore_pending = 0;
        }
    }

    s_disp_vtotal = fb->vtotal_lines;

    if (fb->hz) {
        s_disp_hz = fb->hz;
    }

    s_disp_modeset_busy = 0;
    sched_wake(&s_disp_readback_busy);
    kprintf("amdgpu: DCN3 defensive fallback restored %s timing (%u Hz, stream_up=%d)\n",
            fb == &s_orig_regs ? "UEFI baseline" : "previous", s_disp_hz, prev_up);
    return (prev_up && (!clk_restore_fail || fb == &s_orig_regs)) ? 0 : -2;
}

static int disp_vram_alloc_locked(u64 size_bytes, u64 align_bytes, u64 *offset_out)
{
    if (s_live_vram_hi && vram_alloc(s_live_vram_hi, size_bytes, align_bytes, offset_out)) {
        return 1;
    }

    if (s_live_vram_vis && vram_alloc(s_live_vram_vis, size_bytes, align_bytes, offset_out)) {
        return 1;
    }

    return 0;
}

static int disp_modeset_begin(void)
{
    if (!disp_modeset_wait_readback(DISP_READBACK_WAIT_US)) {
        return 0;
    }

    s_disp_modeset_busy = 1;

    if (!disp_wait_gpu_idle_for_revert(DISP_FLIP_WAIT_MS, DISP_COMP_WAIT_MS)) {
        s_disp_modeset_busy = 0;
        sched_wake(&s_disp_readback_busy);
        return 0;
    }

    return 1;
}

static void disp_modeset_end(void)
{
    s_disp_modeset_busy = 0;
    sched_wake(&s_disp_readback_busy);
}

static void disp_replace_wallpaper_locked(u64 new_wallpaper_mc, u64 new_wallpaper_bytes)
{
    if (!new_wallpaper_mc) {
        return;
    }

    u64 old_wallpaper_mc = s_disp_wp_mc;
    u64 old_wallpaper_bytes = s_disp_wp_bytes;
    s_disp_wp_mc = new_wallpaper_mc;
    s_disp_wp_bytes = new_wallpaper_bytes;

    if (old_wallpaper_mc && old_wallpaper_bytes) {
        disp_vram_free_locked(old_wallpaper_mc, old_wallpaper_bytes);
    }
}

static void disp_hdmi_defer_free_locked(u64 mc, u64 bytes)
{
    if (!mc || !bytes) {
        return;
    }

    int free_slot = -1;

    for (int i = 0; i < HDMI_DEFERRED_FREE_SLOTS; i++) {
        if (s_hdmi_deferred_free[i].mc == mc) {
            return;
        }

        if (free_slot < 0 && s_hdmi_deferred_free[i].mc == 0ull) {
            free_slot = i;
        }
    }

    if (free_slot >= 0) {
        s_hdmi_deferred_free[free_slot].mc = mc;
        s_hdmi_deferred_free[free_slot].bytes = bytes;
    } else {
        kprintf("amdgpu: HDMI modeset: deferred scanout free list full; keeping 0x%llx (%llu B)\n",
                mc, bytes);
    }
}

static void disp_hdmi_drain_deferred_locked(void)
{
    for (int i = 0; i < HDMI_DEFERRED_FREE_SLOTS; i++) {
        if (s_hdmi_deferred_free[i].mc && s_hdmi_deferred_free[i].bytes) {
            disp_vram_free_locked(s_hdmi_deferred_free[i].mc, s_hdmi_deferred_free[i].bytes);
            s_hdmi_deferred_free[i].mc = 0ull;
            s_hdmi_deferred_free[i].bytes = 0ull;
        }
    }
}

typedef struct Dcn3HdmiCommitParams {
    u32 width;
    u32 height;
    u32 pitch;
    u64 fb_bytes;
    u64 buf_mc[2];
    u64 alloc_mc[2];
    u64 alloc_bytes;
    u32 v_total;
    u32 hz;
    u64 frame_us;
    u32 pclk_khz;
    int timing_modified;
    int restore_pending;
    u64 new_wallpaper_mc;
    u64 new_wallpaper_bytes;
    int clear_modeset_busy;
    int old_alloc_action;
} Dcn3HdmiCommitParams;

static void dcn3_hdmi_commit_mode_locked(const Dcn3HdmiCommitParams *params)
{
    u64 old_alloc_mc[2];
    u64 old_alloc_bytes[2];
    old_alloc_mc[0] = s_hdmi_buf_alloc_mc[0];
    old_alloc_mc[1] = s_hdmi_buf_alloc_mc[1];
    old_alloc_bytes[0] = s_hdmi_buf_alloc_bytes[0];
    old_alloc_bytes[1] = s_hdmi_buf_alloc_bytes[1];

    kmutex_lock(&s_gpu_mtx);
    s_native_w = params->width;
    s_native_h = params->height;
    s_disp_w = params->width;
    s_disp_h = params->height;
    s_disp_pitch = params->pitch;
    s_disp_row_bytes = (u64)params->pitch * DISP_BYTES_PER_PIXEL;
    s_native_fb_bytes = params->fb_bytes;
    s_disp_fb_bytes = params->fb_bytes;
    s_disp_scaled = 0;
    s_disp_rec_x = 0u;
    s_disp_rec_y = 0u;
    s_disp_rec_w = params->width;
    s_disp_rec_h = params->height;
    s_disp_buf_mc[0] = params->buf_mc[0];
    s_disp_buf_mc[1] = params->buf_mc[1];
    s_hdmi_buf_alloc_mc[0] = params->alloc_mc[0];
    s_hdmi_buf_alloc_mc[1] = params->alloc_mc[1];
    s_hdmi_buf_alloc_bytes[0] = params->alloc_bytes;
    s_hdmi_buf_alloc_bytes[1] = params->alloc_bytes;
    s_disp_front = 0;
    s_disp_flip_pending = 0;
    s_disp_vtotal = params->v_total;
    s_disp_hz = params->hz;
    s_disp_frame_us = params->frame_us;
    s_hdmi_current_pclk_khz = params->pclk_khz;
    s_timing_modified = params->timing_modified;
    s_disp_restore_pending = params->restore_pending;
    disp_replace_wallpaper_locked(params->new_wallpaper_mc, params->new_wallpaper_bytes);

    for (int i = 0; i < 2; i++) {
        if (old_alloc_mc[i] && old_alloc_bytes[i]) {
            if (params->old_alloc_action == HDMI_OLD_ALLOC_FREE) {
                disp_vram_free_locked(old_alloc_mc[i], old_alloc_bytes[i]);
            } else if (params->old_alloc_action == HDMI_OLD_ALLOC_DEFER) {
                disp_hdmi_defer_free_locked(old_alloc_mc[i], old_alloc_bytes[i]);
            } else {
                static int s_hdmi_quarantine_logged;

                if (!s_hdmi_quarantine_logged) {
                    s_hdmi_quarantine_logged = 1;
                    kprintf("amdgpu: HDMI revert: GPU fence busy; quarantining scanout VRAM "
                            "0x%llx (%llu B)\n",
                            old_alloc_mc[i], old_alloc_bytes[i]);
                }
            }
        }
    }

    if (params->old_alloc_action == HDMI_OLD_ALLOC_FREE) {
        disp_hdmi_drain_deferred_locked();
    }

    s_disp_geom_gen++;

    if (params->clear_modeset_busy) {
        s_disp_modeset_busy = 0;
    }

    kmutex_unlock(&s_gpu_mtx);
}

static int dcn3_hdmi_commit_baseline_state_locked(int gpu_idle, int pipe_restored, int scdc_ok,
                                                  int *pipe_latched_out)
{
    u32 base_width = 0u;
    u32 base_height = 0u;
    u32 base_pitch = 0u;
    u32 base_hz = DISP_DEFAULT_HZ;
    u32 base_pclk_khz = HDMI_DEFAULT_PCLK_KHZ;
    u64 base_buf0_mc = 0ull;

    dcn314_hdmi_get_baseline_mode(&base_width, &base_height, &base_pitch, &base_hz, &base_pclk_khz,
                                  &base_buf0_mc);

    u64 row_bytes = (u64)base_pitch * DISP_BYTES_PER_PIXEL;
    u64 fb_bytes = row_bytes * (u64)base_height;
    u64 frame_us = 0ull;
    u32 measured_hz = dcn3_measure_hz_ex(s_disp_otg, &frame_us);
    int hz_ok =
        measured_hz != 0u && hz_within_tolerance(measured_hz, base_hz, DISP_HZ_VERIFY_TOLERANCE);

    if (pipe_restored && !hz_ok) {
        kprintf("amdgpu: HDMI baseline restore rate mismatch (meas=%u Hz, exp=%u Hz)\n",
                measured_hz, base_hz);
    }

    int pipe_latched = pipe_restored && hz_ok;
    int full_ok = pipe_latched && scdc_ok;

    if (pipe_latched_out) {
        *pipe_latched_out = pipe_latched;
    }

    u32 v_total = (ip_r32(HWID_DMU, 2, DCN3_OTG_V_TOTAL(s_disp_otg)) & DCN3_OTG_TOTAL_MASK) + 1u;

    Dcn3HdmiCommitParams commit;
    memset(&commit, 0, sizeof commit);
    commit.width = base_width;
    commit.height = base_height;
    commit.pitch = base_pitch;
    commit.fb_bytes = fb_bytes;
    commit.buf_mc[0] = s_base_buf_mc[0] ? s_base_buf_mc[0] : base_buf0_mc;
    commit.buf_mc[1] = s_base_buf_mc[1] ? s_base_buf_mc[1] : base_buf0_mc;
    commit.v_total = v_total;
    commit.hz = measured_hz ? measured_hz : base_hz;
    commit.frame_us = frame_us;
    commit.pclk_khz = base_pclk_khz;
    commit.timing_modified = full_ok ? 0 : 1;
    commit.restore_pending = full_ok ? 0 : 1;
    commit.old_alloc_action = amdgpu_hdmi_choose_old_alloc_action(gpu_idle, pipe_latched);

    dcn3_hdmi_commit_mode_locked(&commit);

    if (!full_ok) {
        return 0;
    }

    s_hdmi_max_attempted_pclk_khz = 0u;

    kprintf("amdgpu: reverted DCN 3.1.4 HDMI mode to UEFI baseline (%ux%u @ %u Hz)\n", base_width,
            base_height, s_disp_hz);

    if (s_disp_active && dcn3_hdmi_audio_init()) {
        audio_notify_hdmi_ready();
    }

    return 1;
}

static int dcn3_hdmi_revert_locked(int gpu_idle, u32 scdc_clear_pclk_khz, int *pipe_latched_out)
{
    if (!dcn314_hdmi_has_baseline()) {
        if (pipe_latched_out) {
            *pipe_latched_out = 0;
        }

        return 0;
    }

    u32 restore_pclk_khz = s_hdmi_current_pclk_khz;

    if (scdc_clear_pclk_khz > restore_pclk_khz) {
        restore_pclk_khz = scdc_clear_pclk_khz;
    }

    if (s_hdmi_max_attempted_pclk_khz > restore_pclk_khz) {
        restore_pclk_khz = s_hdmi_max_attempted_pclk_khz;
    }

    int restore = dcn314_hdmi_restore_baseline(restore_pclk_khz);
    int pipe_restored = (restore == HDMI_RESTORE_OK || restore == HDMI_RESTORE_PIPE_ONLY);
    int scdc_ok = (restore == HDMI_RESTORE_OK);

    /* Even if SCDC failed, the baseline pipe registers were written, so synchronize driver
     * dimensions/pitch/buffers to baseline while keeping timing_modified=1 and restore_pending=1.
     */
    return dcn3_hdmi_commit_baseline_state_locked(gpu_idle, pipe_restored, scdc_ok,
                                                  pipe_latched_out);
}

static int dcn3_revert_timing_locked(int force, int free_old_allocs)
{
    if (s_hw_info.is_phoenix && dcn314_hdmi_has_baseline()) {
        if (!force && !s_timing_modified) {
            return 1;
        }

        return dcn3_hdmi_revert_locked(free_old_allocs, s_hdmi_current_pclk_khz, NULL);
    }

    /* FIXDISP-2: allow reverting to UEFI baseline even after GPU compositor fallback
       (s_disp_active == 0) as long as s_orig_regs is valid. */
    if (!s_orig_regs.valid) {
        return 0;
    }

    if (!force && !s_timing_modified) {
        u32 live_d = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
        if ((live_d & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) ==
                (s_orig_regs.dentist & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) &&
            ((live_d >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
             DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) ==
                ((s_orig_regs.dentist >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
                 DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK)) {
            return 1;
        }
    }

    const Dcn3SavedRegs *r = &s_orig_regs;

    int rc = dcn3_program_raw_timing(
        r->otg, r->fe, 0u, r->dentist, r->h_total, r->h_blank, r->h_sync_a, r->h_sync_cntl,
        r->v_total, r->v_total_min, r->v_total_max, r->v_total_ctrl, r->v_blank, r->v_sync_a,
        r->v_sync_cntl, r->vstartup, r->vtg_cntl, r->pix_rate_cntl, r->dto_phase, r->dto_modulo,
        r->msa1, r->msa2, r->msa3, r->msa4, r->vid_m & DP0_DP_VID_M__DP_VID_M_MASK,
        r->vid_n & DP0_DP_VID_N__DP_VID_N_MASK, r->vid_timing);
    if (rc > 0) {
        u32 live_d = ip_r32(HWID_DMU, 1, DCN3_DENTIST_DISPCLK_CNTL);
        int dentist_match = ((live_d & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) ==
                             (r->dentist & DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK)) &&
                            (((live_d >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
                              DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK) ==
                             ((r->dentist >> DENTIST_DISPCLK_CNTL__DENTIST_DPPCLK_WDIVIDER__SHIFT) &
                              DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER_MASK));
        s_timing_modified = dentist_match ? 0 : 1;
        s_disp_restore_pending = 0;
        kprintf("amdgpu: reverted DCN3 timing to UEFI baseline (%u Hz, vtot=%u)\n", s_disp_hz,
                s_disp_vtotal);
        return 1;
    }

    s_disp_restore_pending = 1;
    return 0;
}

int amdgpu_disp_has_baseline(void)
{
    return (s_orig_regs.valid || dcn314_hdmi_has_baseline()) ? 1 : 0;
}

int amdgpu_disp_restore_pending(void) { return s_disp_restore_pending ? 1 : 0; }

int amdgpu_disp_revert_timing_timeout(u32 timeout_ms)
{
    if ((!s_orig_regs.valid && !dcn314_hdmi_has_baseline()) || !s_timing_modified) {
        return 1;
    }

    /* DISP-3: global lock order is always smu_enter() BEFORE s_disp_mtx. */
    if (!smu_enter_timeout(timeout_ms)) {
        kprintf("amdgpu: kexec display timing revert timed out waiting for SMU lock\n");
        return 0;
    }

    if (!kmutex_lock_timeout(&s_disp_mtx, timeout_ms)) {
        smu_leave();
        kprintf("amdgpu: kexec display timing revert timed out waiting for display lock\n");
        return 0;
    }

    int readback_idle = disp_modeset_wait_readback((u64)timeout_ms * 1000ull);
    s_disp_modeset_busy = 1;
    int gpu_idle = readback_idle && disp_wait_gpu_idle_for_revert(DISP_FLIP_WAIT_MS, timeout_ms);
    int ok = dcn3_revert_timing_locked(0, gpu_idle);
    disp_modeset_end();
    kmutex_unlock(&s_disp_mtx);
    smu_leave();
    return ok;
}

int amdgpu_disp_revert_timing(void)
{
    if (!s_orig_regs.valid && !dcn314_hdmi_has_baseline()) {
        return 0;
    }

    /* DISP-3: global lock order is always smu_enter() BEFORE s_disp_mtx. */
    smu_enter();
    kmutex_lock(&s_disp_mtx);

    int readback_idle = disp_modeset_wait_readback(DISP_READBACK_WAIT_US);
    s_disp_modeset_busy = 1;
    int gpu_idle =
        readback_idle && disp_wait_gpu_idle_for_revert(DISP_FLIP_WAIT_MS, DISP_COMP_WAIT_MS);
    int ok = dcn3_revert_timing_locked(0, gpu_idle);
    disp_modeset_end();
    kmutex_unlock(&s_disp_mtx);
    smu_leave();
    return ok;
}

int amdgpu_disp_get_rates(u32 *out_rates, int max_rates)
{
    if (!out_rates || max_rates <= 0) {
        return 0;
    }

    if (!s_disp_active) {
        out_rates[0] = 60u;
        return 1;
    }

    dcn3_discover_modes();
    int n = 0;

    if (s_hdmi_active) {
        if (!dcn314_hdmi_has_baseline()) {
            out_rates[0] = amdgpu_disp_hz();
            return 1;
        }

        for (int i = 0; i < s_num_modes && n < max_rates; i++) {
            if (!s_modes[i].link_ok || s_modes[i].h_active != s_disp_w ||
                s_modes[i].v_active != s_disp_h) {
                continue;
            }

            int is_duplicate = 0;

            for (int rate_index = 0; rate_index < n; rate_index++) {
                if (out_rates[rate_index] == s_modes[i].hz) {
                    is_duplicate = 1;
                    break;
                }
            }

            if (!is_duplicate) {
                out_rates[n++] = s_modes[i].hz;
            }
        }
    } else {
        for (int i = 0; i < s_num_modes && n < max_rates; i++) {
            if (s_modes[i].h_active == s_native_w && s_modes[i].v_active == s_native_h &&
                s_modes[i].link_ok) {
                out_rates[n++] = s_modes[i].hz;
            }
        }
    }

    if (n == 0) {
        out_rates[0] = amdgpu_disp_hz();
        n = 1;
    }

    return n;
}

int amdgpu_disp_set_refresh(u32 target_hz)
{
    if (!s_disp_active || target_hz < DISP_MIN_REFRESH_HZ || target_hz > DISP_MAX_REFRESH_HZ) {
        return 0;
    }

    if (s_hw_info.is_phoenix && s_hdmi_active) {
        if (!dcn314_hdmi_has_baseline()) {
            return 0;
        }

        return amdgpu_disp_set_mode(s_disp_w, s_disp_h, target_hz, NULL, 0u);
    }

    if (!s_hw_info.is_navi21) {
        return 0;
    }

    /* DISP-3: global lock order is always smu_enter() BEFORE s_disp_mtx. */
    smu_enter();
    kmutex_lock(&s_disp_mtx);
    int ret = 0;

    if (!s_disp_active) {
        goto out;
    }

    dcn3_discover_modes();

    if (!s_orig_regs.valid || !s_dp_link_rate_khz || !s_dispclk_hz) {
        goto out;
    }

    /* If requesting baseline UEFI Hz (e.g. 60 Hz), restore exact saved registers! */
    const Dcn3Timing *exact_match =
        amdgpu_hdmi_find_timing(s_modes, s_num_modes, s_native_w, s_native_h, target_hz);

    if (target_hz == s_orig_regs.hz ||
        (!exact_match && hz_within_tolerance(target_hz, s_orig_regs.hz, DISP_HZ_MATCH_TOLERANCE))) {
        ret = dcn3_revert_timing_locked(0, 1);
        goto out;
    }

    const Dcn3Timing *m = exact_match;

    if (!m) {
        kprintf(
            "amdgpu: no safe %ux%u @ %u Hz timing fits current DP link (max pclk %u.%02u MHz)\n",
            s_native_w, s_native_h, target_hz, s_dp_max_pclk_khz / 1000u,
            (s_dp_max_pclk_khz % 1000u) / 10u);
        goto out;
    }

    u32 h_blank_start = m->h_total - m->h_front_porch;
    u32 h_blank_end = h_blank_start - m->h_active;
    u32 v_blank_start = m->v_total - m->v_front_porch;
    u32 v_blank_end = v_blank_start - m->v_active;
    u32 h_polarity = m->h_sync_positive ? 0u : 1u;
    u32 v_polarity = m->v_sync_positive ? 0u : 1u;

    u32 h_sync_cntl =
        (s_orig_regs.h_sync_cntl & ~OTG0_OTG_H_SYNC_A_CNTL__OTG_H_SYNC_A_POL_MASK) | h_polarity;
    u32 v_sync_cntl =
        (s_orig_regs.v_sync_cntl & ~OTG0_OTG_V_SYNC_A_CNTL__OTG_V_SYNC_A_POL_MASK) | v_polarity;

    u32 vstartup = s_orig_regs.vstartup;
    if ((vstartup & OTG0_OTG_VSTARTUP_PARAM__VSTARTUP_START_MASK) > v_blank_end - 2u &&
        v_blank_end > 4u) {
        vstartup = (vstartup & ~OTG0_OTG_VSTARTUP_PARAM__VSTARTUP_START_MASK) | (v_blank_end - 2u);
    }

    u32 msa1 = (m->h_total << 16) | (m->v_total & 0xFFFFu);
    u32 msa2 = (h_blank_end << 16) | (v_blank_end & 0xFFFFu);
    u32 msa3 = (h_polarity << DP0_DP_MSA_TIMING_PARAM3__DP_MSA_HSYNCPOLARITY__SHIFT) |
               ((m->h_sync_width & DP0_DP_MSA_TIMING_PARAM3__DP_MSA_VSYNCWIDTH_MASK)
                << DCN3_REG_HI16_SHIFT) |
               (v_polarity << DP0_DP_MSA_TIMING_PARAM3__DP_MSA_VSYNCPOLARITY__SHIFT) |
               (m->v_sync_width & DP0_DP_MSA_TIMING_PARAM3__DP_MSA_VSYNCWIDTH_MASK);
    u32 msa4 = (m->h_active << 16) | (m->v_active & 0xFFFFu);

    u32 vid_n = 0x8000u;
    u32 vid_m = (u32)(((u64)vid_n * (u64)m->pclk_khz) / (u64)s_dp_link_rate_khz);
    u32 dto_phase = m->pclk_khz * 1000u;

    /* Exact optc1_set_vtg_params: VCOUNT_INIT = v_blank_start, FP2 = 0 if vstartup <= v_blank_end.
     */
    u32 vstart_lines = vstartup & OTG0_OTG_VSTARTUP_PARAM__VSTARTUP_START_MASK;
    i32 vline_start = (i32)v_blank_end - (i32)vstart_lines + 1;
    u32 v_fp2 = (vline_start < 0) ? (u32)(-vline_start) : 0u;
    u32 vtg_reg = ((v_blank_start & VTG0_CONTROL__VTG0_FP2_MASK) << 16) |
                  (v_fp2 & VTG0_CONTROL__VTG0_FP2_MASK);

    kprintf("amdgpu: switching %ux%u -> %u Hz (%s, pclk=%u.%02u MHz, tot=%ux%u, vtg_init=%u, "
            "M=%u/N=%u)...\n",
            m->h_active, m->v_active, m->hz, m->from_edid ? "EDID" : "synth", m->pclk_khz / 1000u,
            (m->pclk_khz % 1000u) / 10u, m->h_total, m->v_total, v_blank_start, vid_m, vid_n);

    int was_modified = s_timing_modified;
    int rc = dcn3_program_raw_timing(
        s_disp_otg, s_dp_fe, m->pclk_khz, 0u, m->h_total - 1u,
        (h_blank_end << DCN3_REG_HI16_SHIFT) | (h_blank_start & DCN3_OTG_TOTAL_MASK),
        (m->h_sync_width << DCN3_REG_HI16_SHIFT), h_sync_cntl, m->v_total - 1u, m->v_total - 1u,
        m->v_total - 1u, s_orig_regs.v_total_ctrl,
        (v_blank_end << DCN3_REG_HI16_SHIFT) | (v_blank_start & DCN3_OTG_TOTAL_MASK),
        (m->v_sync_width << DCN3_REG_HI16_SHIFT), v_sync_cntl, vstartup, vtg_reg,
        s_orig_regs.pix_rate_cntl | OTG0_PIXEL_RATE_CNTL__DP_DTO0_ENABLE_MASK, dto_phase,
        s_dispclk_hz, msa1, msa2, msa3, msa4, vid_m, vid_n, s_orig_regs.vid_timing);

    if (rc <= 0) {
        if (rc == -2 && (was_modified || s_timing_modified)) {
            kprintf("amdgpu: modeset to %u Hz and previous-timing restore failed; reverting to "
                    "UEFI baseline...\n",
                    m->hz);
            dcn3_revert_timing_locked(1, 1);
        }

        goto out;
    }

    s_timing_modified = 1;
    s_disp_restore_pending = 0;

    u32 live_m = ip_r32(HWID_DMU, 2, DCN3_DP_VID_M(s_dp_fe)) & DP0_DP_VID_M__DP_VID_M_MASK;
    u32 live_n = ip_r32(HWID_DMU, 2, DCN3_DP_VID_N(s_dp_fe)) & DP0_DP_VID_N__DP_VID_N_MASK;
    kprintf("amdgpu: display now %ux%u @ %u Hz (live M=%u N=%u, steer=0x%x)\n", s_disp_w, s_disp_h,
            s_disp_hz, live_m, live_n, ip_r32(HWID_DMU, 2, DCN3_DP_STEER_FIFO(s_dp_fe)));
    ret = 1;
out:
    kmutex_unlock(&s_disp_mtx);
    smu_leave();
    return ret;
}

void amdgpu_disp_cmd_hz_list(void)
{
    if (!s_disp_active) {
        kprintf("  GPU display backend not active.\n");
        return;
    }

    dcn3_discover_modes();
    kprintf("  Monitor: \"%s\"  active=%ux%u @ %u Hz  link=%u kHz x%u  DISPCLK=%u MHz  "
            "max_pclk=%u.%02u MHz\n",
            s_mon_name[0] ? s_mon_name : "Unknown", s_disp_w, s_disp_h, amdgpu_disp_hz(),
            s_dp_link_rate_khz, s_dp_lanes, s_dispclk_hz / 1000000u, s_dp_max_pclk_khz / 1000u,
            (s_dp_max_pclk_khz % 1000u) / 10u);

    for (int i = 0; i < s_num_modes; i++) {
        const Dcn3Timing *m = &s_modes[i];

        if (m->h_active != s_native_w || m->v_active != s_native_h) {
            continue;
        }

        kprintf("    %ux%u @ %3u Hz  pclk=%u.%02u MHz  tot=%ux%u  [%s] %s\n", m->h_active,
                m->v_active, m->hz, m->pclk_khz / 1000u, (m->pclk_khz % 1000u) / 10u, m->h_total,
                m->v_total, m->from_edid ? "EDID " : "synth",
                m->link_ok ? "READY" : "(needs HBR3+DISPCLK)");
    }

    kprintf("  Usage: gpu hz <rate> | gpu hz list | gpu hz revert\n");
}

void amdgpu_disp_get_info(char *mon_out, usize mon_cap, char *link_out, usize link_cap,
                          u32 *native_w, u32 *native_h, u32 *native_hz)
{
    if (s_disp_active) {
        dcn3_discover_modes();
    }

    if (mon_out && mon_cap) {
        kstrlcpy(mon_out,
                 s_mon_name[0] ? s_mon_name
                               : (s_disp_active ? (s_hw_info.is_phoenix ? "AMD Radeon Display"
                                                                        : "DisplayPort Monitor")
                                                : "UEFI GOP Display"),
                 mon_cap);
    }

    if (link_out && link_cap) {
        if (s_disp_active && s_dp_link_rate_khz && s_dp_lanes) {
            const char *rn = "DP";

            if (s_dp_link_rate_khz == 162000u) {
                rn = "RBR";
            } else if (s_dp_link_rate_khz == 270000u) {
                rn = "HBR";
            } else if (s_dp_link_rate_khz == 540000u) {
                rn = "HBR2";
            } else if (s_dp_link_rate_khz == 810000u) {
                rn = "HBR3";
            }

            ksnprintf(link_out, link_cap, "DisplayPort %s x%u (DCN 3.0)", rn, s_dp_lanes);
        } else if (s_disp_active && s_hdmi_active) {
            kstrlcpy(link_out, "HDMI TMDS (DCN 3.1.4)", link_cap);
        } else if (s_disp_active && s_hw_info.is_phoenix) {
            kstrlcpy(link_out, "DCN 3.1.4 (UEFI Mode)", link_cap);
        } else {
            kstrlcpy(link_out, "UEFI GOP Framebuffer", link_cap);
        }
    }

    if (native_w) {
        if (s_hdmi_active && s_hdmi_edid_width) {
            *native_w = s_hdmi_edid_width;
        } else {
            *native_w = s_native_w ? s_native_w : (u32)g_boot.fb_width;
        }
    }

    if (native_h) {
        if (s_hdmi_active && s_hdmi_edid_height) {
            *native_h = s_hdmi_edid_height;
        } else {
            *native_h = s_native_h ? s_native_h : (u32)g_boot.fb_height;
        }
    }

    if (native_hz) {
        if (s_hdmi_active && s_hdmi_edid_hz) {
            *native_hz = s_hdmi_edid_hz;
        } else {
            *native_hz = s_orig_regs.valid ? s_orig_regs.hz : amdgpu_disp_hz();
        }
    }
}

u32 amdgpu_disp_pitch(void) { return s_disp_pitch; }

void amdgpu_disp_get_boot_mode(u32 *width_out, u32 *height_out, u32 *hz_out)
{
    if (s_disp_active) {
        dcn3_discover_modes();
    }

    if (dcn314_hdmi_has_baseline()) {
        dcn314_hdmi_get_baseline_mode(width_out, height_out, NULL, hz_out, NULL, NULL);
        return;
    }

    if (width_out) {
        *width_out = (u32)g_boot.fb_width;
    }

    if (height_out) {
        *height_out = (u32)g_boot.fb_height;
    }

    if (hz_out) {
        if (s_orig_regs.valid && s_orig_regs.hz) {
            *hz_out = s_orig_regs.hz;
        } else if (s_disp_boot_hz) {
            *hz_out = s_disp_boot_hz;
        } else {
            *hz_out = amdgpu_disp_hz();
        }
    }
}

void amdgpu_disp_get_live_mode(u32 *width_out, u32 *height_out, u32 *hz_out)
{
    if (width_out) {
        *width_out = (s_disp_active && s_disp_w) ? s_disp_w : (u32)g_boot.fb_width;
    }

    if (height_out) {
        *height_out = (s_disp_active && s_disp_h) ? s_disp_h : (u32)g_boot.fb_height;
    }

    if (hz_out) {
        *hz_out = amdgpu_disp_hz();
    }
}

static int dcn3_hdmi_target_is_baseline(u32 width, u32 height, u32 hz, u32 base_width,
                                        u32 base_height, u32 base_hz, const Dcn3Timing *match)
{
    if (width != base_width || height != base_height) {
        return 0;
    }

    if (hz == 0u || hz == base_hz) {
        return 1;
    }

    return (!match || match->hz == base_hz) &&
           hz_within_tolerance(hz, base_hz, DISP_HZ_MATCH_TOLERANCE);
}

/* Pick the smallest hardware HDMI mode large enough to hold a scaled viewport of (width x height),
 * preferring the UEFI baseline mode first when it fits. */
static const Dcn3Timing *dcn3_find_hdmi_container(u32 width, u32 height, u32 hz, u32 base_width,
                                                  u32 base_height, u32 base_hz,
                                                  int *use_baseline_out)
{
    *use_baseline_out = 0;

    if (width <= base_width && height <= base_height &&
        (hz == 0u || hz == base_hz || hz_within_tolerance(hz, base_hz, DISP_HZ_MATCH_TOLERANCE))) {
        *use_baseline_out = 1;
        return NULL;
    }

    const Dcn3Timing *best = NULL;
    u64 best_area = 0ull;

    for (int i = 0; i < s_num_modes; i++) {
        const Dcn3Timing *entry = &s_modes[i];

        if (!entry->link_ok || entry->h_active < width || entry->v_active < height) {
            continue;
        }

        if (hz != 0u && entry->hz != hz &&
            !hz_within_tolerance(entry->hz, hz, DISP_HZ_MATCH_TOLERANCE)) {
            continue;
        }

        u64 area = (u64)entry->h_active * (u64)entry->v_active;
        int prefer = 0;

        if (!best || area < best_area) {
            prefer = 1;
        } else if (area == best_area) {
            if (hz != 0u && entry->hz == hz && best->hz != hz) {
                prefer = 1;
            } else if (hz == 0u && entry->hz == DISP_DEFAULT_HZ && best->hz != DISP_DEFAULT_HZ) {
                prefer = 1;
            }
        }

        if (prefer) {
            best = entry;
            best_area = area;
        }
    }

    return best;
}

int amdgpu_disp_can_set_mode(u32 width, u32 height)
{
    if (!s_disp_active || width < (u32)DISP_MIN_MODE_WIDTH || height < (u32)DISP_MIN_MODE_HEIGHT) {
        return 0;
    }

    dcn3_discover_modes();

    if (!s_hw_info.is_phoenix || !s_hdmi_active || !dcn314_hdmi_has_baseline()) {
        return width <= s_native_w && height <= s_native_h;
    }

    u32 base_width = 0u;
    u32 base_height = 0u;
    u32 base_hz = DISP_DEFAULT_HZ;
    dcn314_hdmi_get_baseline_mode(&base_width, &base_height, NULL, &base_hz, NULL, NULL);

    if (width <= base_width && height <= base_height) {
        return 1;
    }

    int use_baseline = 0;
    return amdgpu_hdmi_find_timing(s_modes, s_num_modes, width, height, 0u) != NULL ||
           dcn3_find_hdmi_container(width, height, 0u, base_width, base_height, base_hz,
                                    &use_baseline) != NULL;
}

u32 amdgpu_disp_expected_pitch(u32 width, u32 height, u32 hz)
{
    if (!s_disp_active) {
        return s_disp_pitch ? s_disp_pitch : width;
    }

    dcn3_discover_modes();

    if (!s_hw_info.is_phoenix || !s_hdmi_active || !dcn314_hdmi_has_baseline()) {
        return s_disp_pitch;
    }

    u32 base_width = 0u;
    u32 base_height = 0u;
    u32 base_pitch = s_disp_pitch;
    u32 base_hz = DISP_DEFAULT_HZ;
    dcn314_hdmi_get_baseline_mode(&base_width, &base_height, &base_pitch, &base_hz, NULL, NULL);

    const Dcn3Timing *match = amdgpu_hdmi_find_timing(s_modes, s_num_modes, width, height, hz);

    if (dcn3_hdmi_target_is_baseline(width, height, hz, base_width, base_height, base_hz, match)) {
        return base_pitch;
    }

    if (match) {
        return (match->h_active + (DISP_PITCH_ALIGN - 1u)) & ~(DISP_PITCH_ALIGN - 1u);
    }

    if (width <= s_native_w && height <= s_native_h && (hz == 0u || hz == s_disp_hz)) {
        return s_disp_pitch;
    }

    int use_baseline = 0;
    const Dcn3Timing *container = dcn3_find_hdmi_container(width, height, hz, base_width,
                                                           base_height, base_hz, &use_baseline);

    if (use_baseline) {
        return base_pitch;
    }

    if (container) {
        return (container->h_active + (DISP_PITCH_ALIGN - 1u)) & ~(DISP_PITCH_ALIGN - 1u);
    }

    return s_disp_pitch;
}

static int dcn3_hdmi_alloc_scanout(u32 width, u32 height, u32 *pitch_out, u64 *fb_bytes_out,
                                   u64 *alloc_bytes_out, u64 buf_mc_out[2])
{
    u32 new_pitch = (width + (DISP_PITCH_ALIGN - 1u)) & ~(DISP_PITCH_ALIGN - 1u);
    u64 fb_bytes = (u64)new_pitch * DISP_BYTES_PER_PIXEL * (u64)height;
    u64 alloc_bytes = (fb_bytes + (PSP_1_MEG - 1ull)) & ~(PSP_1_MEG - 1ull);
    u64 offsets[2] = {0ull, 0ull};

    if (fb_bytes == 0ull || fb_bytes > DISP_SCANOUT_MAX_BYTES) {
        return 0;
    }

    kmutex_lock(&s_gpu_mtx);

    for (int i = 0; i < 2; i++) {
        if (!disp_vram_alloc_locked(alloc_bytes, PSP_1_MEG, &offsets[i])) {
            if (i == 1) {
                disp_vram_free_locked(s_fb_start + offsets[0], alloc_bytes);
            }

            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }
    }

    kmutex_unlock(&s_gpu_mtx);

    for (int i = 0; i < 2; i++) {
        if (!sdma0_zero_vram_unlocked(offsets[i], fb_bytes)) {
            kmutex_lock(&s_gpu_mtx);
            disp_vram_free_locked(s_fb_start + offsets[0], alloc_bytes);
            disp_vram_free_locked(s_fb_start + offsets[1], alloc_bytes);
            kmutex_unlock(&s_gpu_mtx);
            return 0;
        }

        buf_mc_out[i] = s_fb_start + offsets[i];
    }

    *pitch_out = new_pitch;
    *fb_bytes_out = fb_bytes;
    *alloc_bytes_out = alloc_bytes;
    return 1;
}

static int dcn3_hdmi_upload_wallpaper(const u32 *wall_pixels, u32 wall_pitch, u32 height,
                                      u64 *new_wallpaper_mc_out, u64 *new_wallpaper_bytes_out)
{
    *new_wallpaper_mc_out = 0ull;
    *new_wallpaper_bytes_out = 0ull;

    if (!wall_pixels || !wall_pitch || !height) {
        return 1;
    }

    u64 wallpaper_bytes = (u64)wall_pitch * (u64)height * DISP_BYTES_PER_PIXEL;
    u64 target_mc = s_disp_wp_mc;

    if (!target_mc || wallpaper_bytes > s_disp_wp_bytes) {
        u64 aligned_bytes = (wallpaper_bytes + ((u64)PAGE_SIZE - 1ull)) & ~((u64)PAGE_SIZE - 1ull);
        u64 wallpaper_offset = 0ull;

        kmutex_lock(&s_gpu_mtx);
        int ok = disp_vram_alloc_locked(aligned_bytes, (u64)PAGE_SIZE, &wallpaper_offset);
        kmutex_unlock(&s_gpu_mtx);

        if (!ok) {
            return 0;
        }

        target_mc = s_fb_start + wallpaper_offset;
        *new_wallpaper_mc_out = target_mc;
        *new_wallpaper_bytes_out = aligned_bytes;
    }

    kmutex_lock(&s_disp_gart_mtx);
    int upload_ok = disp_sdma_h2d_locked_gart(target_mc, wall_pixels, wallpaper_bytes);
    kmutex_unlock(&s_disp_gart_mtx);

    if (!upload_ok && *new_wallpaper_mc_out) {
        kmutex_lock(&s_gpu_mtx);
        disp_vram_free_locked(*new_wallpaper_mc_out, *new_wallpaper_bytes_out);
        kmutex_unlock(&s_gpu_mtx);
        *new_wallpaper_mc_out = 0ull;
        *new_wallpaper_bytes_out = 0ull;
    }

    return upload_ok;
}

static int dcn3_hdmi_revert_to_baseline_locked(const u32 *wall_pixels, u32 wall_pitch,
                                               u32 base_height)
{
    u64 new_wallpaper_mc = 0ull;
    u64 new_wallpaper_bytes = 0ull;
    int wallpaper_ok = dcn3_hdmi_upload_wallpaper(wall_pixels, wall_pitch, base_height,
                                                  &new_wallpaper_mc, &new_wallpaper_bytes);
    int revert_ok = wallpaper_ok && dcn3_hdmi_revert_locked(1, s_hdmi_current_pclk_khz, NULL);

    if (revert_ok && new_wallpaper_mc) {
        kmutex_lock(&s_gpu_mtx);
        disp_replace_wallpaper_locked(new_wallpaper_mc, new_wallpaper_bytes);
        kmutex_unlock(&s_gpu_mtx);
    } else if (!revert_ok && new_wallpaper_mc) {
        kmutex_lock(&s_gpu_mtx);
        disp_vram_free_locked(new_wallpaper_mc, new_wallpaper_bytes);
        kmutex_unlock(&s_gpu_mtx);
    }

    disp_modeset_end();
    return revert_ok;
}

static int dcn3_hdmi_verify_timing_locked(const Dcn3Timing *match, int apply_result,
                                          u32 *measured_hz_out, u64 *frame_us_out)
{
    u64 new_frame_us = 0ull;
    int applied = (apply_result == HDMI_APPLY_OK);
    u32 measured_hz = applied ? dcn3_measure_hz_ex(s_disp_otg, &new_frame_us) : 0u;
    u32 otg_control = ip_r32(HWID_DMU, 2, DCN3_OTG_CONTROL(s_disp_otg));
    int verified = applied && (otg_control & DCN3_OTG_MASTER_EN) &&
                   hz_within_tolerance(measured_hz, match->hz, DISP_HZ_VERIFY_TOLERANCE);

    if (!verified) {
        kprintf("amdgpu: HDMI modeset %ux%u @ %u Hz failed verification (rc=%d otg=0x%x "
                "clk=0x%x pos=0x%x fc=%u vtg=0x%x prc=0x%x meas=%u Hz); rolling back\n",
                match->h_active, match->v_active, match->hz, apply_result, otg_control,
                ip_r32(HWID_DMU, 2, DCN314_OTG_CLOCK_CTRL(s_disp_otg)),
                ip_r32(HWID_DMU, 2, DCN3_OTG_STATUS_POS(s_disp_otg)),
                ip_r32(HWID_DMU, 2, DCN3_OTG_FRAME_COUNT(s_disp_otg)),
                ip_r32(HWID_DMU, 2, DCN314_VTG_CONTROL(s_disp_otg)),
                ip_r32(HWID_DMU, 1, DCN3_OTG_PIXEL_RATE_CNTL(s_disp_otg)), measured_hz);
        return 0;
    }

    *measured_hz_out = measured_hz;
    *frame_us_out = new_frame_us;
    return 1;
}

static void dcn3_hdmi_rollback_failed_mode_locked(int apply_result, u32 attempted_pclk_khz,
                                                  const u64 new_buf_mc[2], u64 new_alloc_bytes,
                                                  u64 new_wallpaper_mc, u64 new_wallpaper_bytes)
{
    int safe_to_free_new_bufs = 1;
    int pipe_latched = 0;

    if (apply_result == HDMI_APPLY_OK) {
        if (!dcn3_hdmi_revert_locked(1, attempted_pclk_khz, &pipe_latched) && !pipe_latched) {
            safe_to_free_new_bufs = 0;
            kprintf("amdgpu: HDMI verification rollback failed; keeping timing_modified=1 and "
                    "deferring scanout VRAM free\n");
        }
    } else if (apply_result == HDMI_APPLY_REVERTED_BASELINE) {
        /* Hardware was already restored to UEFI baseline inside dcn314_hdmi_apply_timing();
         * verify baseline Hz and synchronize driver scanout state. */
        (void)dcn3_hdmi_commit_baseline_state_locked(1, 1, 1, &pipe_latched);
        safe_to_free_new_bufs = pipe_latched;
    } else if (apply_result == HDMI_APPLY_RESTORE_PIPE_ONLY) {
        /* Baseline pipe was restored, but SCDC update failed. Once baseline Hz is verified,
         * the baseline surface is latched and failed target buffers can be freed safely. */
        (void)dcn3_hdmi_commit_baseline_state_locked(1, 1, 0, &pipe_latched);
        safe_to_free_new_bufs = pipe_latched;
        kprintf("amdgpu: HDMI modeset rollback restored baseline pipe, but SCDC clear failed\n");
    } else if (apply_result == HDMI_APPLY_RESTORE_FAILED) {
        /* Baseline pipe restore did not complete; sync driver state to baseline while keeping
         * timing_modified=1 and deferring VRAM release until the next successful restore. */
        (void)dcn3_hdmi_commit_baseline_state_locked(1, 0, 0, &pipe_latched);
        safe_to_free_new_bufs = 0;
        kprintf("amdgpu: HDMI modeset and baseline restore both failed; keeping timing_modified=1 "
                "and deferring scanout VRAM free\n");
    }

    kmutex_lock(&s_gpu_mtx);

    if (safe_to_free_new_bufs) {
        disp_vram_free_locked(new_buf_mc[0], new_alloc_bytes);
        disp_vram_free_locked(new_buf_mc[1], new_alloc_bytes);
    } else {
        disp_hdmi_defer_free_locked(new_buf_mc[0], new_alloc_bytes);
        disp_hdmi_defer_free_locked(new_buf_mc[1], new_alloc_bytes);
    }

    if (new_wallpaper_mc) {
        disp_vram_free_locked(new_wallpaper_mc, new_wallpaper_bytes);
    }

    kmutex_unlock(&s_gpu_mtx);
    disp_modeset_end();
}

static int dcn3_hdmi_apply_and_commit_locked(const Dcn3Timing *match, const u32 *wall_pixels,
                                             u32 wall_pitch)
{
    u32 new_pitch = 0u;
    u64 new_fb_bytes = 0ull;
    u64 new_alloc_bytes = 0ull;
    u64 new_buf_mc[2] = {0ull, 0ull};

    if (!dcn3_hdmi_alloc_scanout(match->h_active, match->v_active, &new_pitch, &new_fb_bytes,
                                 &new_alloc_bytes, new_buf_mc)) {
        kprintf("amdgpu: HDMI modeset %ux%u: VRAM scanout alloc failed\n", match->h_active,
                match->v_active);
        disp_modeset_end();
        return 0;
    }

    u64 new_wallpaper_mc = 0ull;
    u64 new_wallpaper_bytes = 0ull;

    if (!dcn3_hdmi_upload_wallpaper(wall_pixels, wall_pitch, match->v_active, &new_wallpaper_mc,
                                    &new_wallpaper_bytes)) {
        kmutex_lock(&s_gpu_mtx);
        disp_vram_free_locked(new_buf_mc[0], new_alloc_bytes);
        disp_vram_free_locked(new_buf_mc[1], new_alloc_bytes);
        kmutex_unlock(&s_gpu_mtx);
        disp_modeset_end();
        return 0;
    }

    if (match->pclk_khz > s_hdmi_max_attempted_pclk_khz) {
        s_hdmi_max_attempted_pclk_khz = match->pclk_khz;
    }

    int apply_result =
        dcn314_hdmi_apply_timing(s_disp_pipe, s_disp_otg, s_hdmi_be, s_hdmi_fe, s_hdmi_hpd, match,
                                 new_pitch, new_buf_mc[0], s_hdmi_current_pclk_khz);
    u32 measured_hz = 0u;
    u64 new_frame_us = 0ull;

    if (!dcn3_hdmi_verify_timing_locked(match, apply_result, &measured_hz, &new_frame_us)) {
        dcn3_hdmi_rollback_failed_mode_locked(apply_result, match->pclk_khz, new_buf_mc,
                                              new_alloc_bytes, new_wallpaper_mc,
                                              new_wallpaper_bytes);
        return 0;
    }

    Dcn3HdmiCommitParams commit;
    memset(&commit, 0, sizeof commit);
    commit.width = match->h_active;
    commit.height = match->v_active;
    commit.pitch = new_pitch;
    commit.fb_bytes = new_fb_bytes;
    commit.buf_mc[0] = new_buf_mc[0];
    commit.buf_mc[1] = new_buf_mc[1];
    commit.alloc_mc[0] = new_buf_mc[0];
    commit.alloc_mc[1] = new_buf_mc[1];
    commit.alloc_bytes = new_alloc_bytes;
    commit.v_total = match->v_total;
    commit.hz = measured_hz;
    commit.frame_us = new_frame_us;
    commit.pclk_khz = match->pclk_khz;
    commit.timing_modified = 1;
    commit.restore_pending = 0;
    commit.new_wallpaper_mc = new_wallpaper_mc;
    commit.new_wallpaper_bytes = new_wallpaper_bytes;
    commit.clear_modeset_busy = 1;
    commit.old_alloc_action = HDMI_OLD_ALLOC_FREE;
    dcn3_hdmi_commit_mode_locked(&commit);
    sched_wake(&s_disp_readback_busy);
    return 1;
}

static int dcn3_hdmi_switch_hardware_mode(int target_is_baseline, const Dcn3Timing *match,
                                          u32 base_height, const u32 *wall_pixels, u32 wall_pitch)
{
    smu_enter();
    kmutex_lock(&s_disp_mtx);

    if (!s_disp_active || !disp_modeset_begin()) {
        kmutex_unlock(&s_disp_mtx);
        smu_leave();
        return 0;
    }

    int mode_ok = 0;

    if (target_is_baseline) {
        mode_ok = dcn3_hdmi_revert_to_baseline_locked(wall_pixels, wall_pitch, base_height);
    } else {
        mode_ok = dcn3_hdmi_apply_and_commit_locked(match, wall_pixels, wall_pitch);
    }

    kmutex_unlock(&s_disp_mtx);
    smu_leave();

    if (mode_ok && !target_is_baseline) {
        kprintf("amdgpu: DCN 3.1.4 HDMI mode now %ux%u @ %u Hz (pitch=%u pclk=%u.%02u MHz)\n",
                s_disp_w, s_disp_h, s_disp_hz, s_disp_pitch, match->pclk_khz / 1000u,
                (match->pclk_khz % 1000u) / 10u);

        if (dcn3_hdmi_audio_init()) {
            audio_notify_hdmi_ready();
        }
    }

    return mode_ok;
}

int amdgpu_disp_set_mode(u32 width, u32 height, u32 hz, const u32 *wall_pixels, u32 wall_pitch)
{
    if (!s_disp_active) {
        return 0;
    }

    dcn3_discover_modes();

    if (!s_hw_info.is_phoenix || !s_hdmi_active || !dcn314_hdmi_has_baseline()) {
        if (width < 640u || height < 480u || width > s_native_w || height > s_native_h) {
            return 0;
        }

        if (hz != 0u && hz != amdgpu_disp_hz() && !amdgpu_disp_set_refresh(hz)) {
            return 0;
        }

        return amdgpu_disp_set_viewport(width, height, wall_pixels, wall_pitch);
    }

    u32 base_width = 0u;
    u32 base_height = 0u;
    u32 base_hz = DISP_DEFAULT_HZ;
    dcn314_hdmi_get_baseline_mode(&base_width, &base_height, NULL, &base_hz, NULL, NULL);

    const Dcn3Timing *match = amdgpu_hdmi_find_timing(s_modes, s_num_modes, width, height, hz);
    int target_is_baseline =
        dcn3_hdmi_target_is_baseline(width, height, hz, base_width, base_height, base_hz, match);

    /* If hardware is already running the UEFI baseline timing (e.g. leaving a scaled viewport
     * like 1600x900 back to 1080p), only update the MEC0 viewport without tearing down the pipe. */
    if (target_is_baseline && !s_timing_modified && s_native_w == base_width &&
        s_native_h == base_height) {
        return amdgpu_disp_set_viewport(width, height, wall_pixels, wall_pitch);
    }

    /* If no direct hardware HDMI timing matches: scale via MEC0 inside the current mode when it
     * fits (at the active rate), or first switch hardware to a container mode large enough to
     * scale from (e.g. 1080p baseline for 1600x900 from 720p, or 4K for 2560x1440). */
    if (!target_is_baseline && !match) {
        int hz_matches_current = (hz == 0u || hz == s_disp_hz);

        if (!s_disp_restore_pending && width <= s_native_w && height <= s_native_h &&
            hz_matches_current) {
            return amdgpu_disp_set_viewport(width, height, wall_pixels, wall_pitch);
        }

        int use_baseline = 0;
        const Dcn3Timing *container = dcn3_find_hdmi_container(width, height, hz, base_width,
                                                               base_height, base_hz, &use_baseline);

        if (!use_baseline && !container) {
            return 0;
        }

        if (!dcn3_hdmi_switch_hardware_mode(use_baseline, container, base_height, NULL, 0u)) {
            return 0;
        }

        if (!amdgpu_disp_set_viewport(width, height, wall_pixels, wall_pitch)) {
            if (!use_baseline) {
                (void)amdgpu_disp_revert_timing();
            }

            return 0;
        }

        return 1;
    }

    u32 target_hz = target_is_baseline ? base_hz : match->hz;

    if (!(target_is_baseline && s_timing_modified) && width == s_native_w && height == s_native_h &&
        !s_disp_scaled &&
        (hz == 0u || s_disp_hz == hz ||
         (target_hz == s_disp_hz && hz_within_tolerance(hz, s_disp_hz, DISP_HZ_MATCH_TOLERANCE)))) {
        return 1;
    }

    return dcn3_hdmi_switch_hardware_mode(target_is_baseline, match, base_height, wall_pixels,
                                          wall_pitch);
}

void amdgpu_disp_cmd_mode_list(void)
{
    if (!s_disp_active) {
        kprintf("  GPU display backend not active.\n");
        return;
    }

    dcn3_discover_modes();
    kprintf("  Monitor: \"%s\"  active=%ux%u @ %u Hz (pitch=%u)\n",
            s_mon_name[0] ? s_mon_name : "Unknown", s_disp_w, s_disp_h, amdgpu_disp_hz(),
            s_disp_pitch);

    for (int i = 0; i < s_num_modes; i++) {
        const Dcn3Timing *entry = &s_modes[i];

        kprintf("    %4ux%-4u @ %3u Hz  pclk=%u.%02u MHz  tot=%ux%u  [%s] %s\n", entry->h_active,
                entry->v_active, entry->hz, entry->pclk_khz / 1000u,
                (entry->pclk_khz % 1000u) / 10u, entry->h_total, entry->v_total,
                entry->from_edid ? "EDID " : "synth", entry->link_ok ? "READY" : "(>TMDS)");
    }

    kprintf("  Usage: gpu mode <WxH[@Hz]> | gpu mode list | gpu mode revert\n");
}

int amdgpu_disp_set_viewport(u32 w, u32 h, const u32 *wall_px, u32 wall_pitch)
{
    if (!s_disp_active || !s_native_w || !s_native_h) {
        return 0;
    }

    if (w < 640u || h < 480u || w > s_native_w || h > s_native_h) {
        return 0;
    }

    w &= ~1u;
    h &= ~1u;

    kmutex_lock(&s_disp_mtx);

    if (!s_disp_active || !s_native_w || !s_native_h || w > s_native_w || h > s_native_h ||
        !disp_modeset_begin()) {
        kmutex_unlock(&s_disp_mtx);
        return 0;
    }

    int scaled = (w != s_native_w || h != s_native_h);
    u32 rec_x = 0, rec_y = 0, rec_w = s_native_w, rec_h = s_native_h;

    if (scaled) {
        /* Lazily allocate persistent logical compositor buffer in VRAM (same pitch as native). */
        int log_fresh = 0;

        if (!s_disp_log_mc || s_disp_log_bytes < s_native_fb_bytes) {
            u64 need = (s_native_fb_bytes + ((u64)PAGE_SIZE - 1ull)) & ~((u64)PAGE_SIZE - 1ull);
            u64 off = 0;
            kmutex_lock(&s_gpu_mtx);

            int alloc_ok = disp_vram_alloc_locked(need, (u64)PAGE_SIZE, &off);
            if (alloc_ok) {
                s_disp_log_mc = s_fb_start + off;
                s_disp_log_bytes = need;
                log_fresh = 1;
            }

            kmutex_unlock(&s_gpu_mtx);

            if (!alloc_ok) {
                kprintf("amdgpu: set_viewport: logical VRAM alloc failed (%llu B)\n", need);
                disp_modeset_end();
                kmutex_unlock(&s_disp_mtx);
                return 0;
            }
        }

        /* Compute largest aspect-preserving destination rect inside native panel. */
        if ((u64)w * (u64)s_native_h >= (u64)h * (u64)s_native_w) {
            rec_w = s_native_w;
            rec_h = (u32)(((u64)h * (u64)s_native_w) / (u64)w) & ~1u;
        } else {
            rec_h = s_native_h;
            rec_w = (u32)(((u64)w * (u64)s_native_h) / (u64)h) & ~1u;
        }

        if (rec_w < w) {
            rec_w = w;
        }

        if (rec_h < h) {
            rec_h = h;
        }

        if (rec_w > s_native_w) {
            rec_w = s_native_w;
        }

        if (rec_h > s_native_h) {
            rec_h = s_native_h;
        }

        rec_x = ((s_native_w - rec_w) / 2u) & ~1u;
        rec_y = ((s_native_h - rec_h) / 2u) & ~1u;

        /* Clear the logical surface and the currently non-visible back scanout buffer
           first; clear the visible front buffer last (after wallpaper upload succeeds) so
           any failure before commit leaves the visible desktop intact. */
        u64 log_zero_bytes = log_fresh ? s_disp_log_bytes : (s_disp_row_bytes * (u64)h);

        int back_idx = s_disp_front ^ 1;
        if (!sdma0_zero_vram_unlocked(s_disp_log_mc - s_fb_start, log_zero_bytes) ||
            !sdma0_zero_vram_unlocked(s_disp_buf_mc[back_idx] - s_fb_start, s_native_fb_bytes)) {
            s_disp_modeset_busy = 0;
            sched_wake(&s_disp_readback_busy);
            kmutex_unlock(&s_disp_mtx);
            return 0;
        }
    }

    /* Upload fresh wallpaper at (w x h) into existing resident s_disp_wp_mc. */
    if (wall_px && wall_pitch && s_disp_wp_mc) {
        u64 wp_bytes = (u64)wall_pitch * (u64)h * 4ull;
        if (wp_bytes <= s_disp_wp_bytes) {
            kmutex_lock(&s_disp_gart_mtx);
            int wp_ok = disp_sdma_h2d_locked_gart(s_disp_wp_mc, wall_px, wp_bytes);
            kmutex_unlock(&s_disp_gart_mtx);

            if (!wp_ok) {
                s_disp_modeset_busy = 0;
                sched_wake(&s_disp_readback_busy);
                kmutex_unlock(&s_disp_mtx);
                return 0;
            }
        }
    }

    if (scaled) {
        if (!sdma0_zero_vram_unlocked(s_disp_buf_mc[s_disp_front] - s_fb_start,
                                      s_native_fb_bytes)) {
            s_disp_modeset_busy = 0;
            sched_wake(&s_disp_readback_busy);
            kmutex_unlock(&s_disp_mtx);
            return 0;
        }
    }

    kmutex_lock(&s_gpu_mtx);
    s_disp_scaled = scaled;
    s_disp_rec_x = rec_x;
    s_disp_rec_y = rec_y;
    s_disp_rec_w = rec_w;
    s_disp_rec_h = rec_h;
    s_disp_w = w;
    s_disp_h = h;
    s_disp_fb_bytes = s_disp_row_bytes * (u64)h;
    s_disp_geom_gen++;
    s_disp_modeset_busy = 0;
    kmutex_unlock(&s_gpu_mtx);
    sched_wake(&s_disp_readback_busy);
    kmutex_unlock(&s_disp_mtx);

    kprintf("amdgpu: MEC0 viewport %ux%u -> (%u,%u %ux%u) %s\n", w, h, rec_x, rec_y, rec_w, rec_h,
            !scaled ? "native" : ((rec_w == w && rec_h == h) ? "1:1" : "bilinear"));
    return 1;
}
