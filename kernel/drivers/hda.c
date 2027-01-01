/* hda.c -- Multi-controller Intel HD Audio (HDA) bus & DMA transport driver.
 *
 * Supports Intel PCH HD Audio (QEMU & bare metal) as well as discrete GPU
 * HDMI/DisplayPort HDA controllers (NVIDIA 10DE:* and AMD 1002:*).
 *
 * Strictly separated from codec routing (hda_codec.c) and the software audio
 * mixer / backend registry (audio.c).
 */
#include "hda_int.h"

/* PCI config registers and vendor-specific HDA PCI offsets */
#define PCI_COMMAND                   0x04
#define PCI_COMMAND_MEMORY            0x0002u
#define PCI_COMMAND_MASTER            0x0004u
#define PCI_CLASS_MULTIMEDIA_HD_AUDIO 0x0403
#define AZX_PCIREG_TCSEL              0x44
#define NVIDIA_HDA_OSTRM_COH          0x4C
#define NVIDIA_HDA_TRANSREG_ADDR      0x4E
#define NVIDIA_HDA_ENABLE_COHBITS     0x000Fu

typedef char hda_bdl_align_chk[((HDA_SEG_BYTES % 128u) == 0u && (HDA_BUF_BYTES % 128u) == 0u &&
                                HDA_BUF_BYTES <= HDA_DMA_PAGES * PAGE_SIZE)
                                   ? 1
                                   : -1];

static HdaDev s_hdas[HDA_MAX_CTRLS];
static int s_nhda;

static __forceinline u8 hda_r8(volatile u8 *b, u32 o) { return *(volatile u8 *)(b + o); }
static __forceinline u16 hda_r16(volatile u8 *b, u32 o) { return *(volatile u16 *)(b + o); }
static __forceinline u32 hda_r32(volatile u8 *b, u32 o) { return *(volatile u32 *)(b + o); }
static __forceinline void hda_w8(volatile u8 *b, u32 o, u8 v) { *(volatile u8 *)(b + o) = v; }
static __forceinline void hda_w16(volatile u8 *b, u32 o, u16 v) { *(volatile u16 *)(b + o) = v; }
static __forceinline void hda_w32(volatile u8 *b, u32 o, u32 v) { *(volatile u32 *)(b + o) = v; }

static void hda_delay_us(u32 us) { udelay(us); }

u16 hda_read_statests(HdaDev *h) { return (h && h->mmio) ? hda_r16(h->mmio, HDA_STATESTS) : 0u; }

/* ----------------------------------------------------- CORB/RIRB & Verbs */

