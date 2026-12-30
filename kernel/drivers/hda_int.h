/* hda_int.h -- Internal contract between the HDA controller/bus transport
 * driver (hda.c) and the HDA codec/widget routing driver (hda_codec.c).
 *
 * Separation of concerns:
 *   - audio.c     : hardware-agnostic mixer, resampler, streams, backend registry
 *   - hda.c       : PCI HDA controller discovery, MMIO/CORB/RIRB transport, BDL DMA, IRQs
 *   - hda_codec.c : AFG widget graph traversal, analog/Realtek & digital HDMI/DP codecs
 */
#pragma once
#include "audio.h"
#include "disk.h"

/* HDA controller MMIO registers */
#define HDA_GCAP      0x00u /* u16 */
#define HDA_VMIN      0x02u /* u8 */
#define HDA_VMAJ      0x03u /* u8 */
#define HDA_GCTL      0x08u /* u32 */
#define HDA_WAKEEN    0x0Cu /* u16 */
#define HDA_STATESTS  0x0Eu /* u16 */
#define HDA_INTCTL    0x20u /* u32 */
#define HDA_INTSTS    0x24u /* u32 */
#define HDA_CORBLBASE 0x40u /* u32 */
#define HDA_CORBUBASE 0x44u /* u32 */
#define HDA_CORBWP    0x48u /* u16 */
#define HDA_CORBRP    0x4Au /* u16 */
#define HDA_CORBCTL   0x4Cu /* u8 */
#define HDA_CORBSTS   0x4Du /* u8 */
#define HDA_CORBSIZE  0x4Eu /* u8 */
#define HDA_RIRBLBASE 0x50u /* u32 */
#define HDA_RIRBUBASE 0x54u /* u32 */
#define HDA_RIRBWP    0x58u /* u16 */
#define HDA_RINTCNT   0x5Au /* u16 */
#define HDA_RIRBCTL   0x5Cu /* u8 */
#define HDA_RIRBSTS   0x5Du /* u8 */
#define HDA_RIRBSIZE  0x5Eu /* u8 */
#define HDA_ICW       0x60u /* u32: Immediate Command Write */
#define HDA_IRR       0x64u /* u32: Immediate Response Read */
#define HDA_ICS       0x68u /* u16: Immediate Command Status */

/* Stream Descriptor registers (base = 0x80 + stream_index * 0x20) */
#define SD_CTL        0x00u
#define SD_STS        0x03u
#define SD_LPIB       0x04u
#define SD_CBL        0x08u
#define SD_LVI        0x0Cu
#define SD_FMT        0x12u
#define SD_BDPL       0x18u
#define SD_BDPU       0x1Cu

#define SD_CTL_SRST   (1u << 0)
#define SD_CTL_RUN    (1u << 1)
#define SD_CTL_IOCE   (1u << 2)
#define SD_CTL_FEIE   (1u << 3)
#define SD_CTL_DEIE   (1u << 4)
#define SD_CTL_STREAM_TAG_SHIFT 20
#define SD_STS_BCIS   (1u << 2)
#define SD_STS_FIFOE  (1u << 3)
#define SD_STS_DESE   (1u << 4)

/* HDA controller register bits */
#define AZX_GCAP_ISS          0x0F00u
#define AZX_GCAP_OSS          0xF000u
#define AZX_GCTL_RESET        (1u << 0)
#define AZX_INT_GLOBAL_EN     (1u << 31)
#define AZX_CORBCTL_RUN       0x02u
#define AZX_RBCTL_DMA_EN      0x02u
#define RIRB_INT_MASK         0x05u
#define AZX_IRS_BUSY          (1u << 0)
#define AZX_IRS_VALID         (1u << 1)
#define HDA_MAX_CODEC_ADDRESS 15

