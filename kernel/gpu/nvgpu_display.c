/* nvgpu_display.c -- NVIDIA GA102 NVDisplay 5.0 (NVC670_DISPLAY 0xC670)
 * display discovery, EDID/refresh query via GSP-RM, GOP-safe scanout flip,
 * and panic/kexec UEFI GOP restoration.
 *
 * Strictly preserves UEFI GOP timing and scanout unless GSP-RM is live and
 * the display object + active head have been verified.
 */
#include "nvgpu_int.h"
#include "audio.h"

/* NV04_DISPLAY_COMMON (0x0073) control parameter layouts (r535.113.01 ctrl0073) */
#define NV0073_CTRL_CMD_SYS_GET_ACTIVE                 0x00730126u
#define NV0073_CTRL_CMD_SPEC_SET_HDMI_ENABLE           0x00730273u
#define NV0073_CTRL_CMD_SPEC_CTRL_HDMI                 0x00730274u
#define NV0073_CTRL_CMD_SPEC_SET_HDMI_AUDIO_MUTESTREAM 0x00730275u
#define NV0073_CTRL_CMD_SPEC_SET_OD_PACKET             0x00730288u
#define NV0073_CTRL_CMD_DFP_GET_INFO                   0x00731140u
#define NV0073_CTRL_CMD_DFP_SET_ELD_AUDIO_CAPS         0x00731144u
#define NV0073_CTRL_CMD_DFP_SET_AUDIO_ENABLE           0x00731150u
#define NV0073_CTRL_CMD_DP_SET_AUDIO_MUTESTREAM        0x00731359u

#define NV0073_DFP_SIGNAL_TMDS                                         0u
#define NV0073_DFP_SIGNAL_DISPLAYPORT                                  3u
#define NV0073_ELD_MAX_FREQ_0480KHZ                                    3u
#define NV0073_ELD_CTRL_PD                                             (1u << 0)
#define NV0073_ELD_CTRL_ELDV                                           (1u << 1)
#define ELD_FIXED_BYTES                                                20u
#define NV0073_CTRL_DFP_ELD_AUDIO_CAPS_ELD_BUFFER                      96u
#define NV0073_CTRL_DP_AUDIO_MUTESTREAM_MUTE_DISABLE                   0u
#define NV0073_CTRL_SPECIFIC_SET_HDMI_ENABLE_TRUE                      1u
#define NV0073_CTRL_SPECIFIC_CTRL_HDMI_ENABLE                          1u
#define NV0073_CTRL_SPECIFIC_SET_OD_PACKET_TRANSMIT_CONTROL_ENABLE_YES 1u
#define NV0073_CTRL_SPECIFIC_SET_HDMI_AUDIO_MUTESTREAM_FALSE           0u
#define pktType_GeneralControl                                         0x03u
#define HDMI_GENCTRL_PACKET_MUTE_DISABLE                               0x10u

typedef struct Nv0073SysGetSuppParams {
    u32 sub_device_instance;
    u32 display_mask;
    u32 display_mask_ddc;
} Nv0073SysGetSuppParams;

typedef struct Nv0073SysGetActiveParams {
    u32 sub_device_instance;
    u32 head;
    u32 flags;
    u32 display_id;
} Nv0073SysGetActiveParams;

typedef struct Nv0073SpecGetEdid2Params {
    u32 sub_device_instance;
    u32 display_id;
    u32 buffer_size;
    u32 flags;
    u8 edid_buffer[2048];
} Nv0073SpecGetEdid2Params;

typedef struct Nv0073DfpGetInfoParams {
    u32 sub_device_instance;
    u32 display_id;
    u32 flags;
    u32 flags2;
} Nv0073DfpGetInfoParams;

typedef struct Nv0073DfpSetEldAudioCapParams {
    u32 sub_device_instance;
    u32 display_id;
    u32 num_eld_size;
    u8 buffer_eld[NV0073_CTRL_DFP_ELD_AUDIO_CAPS_ELD_BUFFER];
    u32 max_freq_supported;
    u32 ctrl;
    u32 device_entry;
} Nv0073DfpSetEldAudioCapParams;

typedef struct Nv0073DfpSetAudioEnableParams {
    u32 sub_device_instance;
    u32 display_id;
    u8 enable;
    u8 pad[3];
} Nv0073DfpSetAudioEnableParams;

typedef struct Nv0073DpSetAudioMuteParams {
    u32 sub_device_instance;
    u32 display_id;
    u32 mute;
} Nv0073DpSetAudioMuteParams;

typedef struct Nv0073SpecSetHdmiByteParams {
    u8 sub_device_instance;
    u8 pad0[3];
    u32 display_id;
    u8 value;
    u8 pad1[3];
} Nv0073SpecSetHdmiByteParams;

