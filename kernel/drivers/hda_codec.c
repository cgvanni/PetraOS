/* hda_codec.c -- HDA codec discovery, analog/Realtek output routing, and
 * digital HDMI/DisplayPort audio codec setup (ELD, channel map, InfoFrame).
 *
 * Pure codec/widget layer: communicates strictly through hda_verb() /
 * hda_get_param() / hda_get_conn() provided by the HDA controller driver (hda.c).
 */
#include "hda_int.h"

static void hda_unmute_widget(HdaDev *h, u8 codec, u8 nid, u32 wcap, u32 max_in)
{
    if (wcap & AC_WCAP_OUT_AMP) { /* Out Amp Present */
        u32 ampcap = (wcap & AC_WCAP_AMP_OVRD)
                         ? hda_get_param(h, codec, nid, AC_PAR_AMP_OUT_CAP)
                         : hda_get_param(h, codec, h->afg_nid, AC_PAR_AMP_OUT_CAP);

        u32 gain = ampcap & AC_AMPCAP_OFFSET; /* Offset = 0 dB gain step */
        if (gain > AC_AMPCAP_OFFSET) {
            gain = AC_AMPCAP_OFFSET;
        }

        /* SET_AMP_GAIN_MUTE: out=1(0x8000), left=1(0x2000), right=1(0x1000), mute=0 */
        hda_verb(h, codec, nid,
                 (AC_VERB_SET_AMP_GAIN_MUTE << 8) | AC_AMP_SET_OUTPUT | AC_AMP_SET_LEFT |
                     AC_AMP_SET_RIGHT | gain);
    }

    if (wcap & AC_WCAP_IN_AMP) { /* In Amp Present */
        u32 ampcap = (wcap & AC_WCAP_AMP_OVRD)
                         ? hda_get_param(h, codec, nid, AC_PAR_AMP_IN_CAP)
                         : hda_get_param(h, codec, h->afg_nid, AC_PAR_AMP_IN_CAP);
        u32 gain = ampcap & AC_AMPCAP_OFFSET;

        if (max_in == 0) {
            max_in = 4u;
        }

        if (max_in > 16u) {
            max_in = 16u;
        }

        for (u32 idx = 0; idx < max_in; idx++) {
            hda_verb(h, codec, nid,
                     (AC_VERB_SET_AMP_GAIN_MUTE << 8) | AC_AMP_SET_INPUT | AC_AMP_SET_LEFT |
                         AC_AMP_SET_RIGHT | (idx << AC_AMP_SET_INDEX_SHIFT) | gain);
        }
    }
}

/* Trace backwards from `nid` to find an Audio Output (DAC/Digital Converter, type 0).
 * When `avoid_mask` is non-zero, prefer converters not already claimed by another pin. */
static u8 hda_trace_to_dac_ex(HdaDev *h, u8 codec, u8 nid, int depth, u32 avoid_mask)
{
    if (depth > 4) {
        return 0;
    }

    u32 wcap = hda_get_param(h, codec, nid, AC_PAR_AUDIO_WIDGET_CAP);

    u32 wtype = (wcap >> AC_WCAP_TYPE_SHIFT) & (AC_WCAP_TYPE >> AC_WCAP_TYPE_SHIFT);
    if (wtype == 0) {
        if (avoid_mask && nid < 32u && (avoid_mask & (1u << nid))) {
            return 0;
        }

        hda_verb(h, codec, nid, (AC_VERB_SET_POWER_STATE << 8) | AC_PWRST_D0); /* D0 */
        hda_unmute_widget(h, codec, nid, wcap, 0);
        return nid;
    }

    u32 clen_raw = hda_get_param(h, codec, nid, AC_PAR_CONNLIST_LEN);
    int long_form = (clen_raw & AC_CLIST_LONG) != 0;

    u32 clen = clen_raw & AC_CLIST_LENGTH;
    if (clen == 0 || clen > HDA_MAX_CONNECTIONS) {
        return 0;
    }

    for (u32 i = 0; i < clen; i++) {
        u32 cnid = hda_get_conn(h, codec, nid, (u8)i, long_form) & 0x7Fu;
        if (cnid == 0 || cnid == nid) {
            continue;
        }

        u8 dac = hda_trace_to_dac_ex(h, codec, (u8)cnid, depth + 1, avoid_mask);
        if (dac) {
            /* Select connection i if this widget has a connection selector */
            if (clen > 1 && (wtype == AC_WID_AUD_SEL || wtype == AC_WID_PIN)) {
                hda_verb(h, codec, nid, (AC_VERB_SET_CONNECT_SEL << 8) | (i & 0xFFu));
            }

            hda_verb(h, codec, nid, (AC_VERB_SET_POWER_STATE << 8) | AC_PWRST_D0); /* D0 */
            hda_unmute_widget(h, codec, nid, wcap, clen);
            return dac;
        }
    }
    return 0;
}

