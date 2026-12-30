/* xhci_audio.inl -- USB Audio Class 1.0 & 2.0 (UAC1/UAC2) Isochronous OUT
 * playback driver for PetraOS xHCI (included by xhci.c).
 *
 * Supports standard USB DACs / headsets such as SteelSeries Arctis Nova Pro X
 * (USB/PC port), 16-bit and 24-bit (3-byte or 4-byte subslot) stereo PCM at
 * 48 kHz over Full-Speed, High-Speed, or SuperSpeed isochronous OUT endpoints.
 */

#define XHCI_MAX_UAC     4
#define UAC_DMA_SLOTS    128u
#define UAC_SLOT_BYTES   1024u /* 128 * 1024 = 128 KB (32 contiguous pages) */
#define UAC_DMA_PAGES    32u
#define UAC_MAX_INFLIGHT 112u             /* cap well below RING_TRBS-1 (255) & UAC_DMA_SLOTS */
#define UAC_RING_USABLE  (RING_TRBS - 1u) /* 255 usable TRB slots; [255] = Link TRB */

#define TRB_ISOCH          5u
#define TRB_SIA            (1u << 31) /* Start Isoch ASAP */
#define CC_RING_UNDERRUN   14u        /* xHCI §6.4.5 Table 6-90: Isoch OUT ring underrun */
#define CC_RING_OVERRUN    15u        /* xHCI §6.4.5 Table 6-90: Isoch IN ring overrun */
#define CC_MISSED_SVC      23u        /* xHCI §6.4.5 Table 6-90: Missed Service Error */
#define COMP_RING_UNDERRUN 14u        /* xHCI §6.4.5 Table 6-90: Ring Underrun */
#define COMP_RING_OVERRUN  15u        /* xHCI §6.4.5 Table 6-90: Ring Overrun */

/* USB Audio Class 1.0 & 2.0 protocol constants */
#define UFRAMES_PER_FRAME                       8u
#define USB_SUBCLASS_AUDIOCONTROL               1
#define USB_SUBCLASS_AUDIOSTREAMING             2
#define USB_DT_CS_INTERFACE                     0x24
#define USB_DT_CS_ENDPOINT                      0x25
#define UAC_VERSION_2                           0x20
#define UAC_FEATURE_UNIT                        0x06
#define UAC2_CLOCK_SOURCE                       0x0A
#define UAC_AS_GENERAL                          0x01
#define UAC_FORMAT_TYPE                         0x02
#define UAC_DT_AS_HEADER_SIZE                   7
#define UAC_FORMAT_TYPE_I                       1
#define UAC_FORMAT_TYPE_I_PCM                   0x0001u
#define UAC_FORMAT_TYPE_I_DISCRETE_DESC_SIZE(n) (8 + ((n) * 3))
#define UAC_FORMAT_TYPE_I_CONTINUOUS_DESC_SIZE  14
#define UAC_EP_GENERAL                          0x01
#define UAC_EP_CS_ATTR_SAMPLE_RATE              1u
#define UAC_SET_CUR                             0x01
#define UAC2_CS_CUR                             0x01
#define UAC2_CS_CONTROL_SAM_FREQ                0x01
#define UAC_FU_MUTE                             0x01

enum {
    UAC1_AS_OFF_FMT_TAG = 5,
    UAC2_AS_OFF_FMT_TYPE = 5,
    UAC2_AS_OFF_FORMATS = 6,
    UAC2_AS_OFF_NR_CHANNELS = 10,
    UAC_FMT1_OFF_TYPE = 3,
    UAC_FMT1_OFF_NR_CHANNELS = 4,
    UAC_FMT1_OFF_SUBFRAME_SIZE = 5,
    UAC_FMT1_OFF_BIT_RES = 6,
    UAC_FMT1_OFF_SAM_FREQ_TYPE = 7,
    UAC_FMT1_OFF_SAM_FREQ = 8,
    UAC2_FMT1_OFF_SUBSLOT_SIZE = 4,
    UAC2_FMT1_OFF_BIT_RES = 5,
};

typedef struct XhciUacCandidate {
    int found;
    int score;
    u8 uac_ver; /* 1 = UAC 1.0, 2 = UAC 2.0 */
    u8 ac_iface;
    u8 as_iface;
    u8 alt;
    u8 ep_addr;
    u16 mps; /* raw packet size (bits 10:0) */
    u8 mult; /* HS additional transactions per uframe (bits 12:11) */
    u8 bInterval;
    u8 channels;
    u8 subslot;      /* bytes per sample: 2, 3, or 4 */
    u8 bits;         /* bit resolution: 16, 24, or 32 */
    u32 rate;        /* 48000 preferred */
    u8 clock_id;     /* UAC2 Clock Source ID */
    u8 ep_freq_ctrl; /* UAC1 endpoint supports SAMPLING_FREQ_CONTROL */
    u8 nfus;
    u8 fu_ids[4]; /* Audio Control Feature Unit IDs to unmute */
} XhciUacCandidate;