typedef struct Nv0073SpecSetOdPacketParams {
    u32 sub_device_instance;
    u32 display_id;
    u32 transmit_control;
    u32 packet_size;
    u32 target_head;
    u8 use_psr_head;
    u8 packet[36];
    u8 pad[3];
} Nv0073SpecSetOdPacketParams;

#define NV_CLS_DISP_COMMON 0x00000073u

/* GA102 NVDisplay FE / RG / SF HDMI & Audio BAR0 registers (gv100/ga102) */
#define NV_PDISP_FE_EVT_STAT_HEAD0      0x611800u
#define NV_PDISP_RG_RASTER_V_CNT(h)     (0x616340u + (u32)(h) * 0x800u)
#define NV_PDISP_SF_AUDIO_DEV_ENTRY(h)  (0x616528u + (u32)(h) * 0x800u)
#define NV_PDISP_SF_HDMI_CTRL(h)        (0x6165C0u + (u32)(h) * 0x800u)
#define NV_PDISP_SF_HDMI_AVI_CTRL(h)    (0x6F0000u + (u32)(h) * 0x400u)
#define NV_PDISP_SF_HDMI_ACR_CTRL(h)    (0x6F0080u + (u32)(h) * 0x400u)
#define NV_PDISP_SF_HDMI_GCP_CTRL(h)    (0x6F00C0u + (u32)(h) * 0x400u)
#define NV_PDISP_SF_HDMI_GCP_SUBPACK(h) (0x6F00CCu + (u32)(h) * 0x400u)

#define NV_DISP_MAX_RATES 8

typedef struct NvDispState {
    int active;
    int gop_found;
    int edid_parsed;
    u32 h_disp;
    u32 h_common;
    u32 display_mask;
    u32 active_disp_id;
    u32 head_id;
    u32 width;
    u32 height;
    u32 hz;
    u32 native_w;
    u32 native_h;
    u32 native_hz;
    u32 native_hblank;
    u64 gop_vram_off;
    u64 cur_vram_off;
    u64 flips;
    int nrates;
    u32 rates[NV_DISP_MAX_RATES];
    char monitor[32];
    char link_info[48];
} NvDispState;

static NvDispState s_nv_disp;

static void nv_disp_parse_edid(const u8 *edid, u32 len)
{
    if (!edid || len < 128u) {
        return;
    }

    static const u8 k_hdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};

    if (memcmp(edid, k_hdr, 8) != 0) {
        return;
    }

    /* Parse 4 x 18-byte descriptor blocks at offset 54..125 */
    for (u32 off = 54u; off + 18u <= 126u; off += 18u) {
        const u8 *d = edid + off;

        u16 pclk10 = (u16)d[0] | ((u16)d[1] << 8);
        if (pclk10 != 0) {
            /* Detailed Timing Descriptor */
            u32 h_act = (u32)d[2] | (((u32)(d[4] >> 4) & 0xFu) << 8);
            u32 h_blank = (u32)d[3] | (((u32)(d[4] & 0xFu)) << 8);
            u32 v_act = (u32)d[5] | (((u32)(d[7] >> 4) & 0xFu) << 8);
            u32 v_blank = (u32)d[6] | (((u32)(d[7] & 0xFu)) << 8);
            u64 htot = (u64)h_act + (u64)h_blank;

            u64 vtot = (u64)v_act + (u64)v_blank;
            if (h_act && v_act && htot && vtot) {
                u32 hz = (u32)(((u64)pclk10 * 10000ull + (htot * vtot) / 2ull) / (htot * vtot));

                if (!s_nv_disp.edid_parsed) {
                    s_nv_disp.edid_parsed = 1;
                    s_nv_disp.native_w = h_act;
                    s_nv_disp.native_h = v_act;
                    s_nv_disp.native_hz = hz ? hz : 60u;
                    s_nv_disp.native_hblank = h_blank;
                }

                if (hz >= 24u && hz <= 480u && s_nv_disp.nrates < NV_DISP_MAX_RATES) {
                    int dup = 0;
                    for (int i = 0; i < s_nv_disp.nrates; i++) {
                        if (s_nv_disp.rates[i] == hz) {
                            dup = 1;
                        }
                    }

                    if (!dup) {
                        s_nv_disp.rates[s_nv_disp.nrates++] = hz;
                    }
                }
            }
        } else if (d[3] == 0xFCu) {
            /* Monitor Name ASCII descriptor */
            char name[14];
            int n = 0;
            for (int i = 0; i < 13; i++) {
                u8 ch = d[5 + i];
                if (ch == '\n' || ch == 0) {
                    break;
                }

                if (ch >= 0x20u && ch < 0x7Fu) {
                    name[n++] = (char)ch;
                }
            }
            while (n > 0 && name[n - 1] == ' ') {
                n--;
            }
            name[n] = 0;

            if (n > 0) {
                kstrlcpy(s_nv_disp.monitor, name, sizeof s_nv_disp.monitor);
            }
        }
    }
}