static int hda_corb_init(HdaDev *h)
{
    volatile u8 *m = h->mmio;
    hda_w8(m, HDA_CORBCTL, 0);
    hda_w8(m, HDA_RIRBCTL, 0);
    for (int i = 0; i < 1000; i++) {
        if (!(hda_r8(m, HDA_CORBCTL) & AZX_CORBCTL_RUN) &&
            !(hda_r8(m, HDA_RIRBCTL) & AZX_RBCTL_DMA_EN)) {
            break;
        }

        hda_delay_us(10);
    }

    u8 csz = hda_r8(m, HDA_CORBSIZE);
    u8 rsz = hda_r8(m, HDA_RIRBSIZE);

    if (csz & 0x40) {
        h->corb_entries = 256;
        hda_w8(m, HDA_CORBSIZE, (csz & 0xFC) | 2);
    } else if (csz & 0x20) {
        h->corb_entries = 16;
        hda_w8(m, HDA_CORBSIZE, (csz & 0xFC) | 1);
    } else if (csz & 0x10) {
        h->corb_entries = 2;
        hda_w8(m, HDA_CORBSIZE, (csz & 0xFC) | 0);
    } else {
        return 0;
    }

    if (rsz & 0x40) {
        h->rirb_entries = 256;
        hda_w8(m, HDA_RIRBSIZE, (rsz & 0xFC) | 2);
    } else if (rsz & 0x20) {
        h->rirb_entries = 16;
        hda_w8(m, HDA_RIRBSIZE, (rsz & 0xFC) | 1);
    } else if (rsz & 0x10) {
        h->rirb_entries = 2;
        hda_w8(m, HDA_RIRBSIZE, (rsz & 0xFC) | 0);
    } else {
        return 0;
    }

    h->corb = (u32 *)page_alloc();

    h->rirb = (u64 *)page_alloc();
    if (!h->corb || !h->rirb) {
        return 0;
    }

    memset(h->corb, 0, PAGE_SIZE);
    memset(h->rirb, 0, PAGE_SIZE);

    hda_w32(m, HDA_CORBLBASE, (u32)(u64)h->corb);
    hda_w32(m, HDA_CORBUBASE, (u32)((u64)h->corb >> 32));
    hda_w32(m, HDA_RIRBLBASE, (u32)(u64)h->rirb);
    hda_w32(m, HDA_RIRBUBASE, (u32)((u64)h->rirb >> 32));

    hda_w16(m, HDA_CORBRP, 0x8000u);
    for (int i = 0; i < 1000 && !(hda_r16(m, HDA_CORBRP) & 0x8000u); i++) {
        hda_delay_us(10);
    }
    hda_w16(m, HDA_CORBRP, 0);
    for (int i = 0; i < 1000 && (hda_r16(m, HDA_CORBRP) & 0x8000u); i++) {
        hda_delay_us(10);
    }

    h->corb_wp = 0;
    hda_w16(m, HDA_CORBWP, 0);

    hda_w16(m, HDA_RIRBWP, 0x8000u);
    h->rirb_rp = 0;
    hda_w16(m, HDA_RINTCNT, 0x00FFu);
    hda_w8(m, HDA_RIRBSTS, RIRB_INT_MASK);

    hda_w8(m, HDA_CORBCTL, AZX_CORBCTL_RUN);
    hda_w8(m, HDA_RIRBCTL, AZX_RBCTL_DMA_EN);
    hda_delay_us(50);
    h->use_corb = 1;
    return 1;
}

u32 hda_verb(HdaDev *h, u8 codec, u8 nid, u32 verb_payload)
{
    volatile u8 *m = h->mmio;
    u32 cmd =
        ((u32)(codec & HDA_MAX_CODEC_ADDRESS) << 28) | ((u32)nid << 20) | (verb_payload & 0xFFFFFu);

    if (h->use_corb) {
        u16 next_wp = (u16)((h->corb_wp + 1u) % h->corb_entries);
        h->corb[next_wp] = cmd;
        _mm_sfence();
        h->corb_wp = next_wp;
        hda_w16(m, HDA_CORBWP, next_wp);

        for (int i = 0; i < 5000; i++) {
            u16 rwp = (u16)((hda_r16(m, HDA_RIRBWP) & 0xFFu) % h->rirb_entries);
            if (rwp != h->rirb_rp) {
                h->rirb_rp = (u16)((h->rirb_rp + 1u) % h->rirb_entries);
                u64 resp = h->rirb[h->rirb_rp];
                hda_w8(m, HDA_RIRBSTS, RIRB_INT_MASK);
                return (u32)resp;
            }

            hda_delay_us(10);
        }
        return 0;
    }

    for (int i = 0; i < 1000 && (hda_r16(m, HDA_ICS) & AZX_IRS_BUSY); i++) {
        hda_delay_us(10);
    }
    hda_w16(m, HDA_ICS, AZX_IRS_VALID);
    hda_w32(m, HDA_ICW, cmd);
    hda_w16(m, HDA_ICS, AZX_IRS_BUSY);
    for (int i = 0; i < 2000; i++) {
        u16 ics = hda_r16(m, HDA_ICS);
        if ((ics & AZX_IRS_VALID) && !(ics & AZX_IRS_BUSY)) {
            u32 resp = hda_r32(m, HDA_IRR);
            hda_w16(m, HDA_ICS, AZX_IRS_VALID);
            return resp;
        }

        hda_delay_us(10);
    }
    return 0;
}