static u8 hda_trace_to_dac(HdaDev *h, u8 codec, u8 nid, int depth)
{
    return hda_trace_to_dac_ex(h, codec, nid, depth, 0u);
}

/* Parse monitor name & connection type (0=HDMI, 1=DP) from ELD via GET_ELD_DATA. */
static void hda_read_eld(HdaDev *h, u8 codec, u8 pin, char *mon_out, usize mon_cap,
                         u8 *conn_type_out)
{
    if (mon_out && mon_cap) {
        mon_out[0] = 0;
    }

    if (conn_type_out) {
        *conn_type_out = 0;
    }

    /* GET_DIP_SIZE / ELD size: param 0xF2E00 (bit 3:0 = 0x8 -> ELD size) */
    u32 eld_sz =
        hda_verb(h, codec, pin, (AC_VERB_GET_HDMI_DIP_SIZE << 8) | AC_DIPSIZE_ELD_BUF) & 0xFFu;
    if (eld_sz < ELD_FIXED_BYTES) {
        return;
    }

    if (eld_sz > 96u) {
        eld_sz = 96u;
    }

    u8 eld[96];
    for (u32 i = 0; i < eld_sz; i++) {
        u32 v = hda_verb(h, codec, pin, (AC_VERB_GET_HDMI_ELDD << 8) | i);
        if (!(v & AC_ELDD_ELD_VALID)) {
            return; /* Valid bit clear */
        }

        eld[i] = (u8)(v & AC_ELDD_ELD_DATA);
    }

    if (conn_type_out) {
        *conn_type_out = (u8)((eld[5] >> 2) & 3u); /* 0 = HDMI, 1 = DP */
    }

    u32 mnl = eld[4] & 0x1Fu; /* Monitor Name Length (bytes 20..20+mnl-1) */
    if (!mon_out || mon_cap < 2 || mnl == 0 || ELD_FIXED_BYTES + mnl > eld_sz) {
        return;
    }

    usize n = 0;
    for (u32 i = 0; i < mnl && n + 1 < mon_cap; i++) {
        u8 ch = eld[ELD_FIXED_BYTES + i];
        if (ch == '\n' || ch == 0) {
            break;
        }

        if (ch >= 0x20u && ch < 0x7Fu) {
            mon_out[n++] = (char)ch;
        }
    }
    while (n > 0 && mon_out[n - 1] == ' ') {
        n--;
    }
    mon_out[n] = 0;
}

/* Program an HDMI or DisplayPort Audio InfoFrame (2ch, 48 kHz, 16-bit LPCM) via DIP verbs.
 * Standard HDMI and DisplayPort sequences follow FreeBSD sys/dev/sound/pci/hda/hdaa.c
 * (BSD-2-Clause): stop DIP transmit, clear the 32-byte DIP buffer, write the Audio
 * InfoFrame header and 2-channel stereo payload (CC=1, CA=0), and enable best-effort
 * transmission.
 * The NVIDIA DisplayPort branch is written independently for NVIDIA HDA hardware, which
 * expects the HDMI byte layout and checksum byte together with DisplayPort header values. */