/* Build a standard 96-byte HDA ELD v2 buffer from the monitor's EDID + CEA-861
 * extension blocks (matching open-gpu-kernel-modules nvkms-hdmi.c FillELDBuffer). */
static void nv_disp_build_eld(u32 disp_id, int is_dp, const u8 *edid, u32 edid_len,
                              u8 eld[NV0073_CTRL_DFP_ELD_AUDIO_CAPS_ELD_BUFFER], u32 *max_freq_out)
{
    memset(eld, 0, NV0073_CTRL_DFP_ELD_AUDIO_CAPS_ELD_BUFFER);
    u8 cea_rev = 3u;
    u8 speaker_alloc = 0x01u; /* FL/FR stereo default */
    u8 sads[15 * 3];
    u32 sad_cnt = 0;
    u32 max_freq = NV0073_ELD_MAX_FREQ_0480KHZ;

    /* Scan CEA-861 extension blocks (128-byte blocks after base EDID) for SADs & speaker alloc. */
    if (edid && edid_len >= 256u) {
        u32 nblocks = edid_len / 128u;
        for (u32 b = 1u; b < nblocks; b++) {
            const u8 *ext = edid + b * 128u;
            if (ext[0] != 0x02u) {
                continue; /* Not CEA-861 */
            }

            if (ext[1] >= 1u && ext[1] <= 7u) {
                cea_rev = ext[1];
            }

            u32 dtd_off = ext[2];
            if (dtd_off < 4u || dtd_off > 127u) {
                continue;
            }

            u32 p = 4u;
            while (p < dtd_off) {
                u8 hdr = ext[p++];
                u8 tag = (u8)((hdr >> 5) & 7u);

                u8 blen = (u8)(hdr & 0x1Fu);
                if (p + blen > dtd_off) {
                    break;
                }

                if (tag == 1u) { /* Audio Data Block: 3-byte Short Audio Descriptors */
                    for (u32 off = 0; off + 3u <= blen && sad_cnt < 15u; off += 3u) {
                        u8 b0 = ext[p + off + 0u];
                        u8 b1 = ext[p + off + 1u];
                        u8 b2 = ext[p + off + 2u];

                        if (b0 == 0) {
                            continue;
                        }

                        sads[sad_cnt * 3u + 0u] = b0;
                        sads[sad_cnt * 3u + 1u] = b1;
                        sads[sad_cnt * 3u + 2u] = b2;
                        sad_cnt++;
                        for (u32 bit = 7u; bit >= 1u; bit--) {
                            if (b1 & (1u << (bit - 1u))) {
                                if (bit > max_freq) {
                                    max_freq = bit;
                                }

                                break;
                            }
                        }
                    }
                } else if (tag == 4u && blen >= 1u) { /* Speaker Allocation Data Block */
                    speaker_alloc = ext[p];
                }

                p += blen;
            }
        }
    }

    if (sad_cnt == 0) {
        /* Fallback basic CEA-861 2ch LPCM 32/44.1/48 kHz 16-bit SAD */
        sads[0] = 0x09u; /* format=1 (LPCM), ch=2-1=1 */
        sads[1] = 0x07u; /* 32/44.1/48 kHz */
        sads[2] = 0x01u; /* 16-bit */
        sad_cnt = 1u;
    }

    /* Monitor name (up to 13 bytes, matching EDID monitor name descriptor) */
    u32 mnl = 0;
    const char *mon = s_nv_disp.monitor;
    while (mon[mnl] && mnl < 13u) {
        mnl++;
    }

    eld[0] = (u8)(2u << 3); /* ELD_Ver = 2 */
    eld[4] = (u8)((cea_rev << 5) | (mnl & 0x1Fu));
    eld[5] = (u8)(((sad_cnt & 0x0Fu) << 4) | ((is_dp ? 1u : 0u) << 2));
    eld[6] = 0u; /* Aud_Synch_Delay */
    eld[7] = speaker_alloc;

    /* Port ID = displayId (matching nvkms-hdmi.c) */
    eld[8] = (u8)(disp_id & 0xFFu);
    eld[9] = (u8)((disp_id >> 8) & 0xFFu);
    eld[10] = (u8)((disp_id >> 16) & 0xFFu);
    eld[11] = (u8)((disp_id >> 24) & 0xFFu);

    /* EDID Manufacturer ID & Product Code */
    if (edid && edid_len >= 12u) {
        eld[16] = edid[8];
        eld[17] = edid[9];
        eld[18] = edid[10];
        eld[19] = edid[11];
    }

    if (mnl > 0) {
        memcpy(&eld[ELD_FIXED_BYTES], mon, mnl);
    }

    u32 sad_off = ELD_FIXED_BYTES + mnl;

    u32 max_sads = (sad_off < NV0073_CTRL_DFP_ELD_AUDIO_CAPS_ELD_BUFFER)
                       ? ((NV0073_CTRL_DFP_ELD_AUDIO_CAPS_ELD_BUFFER - sad_off) / 3u)
                       : 0u;
    if (sad_cnt > max_sads) {
        sad_cnt = max_sads;
        eld[5] = (u8)(((sad_cnt & 0x0Fu) << 4) | ((is_dp ? 1u : 0u) << 2));
    }

    if (sad_cnt > 0) {
        memcpy(&eld[sad_off], sads, sad_cnt * 3u);
    }

    /* Baseline_ELD_Len in 32-bit DWORDs (excluding 4-byte header) */
    u32 base_dwords = (16u + mnl + sad_cnt * 3u + 3u) / 4u;
    eld[2] = (u8)base_dwords;

    if (max_freq_out) {
        *max_freq_out = max_freq;
    }
}