typedef struct XhciUac {
    int used;
    int running;
    int backend_id;
    int ctrl_idx;
    u8 root_port;
    u8 slot_id;
    u8 speed;
    u8 uac_ver;
    u8 ac_iface;
    u8 as_iface;
    u8 alt;
    u8 ep_addr;
    u8 dci;
    u16 mps;
    u8 mult;
    u8 bInterval;
    u8 channels;
    u8 subslot;
    u8 bits;
    u32 rate;
    u32 frames_per_pkt;
    u32 pkt_bytes;
    u32 target_inflight;
    u8 clock_id;
    u8 ep_freq_ctrl;
    u8 nfus;
    u8 fu_ids[4];
    u16 vid, pid;
    char name[64];

    XhciRing ring;
    u8 *dma_buf; /* UAC_DMA_PAGES * 4096 bytes */
    u32 next_slot;
    u32 deq_idx;    /* oldest uncompleted TRB index in [0, UAC_RING_USABLE) */
    u32 ioc_stride; /* set TRB_IOC every Nth TRB (~2 ms) */
    u32 ioc_cnt;
    u32 inflight;
    u64 pkts_done;
    u64 errs;
    u32 last_cc;
} XhciUac;

static XhciUac s_uacs[XHCI_MAX_UAC];
static int s_nuacs;

/* Convert USB bInterval + port speed to xHCI Endpoint Context Interval (0..15)
 * and compute exact number of 48 kHz frames per service interval. */
static u32 uac_calc_interval(u8 speed, u8 bInterval, u32 rate, u32 *frames_out, u32 *uframes_out)
{
    u32 iv_xhci;
    u32 uframes;

    if (speed >= 3) {
        /* High-Speed / SuperSpeed: bInterval 1..16 -> 2^(bInterval-1) microframes */
        u32 bi = (bInterval >= 1 && bInterval <= XHCI_MAX_INTERVAL) ? (u32)bInterval : 1u;
        if (bi > 6) {
            bi = 6; /* guard against malformed descriptors (> 4 ms) */
        }

        iv_xhci = bi - 1u;
        uframes = 1u << iv_xhci; /* 1, 2, 4, 8, ... microframes */
    } else {
        /* Full-Speed: bInterval in 1 ms frames -> 1 ms = 8 microframes (2^3) */
        iv_xhci = 3u;
        uframes = UFRAMES_PER_FRAME;
    }

    /* frames_per_pkt = rate * uframes / 8000 (for 48000 Hz: 6, 12, 24, or 48 exact!) */
    u32 fpp = (u32)(((u64)rate * (u64)uframes + 4000u) / 8000u);
    if (fpp < 1) {
        fpp = 1;
    }

    if (frames_out) {
        *frames_out = fpp;
    }

    if (uframes_out) {
        *uframes_out = uframes;
    }

    return iv_xhci;
}

static void uac_commit_cand(XhciUacCandidate *best, u8 ac_iface, u8 clock_id, const u8 *fu_ids,
                            u8 nfus, u8 cur_iface, u8 cur_alt, u8 cur_ver, int cur_pcm, u8 cur_ch,
                            u8 cur_subslot, u8 cur_bits, u32 cur_rate, int cur_has_48k, u8 cur_ep,
                            u16 cur_mps, u8 cur_mult, u8 cur_iv, u8 cur_freq_ctrl)
{
    if (!cur_pcm || !cur_ep) {
        return;
    }

    if (cur_subslot != 2 && cur_subslot != 3 && cur_subslot != 4) {
        return;
    }

    if (cur_ch != 2 && cur_ch != 1) {
        return;
    }

    int score = 0;

    if (cur_has_48k) {
        score += 200;
    }

    if (cur_ch == 2) {
        score += 80;
    }

    if (cur_bits == 16 && cur_subslot == 2) {
        score += 30;
    } else if (cur_bits == 24) {
        score += 20;
    } else {
        score += 10;
    }

    /* Prefer earlier interface (primary/Game playback on multi-stream DACs) */
    if (!best->found || score > best->score) {
        best->found = 1;
        best->score = score;
        best->uac_ver = cur_ver;
        best->ac_iface = ac_iface;
        best->as_iface = cur_iface;
        best->alt = cur_alt;
        best->ep_addr = cur_ep;
        best->mps = cur_mps;
        best->mult = cur_mult;
        best->bInterval = cur_iv;
        best->channels = cur_ch;
        best->subslot = cur_subslot;
        best->bits = cur_bits ? cur_bits : (u8)(cur_subslot * 8);
        best->rate = cur_rate ? cur_rate : AUDIO_MIX_RATE;
        best->clock_id = clock_id;
        best->ep_freq_ctrl = cur_freq_ctrl;
        best->nfus = nfus;
        for (u8 f = 0; f < nfus; f++) {
            best->fu_ids[f] = fu_ids[f];
        }
    }
}