static void hda_hdmi_program_dip(HdaDev *h, u8 codec, u8 pin, u8 conn_type)
{
    /* Stop audio infoframe transmission. */
    hda_verb(h, codec, pin, AC_VERB_SET_HDMI_DIP_INDEX << 8); /* SET_HDMI_DIP_INDEX = 0x00 */
    hda_verb(h, codec, pin,
             (AC_VERB_SET_HDMI_DIP_XMIT << 8) |
                 AC_DIPXMIT_DISABLE); /* SET_HDMI_DIP_XMIT  = 0x00 (disable) */

    /* Clear the 32-byte audio infoframe buffer. */
    hda_verb(h, codec, pin, AC_VERB_SET_HDMI_DIP_INDEX << 8);
    for (int k = 0; k < 32; k++) {
        hda_verb(h, codec, pin, AC_VERB_SET_HDMI_DIP_DATA << 8);
    }

    /* Write HDMI / DisplayPort 2-channel LPCM Audio InfoFrame (totalchn = 2 -> CC = 1, CA = 0). */
    const u8 cc = 0x01u; /* 2 channels - 1 */
    const u8 ca = 0x00u; /* FL, FR stereo */
    int is_dp = (conn_type == 1u);
    int is_nv = ((h->codec_vid >> 16) == 0x10DEu) || (h->pci.vendor == 0x10DEu);

    hda_verb(h, codec, pin, AC_VERB_SET_HDMI_DIP_INDEX << 8);

    if (is_dp && !is_nv) {
        /* Standard DisplayPort Audio InfoFrame (FreeBSD hdaa.c): 3-byte DP header, no checksum */
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | HDMI_INFOFRAME_TYPE_AUDIO);
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | 0x1Bu);
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | 0x44u);
    } else if (is_dp && is_nv) {
        /* NVIDIA DisplayPort: DisplayPort header bytes with HDMI layout and checksum byte */
        u8 csum = (u8)(0u - (u8)(HDMI_INFOFRAME_TYPE_AUDIO + 0x1Bu + 0x44u + cc + ca));
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | HDMI_INFOFRAME_TYPE_AUDIO);
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | 0x1Bu);
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | 0x44u);
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | csum);
    } else {
        /* Standard HDMI Audio InfoFrame (FreeBSD hdaa.c): 3-byte HDMI header + checksum */
        u8 csum = (u8)(0u - (u8)(HDMI_INFOFRAME_TYPE_AUDIO + 0x01u + HDMI_AUDIO_INFOFRAME_SIZE +
                                 cc + ca));
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | HDMI_INFOFRAME_TYPE_AUDIO);
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | 0x01u);
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | HDMI_AUDIO_INFOFRAME_SIZE);
        hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | csum);
    }

    hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | cc);
    hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | 0x00u);
    hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | 0x00u);
    hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_DIP_DATA << 8) | ca);

    /* Start audio infoframe transmission (best effort). */
    hda_verb(h, codec, pin, AC_VERB_SET_HDMI_DIP_INDEX << 8);
    hda_verb(h, codec, pin,
             (AC_VERB_SET_HDMI_DIP_XMIT << 8) | AC_DIPXMIT_BEST); /* SET_HDMI_DIP_XMIT = 0xC0 */
}