/* Enable DP/HDMI audio on the active NVDisplay output and push ELD to the GPU HDA codec. */
static void nv_disp_enable_audio(u32 h_comm, const u8 *edid, u32 edid_len)
{
    if (!h_comm || !s_nv_disp.active_disp_id) {
        return;
    }

    u32 disp_id = s_nv_disp.active_disp_id;
    Nv0073DfpGetInfoParams dfp;
    memset(&dfp, 0, sizeof dfp);
    dfp.display_id = disp_id;
    int is_dp = 0;

    int info_ok = nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_DFP_GET_INFO, &dfp,
                                    (u32)sizeof dfp);
    if (info_ok) {
        is_dp = ((dfp.flags & 7u) == NV0073_DFP_SIGNAL_DISPLAYPORT);
    }

    int en_ok = 0, unmute_ok = 0, ctrl_ok = 0, pkt_ok = 0;
    u32 head = s_nv_disp.head_id;

    if (is_dp) {
        Nv0073DfpSetAudioEnableParams aen;
        memset(&aen, 0, sizeof aen);
        aen.display_id = disp_id;
        aen.enable = 1;
        en_ok = nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_DFP_SET_AUDIO_ENABLE,
                                  &aen, (u32)sizeof aen);

        Nv0073DpSetAudioMuteParams dpm;
        memset(&dpm, 0, sizeof dpm);
        dpm.display_id = disp_id;
        dpm.mute = NV0073_CTRL_DP_AUDIO_MUTESTREAM_MUTE_DISABLE;
        unmute_ok =
            nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_DP_SET_AUDIO_MUTESTREAM,
                              &dpm, (u32)sizeof dpm);
    } else {
        u32 pre_hctrl = g_nv_bar0 ? nv_rd32(NV_PDISP_SF_HDMI_CTRL(head)) : 0u;
        u32 pre_acr = g_nv_bar0 ? nv_rd32(NV_PDISP_SF_HDMI_ACR_CTRL(head)) : 0u;
        u32 pre_gcp = g_nv_bar0 ? nv_rd32(NV_PDISP_SF_HDMI_GCP_CTRL(head)) : 0u;
        u32 pre_avi = g_nv_bar0 ? nv_rd32(NV_PDISP_SF_HDMI_AVI_CTRL(head)) : 0u;
        u32 pre_dev = g_nv_bar0 ? nv_rd32(NV_PDISP_SF_AUDIO_DEV_ENTRY(head)) : 0u;

        Nv0073SpecSetHdmiByteParams hen;
        memset(&hen, 0, sizeof hen);
        hen.display_id = disp_id;
        hen.value = NV0073_CTRL_SPECIFIC_SET_HDMI_ENABLE_TRUE;
        en_ok = nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_SPEC_SET_HDMI_ENABLE,
                                  &hen, (u32)sizeof hen);

        Nv0073SpecSetHdmiByteParams hctl;
        memset(&hctl, 0, sizeof hctl);
        hctl.display_id = disp_id;
        hctl.value = NV0073_CTRL_SPECIFIC_CTRL_HDMI_ENABLE;
        ctrl_ok = nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_SPEC_CTRL_HDMI, &hctl,
                                    (u32)sizeof hctl);

        /* Program HDMI General Control Packet (CLEAR_AVMUTE = 0x10), matching
         * r535_sor_hdmi_ctrl_audio. */
        Nv0073SpecSetOdPacketParams pkt;
        memset(&pkt, 0, sizeof pkt);
        pkt.display_id = disp_id;
        pkt.transmit_control = NV0073_CTRL_SPECIFIC_SET_OD_PACKET_TRANSMIT_CONTROL_ENABLE_YES;
        pkt.packet_size = 10u;
        pkt.packet[0] = pktType_GeneralControl;
        pkt.packet[3] = HDMI_GENCTRL_PACKET_MUTE_DISABLE;
        pkt_ok = nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_SPEC_SET_OD_PACKET,
                                   &pkt, (u32)sizeof pkt);

        Nv0073SpecSetHdmiByteParams hmut;
        memset(&hmut, 0, sizeof hmut);
        hmut.display_id = disp_id;
        hmut.value = NV0073_CTRL_SPECIFIC_SET_HDMI_AUDIO_MUTESTREAM_FALSE;
        unmute_ok = nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm,
                                      NV0073_CTRL_CMD_SPEC_SET_HDMI_AUDIO_MUTESTREAM, &hmut,
                                      (u32)sizeof hmut);

        /* UEFI GOP runs the SOR in DVI mode (HDMI_CTRL.ENABLE=0, ACR=0).
         * Program SF HDMI framing, Audio Clock Regeneration (ACR), and GCP CLEAR_AVMUTE
         * directly on BAR0 (matching Linux nouveau gv100_sor_hdmi_ctrl + r535_sor_hdmi_audio). */
        if (g_nv_bar0) {
            const u32 rekey = 56u;
            u32 hblank = s_nv_disp.native_hblank ? s_nv_disp.native_hblank : 160u;

            u32 max_ac = (hblank > (rekey + 18u)) ? ((hblank - rekey - 18u) / 32u) : 1u;
            if (max_ac < 1u) {
                max_ac = 1u;
            }

            if (max_ac > 0x1Fu) {
                max_ac = 0x1Fu;
            }

            /* GCP: disable -> write CLEAR_AVMUTE (0x10) -> enable */
            nv_wr32(NV_PDISP_SF_HDMI_GCP_CTRL(head),
                    nv_rd32(NV_PDISP_SF_HDMI_GCP_CTRL(head)) & ~1u);
            nv_wr32(NV_PDISP_SF_HDMI_GCP_SUBPACK(head), HDMI_GENCTRL_PACKET_MUTE_DISABLE);
            nv_wr32(NV_PDISP_SF_HDMI_GCP_CTRL(head), nv_rd32(NV_PDISP_SF_HDMI_GCP_CTRL(head)) | 1u);

            /* ACR: enable automatic Audio Clock Regeneration (N/CTS for 48 kHz) */
            nv_wr32(NV_PDISP_SF_HDMI_ACR_CTRL(head), 0x82000000u);

            /* SF_HDMI_CTRL: enable HDMI data islands + MAX_AC_PACKET + REKEY=56 */
            u32 sf = nv_rd32(NV_PDISP_SF_HDMI_CTRL(head));
            sf = (sf & ~0x401F007Fu) | 0x40000000u | (max_ac << 16) | rekey;
            nv_wr32(NV_PDISP_SF_HDMI_CTRL(head), sf);

            u32 post_hctrl = nv_rd32(NV_PDISP_SF_HDMI_CTRL(head));
            u32 post_acr = nv_rd32(NV_PDISP_SF_HDMI_ACR_CTRL(head));
            u32 post_gcp = nv_rd32(NV_PDISP_SF_HDMI_GCP_CTRL(head));
            kprintf("nvgpu: HDMI regs head=%u pre(ctrl=0x%08x acr=0x%08x gcp=0x%08x avi=0x%08x "
                    "dev=0x%08x) "
                    "post(ctrl=0x%08x acr=0x%08x gcp=0x%08x) ctrl_rm=%d pkt_rm=%d\n",
                    head, pre_hctrl, pre_acr, pre_gcp, pre_avi, pre_dev, post_hctrl, post_acr,
                    post_gcp, ctrl_ok, pkt_ok);
        }
    }

    Nv0073DfpSetEldAudioCapParams eld;
    memset(&eld, 0, sizeof eld);
    eld.display_id = disp_id;
    eld.num_eld_size = sizeof eld.buffer_eld;
    eld.ctrl = NV0073_ELD_CTRL_PD | NV0073_ELD_CTRL_ELDV;
    eld.device_entry = 0u;
    nv_disp_build_eld(disp_id, is_dp, edid, edid_len, eld.buffer_eld, &eld.max_freq_supported);

    int eld_ok = nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_DFP_SET_ELD_AUDIO_CAPS,
                                   &eld, (u32)sizeof eld);
    kprintf("nvgpu: NVDisplay audio (%s, disp=0x%x, head=%u): en=%d unmute=%d eld=%d (maxf=%u)\n",
            is_dp ? "DP" : "HDMI", disp_id, s_nv_disp.head_id, en_ok, unmute_ok, eld_ok,
            eld.max_freq_supported);

    if (eld_ok) {
        udelay(5000); /* Give GPU HDA codec time to latch PD/ELDV before audio layer re-probes */
        audio_notify_hdmi_ready();
    }
}