static void uac_parse_cfg(const u8 *cfg, u16 tot, XhciUacCandidate *best)
{
    memset(best, 0, sizeof *best);

    u8 ac_iface = 0;
    u8 ac_ver = 1;
    u8 clock_id = 0;
    u8 fu_ids[4] = {0};
    u8 nfus = 0;

    /* Pass 1: find Audio Control interface, Clock Sources (UAC2), and Feature Units */
    int in_ac = 0;
    for (u16 off = 0; off + 2 <= tot;) {
        u8 dlen = cfg[off], dtype = cfg[off + 1];
        if (dlen < 2 || off + dlen > tot) {
            break;
        }

        if (dtype == USB_DT_INTERFACE && dlen >= USB_DT_INTERFACE_SIZE) {
            u8 icls = cfg[off + USB_IFDESC_OFF_CLASS], isub = cfg[off + USB_IFDESC_OFF_SUBCLASS],
               ipro = cfg[off + USB_IFDESC_OFF_PROTO];
            if (icls == USB_CLASS_AUDIO && isub == USB_SUBCLASS_AUDIOCONTROL) {
                in_ac = 1;
                ac_iface = cfg[off + USB_IFDESC_OFF_NUM];
                ac_ver = (ipro == UAC_VERSION_2) ? 2 : 1;
            } else {
                in_ac = 0;
            }
        } else if (in_ac && dtype == USB_DT_CS_INTERFACE && dlen >= 4) {
            u8 sub = cfg[off + 2];
            if (ac_ver == 2 && sub == UAC2_CLOCK_SOURCE && !clock_id) {
                clock_id = cfg[off + 3];
            }

            if (sub == UAC_FEATURE_UNIT && nfus < 4) {
                fu_ids[nfus++] = cfg[off + 3];
            }
        }

        off = (u16)(off + dlen);
    }

    /* Pass 2: scan all Audio Streaming interfaces & alternate settings for best OUT PCM */
    int in_as = 0;
    u8 cur_iface = 0, cur_alt = 0, cur_ver = 1;
    int cur_pcm = 0;
    u8 cur_ch = 0, cur_subslot = 0, cur_bits = 0;
    u32 cur_rate = 0;
    int cur_has_48k = 0;
    u8 cur_ep = 0, cur_mult = 0, cur_iv = 1, cur_freq_ctrl = 0;
    u16 cur_mps = 0;
    int seen_ep = 0;

    for (u16 off = 0; off + 2 <= tot;) {
        u8 dlen = cfg[off], dtype = cfg[off + 1];
        if (dlen < 2 || off + dlen > tot) {
            break;
        }

        if (dtype == USB_DT_INTERFACE && dlen >= USB_DT_INTERFACE_SIZE) {
            if (in_as && seen_ep) {
                uac_commit_cand(best, ac_iface, clock_id, fu_ids, nfus, cur_iface, cur_alt, cur_ver,
                                cur_pcm, cur_ch, cur_subslot, cur_bits, cur_rate, cur_has_48k,
                                cur_ep, cur_mps, cur_mult, cur_iv, cur_freq_ctrl);
            }

            u8 icls = cfg[off + USB_IFDESC_OFF_CLASS], isub = cfg[off + USB_IFDESC_OFF_SUBCLASS],
               ipro = cfg[off + USB_IFDESC_OFF_PROTO];
            if (icls == USB_CLASS_AUDIO && isub == USB_SUBCLASS_AUDIOSTREAMING &&
                cfg[off + USB_IFDESC_OFF_ALT] != 0) {
                in_as = 1;
                cur_iface = cfg[off + USB_IFDESC_OFF_NUM];
                cur_alt = cfg[off + USB_IFDESC_OFF_ALT];
                cur_ver = (ipro == UAC_VERSION_2) ? 2 : 1;
                cur_pcm = 0;
                cur_ch = 2;
                cur_subslot = 0;
                cur_bits = 0;
                cur_rate = 0;
                cur_has_48k = 0;
                cur_ep = 0;
                cur_mps = 0;
                cur_mult = 0;
                cur_iv = 1;
                cur_freq_ctrl = 0;
                seen_ep = 0;
            } else {
                in_as = 0;
            }
        } else if (in_as && dtype == USB_DT_CS_INTERFACE && dlen >= 6) {
            u8 sub = cfg[off + 2];
            if (sub == UAC_AS_GENERAL) {
                if (cur_ver == 1 && dlen >= UAC_DT_AS_HEADER_SIZE) {
                    u16 ftag = (u16)(cfg[off + UAC1_AS_OFF_FMT_TAG] |
                                     (cfg[off + UAC1_AS_OFF_FMT_TAG + 1] << 8));
                    cur_pcm = (ftag == UAC_FORMAT_TYPE_I_PCM);
                } else if (cur_ver == 2 && dlen >= 11) {
                    /* UAC 2.0 Table 4-27: 5=bFormatType, 6..9=bmFormats, 10=bNrChannels */
                    u8 ftype = cfg[off + UAC2_AS_OFF_FMT_TYPE];
                    u32 bmfmt = (u32)cfg[off + UAC2_AS_OFF_FORMATS] |
                                ((u32)cfg[off + UAC2_AS_OFF_FORMATS + 1] << 8) |
                                ((u32)cfg[off + UAC2_AS_OFF_FORMATS + 2] << 16) |
                                ((u32)cfg[off + UAC2_AS_OFF_FORMATS + 3] << 24);
                    cur_pcm = (ftype == UAC_FORMAT_TYPE_I && (bmfmt & 1u) != 0);

                    if (cfg[off + UAC2_AS_OFF_NR_CHANNELS] >= 1 &&
                        cfg[off + UAC2_AS_OFF_NR_CHANNELS] <= 8) {
                        cur_ch = cfg[off + UAC2_AS_OFF_NR_CHANNELS];
                    }

                    cur_rate = AUDIO_MIX_RATE;
                    cur_has_48k = 1;
                }
            } else if (sub == UAC_FORMAT_TYPE) {
                if (cur_ver == 1 && dlen >= UAC_FORMAT_TYPE_I_DISCRETE_DESC_SIZE(1) &&
                    cfg[off + UAC_FMT1_OFF_TYPE] == UAC_FORMAT_TYPE_I) {
                    cur_ch = cfg[off + UAC_FMT1_OFF_NR_CHANNELS];
                    cur_subslot = cfg[off + UAC_FMT1_OFF_SUBFRAME_SIZE];
                    cur_bits = cfg[off + UAC_FMT1_OFF_BIT_RES];

                    u8 nsam = cfg[off + UAC_FMT1_OFF_SAM_FREQ_TYPE];
                    if (nsam == 0 && dlen >= UAC_FORMAT_TYPE_I_CONTINUOUS_DESC_SIZE) {
                        u32 rmin = (u32)cfg[off + UAC_FMT1_OFF_SAM_FREQ] |
                                   ((u32)cfg[off + UAC_FMT1_OFF_SAM_FREQ + 1] << 8) |
                                   ((u32)cfg[off + UAC_FMT1_OFF_SAM_FREQ + 2] << 16);

                        u32 rmax = (u32)cfg[off + UAC_FMT1_OFF_SAM_FREQ + 3] |
                                   ((u32)cfg[off + UAC_FMT1_OFF_SAM_FREQ + 4] << 8) |
                                   ((u32)cfg[off + UAC_FMT1_OFF_SAM_FREQ + 5] << 16);
                        if (rmin <= AUDIO_MIX_RATE && AUDIO_MIX_RATE <= rmax) {
                            cur_rate = AUDIO_MIX_RATE;
                            cur_has_48k = 1;
                        } else {
                            cur_rate = rmax ? rmax : AUDIO_MIX_RATE;
                        }
                    } else {
                        for (u8 s = 0; s < nsam &&
                                       (u16)(off + UAC_FMT1_OFF_SAM_FREQ + s * 3 + 3) <= off + dlen;
                             s++) {
                            u16 ro = (u16)(off + UAC_FMT1_OFF_SAM_FREQ + s * 3);

                            u32 r =
                                (u32)cfg[ro] | ((u32)cfg[ro + 1] << 8) | ((u32)cfg[ro + 2] << 16);
                            if (r == AUDIO_MIX_RATE) {
                                cur_rate = AUDIO_MIX_RATE;
                                cur_has_48k = 1;
                            } else if (cur_rate == 0) {
                                cur_rate = r;
                            }
                        }
                    }
                } else if (cur_ver == 2 && dlen >= 6 &&
                           cfg[off + UAC_FMT1_OFF_TYPE] == UAC_FORMAT_TYPE_I) {
                    cur_subslot = cfg[off + UAC2_FMT1_OFF_SUBSLOT_SIZE];
                    cur_bits = cfg[off + UAC2_FMT1_OFF_BIT_RES];
                    cur_rate = AUDIO_MIX_RATE;
                    cur_has_48k = 1;
                }
            }
        } else if (in_as && dtype == USB_DT_ENDPOINT && dlen >= USB_DT_ENDPOINT_SIZE) {
            u8 addr = cfg[off + USB_EPDESC_OFF_ADDR], attr = cfg[off + USB_EPDESC_OFF_ATTR];
            u16 raw_mps =
                (u16)(cfg[off + USB_EPDESC_OFF_MAXP] | (cfg[off + USB_EPDESC_OFF_MAXP + 1] << 8));
            u16 mps = raw_mps & USB_ENDPOINT_MAXP_MASK;
            u8 mult = (u8)((raw_mps >> USB_EP_MAXP_MULT_SHIFT) &
                           (USB_EP_MAXP_MULT_MASK >> USB_EP_MAXP_MULT_SHIFT));
            u8 iv = cfg[off + USB_EPDESC_OFF_INTERVAL];

            /* Isochronous OUT data endpoint (not feedback IN endpoint) */
            if ((attr & 3u) == USB_ENDPOINT_XFER_ISOC && !(addr & USB_ENDPOINT_DIR_MASK) &&
                mps >= 8u) {
                cur_ep = addr;
                cur_mps = mps;
                cur_mult = mult;
                cur_iv = iv;
                seen_ep = 1;
            }
        } else if (in_as && seen_ep && dtype == USB_DT_CS_ENDPOINT && dlen >= 4) {
            if (cfg[off + 2] == UAC_EP_GENERAL) {
                cur_freq_ctrl = (u8)(cfg[off + 3] & UAC_EP_CS_ATTR_SAMPLE_RATE);
            }
        }

        off = (u16)(off + dlen);
    }

    if (in_as && seen_ep) {
        uac_commit_cand(best, ac_iface, clock_id, fu_ids, nfus, cur_iface, cur_alt, cur_ver,
                        cur_pcm, cur_ch, cur_subslot, cur_bits, cur_rate, cur_has_48k, cur_ep,
                        cur_mps, cur_mult, cur_iv, cur_freq_ctrl);
    }
}