/* Configure a digital HDMI/DP pin + converter pair for 48 kHz 16-bit stereo on Stream 1. */
static int hda_setup_hdmi_pin(HdaDev *h, u8 codec, u8 pin, u32 wcap, u8 dac, u8 conn_type)
{
    /* Power on pin and converter */
    hda_verb(h, codec, pin, (AC_VERB_SET_POWER_STATE << 8) | AC_PWRST_D0);
    hda_verb(h, codec, dac, (AC_VERB_SET_POWER_STATE << 8) | AC_PWRST_D0);

    /* Enable IEC60958 digital converter output (DIGEN = 1, LPCM) */
    hda_verb(h, codec, dac, (AC_VERB_SET_DIGI_CONVERT_1 << 8) | AC_DIG1_ENABLE);

    /* Configure converter for Stream 1, channel 0, 2 channels (cnt=1), 48 kHz 16-bit stereo */
    hda_verb(h, codec, dac,
             (AC_VERB_SET_CVT_CHAN_COUNT << 8) | 1u); /* SET_CVT_CHAN_COUNT = 2 - 1 = 1 */
    hda_verb(h, codec, dac,
             (AC_VERB_SET_CHANNEL_STREAMID << 8) |
                 (1u << AC_CONV_STREAM_SHIFT)); /* SET_CHANNEL_STREAMID = stream 1, ch 0 */
    hda_verb(h, codec, dac, (AC_VERB_SET_STREAM_FORMAT << 8) | HDA_FMT_48K_16_2CH);

    /* Map HDA stereo channels 0/1 to HDMI/DP ASP slots 0/1 (SET_ASP_CHAN_MAP) */
    hda_verb(h, codec, pin, AC_VERB_SET_HDMI_CHAN_SLOT << 8);           /* slot 0 <- ch 0 */
    hda_verb(h, codec, pin, (AC_VERB_SET_HDMI_CHAN_SLOT << 8) | 0x11u); /* slot 1 <- ch 1 */
    for (u32 slot = 2u; slot < 8u; slot++) {
        hda_verb(h, codec, pin,
                 (AC_VERB_SET_HDMI_CHAN_SLOT << 8) | AC_CVTMAP_CHAN |
                     slot); /* mute unused slots 2..7 */
    }

    /* Enable pin output and unmute */
    hda_verb(h, codec, pin, (AC_VERB_SET_PIN_WIDGET_CONTROL << 8) | AC_PINCTL_OUT_EN); /* OUT_EN */
    hda_unmute_widget(h, codec, pin, wcap, 0);

    /* Program HDMI / DisplayPort stereo Audio InfoFrame */
    hda_hdmi_program_dip(h, codec, pin, conn_type);
    return 1;
}

static int hda_setup_hdmi_codec(HdaDev *h, u8 codec, u8 wstart, u8 wcount)
{
    /* Disable previously active fallback pins before re-binding. */
    for (int k = 0; k < h->npaths; k++) {
        hda_verb(h, codec, h->pin_nid[k],
                 (AC_VERB_SET_HDMI_DIP_XMIT << 8) | AC_DIPXMIT_DISABLE); /* DIP_XMIT = DISABLE */
        hda_verb(h, codec, h->pin_nid[k], AC_VERB_SET_PIN_WIDGET_CONTROL << 8); /* OUT_EN = 0 */
    }
    h->npaths = 0;
    h->eld_monitor[0] = 0;
    h->eld_conn_type = 0;

    u32 used_dacs = 0;
    int plugged_found = 0;

    /* Pass 0: digital pins with Presence Detect (bit 31) active;
     * Pass 1: fallback to any physically connected digital output pin if none sensed yet. */
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 && h->npaths > 0) {
            break;
        }

        for (u8 i = 0; i < wcount && h->npaths < HDA_MAX_PATHS; i++) {
            u8 nid = (u8)(wstart + i);

            u32 wcap = hda_get_param(h, codec, nid, AC_PAR_AUDIO_WIDGET_CAP);
            if (((wcap >> AC_WCAP_TYPE_SHIFT) & (AC_WCAP_TYPE >> AC_WCAP_TYPE_SHIFT)) !=
                AC_WID_PIN) {
                continue; /* Pin Complex */
            }

            u32 pincap = hda_get_param(h, codec, nid, AC_PAR_PIN_CAP);
            if (!(pincap & AC_PINCAP_OUT)) {
                continue; /* Output capable */
            }

            if (!(wcap & AC_WCAP_DIGITAL)) {
                continue; /* Digital widget */
            }

            u32 cfg = hda_verb(h, codec, nid, AC_VERB_GET_CONFIG_DEFAULT << 8);

            u32 port_conn = (cfg >> AC_DEFCFG_PORT_CONN_SHIFT) &
                            (AC_DEFCFG_PORT_CONN >> AC_DEFCFG_PORT_CONN_SHIFT);
            if (port_conn == AC_JACK_PORT_NONE) {
                continue; /* No physical connection */
            }

            u32 sense = hda_verb(h, codec, nid, AC_VERB_GET_PIN_SENSE << 8);
            int present = (sense & AC_PINSENSE_PRESENCE) != 0;
            int eldv = (sense & 0x40000000u) != 0;

            if (pass == 0 && !present) {
                continue;
            }

            u8 dac = hda_trace_to_dac_ex(h, codec, nid, 0, used_dacs);
            if (!dac) {
                dac = hda_trace_to_dac(h, codec, nid, 0);
            }

            if (!dac) {
                continue;
            }

            if (dac < 32u) {
                used_dacs |= (1u << dac);
            }

            u8 conn_type = 0;

            if (eldv) {
                char mon[32];
                hda_read_eld(h, codec, nid, mon, sizeof mon, &conn_type);

                if (mon[0] && !h->eld_monitor[0]) {
                    kstrlcpy(h->eld_monitor, mon, sizeof h->eld_monitor);
                    h->eld_conn_type = conn_type;
                } else if (!h->eld_monitor[0]) {
                    h->eld_conn_type = conn_type;
                }
            }

            hda_setup_hdmi_pin(h, codec, nid, wcap, dac, conn_type);

            if (present) {
                plugged_found = 1;
            }

            h->pin_nid[h->npaths] = nid;
            h->dac_nid[h->npaths] = dac;
            h->npaths++;
        }
    }
    return (h->npaths > 0) ? (plugged_found ? 2 : 1) : 0;
}