u32 hda_get_param(HdaDev *h, u8 codec, u8 nid, u8 param)
{
    return hda_verb(h, codec, nid, (AC_VERB_PARAMETERS << 8) | param);
}

u32 hda_get_conn(HdaDev *h, u8 codec, u8 nid, u8 idx, int long_form)
{
    if (long_form) {
        u32 v = hda_verb(h, codec, nid, (AC_VERB_GET_CONNECT_LIST << 8) | (idx & ~1u));
        return (idx & 1u) ? ((v >> 16) & 0xFFFFu) : (v & 0xFFFFu);
    }

    u32 v = hda_verb(h, codec, nid, (AC_VERB_GET_CONNECT_LIST << 8) | (idx & ~3u));
    return (v >> ((idx & 3u) * 8u)) & 0xFFu;
}

/* ----------------------------------------------------- Streaming & IRQ */

static void hda_refill_ahead(HdaDev *h)
{
    if (!h->running) {
        return;
    }

    u32 lpib = hda_r32(h->mmio, h->out_sd_base + SD_LPIB);
    u32 hw_seg = (lpib / HDA_SEG_BYTES) % HDA_BDL_ENTRIES;

    for (int guard = 0; guard < (int)HDA_BDL_ENTRIES; guard++) {
        if (h->fill_seg == hw_seg) {
            break;
        }

        i16 *dst = (i16 *)(h->dma_buf + h->fill_seg * HDA_SEG_BYTES);
        audio_mix_frames(dst, HDA_SEG_FRAMES);
        h->fill_seg = (h->fill_seg + 1u) % HDA_BDL_ENTRIES;
        h->refills++;
    }
}

static void hda_irq(void *arg)
{
    HdaDev *h = (HdaDev *)arg;
    if (!h->present || !h->mmio) {
        return;
    }

    u32 ists = hda_r32(h->mmio, HDA_INTSTS);
    if (!ists) {
        return;
    }

    h->irqs++;

    u8 sdsts = hda_r8(h->mmio, h->out_sd_base + SD_STS);
    if (sdsts & (SD_STS_BCIS | SD_STS_FIFOE | SD_STS_DESE)) {
        hda_w8(h->mmio, h->out_sd_base + SD_STS, sdsts);
        hda_refill_ahead(h);
        sched_wake(h);
    }
}

static void hda_pump_thread(void *arg)
{
    HdaDev *h = (HdaDev *)arg;
    for (;;) {
        if (h->running) {
            hda_refill_ahead(h);
        }

        sched_sleep(h, 1);
    }
}

static int hda_backend_start(void *priv)
{
    HdaDev *h = (HdaDev *)priv;
    if (!h->present || !h->dma_buf || !h->bdl) {
        return 0;
    }

    if (h->running) {
        return 1;
    }

    volatile u8 *m = h->mmio;
    u32 sb = h->out_sd_base;

    hda_w8(m, sb + SD_CTL, 0);
    for (int i = 0; i < 1000 && (hda_r8(m, sb + SD_CTL) & SD_CTL_RUN); i++) {
        hda_delay_us(10);
    }
    hda_w8(m, sb + SD_CTL, SD_CTL_SRST);
    for (int i = 0; i < 1000 && !(hda_r8(m, sb + SD_CTL) & SD_CTL_SRST); i++) {
        hda_delay_us(10);
    }
    hda_w8(m, sb + SD_CTL, 0);
    for (int i = 0; i < 1000 && (hda_r8(m, sb + SD_CTL) & SD_CTL_SRST); i++) {
        hda_delay_us(10);
    }

    hda_w8(m, sb + SD_STS, SD_STS_BCIS | SD_STS_FIFOE | SD_STS_DESE);
    memset(h->dma_buf, 0, HDA_BUF_BYTES);
    h->fill_seg = 1;

    for (u32 i = 0; i < HDA_BDL_ENTRIES; i++) {
        h->bdl[i].addr = (u64)(h->dma_buf + i * HDA_SEG_BYTES);
        h->bdl[i].len = HDA_SEG_BYTES;
        h->bdl[i].ioc = 1u;
    }

    hda_w32(m, sb + SD_CBL, HDA_BUF_BYTES);
    hda_w16(m, sb + SD_LVI, (u16)(HDA_BDL_ENTRIES - 1u));
    hda_w16(m, sb + SD_FMT, HDA_FMT_48K_16_2CH);
    hda_w32(m, sb + SD_BDPL, (u32)(u64)h->bdl);
    hda_w32(m, sb + SD_BDPU, (u32)((u64)h->bdl >> 32));

    hda_w32(m, HDA_INTCTL, AZX_INT_GLOBAL_EN | (1u << h->out_sd_idx));
    hda_w32(m, sb + SD_CTL, (1u << SD_CTL_STREAM_TAG_SHIFT) | SD_CTL_IOCE | SD_CTL_RUN);
    h->running = 1;

    if (!h->thread_started) {
        h->thread_started = 1;
        thread_create(h->is_hdmi ? "hda_hdmi" : "hda_audio", hda_pump_thread, h, NULL, as_kernel(),
                      0);
    }

    return 1;
}