static void uac_pack_slot(XhciUac *u, u8 *dst, u32 nframes)
{
    i16 mix[192]; /* up to 96 stereo frames (max 48 frames/pkt at 48 kHz) */

    if (nframes > 96u) {
        nframes = 96u;
    }

    audio_mix_frames(mix, nframes);

    if (u->channels == 2 && u->subslot == 2) {
        memcpy(dst, mix, (usize)nframes * 4u);
        return;
    }

    if (u->channels == 2 && u->subslot == 3) {
        /* 24-bit signed little-endian packed (shift 16-bit sample up by 8 bits) */
        u8 *p = dst;
        for (u32 i = 0; i < nframes * 2u; i++) {
            u16 s = (u16)mix[i];
            p[0] = 0;
            p[1] = (u8)(s & 0xFFu);
            p[2] = (u8)(s >> 8);
            p += 3;
        }
        return;
    }

    if (u->channels == 2 && u->subslot == 4) {
        /* 32-bit container (MSB-aligned 24/32-bit PCM) */
        i32 *p = (i32 *)dst;
        for (u32 i = 0; i < nframes * 2u; i++) {
            p[i] = ((i32)mix[i]) << 16;
        }
        return;
    }

    /* Mono fallback */
    if (u->subslot == 2) {
        i16 *p = (i16 *)dst;
        for (u32 i = 0; i < nframes; i++) {
            p[i] = (i16)(((i32)mix[i * 2] + (i32)mix[i * 2 + 1]) >> 1);
        }
    } else if (u->subslot == 3) {
        u8 *p = dst;
        for (u32 i = 0; i < nframes; i++) {
            u16 s = (u16)(i16)(((i32)mix[i * 2] + (i32)mix[i * 2 + 1]) >> 1);
            p[0] = 0;
            p[1] = (u8)(s & 0xFFu);
            p[2] = (u8)(s >> 8);
            p += 3;
        }
    } else {
        i32 *p = (i32 *)dst;
        for (u32 i = 0; i < nframes; i++) {
            p[i] = (((i32)mix[i * 2] + (i32)mix[i * 2 + 1]) >> 1) << 16;
        }
    }
}