int nvgpu_disp_init(void)
{
    memset(&s_nv_disp, 0, sizeof s_nv_disp);
    s_nv_disp.width = (u32)g_boot.fb_width;
    s_nv_disp.height = (u32)g_boot.fb_height;
    s_nv_disp.native_w = s_nv_disp.width;
    s_nv_disp.native_h = s_nv_disp.height;
    s_nv_disp.hz = 60u;
    s_nv_disp.native_hz = 60u;
    s_nv_disp.rates[0] = 60u;
    s_nv_disp.nrates = 1;
    kstrlcpy(s_nv_disp.monitor, "NVIDIA Display", sizeof s_nv_disp.monitor);
    kstrlcpy(s_nv_disp.link_info, "NVDisplay 5.0 (GOP)", sizeof s_nv_disp.link_info);

    if (!nvgpu_is_live() || !g_nv_gsp.rm_root || !g_nv_gsp.rm_dev) {
        return 0;
    }

    if (g_nv_info.bar1_pa && g_boot.fb_base >= g_nv_info.bar1_pa &&
        g_boot.fb_base < g_nv_info.bar1_pa + g_nv_info.bar1_size) {
        s_nv_disp.gop_vram_off = g_boot.fb_base - g_nv_info.bar1_pa;
        s_nv_disp.cur_vram_off = s_nv_disp.gop_vram_off;
        s_nv_disp.gop_found = 1;
    }

    /* Allocate NVC670_DISPLAY + NV04_DISPLAY_COMMON via GSP-RM. */
    u32 h_disp = g_nv_gsp.next_handle ? g_nv_gsp.next_handle++ : 0xD1500001u;
    u32 h_comm = g_nv_gsp.next_handle ? g_nv_gsp.next_handle++ : 0xD1500002u;

    if (nvgpu_gsp_rm_alloc(g_nv_gsp.rm_root, g_nv_gsp.rm_dev, h_disp, NV_CLS_GA102_DISP, NULL, 0)) {
        s_nv_disp.h_disp = h_disp;
    }

    if (nvgpu_gsp_rm_alloc(g_nv_gsp.rm_root, g_nv_gsp.rm_dev, h_comm, NV_CLS_DISP_COMMON, NULL,
                           0)) {
        s_nv_disp.h_common = h_comm;

        Nv0073SysGetSuppParams supp;
        memset(&supp, 0, sizeof supp);

        if (nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_SYS_GET_SUPP, &supp,
                              (u32)sizeof supp)) {
            s_nv_disp.display_mask = supp.display_mask;

            /* Query the boot/GOP-active head & displayId first. */
            u32 active_id = 0;
            for (u32 h = 0; h < 4u; h++) {
                Nv0073SysGetActiveParams act;
                memset(&act, 0, sizeof act);
                act.head = h;

                if (nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_SYS_GET_ACTIVE,
                                      &act, (u32)sizeof act) &&
                    act.display_id) {
                    active_id = act.display_id;
                    s_nv_disp.head_id = h;
                    break;
                }
            }

            Nv0073SpecGetEdid2Params *ed = (Nv0073SpecGetEdid2Params *)pages_alloc(1, 1);
            if (ed) {
                u32 edid_len = 0;

                if (active_id) {
                    memset(ed, 0, sizeof *ed);
                    ed->display_id = active_id;

                    ed->buffer_size = sizeof ed->edid_buffer;
                    if (nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm, NV0073_CTRL_CMD_SPEC_GET_EDID2,
                                          ed, (u32)sizeof *ed) &&
                        ed->buffer_size >= 128u) {
                        s_nv_disp.active_disp_id = active_id;
                        edid_len = ed->buffer_size;
                        nv_disp_parse_edid(ed->edid_buffer, edid_len);
                    }
                }

                if (!s_nv_disp.active_disp_id) {
                    for (u32 bit = 0; bit < 32u; bit++) {
                        u32 id = 1u << bit;
                        if (!(supp.display_mask & id)) {
                            continue;
                        }

                        memset(ed, 0, sizeof *ed);
                        ed->display_id = id;

                        ed->buffer_size = sizeof ed->edid_buffer;
                        if (nvgpu_gsp_rm_ctrl(g_nv_gsp.rm_root, h_comm,
                                              NV0073_CTRL_CMD_SPEC_GET_EDID2, ed,
                                              (u32)sizeof *ed) &&
                            ed->buffer_size >= 128u) {
                            s_nv_disp.active_disp_id = id;
                            edid_len = ed->buffer_size;
                            nv_disp_parse_edid(ed->edid_buffer, edid_len);
                            break;
                        }
                    }
                }

                if (s_nv_disp.active_disp_id) {
                    nv_disp_enable_audio(h_comm, edid_len ? ed->edid_buffer : NULL, edid_len);
                }

                pages_free(ed, 1);
            }
        }
    }

    ksnprintf(s_nv_disp.link_info, sizeof s_nv_disp.link_info, "NVDisplay 5.0 (mask=0x%x)",
              s_nv_disp.display_mask);

    s_nv_disp.active = (s_nv_disp.h_disp != 0 || s_nv_disp.h_common != 0);
    if (s_nv_disp.active) {
        kprintf("nvgpu: NVDisplay ready: %s %ux%u@%uHz (disp_mask=0x%x)\n", s_nv_disp.monitor,
                s_nv_disp.native_w, s_nv_disp.native_h, s_nv_disp.native_hz,
                s_nv_disp.display_mask);
    }

    return s_nv_disp.active;
}