static void hda_backend_stop(void *priv)
{
    HdaDev *h = (HdaDev *)priv;
    if (!h->present || !h->mmio) {
        return;
    }

    h->running = 0;
    hda_w32(h->mmio, HDA_INTCTL, 0);
    hda_w8(h->mmio, h->out_sd_base + SD_CTL, 0);
}

static void hda_backend_dump(void *priv)
{
    HdaDev *h = (HdaDev *)priv;
    u32 lpib = h->mmio ? hda_r32(h->mmio, h->out_sd_base + SD_LPIB) : 0;
    kprintf("      HDA %02x:%02x.%u (%04x:%04x) %s codec=%u afg=%u paths=%d "
            "(pin=0x%02x->dac=0x%02x) lpib=%u irqs=%u refills=%llu\n",
            h->pci.bus, h->pci.dev, h->pci.fn, h->pci.vendor, h->pci.device,
            h->is_hdmi ? "HDMI/DP" : "Analog", h->codec_addr, h->afg_nid, h->npaths,
            h->npaths > 0 ? h->pin_nid[0] : 0, h->npaths > 0 ? h->dac_nid[0] : 0, lpib, h->irqs,
            h->refills);
}

static void hda_backend_diag(void *priv) { hda_codec_diag((HdaDev *)priv); }

static void hda_quiesce_one(HdaDev *h)
{
    if (!h || !h->mmio) {
        return;
    }

    h->running = 0;
    hda_w32(h->mmio, HDA_INTCTL, 0);

    if (h->out_sd_base) {
        hda_w8(h->mmio, h->out_sd_base + SD_CTL, 0);
    }

    hda_w8(h->mmio, HDA_CORBCTL, 0);
    hda_w8(h->mmio, HDA_RIRBCTL, 0);
    hda_w32(h->mmio, HDA_GCTL, 0);
    pci_write16(&h->pci, PCI_COMMAND,
                (u16)(pci_read16(&h->pci, PCI_COMMAND) & ~PCI_COMMAND_MASTER));
}

static void hda_backend_quiesce(void *priv) { hda_quiesce_one((HdaDev *)priv); }

static int hda_backend_refresh(void *priv, char *name_out, usize name_cap)
{
    HdaDev *hda_device = (HdaDev *)priv;

    if (!hda_device || !hda_device->present || !hda_device->mmio) {
        return 0;
    }

    int was_running = hda_device->running;

    /* Stop an already-running HDA output stream before reprogramming HDMI codec
       format, stream ID, and pin enable so AMD Azalia hardware latches them cleanly. */
    if (was_running) {
        enum { HDA_STOP_POLL_MAX = 100, HDA_STOP_POLL_DELAY_US = 10 };

        hda_backend_stop(hda_device);

        for (int i = 0; i < HDA_STOP_POLL_MAX &&
                        (hda_r8(hda_device->mmio, hda_device->out_sd_base + SD_CTL) & SD_CTL_RUN);
             i++) {
            hda_delay_us(HDA_STOP_POLL_DELAY_US);
        }
    }

    int plugged = hda_codec_refresh(hda_device);

    if (was_running && !hda_backend_start(hda_device)) {
        kprintf("hda: %02x:%02x.%u failed to restart stream after HDMI codec refresh\n",
                hda_device->pci.bus, hda_device->pci.dev, hda_device->pci.fn);
    }

    if (name_out && name_cap) {
        hda_codec_build_label(hda_device, name_out, name_cap);
    }

    return plugged;
}