/* HDA codec verbs (12-bit verb IDs, shifted << 8 into 20-bit verb_payload) */
#define AC_VERB_GET_STREAM_FORMAT       0x0A00u
#define AC_VERB_GET_AMP_GAIN_MUTE       0x0B00u
#define AC_VERB_PARAMETERS              0x0F00u
#define AC_VERB_GET_CONNECT_LIST        0x0F02u
#define AC_VERB_GET_CONV                0x0F06u
#define AC_VERB_GET_PIN_WIDGET_CONTROL  0x0F07u
#define AC_VERB_GET_PIN_SENSE           0x0F09u
#define AC_VERB_GET_EAPD_BTLENABLE      0x0F0Cu
#define AC_VERB_GET_DIGI_CONVERT_1      0x0F0Du
#define AC_VERB_GET_CONFIG_DEFAULT      0x0F1Cu
#define AC_VERB_GET_HDMI_DIP_SIZE       0x0F2Eu
#define AC_VERB_GET_HDMI_ELDD           0x0F2Fu
#define AC_VERB_GET_HDMI_DIP_XMIT       0x0F32u
#define AC_VERB_SET_STREAM_FORMAT       0x0200u
#define AC_VERB_SET_AMP_GAIN_MUTE       0x0300u
#define AC_VERB_SET_CONNECT_SEL         0x0701u
#define AC_VERB_SET_POWER_STATE         0x0705u
#define AC_VERB_SET_CHANNEL_STREAMID    0x0706u
#define AC_VERB_SET_PIN_WIDGET_CONTROL  0x0707u
#define AC_VERB_SET_PIN_SENSE           0x0709u
#define AC_VERB_SET_EAPD_BTLENABLE      0x070Cu
#define AC_VERB_SET_DIGI_CONVERT_1      0x070Du
#define AC_VERB_SET_CVT_CHAN_COUNT      0x072Du
#define AC_VERB_SET_HDMI_DIP_INDEX      0x0730u
#define AC_VERB_SET_HDMI_DIP_DATA       0x0731u
#define AC_VERB_SET_HDMI_DIP_XMIT       0x0732u
#define AC_VERB_SET_HDMI_CHAN_SLOT      0x0734u

/* HDA codec parameters */
#define AC_PAR_VENDOR_ID                0x00
#define AC_PAR_REV_ID                   0x02
#define AC_PAR_NODE_COUNT               0x04
#define AC_PAR_FUNCTION_TYPE            0x05
#define AC_PAR_AUDIO_WIDGET_CAP         0x09
#define AC_PAR_PIN_CAP                  0x0C
#define AC_PAR_AMP_IN_CAP               0x0D
#define AC_PAR_CONNLIST_LEN             0x0E
#define AC_PAR_AMP_OUT_CAP              0x12

/* HDA codec widget, pin, amp, and HDMI/ELD constants */
#define AC_FGT_TYPE                     0xFFu
#define AC_GRP_AUDIO_FUNCTION           0x01
#define AC_WCAP_IN_AMP                  (1u << 1)
#define AC_WCAP_OUT_AMP                 (1u << 2)
#define AC_WCAP_AMP_OVRD                (1u << 3)
#define AC_WCAP_DIGITAL                 (1u << 9)
#define AC_WCAP_TYPE_SHIFT              20
#define AC_WCAP_TYPE                    (0xFu << 20)
#define AC_WID_AUD_SEL                  3u
#define AC_WID_PIN                      4u
#define AC_AMPCAP_OFFSET                0x7Fu
#define AC_AMP_GET_OUTPUT               (1u << 15)
#define AC_AMP_GET_LEFT                 (1u << 13)
#define AC_AMP_SET_OUTPUT               (1u << 15)
#define AC_AMP_SET_INPUT                (1u << 14)
#define AC_AMP_SET_LEFT                 (1u << 13)
#define AC_AMP_SET_RIGHT                (1u << 12)
#define AC_AMP_SET_INDEX_SHIFT          8
#define AC_CLIST_LENGTH                 0x7Fu
#define AC_CLIST_LONG                   0x80u
#define HDA_MAX_CONNECTIONS             32
#define AC_PINCAP_TRIG_REQ              (1u << 1)
#define AC_PINCAP_PRES_DETECT           (1u << 2)
#define AC_PINCAP_HP_DRV                (1u << 3)
#define AC_PINCAP_OUT                   (1u << 4)
#define AC_PINCAP_EAPD                  (1u << 16)
#define AC_PINCTL_OUT_EN                0x40u
#define AC_PINCTL_HP_EN                 0x80u
#define AC_EAPDBTL_EAPD                 0x02u
#define AC_DIG1_ENABLE                  0x01u
#define AC_PWRST_D0                     0x00u
#define AC_CONV_STREAM_SHIFT            4
#define AC_DEFCFG_SEQUENCE              0xFu
#define AC_DEFCFG_DEF_ASSOC             (0xFu << 4)
#define AC_DEFCFG_ASSOC_SHIFT           4
#define AC_DEFCFG_DEVICE                (0xFu << 20)
#define AC_DEFCFG_DEVICE_SHIFT          20
#define AC_DEFCFG_LOCATION              (0x3Fu << 24)
#define AC_DEFCFG_LOCATION_SHIFT        24
#define AC_DEFCFG_PORT_CONN             (3u << 30)
#define AC_DEFCFG_PORT_CONN_SHIFT       30
#define AC_JACK_LINE_OUT                0u
#define AC_JACK_SPEAKER                 1u
#define AC_JACK_HP_OUT                  2u
#define AC_JACK_PORT_NONE               1u
#define AC_JACK_PORT_FIXED              2u
#define AC_PINSENSE_PRESENCE            0x80000000u
#define AC_DIPSIZE_ELD_BUF              0x08u
#define AC_DIPXMIT_DISABLE              0x00u
#define AC_DIPXMIT_BEST                 0xC0u
#define AC_CVTMAP_CHAN                  0xF0u
#define AC_ELDD_ELD_VALID               (1u << 31)
#define AC_ELDD_ELD_DATA                0xFFu
#define ELD_FIXED_BYTES                 20u
#define HDMI_INFOFRAME_TYPE_AUDIO       0x84u
#define HDMI_AUDIO_INFOFRAME_SIZE       0x0Au