static void uac_pump_one(XhciCtrl *c, XhciUac *u)
{
    if (!u->used || !u->running || !c->present || c->failed) {
        return;
    }

    /* Derive real in-flight count directly from ring enqueue vs tracked dequeue */
    u32 used_trbs = (u->ring.idx + UAC_RING_USABLE - u->deq_idx) % UAC_RING_USABLE;
    u->inflight = used_trbs;

    u32 max_allowed = u->target_inflight;
    if (max_allowed > UAC_MAX_INFLIGHT) {
        max_allowed = UAC_MAX_INFLIGHT;
    }

    if (max_allowed >= UAC_RING_USABLE) {
        max_allowed = UAC_RING_USABLE - 1u;
    }

    if (max_allowed >= UAC_DMA_SLOTS) {
        max_allowed = UAC_DMA_SLOTS - 1u;
    }

    u32 stride = u->ioc_stride ? u->ioc_stride : 1u;
    int pushed = 0;
    while (u->inflight < max_allowed) {
        u32 slot = u->next_slot;
        u->next_slot = (slot + 1u) % UAC_DMA_SLOTS;
        u8 *buf = u->dma_buf + slot * UAC_SLOT_BYTES;
        uac_pack_slot(u, buf, u->frames_per_pkt);
        u32 ioc = 0;

        if (++u->ioc_cnt >= stride) {
            u->ioc_cnt = 0;
            ioc = TRB_IOC;
        }

        /* TRB_ISOCH | SIA (Start Isoch ASAP), with IOC batched every ~2 ms */
        ring_push(&u->ring, (u64)buf, u->pkt_bytes, TRB_TYPE(TRB_ISOCH) | TRB_SIA | ioc);
        u->inflight = (u->ring.idx + UAC_RING_USABLE - u->deq_idx) % UAC_RING_USABLE;
        pushed = 1;
    }

    if (pushed) {
        ring_doorbell(c, u->slot_id, u->dci);
    }
}

static int uac_on_xfer_evt(XhciCtrl *c, u8 slot, u8 ep_id, u32 cc)
{
    for (int i = 0; i < XHCI_MAX_UAC; i++) {
        XhciUac *u = &s_uacs[i];
        if (!u->used || &s_ctrls[u->ctrl_idx] != c || u->slot_id != slot || u->dci != ep_id) {
            continue;
        }

        u->last_cc = cc;

        /* Do NOT decrement inflight on Ring Underrun or Ring Overrun (non-TRB status events). */
        if (cc == COMP_RING_UNDERRUN || cc == COMP_RING_OVERRUN) {
            if (u->running) {
                uac_pump_one(c, u);
            }

            return 1;
        }

        /* Compute completed TRBs safely from the Transfer Event's TRB pointer against deq_idx. */
        u32 prev_evt = (c->evt_idx == 0u) ? (EVT_TRBS - 1u) : (c->evt_idx - 1u);
        u64 trb_pa = c->evt[prev_evt].param;
        u64 ring_base = (u64)u->ring.trbs;
        u32 adv = 0;

        if (ring_base && trb_pa >= ring_base &&
            trb_pa < ring_base + (u64)RING_TRBS * sizeof(XhciTrb) &&
            ((trb_pa - ring_base) % sizeof(XhciTrb)) == 0) {
            u32 evt_trb = (u32)((trb_pa - ring_base) / sizeof(XhciTrb));
            u32 new_deq = (evt_trb >= UAC_RING_USABLE) ? 0u : ((evt_trb + 1u) % UAC_RING_USABLE);
            u32 cur_in = (u->ring.idx + UAC_RING_USABLE - u->deq_idx) % UAC_RING_USABLE;

            u32 dist = (new_deq + UAC_RING_USABLE - u->deq_idx) % UAC_RING_USABLE;
            if (dist > 0u && dist <= cur_in) {
                u->deq_idx = new_deq;
                adv = dist;
            }
        }

        u->inflight = (u->ring.idx + UAC_RING_USABLE - u->deq_idx) % UAC_RING_USABLE;
        if (u->inflight >= UAC_RING_USABLE) {
            u->inflight = UAC_RING_USABLE - 1u;
        }

        if (cc == CC_SUCCESS || cc == CC_SHORT_PKT) {
            u->pkts_done += (adv ? adv : 1u);
        } else {
            u->errs++;
        }

        if (u->running) {
            uac_pump_one(c, u);
        }

        return 1;
    }
    return 0;
}