int nvgpu_disp_is_active(void) { return s_nv_disp.active && nvgpu_is_live(); }

u32 nvgpu_disp_hz(void) { return s_nv_disp.hz ? s_nv_disp.hz : 60u; }

int nvgpu_disp_get_rates(u32 *out_rates, int max_rates)
{
    if (!out_rates || max_rates <= 0) {
        return 0;
    }

    /* Until full NVDisplay modesetting is implemented, advertise only the active GOP rate
       so Settings/Win32 never claims a rate the display pipeline did not switch to. */
    out_rates[0] = nvgpu_disp_hz();
    return 1;
}

void nvgpu_disp_get_info(char *mon_out, usize mon_cap, char *link_out, usize link_cap, u32 *nat_w,
                         u32 *nat_h, u32 *nat_hz)
{
    if (mon_out && mon_cap) {
        kstrlcpy(mon_out, s_nv_disp.monitor[0] ? s_nv_disp.monitor : "NVIDIA Display", mon_cap);
    }

    if (link_out && link_cap) {
        kstrlcpy(link_out, s_nv_disp.link_info[0] ? s_nv_disp.link_info : "NVDisplay 5.0",
                 link_cap);
    }

    if (nat_w) {
        *nat_w = s_nv_disp.native_w ? s_nv_disp.native_w : (u32)g_boot.fb_width;
    }

    if (nat_h) {
        *nat_h = s_nv_disp.native_h ? s_nv_disp.native_h : (u32)g_boot.fb_height;
    }

    if (nat_hz) {
        *nat_hz = s_nv_disp.native_hz ? s_nv_disp.native_hz : 60u;
    }
}