static int hda_setup_analog_codec(HdaDev *h, u8 codec, u8 wstart, u8 wcount)
{
    /* Enable ALL connected primary analog output pins (Line Out, Speaker, HP Out)
     * so both rear speakers (e.g. ALC1220 pin 0x14) and front-panel headphones
     * (e.g. ALC1220 pin 0x1b) receive Stream 1 simultaneously. */
    h->npaths = 0;
    for (int pass = 0; pass < 2 && h->npaths < HDA_MAX_PATHS; pass++) {
        for (u8 i = 0; i < wcount && h->npaths < HDA_MAX_PATHS; i++) {
            u8 nid = (u8)(wstart + i);

            u32 wcap = hda_get_param(h, codec, nid, AC_PAR_AUDIO_WIDGET_CAP);
            if (((wcap >> AC_WCAP_TYPE_SHIFT) & (AC_WCAP_TYPE >> AC_WCAP_TYPE_SHIFT)) !=
                AC_WID_PIN) {
                continue; /* Pin Complex */
            }

            u32 pincap = hda_get_param(h, codec, nid, AC_PAR_PIN_CAP);
            if (!(pincap & AC_PINCAP_OUT)) {
                continue; /* Output capable */
            }

            u32 cfg = hda_verb(h, codec, nid, AC_VERB_GET_CONFIG_DEFAULT << 8);
            u32 port_conn = (cfg >> AC_DEFCFG_PORT_CONN_SHIFT) &
                            (AC_DEFCFG_PORT_CONN >> AC_DEFCFG_PORT_CONN_SHIFT);
            u32 def_dev =
                (cfg >> AC_DEFCFG_DEVICE_SHIFT) & (AC_DEFCFG_DEVICE >> AC_DEFCFG_DEVICE_SHIFT);

            if (port_conn == AC_JACK_PORT_NONE) {
                continue; /* No physical connection */
            }

            int is_primary = (def_dev == AC_JACK_LINE_OUT || def_dev == AC_JACK_SPEAKER ||
                              def_dev == AC_JACK_HP_OUT); /* LineOut/Spkr/HP */
            if (pass == 0 && !is_primary) {
                continue;
            }

            if (pass == 1 && (is_primary || h->npaths > 0)) {
                continue;
            }

            int dup = 0;
            for (int k = 0; k < h->npaths; k++) {
                if (h->pin_nid[k] == nid) {
                    dup = 1;
                }
            }

            if (dup) {
                continue;
            }

            u8 dac = hda_trace_to_dac(h, codec, nid, 0);
            if (!dac) {
                continue;
            }

            /* Power on pin, enable output (+ HP drive if supported) and EAPD */
            hda_verb(h, codec, nid, (AC_VERB_SET_POWER_STATE << 8) | AC_PWRST_D0);
            u8 pctl = AC_PINCTL_OUT_EN;

            if (pincap & AC_PINCAP_HP_DRV) {
                pctl |= AC_PINCTL_HP_EN; /* HP amp enable */
            }

            hda_verb(h, codec, nid, (AC_VERB_SET_PIN_WIDGET_CONTROL << 8) | pctl);

            if (pincap & AC_PINCAP_EAPD) {
                hda_verb(h, codec, nid,
                         (AC_VERB_SET_EAPD_BTLENABLE << 8) | AC_EAPDBTL_EAPD); /* EAPD enable */
            }

            hda_unmute_widget(h, codec, nid, wcap, 0);

            /* Configure DAC for Stream 1, channel 0, 48 kHz 16-bit stereo */
            hda_verb(h, codec, dac,
                     (AC_VERB_SET_CHANNEL_STREAMID << 8) | (1u << AC_CONV_STREAM_SHIFT));
            hda_verb(h, codec, dac, (AC_VERB_SET_STREAM_FORMAT << 8) | HDA_FMT_48K_16_2CH);

            h->pin_nid[h->npaths] = nid;
            h->dac_nid[h->npaths] = dac;
            h->npaths++;
        }
    }
    return h->npaths > 0;
}