static void uac_poll_all(void)
{
    for (int i = 0; i < XHCI_MAX_UAC; i++) {
        XhciUac *u = &s_uacs[i];
        if (u->used && u->running && u->inflight < u->target_inflight) {
            uac_pump_one(&s_ctrls[u->ctrl_idx], u);
        }
    }
}

static int uac_backend_start(void *priv)
{
    XhciUac *u = (XhciUac *)priv;
    if (!u->used) {
        return 0;
    }

    XhciCtrl *c = &s_ctrls[u->ctrl_idx];
    if (!c->present || c->failed) {
        return 0;
    }

    u->running = 1;
    uac_pump_one(c, u);
    return 1;
}

static void uac_backend_stop(void *priv)
{
    XhciUac *u = (XhciUac *)priv;
    u->running = 0;
}

static void uac_backend_dump(void *priv)
{
    XhciUac *u = (XhciUac *)priv;
    kprintf("      USB UAC%u ctrl %d slot %u (%04x:%04x) if=%u alt=%u ep=0x%02x mps=%u fpp=%u "
            "(%uB/pkt) pkts=%llu errs=%llu cc=%u\n",
            u->uac_ver, u->ctrl_idx, u->slot_id, u->vid, u->pid, u->as_iface, u->alt, u->ep_addr,
            u->mps, u->frames_per_pkt, u->pkt_bytes, u->pkts_done, u->errs, u->last_cc);
}

static void uac_read_product_name(XhciCtrl *c, u8 slot, u8 str_idx, u16 vid, u16 pid, char *out,
                                  usize cap)
{
    if (str_idx != 0) {
        u8 sbuf[128];
        memset(sbuf, 0, sizeof sbuf);

        const u16 req_len = 126u;
        if (xhci_ctrl_xfer(c, slot, USB_DIR_IN, USB_REQ_GET_DESCRIPTOR,
                           (u16)((USB_DT_STRING << 8) | str_idx), 0x0409, sbuf, req_len)) {
            u32 recvd = (c->ep0_rem <= req_len) ? (u32)(req_len - c->ep0_rem) : 0u;

            u32 slen = sbuf[0];
            if (slen > recvd) {
                slen = recvd;
            }

            if (slen > sizeof sbuf) {
                slen = (u32)sizeof sbuf;
            }

            if (slen >= 4u && sbuf[1] == USB_DT_STRING) {
                usize n = 0;
                for (u32 i = 2u; i + 1u < slen && n + 1u < cap; i += 2u) {
                    u16 ch = (u16)(sbuf[i] | ((u16)sbuf[i + 1u] << 8));
                    if (ch >= 0x20u && ch < 0x7Fu) {
                        out[n++] = (char)ch;
                    }
                }
                while (n > 0 && out[n - 1] == ' ') {
                    n--;
                }
                out[n] = 0;

                if (n > 0) {
                    return;
                }
            }
        }
    }

    ksnprintf(out, cap, "USB Audio (%04x:%04x)", vid, pid);
}