void nvgpu_disp_get_boot_mode(u32 *width_out, u32 *height_out, u32 *hz_out)
{
    if (width_out) {
        *width_out = (u32)g_boot.fb_width;
    }

    if (height_out) {
        *height_out = (u32)g_boot.fb_height;
    }

    if (hz_out) {
        *hz_out = nvgpu_disp_hz();
    }
}

void nvgpu_disp_get_live_mode(u32 *width_out, u32 *height_out, u32 *hz_out)
{
    u32 log_w = 0u;
    u32 log_h = 0u;
    nvgpu_comp_get_logical_size(&log_w, &log_h);

    if (width_out) {
        *width_out = log_w ? log_w : (u32)g_boot.fb_width;
    }

    if (height_out) {
        *height_out = log_h ? log_h : (u32)g_boot.fb_height;
    }

    if (hz_out) {
        *hz_out = nvgpu_disp_hz();
    }
}

void nvgpu_disp_list_modes(void)
{
    if (!nvgpu_disp_is_active()) {
        kprintf("  GPU display backend not active.\n");
        return;
    }

    u32 width = 0u;
    u32 height = 0u;
    u32 hz = 0u;
    nvgpu_disp_get_live_mode(&width, &height, &hz);
    kprintf("  Monitor: \"%s\"  active=%ux%u @ %u Hz (UEFI GOP mode)\n",
            s_nv_disp.monitor[0] ? s_nv_disp.monitor : "NVIDIA Display", width, height, hz);
    kprintf("  Usage: gpu mode <WxH[@Hz]> | gpu mode list | gpu mode revert\n");
}