int hda_codec_setup(HdaDev *h, u8 codec)
{
    u32 sub = hda_get_param(h, codec, 0, AC_PAR_NODE_COUNT);
    u8 start = (u8)((sub >> 16) & 0xFFu);

    u8 count = (u8)(sub & 0xFFu);
    if (count == 0) {
        return 0;
    }

    u8 afg = 0;
    for (u8 i = 0; i < count; i++) {
        u8 nid = (u8)(start + i);

        u32 ftype = hda_get_param(h, codec, nid, AC_PAR_FUNCTION_TYPE) & AC_FGT_TYPE;
        if (ftype == AC_GRP_AUDIO_FUNCTION) {
            afg = nid;
            break;
        }
    }

    if (!afg) {
        return 0;
    }

    h->codec_addr = codec;
    h->afg_nid = afg;
    h->codec_vid = hda_get_param(h, codec, 0, AC_PAR_VENDOR_ID);

    /* Power on AFG (D0) and let codec settle */
    hda_verb(h, codec, afg, (AC_VERB_SET_POWER_STATE << 8) | AC_PWRST_D0);
    udelay(10000);

    u32 wsub = hda_get_param(h, codec, afg, AC_PAR_NODE_COUNT);
    u8 wstart = (u8)((wsub >> 16) & 0xFFu);
    u8 wcount = (u8)(wsub & 0xFFu);

    if (h->is_hdmi) {
        return hda_setup_hdmi_codec(h, codec, wstart, wcount) > 0;
    }

    return hda_setup_analog_codec(h, codec, wstart, wcount);
}

int hda_codec_refresh(HdaDev *h)
{
    if (!h || !h->present || !h->mmio || !h->afg_nid) {
        return 0;
    }

    u32 wsub = hda_get_param(h, h->codec_addr, h->afg_nid, AC_PAR_NODE_COUNT);
    u8 wstart = (u8)((wsub >> 16) & 0xFFu);

    u8 wcount = (u8)(wsub & 0xFFu);
    if (!wcount) {
        return 0;
    }

    if (h->is_hdmi) {
        int rc = hda_setup_hdmi_codec(h, h->codec_addr, wstart, wcount);
        if (rc == 2) {
            kprintf("hda: %02x:%02x.%u HDMI/DP active (%s, mon=\"%s\", paths=%d, "
                    "pin=0x%02x->dac=0x%02x)\n",
                    h->pci.bus, h->pci.dev, h->pci.fn, h->eld_conn_type == 1u ? "DP" : "HDMI",
                    h->eld_monitor[0] ? h->eld_monitor : "unknown", h->npaths,
                    h->npaths > 0 ? h->pin_nid[0] : 0, h->npaths > 0 ? h->dac_nid[0] : 0);
            return 1;
        }

        return 0;
    }

    return hda_codec_is_plugged(h);
}