static int xhci_setup_uac(XhciCtrl *c, int ctrl_idx, u8 root_port, u8 slot, u8 speed, u16 vid,
                          u16 pid, u8 prod_str_idx, const XhciUacCandidate *cand)
{
    int uslot = -1;
    for (int i = 0; i < XHCI_MAX_UAC; i++) {
        if (!s_uacs[i].used) {
            uslot = i;
            break;
        }
    }

    if (uslot < 0) {
        kprintf("usb: UAC table full (%d/%d), ignoring %04x:%04x\n", XHCI_MAX_UAC, XHCI_MAX_UAC,
                vid, pid);
        return 0;
    }

    if (!audio_has_free_backend_slot()) {
        kprintf("usb: audio backend table full (%d/%d), ignoring UAC %04x:%04x\n",
                AUDIO_MAX_BACKENDS, AUDIO_MAX_BACKENDS, vid, pid);
        return 0;
    }

    u8 ep_num = cand->ep_addr & USB_ENDPOINT_NUMBER_MASK;
    if (ep_num == 0 || ep_num > 15) {
        return 0;
    }

    u8 dci = (u8)(ep_num * 2u); /* Isoch OUT DCI = ep_num * 2 */

    u32 fpp = 0, uframes = 8;
    u32 iv_xhci = uac_calc_interval(speed, cand->bInterval, cand->rate, &fpp, &uframes);

    u32 ioc_stride = (uframes < 16u) ? (16u / (uframes ? uframes : 1u)) : 1u;
    if (ioc_stride < 1u) {
        ioc_stride = 1u;
    }

    u32 target_inflight = (16u * 8u) / (uframes ? uframes : 1u);
    if (target_inflight < 24u) {
        target_inflight = 24u;
    }

    if (target_inflight > UAC_MAX_INFLIGHT) {
        target_inflight = UAC_MAX_INFLIGHT;
    }

    u32 pkt_bytes = fpp * cand->channels * cand->subslot;

    u32 max_esit = (u32)cand->mps * ((u32)cand->mult + 1u);
    if (pkt_bytes > max_esit && max_esit > 0) {
        fpp = max_esit / (cand->channels * cand->subslot);
        pkt_bytes = fpp * cand->channels * cand->subslot;
    }

    if (pkt_bytes == 0 || pkt_bytes > UAC_SLOT_BYTES) {
        return 0;
    }

    XhciTrb *tr_page = (XhciTrb *)page_alloc();

    u8 *dma_buf = (u8 *)pages_alloc(UAC_DMA_PAGES, 1);
    if (!tr_page || !dma_buf) {
        if (tr_page) {
            page_free(tr_page);
        }

        if (dma_buf) {
            pages_free(dma_buf, UAC_DMA_PAGES);
        }

        return 0;
    }

    /* Configure Isochronous OUT endpoint in xHCI */
    memset(c->in_ctx, 0, PAGE_SIZE);
    u32 *icc = ctx_slot_ptr(c, c->in_ctx, 0);
    u32 *in_slot = ctx_slot_ptr(c, c->in_ctx, 1);
    u32 *dev_slot = ctx_slot_ptr(c, c->dev_ctx[slot], 0);
    icc[1] = SLOT_FLAG | (1u << dci);
    memcpy(in_slot, dev_slot, c->csz ? 64u : 32u);

    u32 old_ent = (in_slot[0] >> 27) & (LAST_CTX_MASK >> 27);
    if (dci > old_ent) {
        in_slot[0] = (in_slot[0] & ~LAST_CTX_MASK) | LAST_CTX(dci);
    }

    u32 *ep = ctx_slot_ptr(c, c->in_ctx, (int)dci + 1);
    /* EP Type = Isoch OUT, CErr = 0 (mandatory for Isoch per xHCI §4.8.2) */
    ep[0] = (iv_xhci << 16) | (((max_esit >> 16) & 0xFFu) << 24);
    ep[1] = EP_TYPE(ISOC_OUT_EP) | ((u32)cand->mult << 8) | MAX_PACKET(cand->mps);
    u64 tr_pa = (u64)tr_page | EP_CTX_CYCLE_MASK;
    ep[2] = (u32)tr_pa;
    ep[3] = (u32)(tr_pa >> 32);
    ep[4] = ((max_esit & 0xFFFFu) << 16) | (pkt_bytes & 0xFFFFu);

    if (!xhci_cmd(c, (u64)c->in_ctx, 0, TRB_TYPE(TRB_CONFIG_EP) | ((u32)slot << 24), NULL)) {
        kprintf("usb: UAC CONFIG_EP failed (slot %u dci %u cc=%u)\n", slot, dci, c->cmd_cc);
        page_free(tr_page);
        pages_free(dma_buf, UAC_DMA_PAGES);
        return 0;
    }

    /* Activate the chosen Audio Streaming alternate setting */
    if (!xhci_ctrl_xfer(c, slot, USB_RECIP_INTERFACE, USB_REQ_SET_INTERFACE, cand->alt,
                        cand->as_iface, NULL, 0)) {
        kprintf("usb: UAC SET_INTERFACE(%u, alt %u) failed (cc=%u)\n", cand->as_iface, cand->alt,
                c->ep0_cc);
    }

    /* Set 48 kHz sample rate (UAC1 endpoint control or UAC2 clock source) */
    if (cand->uac_ver == 1 && cand->ep_freq_ctrl) {
        u8 freq3[3] = {(u8)(cand->rate & 0xFFu), (u8)((cand->rate >> 8) & 0xFFu),
                       (u8)((cand->rate >> 16) & 0xFFu)};
        xhci_ctrl_xfer(c, slot, USB_TYPE_CLASS | USB_RECIP_ENDPOINT, UAC_SET_CUR,
                       UAC_EP_CS_ATTR_SAMPLE_RATE << 8, cand->ep_addr, freq3, 3);
    } else if (cand->uac_ver == 2 && cand->clock_id) {
        u8 freq4[4] = {(u8)(cand->rate & 0xFFu), (u8)((cand->rate >> 8) & 0xFFu),
                       (u8)((cand->rate >> 16) & 0xFFu), (u8)((cand->rate >> 24) & 0xFFu)};
        xhci_ctrl_xfer(c, slot, USB_TYPE_CLASS | USB_RECIP_INTERFACE, UAC2_CS_CUR,
                       UAC2_CS_CONTROL_SAM_FREQ << 8,
                       (u16)(((u16)cand->clock_id << 8) | cand->ac_iface), freq4, 4);
    }

    /* Unmute discovered Feature Units (master + L/R channels) */
    u8 unmute = 0;
    for (u8 f = 0; f < cand->nfus; f++) {
        u16 widx = (u16)(((u16)cand->fu_ids[f] << 8) | cand->ac_iface);
        xhci_ctrl_xfer(c, slot, USB_TYPE_CLASS | USB_RECIP_INTERFACE, UAC_SET_CUR, UAC_FU_MUTE << 8,
                       widx, &unmute, 1); /* ch 0 */
        xhci_ctrl_xfer(c, slot, USB_TYPE_CLASS | USB_RECIP_INTERFACE, UAC_SET_CUR,
                       (UAC_FU_MUTE << 8) | 1, widx, &unmute, 1); /* ch 1 */
        xhci_ctrl_xfer(c, slot, USB_TYPE_CLASS | USB_RECIP_INTERFACE, UAC_SET_CUR,
                       (UAC_FU_MUTE << 8) | 2, widx, &unmute, 1); /* ch 2 */
    }

    XhciUac *u = &s_uacs[uslot];
    memset(u, 0, sizeof *u);
    ring_init(&u->ring, tr_page);
    u->used = 1;
    u->backend_id = -1;
    u->ctrl_idx = ctrl_idx;
    u->root_port = root_port;
    u->slot_id = slot;
    u->speed = speed;
    u->uac_ver = cand->uac_ver;
    u->ac_iface = cand->ac_iface;
    u->as_iface = cand->as_iface;
    u->alt = cand->alt;
    u->ep_addr = cand->ep_addr;
    u->dci = dci;
    u->mps = cand->mps;
    u->mult = cand->mult;
    u->bInterval = cand->bInterval;
    u->channels = cand->channels;
    u->subslot = cand->subslot;
    u->bits = cand->bits;
    u->rate = cand->rate;
    u->frames_per_pkt = fpp;
    u->pkt_bytes = pkt_bytes;
    u->target_inflight = target_inflight;
    u->ioc_stride = ioc_stride;
    u->deq_idx = 0;
    u->ioc_cnt = 0;
    u->clock_id = cand->clock_id;
    u->ep_freq_ctrl = cand->ep_freq_ctrl;
    u->nfus = cand->nfus;
    for (u8 f = 0; f < cand->nfus; f++) {
        u->fu_ids[f] = cand->fu_ids[f];
    }
    u->vid = vid;
    u->pid = pid;
    u->dma_buf = dma_buf;
    uac_read_product_name(c, slot, prod_str_idx, vid, pid, u->name, sizeof u->name);
    s_nuacs++;

    kprintf("usb: UAC%u audio \"%s\" (%04x:%04x) if=%u alt=%u ep=0x%02x %uHz %uch %u-bit "
            "(%uB/subslot, %uB/pkt, ioc/%u)\n",
            u->uac_ver, u->name, vid, pid, u->as_iface, u->alt, u->ep_addr, u->rate, u->channels,
            u->bits, u->subslot, u->pkt_bytes, u->ioc_stride);

    static const AudioBackendOps ops = {
        uac_backend_start,
        uac_backend_stop,
        uac_backend_dump,
    };

    u->backend_id =
        audio_register_backend(AUDIO_BACK_USB, u->name, u->rate, u->channels, u->bits, &ops, u);
    if (u->backend_id < 0) {
        u->running = 0;
        u->used = 0;

        if (s_nuacs > 0) {
            s_nuacs--;
        }

        /* Deselect streaming alt setting and stop/drop the configured Isoch OUT endpoint
         * before freeing its transfer ring and DMA buffers. */
        if (c->present && !c->failed && c->dev_ctx[slot]) {
            xhci_ctrl_xfer(c, slot, USB_RECIP_INTERFACE, USB_REQ_SET_INTERFACE, 0, cand->as_iface,
                           NULL, 0);
            xhci_cmd(c, 0, 0, TRB_TYPE(TRB_STOP_EP) | ((u32)dci << 16) | ((u32)slot << 24), NULL);
            memset(c->in_ctx, 0, PAGE_SIZE);
            u32 *drop_icc = ctx_slot_ptr(c, c->in_ctx, 0);
            u32 *drop_slot = ctx_slot_ptr(c, c->in_ctx, 1);
            u32 *cur_dev_slot = ctx_slot_ptr(c, c->dev_ctx[slot], 0);
            drop_icc[0] = (1u << dci);
            drop_icc[1] = SLOT_FLAG;
            memcpy(drop_slot, cur_dev_slot, c->csz ? 64u : 32u);
            u32 new_ent = 1u;
            for (u32 k = EP_CTX_PER_DEV; k >= 2u; k--) {
                if (k == dci) {
                    continue;
                }

                u32 *epc = ctx_slot_ptr(c, c->dev_ctx[slot], (int)k);
                if ((epc[0] & EP_STATE_MASK) != EP_STATE_DISABLED) {
                    new_ent = k;
                    break;
                }
            }
            drop_slot[0] = (drop_slot[0] & ~LAST_CTX_MASK) | LAST_CTX(new_ent);
            xhci_cmd(c, (u64)c->in_ctx, 0, TRB_TYPE(TRB_CONFIG_EP) | ((u32)slot << 24), NULL);
        }

        page_free(tr_page);
        pages_free(dma_buf, UAC_DMA_PAGES);
        u->ring.trbs = NULL;
        u->dma_buf = NULL;
        return 0;
    }

    return 1;
}