static int hda_backend_is_plugged(void *priv) { return hda_codec_is_plugged((HdaDev *)priv); }

/* ----------------------------------------------------- Controller Probe */

static int hda_probe_controller(const PciDev *pdev, int is_hdmi)
{
    if (s_nhda >= HDA_MAX_CTRLS || !audio_has_free_backend_slot()) {
        return 0;
    }

    u64 bar_sz = 0;

    u64 bar0 = pci_bar(pdev, 0, &bar_sz);
    if (!bar0) {
        return 0;
    }

    /* Enable Memory Space first; keep Bus Master OFF until CRST reset completes. */
    u16 cmd = pci_read16(pdev, PCI_COMMAND);
    pci_write16(pdev, PCI_COMMAND, (u16)((cmd | PCI_COMMAND_MEMORY) & ~PCI_COMMAND_MASTER));

    /* Intel TCSEL: map to TC0 (prevents DMA snoop issues on Intel PCH). */
    if (pdev->vendor == 0x8086) {
        pci_write16(pdev, AZX_PCIREG_TCSEL, (u16)(pci_read16(pdev, AZX_PCIREG_TCSEL) & ~0x0007u));
    }

    /* NVIDIA GPU HDA: enable PCIe DMA snooping (reg 0x4E low nibble = 0xF, per
     * FreeBSD sys/dev/sound/pci/hda/hdac.c) and output/input stream coherency
     * (regs 0x4C/0x4D bit 0, per OpenBSD/NetBSD sys/dev/pci/azalia.c). */
    if (pdev->vendor == 0x10DE) {
        u16 coh = pci_read16(pdev, NVIDIA_HDA_OSTRM_COH);
        pci_write16(pdev, NVIDIA_HDA_OSTRM_COH, (u16)(coh | 0x0101u));
        u16 snoop = pci_read16(pdev, NVIDIA_HDA_TRANSREG_ADDR);
        pci_write16(pdev, NVIDIA_HDA_TRANSREG_ADDR, (u16)(snoop | NVIDIA_HDA_ENABLE_COHBITS));
    }

    volatile u8 *mmio = (volatile u8 *)mmio_map(bar0, 0x4000);
    if (!mmio) {
        return 0;
    }

    HdaDev *h = &s_hdas[s_nhda];
    memset(h, 0, sizeof *h);
    h->backend_id = -1;
    h->irq_vec = -1;
    h->legacy_irq = -1;
    h->is_hdmi = is_hdmi;
    h->pci = *pdev;
    h->mmio = mmio;
    h->mmio_size = 0x4000;

    /* Reset controller (CRST=0 -> CRST=1) BEFORE enabling PCI Bus Mastering. */
    hda_w32(mmio, HDA_GCTL, hda_r32(mmio, HDA_GCTL) & ~AZX_GCTL_RESET);
    for (int i = 0; i < 1000 && (hda_r32(mmio, HDA_GCTL) & AZX_GCTL_RESET); i++) {
        hda_delay_us(10);
    }
    hda_w32(mmio, HDA_GCTL, hda_r32(mmio, HDA_GCTL) | AZX_GCTL_RESET);
    for (int i = 0; i < 1000 && !(hda_r32(mmio, HDA_GCTL) & AZX_GCTL_RESET); i++) {
        hda_delay_us(10);
    }

    if (!(hda_r32(mmio, HDA_GCTL) & AZX_GCTL_RESET)) {
        memset(h, 0, sizeof *h);
        return 0;
    }

    udelay(2000);

    cmd = pci_read16(pdev, PCI_COMMAND);
    pci_write16(pdev, PCI_COMMAND, (u16)(cmd | 0x0006u));

    u16 gcap = hda_r16(mmio, HDA_GCAP);
    u32 iss = (gcap >> 8) & (AZX_GCAP_ISS >> 8);

    u32 oss = (gcap >> 12) & (AZX_GCAP_OSS >> 12);
    if (oss == 0) {
        hda_quiesce_one(h);
        memset(h, 0, sizeof *h);
        return 0;
    }

    h->out_sd_idx = iss;
    h->out_sd_base = 0x80u + iss * 0x20u;

    u16 statests = hda_r16(mmio, HDA_STATESTS);
    if (statests == 0) {
        hda_quiesce_one(h);
        memset(h, 0, sizeof *h);
        return 0;
    }

    hda_corb_init(h);

    int codec_ok = 0;
    for (u8 c = 0; c < HDA_MAX_CODEC_ADDRESS; c++) {
        if (!(statests & (1u << c))) {
            continue;
        }

        if (hda_codec_setup(h, c)) {
            codec_ok = 1;
            break;
        }
    }

    if (!codec_ok) {
        hda_quiesce_one(h);

        if (h->corb) {
            page_free(h->corb);
        }

        if (h->rirb) {
            page_free(h->rirb);
        }

        memset(h, 0, sizeof *h);
        return 0;
    }

    h->bdl = (HdaBdlEntry *)page_alloc();

    h->dma_buf = (u8 *)pages_alloc(HDA_DMA_PAGES, 1);
    if (!h->bdl || !h->dma_buf) {
        hda_quiesce_one(h);

        if (h->bdl) {
            page_free(h->bdl);
        }

        if (h->dma_buf) {
            pages_free(h->dma_buf, HDA_DMA_PAGES);
        }

        if (h->corb) {
            page_free(h->corb);
        }

        if (h->rirb) {
            page_free(h->rirb);
        }

        memset(h, 0, sizeof *h);
        return 0;
    }

    memset(h->bdl, 0, PAGE_SIZE);

    h->irq_vec = pci_setup_irq(&h->pci, hda_irq, h);
    h->present = 1;
    s_nhda++;

    static const AudioBackendOps ops = {
        .start = hda_backend_start,
        .stop = hda_backend_stop,
        .dump = hda_backend_dump,
        .diag = hda_backend_diag,
        .quiesce = hda_backend_quiesce,
        .refresh = hda_backend_refresh,
        .is_plugged = hda_backend_is_plugged,
    };
    char label[64];
    hda_codec_build_label(h, label, sizeof label);
    h->backend_id = audio_register_backend(is_hdmi ? AUDIO_BACK_HDMI : AUDIO_BACK_HDA, label,
                                           AUDIO_MIX_RATE, 2, 16, &ops, h);
    return 1;
}

void hda_init(void)
{
    memset(s_hdas, 0, sizeof s_hdas);
    s_nhda = 0;

    /* Pass 0: Intel PCH HD Audio (primary analog output).
     * Pass 1: Other non-GPU analog HDA controllers.
     * Pass 2: GPU HDMI/DisplayPort HDA controllers (NVIDIA 10DE, AMD 1002). */
    for (int pass = 0; pass < 3 && s_nhda < HDA_MAX_CTRLS; pass++) {
        PciDev d;
        for (int idx = 0; pci_find_class(PCI_CLASS_MULTIMEDIA_HD_AUDIO >> 8,
                                         PCI_CLASS_MULTIMEDIA_HD_AUDIO & 0xFF, idx, &d) &&
                          s_nhda < HDA_MAX_CTRLS;
             idx++) {
            int is_gpu = (d.vendor == 0x10DE || d.vendor == 0x1002);

            if (pass == 0 && d.vendor != 0x8086) {
                continue;
            }

            if (pass == 1 && (d.vendor == 0x8086 || is_gpu)) {
                continue;
            }

            if (pass == 2 && !is_gpu) {
                continue;
            }

            (void)hda_probe_controller(&d, is_gpu);
        }
    }
}