int hda_codec_is_plugged(HdaDev *h)
{
    if (!h || !h->present || !h->mmio || h->npaths <= 0) {
        return 0;
    }

    u8 c = h->codec_addr;
    for (int i = 0; i < h->npaths; i++) {
        u8 pin = h->pin_nid[i];
        u32 cfg = hda_verb(h, c, pin, AC_VERB_GET_CONFIG_DEFAULT << 8);

        u32 port =
            (cfg >> AC_DEFCFG_PORT_CONN_SHIFT) & (AC_DEFCFG_PORT_CONN >> AC_DEFCFG_PORT_CONN_SHIFT);
        if (!h->is_hdmi &&
            port == AC_JACK_PORT_FIXED) { /* Fixed built-in speaker / QEMU internal */
            return 1;
        }

        u32 pincap = hda_get_param(h, c, pin, AC_PAR_PIN_CAP);
        if (!(pincap & AC_PINCAP_PRES_DETECT)) {
            if (!h->is_hdmi) {
                return 1; /* No presence sense capability -> assume connected */
            }

            continue;
        }

        u32 sense = hda_verb(h, c, pin, AC_VERB_GET_PIN_SENSE << 8);
        if (sense & AC_PINSENSE_PRESENCE) {
            return 1;
        }
    }
    return 0;
}

void hda_codec_build_label(const HdaDev *h, char *out, usize cap)
{
    if (!h || !out || !cap) {
        return;
    }

    if (h->is_hdmi) {
        const char *vendor = (h->pci.vendor == 0x10DE)   ? "NVIDIA"
                             : (h->pci.vendor == 0x1002) ? "AMD"
                                                         : "GPU";

        if (h->eld_monitor[0]) {
            ksnprintf(out, cap, "%s HDMI/DP (%s)", vendor, h->eld_monitor);
        } else {
            ksnprintf(out, cap, "%s HDMI/DP Audio (%04x:%04x)", vendor, h->pci.vendor,
                      h->pci.device);
        }

        return;
    }

    if ((h->codec_vid >> 16) == 0x10ECu) {
        ksnprintf(out, cap, "Realtek ALC%04X (%04x:%04x)", h->codec_vid & 0xFFFFu, h->pci.vendor,
                  h->pci.device);
        return;
    }

    ksnprintf(out, cap, "Intel HD Audio (%04x:%04x)", h->pci.vendor, h->pci.device);
}

static const char *hda_def_dev_name(u32 d)
{
    static const char *const k[16] = {
        "LineOut", "Speaker", "HPOut", "CD",        "SPDIFOut", "DigOut", "ModemLine", "ModemHand",
        "LineIn",  "AUX",     "MicIn", "Telephony", "SPDIFIn",  "DigIn",  "Rsvd",      "Other"};
    return k[d & 15u];
}