static void uac_detach_port(XhciCtrl *c, int ctrl_idx, u8 port)
{
    for (int i = 0; i < XHCI_MAX_UAC; i++) {
        XhciUac *u = &s_uacs[i];
        if (!u->used || u->ctrl_idx != ctrl_idx || u->root_port != port) {
            continue;
        }

        u8 slot = u->slot_id;
        int bid = u->backend_id;
        u->running = 0;
        u->used = 0;
        u->backend_id = -1;

        if (s_nuacs > 0) {
            s_nuacs--;
        }

        if (bid >= 0) {
            audio_unregister_backend(bid);
        }

        if (slot && c->dev_ctx[slot]) {
            xhci_cmd(c, 0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | ((u32)slot << 24), NULL);
            c->dcbaa[slot] = 0;
            page_free(c->dev_ctx[slot]);
            c->dev_ctx[slot] = NULL;

            if (c->ep0[slot].trbs) {
                page_free(c->ep0[slot].trbs);
                c->ep0[slot].trbs = NULL;
            }
        }

        if (u->ring.trbs) {
            page_free(u->ring.trbs);
        }

        if (u->dma_buf) {
            pages_free(u->dma_buf, UAC_DMA_PAGES);
        }

        u->ring.trbs = NULL;
        u->dma_buf = NULL;
        kprintf("usb: detached UAC audio \"%s\" (ctrl %d port %u)\n", u->name, ctrl_idx, port);
    }
}
