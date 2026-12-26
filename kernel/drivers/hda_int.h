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
#define SD_STS_BCIS   (1u << 2)
#define SD_STS_FIFOE  (1u << 3)
#define SD_STS_DESE   (1u << 4)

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