void hda_codec_diag(HdaDev *h)
{
    if (!h || !h->present || !h->mmio) {
        return;
    }

    u8 c = h->codec_addr;
    u32 vid = hda_get_param(h, c, 0, AC_PAR_VENDOR_ID);
    u32 rev = hda_get_param(h, c, 0, AC_PAR_REV_ID);
    kprintf(
        "hda diag: %02x:%02x.%u (%04x:%04x) %s codec=%u vid=0x%08x rev=0x%08x afg=%u statests=0x%x",
        h->pci.bus, h->pci.dev, h->pci.fn, h->pci.vendor, h->pci.device,
        h->is_hdmi ? "HDMI/DP" : "Analog", c, vid, rev, h->afg_nid, hda_read_statests(h));

    if (h->eld_monitor[0]) {
        kprintf(" mon=\"%s\" (%s)", h->eld_monitor, h->eld_conn_type == 1u ? "DP" : "HDMI");
    }

    kprintf("\n");

    kprintf("  active paths (%d):", h->npaths);
    for (int i = 0; i < h->npaths; i++) {
        u8 pin = h->pin_nid[i], dac = h->dac_nid[i];

        if (h->is_hdmi) {
            u32 fmt = hda_verb(h, c, dac, AC_VERB_GET_STREAM_FORMAT << 8) & 0xFFFFu;
            u32 stm = hda_verb(h, c, dac, AC_VERB_GET_CONV << 8) & 0xFFu;
            u32 dig = hda_verb(h, c, dac, AC_VERB_GET_DIGI_CONVERT_1 << 8) & 0xFFFFu;
            u32 dip = hda_verb(h, c, pin, AC_VERB_GET_HDMI_DIP_XMIT << 8) & 0xFFu;
            kprintf(" [pin=0x%02x->dac=0x%02x fmt=0x%04x stm=0x%02x dig=0x%02x dip=0x%02x]", pin,
                    dac, fmt, stm, dig & 0xFFu, dip);
        } else {
            kprintf(" [pin=0x%02x(%u)->dac=0x%02x(%u)]", pin, pin, dac, dac);
        }
    }
    kprintf("\n");

    u32 wsub = hda_get_param(h, c, h->afg_nid, AC_PAR_NODE_COUNT);
    u8 wstart = (u8)((wsub >> 16) & 0xFFu);
    u8 wcount = (u8)(wsub & 0xFFu);
    for (u8 i = 0; i < wcount; i++) {
        u8 nid = (u8)(wstart + i);
        u32 wcap = hda_get_param(h, c, nid, AC_PAR_AUDIO_WIDGET_CAP);

        u32 wtype = (wcap >> AC_WCAP_TYPE_SHIFT) & (AC_WCAP_TYPE >> AC_WCAP_TYPE_SHIFT);
        if (wtype != AC_WID_PIN) {
            continue;
        }

        u32 pincap = hda_get_param(h, c, nid, AC_PAR_PIN_CAP);
        u32 cfg = hda_verb(h, c, nid, AC_VERB_GET_CONFIG_DEFAULT << 8);
        u32 port =
            (cfg >> AC_DEFCFG_PORT_CONN_SHIFT) & (AC_DEFCFG_PORT_CONN >> AC_DEFCFG_PORT_CONN_SHIFT);
        u32 defdev = (cfg >> AC_DEFCFG_DEVICE_SHIFT) & (AC_DEFCFG_DEVICE >> AC_DEFCFG_DEVICE_SHIFT);
        u32 loc =
            (cfg >> AC_DEFCFG_LOCATION_SHIFT) & (AC_DEFCFG_LOCATION >> AC_DEFCFG_LOCATION_SHIFT);
        u32 assoc = (cfg >> AC_DEFCFG_ASSOC_SHIFT) & (AC_DEFCFG_DEF_ASSOC >> AC_DEFCFG_ASSOC_SHIFT);
        u32 seq = cfg & AC_DEFCFG_SEQUENCE;
        u32 pctl = hda_verb(h, c, nid, AC_VERB_GET_PIN_WIDGET_CONTROL << 8);
        u32 eapd =
            (pincap & AC_PINCAP_EAPD) ? hda_verb(h, c, nid, AC_VERB_GET_EAPD_BTLENABLE << 8) : 0u;
        u32 sense = 0u;

        if (pincap & AC_PINCAP_PRES_DETECT) {
            if (!h->is_hdmi && (pincap & AC_PINCAP_TRIG_REQ)) {
                hda_verb(h, c, nid,
                         AC_VERB_SET_PIN_SENSE << 8); /* Trigger impedance/presence sense */
                udelay(500);
            }

            sense = hda_verb(h, c, nid, AC_VERB_GET_PIN_SENSE << 8);
        }

        u32 amp_l =
            (wcap & AC_WCAP_OUT_AMP)
                ? hda_verb(h, c, nid,
                           (AC_VERB_GET_AMP_GAIN_MUTE << 8) | AC_AMP_GET_OUTPUT | AC_AMP_GET_LEFT)
                : 0u;
        kprintf("  pin 0x%02x(%2u): %-8s port=%u loc=0x%02x assoc=%u.%u cap=0x%05x ctl=0x%02x "
                "eapd=0x%x ampL=0x%02x sense=0x%08x%s%s\n",
                nid, nid, hda_def_dev_name(defdev), port, loc, assoc, seq, pincap, pctl & 0xFFu,
                eapd & 0xFu, amp_l & 0xFFu, sense,
                (sense & AC_PINSENSE_PRESENCE) ? " [PLUGGED]" : "",
                (h->is_hdmi && (sense & 0x40000000u)) ? " [ELD]" : "");
    }
}