int nvgpu_disp_set_refresh(u32 hz)
{
    /* Conservative baseline: accept only the active UEFI GOP rate until full
       NVDisplay Core/Window channel modeset is enabled. */
    if (!s_nv_disp.active || !hz) {
        return 0;
    }

    return (hz == nvgpu_disp_hz()) ? 1 : 0;
}

int nvgpu_disp_revert_timing(void)
{
    /* No-op while running on UEFI GOP timing; preserve actual active rate. */
    if (!s_nv_disp.hz) {
        s_nv_disp.hz = 60u;
    }

    return 1;
}

u64 nvgpu_disp_gop_vram_off(void) { return s_nv_disp.gop_vram_off; }

int nvgpu_disp_gop_found(void) { return s_nv_disp.gop_found; }

u32 nvgpu_disp_head_id(void) { return s_nv_disp.head_id; }

void nvgpu_disp_note_flip(u32 log_w, u32 log_h)
{
    if (log_w && log_h) {
        s_nv_disp.width = log_w;
        s_nv_disp.height = log_h;
    }

    s_nv_disp.flips++;
}

void nvgpu_disp_restore_gop(void)
{
    /* UEFI GOP scanout remains intact; flush BAR1 writes on panic/kexec. */
    if (g_nv_bar0) {
        nv_fb_flush();
    }

    s_nv_disp.cur_vram_off = s_nv_disp.gop_vram_off;
}

void nvgpu_disp_status(char *buf, usize cap)
{
    if (!buf || !cap) {
        return;
    }

    if (!nvgpu_is_live()) {
        ksnprintf(buf, cap, "nvdisp: inactive (%s)",
                  g_nv_gsp.status_msg[0] ? g_nv_gsp.status_msg : "no GSP");
        return;
    }

    ksnprintf(buf, cap, "nvdisp: %s %ux%u@%uHz (%s) flips=%llu mask=0x%x",
              s_nv_disp.active ? "active" : "gop-only", s_nv_disp.width, s_nv_disp.height,
              nvgpu_disp_hz(),
              nvgpu_comp_is_active() ? "GPU 2D/CE compositor" : "CPU compositor -> BAR1",
              s_nv_disp.flips, s_nv_disp.display_mask);
}

int nvgpu_disp_flip(u64 vram_off, u32 width, u32 height, u32 pitch_bytes, int vsync)
{
    if (!nvgpu_is_live() || !g_nv_bar1 || !s_nv_disp.gop_found) {
        return 0;
    }

    if (!width || !height || (pitch_bytes & 3u) || (u64)pitch_bytes < (u64)width * 4ull) {
        return 0;
    }

    u64 bytes = (u64)height * (u64)pitch_bytes;

    u64 lim = g_nv_bar1_map_size;
    if (!nv_span_ok(vram_off, bytes, lim)) {
        return 0;
    }

    /* Copy into the active UEFI GOP linear framebuffer inside BAR1 (zero-modeset,
       100% safe on any monitor/connector until full Core/Window channel flips land). */
    u64 gop_pitch = (u64)g_boot.fb_pitch * 4ull;

    u64 gop_size = gop_pitch * (u64)g_boot.fb_height;
    if (!gop_pitch || !nv_span_ok(s_nv_disp.gop_vram_off, gop_size, lim)) {
        return 0;
    }

    if (vsync && g_nv_bar0) {
        /* Poll RG raster line counter against display height to avoid tearing (max 20 ms). */
        u32 disp_h = s_nv_disp.height ? s_nv_disp.height : (u32)g_boot.fb_height;
        u64 deadline = time_us() + 20000ull;
        u32 prev_v = nv_rd32(NV_PDISP_RG_RASTER_V_CNT(s_nv_disp.head_id)) & 0xFFFFu;
        while (time_us() < deadline) {
            u32 cur_v = nv_rd32(NV_PDISP_RG_RASTER_V_CNT(s_nv_disp.head_id)) & 0xFFFFu;
            if (cur_v < prev_v || cur_v >= disp_h) {
                break;
            }

            prev_v = cur_v;
            _mm_pause();
        }
    }

    u32 cw = (width < g_boot.fb_width) ? width : g_boot.fb_width;
    u32 ch = (height < g_boot.fb_height) ? height : g_boot.fb_height;
    for (u32 y = 0; y < ch; y++) {
        memmove((void *)(g_nv_bar1 + s_nv_disp.gop_vram_off + (u64)y * gop_pitch),
                (const void *)(g_nv_bar1 + vram_off + (u64)y * (u64)pitch_bytes), (usize)cw * 4u);
    }
    nv_fb_flush();
    s_nv_disp.cur_vram_off = vram_off;
    s_nv_disp.flips++;
    return 1;
}