/* 48 kHz, 16-bit, 2 channels: base=48k(0), mult=1(0), div=1(0), bits=16(1<<4), chan=2(1) */
#define HDA_FMT_48K_16_2CH 0x0011u

#define HDA_MAX_CTRLS     4
#define HDA_MAX_PATHS     8
#define HDA_BDL_ENTRIES   8u
#define HDA_SEG_FRAMES    AUDIO_PERIOD_FRAMES   /* 480 stereo i16 frames = 10.0 ms at 48 kHz */
#define HDA_SEG_BYTES     (HDA_SEG_FRAMES * 4u) /* 1920 bytes = 15 * 128 B (exact HDA alignment) */
#define HDA_BUF_BYTES     (HDA_BDL_ENTRIES * HDA_SEG_BYTES) /* 15360 bytes = 80.0 ms */
#define HDA_DMA_PAGES     ((HDA_BUF_BYTES + PAGE_SIZE - 1u) / PAGE_SIZE)

typedef struct HdaBdlEntry {
    u64 addr;
    u32 len;
    u32 ioc;
} HdaBdlEntry;

typedef struct HdaDev {
    int          present;
    int          running;
    int          is_hdmi;
    int          backend_id;
    PciDev       pci;
    volatile u8 *mmio;
    u64          mmio_size;
    u32          out_sd_base;
    u32          out_sd_idx;
    int          irq_vec;
    int          legacy_irq;

    /* CORB / RIRB */
    u32         *corb;
    u64         *rirb;
    u16          corb_wp;
    u16          rirb_rp;
    u16          corb_entries;
    u16          rirb_entries;
    int          use_corb;

    /* Codec & active output routing */
    u8           codec_addr;
    u8           afg_nid;
    u32          codec_vid;
    u8           dac_nid[HDA_MAX_PATHS];
    u8           pin_nid[HDA_MAX_PATHS];
    int          npaths;
    u8           eld_conn_type; /* 0 = HDMI, 1 = DisplayPort */
    char         eld_monitor[32];

    /* DMA BDL + 8 x 1920 B (10 ms) ring = 80 ms circular buffer */
    HdaBdlEntry *bdl;
    u8          *dma_buf;
    u32          fill_seg;
    u32          irqs;
    u64          refills;
    int          thread_started;
} HdaDev;

/* Transport primitives (implemented in hda.c, called by hda_codec.c) */
u32  hda_verb(HdaDev *h, u8 codec, u8 nid, u32 verb_payload);
u32  hda_get_param(HdaDev *h, u8 codec, u8 nid, u8 param);
u32  hda_get_conn(HdaDev *h, u8 codec, u8 nid, u8 idx, int long_form);
u16  hda_read_statests(HdaDev *h);

/* Codec layer (implemented in hda_codec.c, called by hda.c) */
int  hda_codec_setup(HdaDev *h, u8 codec);
int  hda_codec_refresh(HdaDev *h);
int  hda_codec_is_plugged(HdaDev *h);
void hda_codec_build_label(const HdaDev *h, char *out, usize cap);
void hda_codec_diag(HdaDev *h);
