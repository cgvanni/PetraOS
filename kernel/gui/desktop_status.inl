/* desktop_status.inl -- Unified taskbar status panel popup (network summary,
 * volume slider, expandable audio output picker, Screenshot/Record actions,
 * and live CPU/memory footer), plus shared status bar icon renderers.
 * Included directly by kernel/gui/desktop.c before panel_draw().
 */

#define STPOP_W         296
#define STPOP_DEV_ROW_H 28

static PetraWifiStateAbi s_st_wifi_abi;

static Window *s_status_pop;
static int s_st_drag;
static int s_st_dev_open;
static int s_st_hover_part; /* 1=net, 2=mute, 3=dev_hdr, 4=shot, 5=rec, 6=mon, 7=test, 8=snd_cfg */
static int s_st_hover_dev = -1;
static Rect s_st_net_r, s_st_mute_r, s_st_track_r, s_st_dev_hdr_r;
static Rect s_st_shot_r, s_st_rec_r, s_st_mon_r, s_st_test_r, s_st_cfg_r;
static Rect s_st_dev_r[AUDIO_MAX_BACKENDS];
static int s_st_dev_id[AUDIO_MAX_BACKENDS];
static int s_st_ndevs;
static int s_aud_cfg_saving;
static int s_aud_cfg_again;

static void audio_cfg_save_thread(void *arg)
{
    (void)arg;
    for (;;) {
        s_aud_cfg_again = 0;

        if (fs_mounted()) {
            AudioBackendInfo act;
            const char *dev_name = audio_get_active_backend(&act) ? act.name : "";
            u32 vol = audio_get_master_vol();
            u32 mute = audio_get_master_mute() ? 1u : 0u;
            char buf[256];
            int n = ksnprintf(
                buf, sizeof buf,
                "# PetraOS System Audio Configuration\r\ndevice=%s\r\nvolume=%u\r\nmute=%u\r\n",
                dev_name, vol, mute);
            fs_mkdir("\\PetraOS");
            fs_mkdir("\\PetraOS\\config");

            FsFile *f = NULL;
            if (n > 0 &&
                fs_open("\\PetraOS\\config\\audio.cfg", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC,
                        &f) == FS_OK &&
                f) {
                fs_write(f, 0, buf, (u64)n);
                fs_close(f);
                fs_sync();
            }
        }

        if (!s_aud_cfg_again) {
            break;
        }
    }
    s_aud_cfg_saving = 0;
    thread_exit();
}

static void desktop_save_audio_cfg(void)
{
    if (!fs_mounted()) {
        return;
    }

    if (s_aud_cfg_saving) {
        s_aud_cfg_again = 1;
        return;
    }

    s_aud_cfg_saving = 1;
    s_aud_cfg_again = 0;

    if (!thread_create("audcfg", audio_cfg_save_thread, NULL, NULL, as_kernel(), 0)) {
        s_aud_cfg_saving = 0;
    }
}

/* ----------------------------------------------------- shared status icons */

static void draw_speaker_icon(Surface *s, i32 ix, i32 iy, u32 vol, int muted, int has_dev, u32 col)
{
    /* Speaker body (3x5 rectangle + cone) */
    gfx_fill(s, NULL, rect_wh(ix + 0, iy + 3, 3, 5), col);
    gfx_fill(s, NULL, rect_wh(ix + 3, iy + 2, 1, 7), col);
    gfx_fill(s, NULL, rect_wh(ix + 4, iy + 1, 1, 9), col);
    gfx_fill(s, NULL, rect_wh(ix + 5, iy + 0, 2, 11), col);

    if (!has_dev) {
        gfx_fill(s, NULL, rect_wh(ix + 9, iy + 5, 4, 1), C_OVERLAY0);
        return;
    }

    if (muted || vol == 0) {
        u32 xc = muted ? C_RED : C_OVERLAY1;
        gfx_line(s, NULL, ix + 9, iy + 3, ix + 13, iy + 7, 1, xc);
        gfx_line(s, NULL, ix + 13, iy + 3, ix + 9, iy + 7, 1, xc);
    } else {
        gfx_fill(s, NULL, rect_wh(ix + 9, iy + 3, 1, 5), col);

        if (vol >= 40) {
            gfx_fill(s, NULL, rect_wh(ix + 11, iy + 2, 1, 7), col);
        }

        if (vol >= 75) {
            gfx_fill(s, NULL, rect_wh(ix + 13, iy + 1, 1, 9), col);
        }
    }
}

static void draw_camera_icon(Surface *s, i32 ix, i32 iy, u32 col)
{
    gfx_round(s, NULL, rect_wh(ix + 4, iy - 1, 6, 2), 1, col);
    gfx_round_frame(s, NULL, rect_wh(ix, iy + 1, 14, 10), 2, col);
    gfx_ellipse(s, NULL, rect_wh(ix + 4, iy + 3, 6, 6), 0, 0, col, 1);
    gfx_fill(s, NULL, rect_wh(ix + 11, iy + 3, 1, 1), col);
}

static void draw_wifi_icon(Surface *s, i32 ix, i32 iy, int state, u32 bg_col, u32 up_col)
{
    u32 ic = (state == NET_ST_UP) ? up_col : (state == NET_ST_DHCP) ? C_YELLOW : C_OVERLAY0;
    /* Concentric signal arcs (top half) + base dot */
    gfx_fill(s, NULL, rect_wh(ix + 2, iy + 1, 10, 1), ic);
    gfx_fill(s, NULL, rect_wh(ix + 1, iy + 2, 2, 1), ic);
    gfx_fill(s, NULL, rect_wh(ix + 11, iy + 2, 2, 1), ic);

    gfx_fill(s, NULL, rect_wh(ix + 4, iy + 4, 6, 1), ic);
    gfx_fill(s, NULL, rect_wh(ix + 3, iy + 5, 2, 1), ic);
    gfx_fill(s, NULL, rect_wh(ix + 9, iy + 5, 2, 1), ic);

    gfx_round(s, NULL, rect_wh(ix + 5, iy + 8, 4, 3), 1, ic);

    if (state != NET_ST_UP && state != NET_ST_DHCP) {
        u32 sc = (state == NET_ST_DOWN) ? C_RED : C_OVERLAY1;
        gfx_line(s, NULL, ix + 1, iy + 11, ix + 12, iy + 0, 2, bg_col);
        gfx_line(s, NULL, ix + 1, iy + 10, ix + 12, iy - 1, 1, sc);
    }
}

static void draw_eth_icon(Surface *s, i32 ix, i32 iy, const NetSummary *ns, u32 bg_col, u32 up_col)
{
    u32 ic = (ns->state == NET_ST_UP) ? up_col : (ns->state == NET_ST_DHCP) ? C_YELLOW : C_OVERLAY0;

    gfx_round_frame(s, NULL, rect_wh(ix + 5, iy + 0, 4, 3), 1, ic);
    gfx_fill(s, NULL, rect_wh(ix + 6, iy + 1, 2, 1), ic);
    gfx_round_frame(s, NULL, rect_wh(ix + 0, iy + 8, 5, 3), 1, ic);
    gfx_round_frame(s, NULL, rect_wh(ix + 9, iy + 8, 5, 3), 1, ic);

    if (ns->state == NET_ST_UP) {
        gfx_fill(s, NULL, rect_wh(ix + 6, iy + 3, 2, 2), ic);
        gfx_fill(s, NULL, rect_wh(ix + 2, iy + 5, 10, 1), ic);
        gfx_fill(s, NULL, rect_wh(ix + 2, iy + 6, 1, 2), ic);
        gfx_fill(s, NULL, rect_wh(ix + 11, iy + 6, 1, 2), ic);
        gfx_fill(s, NULL, rect_wh(ix + 1, iy + 9, 3, 1), ic);
        gfx_fill(s, NULL, rect_wh(ix + 10, iy + 9, 3, 1), ic);
    } else if (ns->state == NET_ST_DHCP) {
        u32 phase = (u32)((g_ticks / HZ) % 3u);
        for (u32 di = 0; di < 3; di++) {
            u32 dc = (di == phase) ? C_YELLOW : C_SURFACE2;
            gfx_fill(s, NULL, rect_wh(ix + 2 + (i32)di * 4, iy + 5, 2, 2), dc);
        }
    } else {
        gfx_fill(s, NULL, rect_wh(ix + 6, iy + 3, 2, 2), ic);
        gfx_fill(s, NULL, rect_wh(ix + 2, iy + 5, 10, 1), ic);
        gfx_fill(s, NULL, rect_wh(ix + 2, iy + 6, 1, 2), ic);
        gfx_fill(s, NULL, rect_wh(ix + 11, iy + 6, 1, 2), ic);
        u32 sc = (ns->state == NET_ST_DOWN) ? C_RED : C_OVERLAY1;
        gfx_line(s, NULL, ix + 1, iy + 11, ix + 12, iy + 0, 2, bg_col);
        gfx_line(s, NULL, ix + 1, iy + 10, ix + 12, iy - 1, 1, sc);
    }
}

static int net_is_wifi(const NetSummary *ns)
{
    if (ns->name[0] && kstrnicmp(ns->name, "wlan", 4) == 0) {
        return 1;
    }

    if (ns->state == NET_ST_NONE) {
        wifi_query_abi(&s_st_wifi_abi);

        if (s_st_wifi_abi.present) {
            return 1;
        }
    }

    return 0;
}

static void draw_net_icon(Surface *s, i32 ix, i32 iy, const NetSummary *ns, u32 bg_col, u32 up_col)
{
    if (net_is_wifi(ns)) {
        draw_wifi_icon(s, ix, iy, ns->state, bg_col, up_col);
    } else {
        draw_eth_icon(s, ix, iy, ns, bg_col, up_col);
    }
}

static void draw_chevron(Surface *s, i32 cx, i32 cy, int down, u32 col)
{
    if (down) {
        gfx_line(s, NULL, cx - 3, cy - 1, cx, cy + 2, 1, col);
        gfx_line(s, NULL, cx, cy + 2, cx + 3, cy - 1, 1, col);
    } else {
        gfx_line(s, NULL, cx - 1, cy - 3, cx + 2, cy, 1, col);
        gfx_line(s, NULL, cx + 2, cy, cx - 1, cy + 3, 1, col);
    }
}

static int fmt_mem_used(u64 mb, char *buf, usize cap)
{
    if (mb >= 1024ull) {
        u64 t10 = (mb * 10ull + 512ull) / 1024ull;
        return ksnprintf(buf, cap, "%llu.%llu GB", t10 / 10ull, t10 % 10ull);
    }

    return ksnprintf(buf, cap, "%llu MB", mb);
}

static int fmt_mem_pair(u64 used_mb, u64 total_mb, char *buf, usize cap)
{
    if (total_mb >= 1024ull) {
        u64 ut = (used_mb * 10ull + 512ull) / 1024ull;

        u64 tt = (total_mb * 10ull + 512ull) / 1024ull;
        if (tt % 10ull == 0) {
            return ksnprintf(buf, cap, "%llu.%llu / %llu GB", ut / 10ull, ut % 10ull, tt / 10ull);
        }

        return ksnprintf(buf, cap, "%llu.%llu / %llu.%llu GB", ut / 10ull, ut % 10ull, tt / 10ull,
                         tt % 10ull);
    }

    return ksnprintf(buf, cap, "%llu / %llu MB", used_mb, total_mb);
}

static void draw_trunc_text(Surface *s, i32 x, i32 y, i32 avail, const Font *f, const char *txt,
                            u32 col)
{
    i32 len = (i32)kstrlen(txt);

    if (avail <= 0) {
        return;
    }

    if (gfx_text_w(f, txt, len) <= avail) {
        gfx_text(s, NULL, x, y, f, txt, len, col, -1);
    } else {
        i32 dw = gfx_text_w(f, "..", 2);
        i32 show = gfx_text_fit(f, txt, len, avail > dw ? avail - dw : 0);
        i32 tx = gfx_text(s, NULL, x, y, f, txt, show, col, -1);

        if (avail >= dw) {
            gfx_text(s, NULL, tx, y, f, "..", 2, C_OVERLAY0, -1);
        }
    }
}

/* ----------------------------------------------------- unified status popup */

static i32 status_pop_calc_h(int dev_open)
{
    i32 h = 266;

    if (dev_open) {
        AudioBackendInfo devs[AUDIO_MAX_BACKENDS];

        int n = audio_enum_backends(devs, AUDIO_MAX_BACKENDS);
        if (n < 1) {
            n = 1;
        }

        h += n * STPOP_DEV_ROW_H + 38;
    }

    return h;
}

static void status_pop_close(void)
{
    if (s_status_pop) {
        Window *w = s_status_pop;
        int was_drag = s_st_drag;
        s_status_pop = NULL;
        s_st_drag = 0;
        s_st_dev_open = 0;

        if (was_drag) {
            desktop_save_audio_cfg();
        }

        wm_destroy(w);
        panel_changed();
    }
}

static void status_pop_draw(void)
{
    if (!s_status_pop) {
        return;
    }

    i32 want_h = status_pop_calc_h(s_st_dev_open);
    if (wm_client(s_status_pop).h != want_h) {
        i32 ny = g_scr_h - PANEL_H - want_h - 8;
        if (ny < 6) {
            ny = 6;
        }

        wm_move(s_status_pop, s_status_pop->r.x0, ny);
        wm_resize(s_status_pop, STPOP_W, want_h);
    }

    Surface s = wm_client(s_status_pop);
    i32 W = s.w, H = s.h;
    gfx_vgrad(&s, NULL, rect(0, 0, W, H), 0x1E2030, C_MANTLE);
    gfx_frame(&s, NULL, rect(0, 0, W, H), 0x4A4E6A);

    /* 1. Network row */
    NetSummary ns;
    net_summary(&ns);
    int is_wifi = net_is_wifi(&ns);
    char ssid[WIFI_MAX_SSID + 1];
    ssid[0] = 0;

    if (is_wifi) {
        wifi_query_abi(&s_st_wifi_abi);

        if (s_st_wifi_abi.present && s_st_wifi_abi.ssid[0]) {
            kstrlcpy(ssid, s_st_wifi_abi.ssid, sizeof ssid);
        }
    }

    i32 y = 8;
    s_st_net_r = rect(8, y, W - 8, y + 52);
    u32 net_bg = (s_st_hover_part == 1) ? C_SURFACE0 : 0x1E2030;

    if (s_st_hover_part == 1) {
        gfx_round(&s, NULL, s_st_net_r, 7, C_SURFACE0);
    }

    draw_net_icon(&s, 20, y + 20, &ns, net_bg, C_TEXT);
    const char *net_title = is_wifi ? "Wi-Fi" : "Ethernet";
    char net_sub[64];
    u32 sub_col = C_SUBTEXT;

    if (ns.state == NET_ST_UP) {
        if (is_wifi && ssid[0]) {
            ksnprintf(net_sub, sizeof net_sub, "Connected, %s", ssid);
        } else if (ns.speed_mbps >= 1000u && (ns.speed_mbps % 1000u) == 0u) {
            ksnprintf(net_sub, sizeof net_sub, "Connected, %u Gbit/s", ns.speed_mbps / 1000u);
        } else if (ns.speed_mbps > 0u) {
            ksnprintf(net_sub, sizeof net_sub, "Connected, %u Mbit/s", ns.speed_mbps);
        } else {
            kstrlcpy(net_sub, "Connected", sizeof net_sub);
        }
    } else if (ns.state == NET_ST_DHCP) {
        kstrlcpy(net_sub, "Connecting...", sizeof net_sub);
        sub_col = C_YELLOW;
    } else if (ns.state == NET_ST_DOWN) {
        kstrlcpy(net_sub, is_wifi ? "Not connected" : "Cable disconnected", sizeof net_sub);
        sub_col = C_RED;
    } else {
        kstrlcpy(net_sub, is_wifi ? "Not connected" : "No network", sizeof net_sub);
        sub_col = C_OVERLAY1;
    }

    gfx_text(&s, NULL, 46, y + 8, &font_ui_bold, net_title, -1, C_TEXT, -1);
    draw_trunc_text(&s, 46, y + 28, W - 78, &font_ui_sm, net_sub, sub_col);
    draw_chevron(&s, W - 22, y + 26, 0, s_st_hover_part == 1 ? C_TEXT : C_SUBTEXT);

    /* Divider */
    y += 58;
    gfx_fill(&s, NULL, rect(14, y, W - 14, y + 1), C_SURFACE0);
    y += 8;

    /* 2. Audio volume slider row */
    int has_dev = audio_has_device();
    u32 vol = audio_get_master_vol();
    int muted = audio_get_master_mute();

    s_st_mute_r = rect_wh(12, y, 28, 28);

    if (s_st_hover_part == 2) {
        gfx_round(&s, NULL, s_st_mute_r, 6, C_SURFACE0);
    }

    draw_speaker_icon(&s, s_st_mute_r.x0 + 7, s_st_mute_r.y0 + 8, vol, muted, has_dev,
                      !has_dev ? C_OVERLAY0
                      : muted  ? C_RED
                               : C_TEXT);

    char vbuf[16];
    int vn;
    u32 vcol;

    if (!has_dev) {
        vn = ksnprintf(vbuf, sizeof vbuf, "--");
        vcol = C_OVERLAY0;
    } else if (muted) {
        vn = ksnprintf(vbuf, sizeof vbuf, "Mute");
        vcol = C_RED;
    } else {
        vn = ksnprintf(vbuf, sizeof vbuf, "%u", vol);
        vcol = C_TEXT;
    }

    i32 vw = gfx_text_w(&font_ui, vbuf, vn);
    gfx_text(&s, NULL, W - 16 - vw, y + (28 - font_ui.height) / 2, &font_ui, vbuf, vn, vcol, -1);

    s_st_track_r = rect(46, y + 4, W - 52, y + 24);
    i32 ty = (s_st_track_r.y0 + s_st_track_r.y1) / 2;
    i32 tw = s_st_track_r.x1 - s_st_track_r.x0;
    gfx_round(&s, NULL, rect(s_st_track_r.x0, ty - 2, s_st_track_r.x1, ty + 2), 2, C_SURFACE1);
    u32 fill_vol = (has_dev && !muted) ? vol : 0u;

    i32 fw = (i32)((fill_vol * (u32)tw) / 100u);
    if (fw > 0) {
        gfx_round(&s, NULL, rect(s_st_track_r.x0, ty - 2, s_st_track_r.x0 + fw, ty + 2), 2, C_BLUE);
    }

    i32 kx = s_st_track_r.x0 + fw;
    if (kx < s_st_track_r.x0 + 6) {
        kx = s_st_track_r.x0 + 6;
    }

    if (kx > s_st_track_r.x1 - 6) {
        kx = s_st_track_r.x1 - 6;
    }

    gfx_round(&s, NULL, rect(kx - 6, ty - 6, kx + 6, ty + 6), 6,
              s_st_drag ? C_LAVENDER : (!has_dev || muted ? C_OVERLAY1 : C_TEXT));
    y += 34;

    /* Output device selector row */
    AudioBackendInfo act;
    int has_act = audio_get_active_backend(&act);
    const char *dev_lbl = has_act ? act.name : "No audio device";

    s_st_dev_hdr_r = rect(8, y, W - 8, y + 32);

    if (s_st_hover_part == 3 || s_st_dev_open) {
        gfx_round(&s, NULL, s_st_dev_hdr_r, 7, s_st_hover_part == 3 ? C_SURFACE0 : 0x222436);
    }

    draw_trunc_text(&s, 46, y + (32 - font_ui.height) / 2, W - 78, &font_ui, dev_lbl,
                    has_act ? C_TEXT : C_OVERLAY1);
    draw_chevron(&s, W - 22, y + 16, s_st_dev_open,
                 (s_st_hover_part == 3 || s_st_dev_open) ? C_TEXT : C_SUBTEXT);
    y += 36;

    /* Optional inline device list */
    s_st_ndevs = 0;
    s_st_test_r = rect(0, 0, 0, 0);
    s_st_cfg_r = rect(0, 0, 0, 0);

    if (s_st_dev_open) {
        AudioBackendInfo devs[AUDIO_MAX_BACKENDS];

        s_st_ndevs = audio_enum_backends(devs, AUDIO_MAX_BACKENDS);
        if (s_st_ndevs == 0) {
            gfx_text(&s, NULL, 24, y + 6, &font_ui_sm, "No audio hardware detected", -1, C_OVERLAY1,
                     -1);
            y += STPOP_DEV_ROW_H;
        } else {
            for (int i = 0; i < s_st_ndevs; i++) {
                s_st_dev_r[i] = rect(14, y, W - 14, y + STPOP_DEV_ROW_H - 2);
                s_st_dev_id[i] = devs[i].id;
                int is_act = devs[i].active;
                int hov = (i == s_st_hover_dev);

                if (is_act || hov) {
                    gfx_round(&s, NULL, s_st_dev_r[i], 6, is_act ? C_SURFACE1 : C_SURFACE0);
                }

                i32 rcx = 26, rcy = y + (STPOP_DEV_ROW_H - 2) / 2;
                gfx_round_frame(&s, NULL, rect(rcx - 4, rcy - 4, rcx + 4, rcy + 4), 4,
                                is_act ? C_BLUE : C_OVERLAY0);

                if (is_act) {
                    gfx_round(&s, NULL, rect(rcx - 2, rcy - 2, rcx + 2, rcy + 2), 2, C_BLUE);
                }

                const char *tag = devs[i].kind == AUDIO_BACK_USB    ? "USB"
                                  : devs[i].kind == AUDIO_BACK_HDMI ? "HDMI"
                                                                    : "HDA";
                u32 tc = devs[i].kind == AUDIO_BACK_USB    ? C_TEAL
                         : devs[i].kind == AUDIO_BACK_HDMI ? C_PEACH
                                                           : C_MAUVE;
                i32 tlen = (i32)kstrlen(tag);
                i32 tag_w = gfx_text_w(&font_ui_sm, tag, tlen) + 10;
                Rect tr = rect(W - 20 - tag_w, y + 5, W - 20, y + STPOP_DEV_ROW_H - 7);
                gfx_round(&s, NULL, tr, 4, C_BASE);
                gfx_text(&s, NULL, tr.x0 + 5, (tr.y0 + tr.y1 - font_ui_sm.height) / 2, &font_ui_sm,
                         tag, tlen, tc, -1);

                const Font *nf = is_act ? &font_ui_bold : &font_ui_sm;
                draw_trunc_text(&s, 38, y + (STPOP_DEV_ROW_H - 2 - nf->height) / 2, tr.x0 - 44, nf,
                                devs[i].name, is_act ? C_TEXT : C_SUBTEXT);
                y += STPOP_DEV_ROW_H;
            }
        }

        y += 4;
        s_st_test_r = rect(14, y, 114, y + 26);
        s_st_cfg_r = rect(122, y, W - 14, y + 26);
        gfx_round(&s, NULL, s_st_test_r, 6, s_st_hover_part == 7 ? C_SURFACE1 : C_SURFACE0);
        gfx_text(&s, NULL,
                 (s_st_test_r.x0 + s_st_test_r.x1 - gfx_text_w(&font_ui_sm, "Test Tone", 9)) / 2,
                 (s_st_test_r.y0 + s_st_test_r.y1 - font_ui_sm.height) / 2, &font_ui_sm,
                 "Test Tone", 9, has_dev ? C_TEAL : C_OVERLAY0, -1);

        gfx_round(&s, NULL, s_st_cfg_r, 6, s_st_hover_part == 8 ? C_SURFACE1 : C_SURFACE0);
        gfx_text(
            &s, NULL,
            (s_st_cfg_r.x0 + s_st_cfg_r.x1 - gfx_text_w(&font_ui_sm, "Sound Settings...", 17)) / 2,
            (s_st_cfg_r.y0 + s_st_cfg_r.y1 - font_ui_sm.height) / 2, &font_ui_sm,
            "Sound Settings...", 17, C_TEXT, -1);
        y += 34;
    }

    /* Divider */
    y += 4;
    gfx_fill(&s, NULL, rect(14, y, W - 14, y + 1), C_SURFACE0);
    y += 12;

    /* 3. Quick actions: Screenshot + Record */
    s_st_shot_r = rect(14, y, W / 2 - 5, y + 34);
    s_st_rec_r = rect(W / 2 + 5, y, W - 14, y + 34);

    gfx_round(&s, NULL, s_st_shot_r, 7, s_st_hover_part == 4 ? C_SURFACE1 : C_SURFACE0);
    gfx_round_frame(&s, NULL, s_st_shot_r, 7, s_st_hover_part == 4 ? C_BLUE : 0x3E415C);
    {
        i32 tw_s = gfx_text_w(&font_ui, "Screenshot", 10);
        i32 tot = 14 + 8 + tw_s;
        i32 sx = (s_st_shot_r.x0 + s_st_shot_r.x1 - tot) / 2;
        draw_camera_icon(&s, sx, s_st_shot_r.y0 + 12, C_TEXT);
        gfx_text(&s, NULL, sx + 22, (s_st_shot_r.y0 + s_st_shot_r.y1 - font_ui.height) / 2,
                 &font_ui, "Screenshot", 10, C_TEXT, -1);
    }

    if (s_rec_active) {
        char rbuf[20];
        int rn = ksnprintf(rbuf, sizeof rbuf, "Stop %02u:%02u", (s_rec_elapsed_sec / 60u) % 100u,
                           s_rec_elapsed_sec % 60u);
        gfx_round(&s, NULL, s_st_rec_r, 7, s_st_hover_part == 5 ? 0x4A1D28 : 0x381620);
        gfx_round_frame(&s, NULL, s_st_rec_r, 7, C_RED);
        i32 tw_r = gfx_text_w(&font_ui, rbuf, rn);
        i32 tot = 8 + 8 + tw_r;
        i32 rx = (s_st_rec_r.x0 + s_st_rec_r.x1 - tot) / 2;
        u32 dot = ((g_ticks / (HZ / 2)) & 1u) ? C_RED : 0xF5A9B8;
        gfx_round(&s, NULL, rect_wh(rx, s_st_rec_r.y0 + 13, 8, 8), 4, dot);
        gfx_text(&s, NULL, rx + 16, (s_st_rec_r.y0 + s_st_rec_r.y1 - font_ui.height) / 2, &font_ui,
                 rbuf, rn, C_TEXT, -1);
    } else {
        gfx_round(&s, NULL, s_st_rec_r, 7, s_st_hover_part == 5 ? C_SURFACE1 : C_SURFACE0);
        gfx_round_frame(&s, NULL, s_st_rec_r, 7, s_st_hover_part == 5 ? C_RED : 0x3E415C);
        i32 tw_r = gfx_text_w(&font_ui, "Record", 6);
        i32 tot = 8 + 8 + tw_r;
        i32 rx = (s_st_rec_r.x0 + s_st_rec_r.x1 - tot) / 2;
        gfx_round(&s, NULL, rect_wh(rx, s_st_rec_r.y0 + 13, 8, 8), 4, C_RED);
        gfx_text(&s, NULL, rx + 16, (s_st_rec_r.y0 + s_st_rec_r.y1 - font_ui.height) / 2, &font_ui,
                 "Record", 6, C_TEXT, -1);
    }

    y += 44;
    gfx_fill(&s, NULL, rect(14, y, W - 14, y + 1), C_SURFACE0);
    y += 8;

    /* 4. System telemetry footer (clickable -> Resource Monitor) */
    s_st_mon_r = rect(8, y, W - 8, H - 8);

    if (s_st_hover_part == 6) {
        gfx_round(&s, NULL, s_st_mon_r, 7, C_SURFACE0);
    }

    u64 tot_pages = mm_total_pages();
    u64 free_pages = mm_free_pages();
    u64 used_pages = tot_pages > free_pages ? tot_pages - free_pages : 0;
    u64 tot_mb = tot_pages / 256ull;
    u64 used_mb = used_pages / 256ull;

    u32 mem_pct = tot_pages ? (u32)(used_pages * 100ull / tot_pages) : 0u;
    if (mem_pct > 100u) {
        mem_pct = 100u;
    }

    char cbuf[16], mbuf[32];
    int cn = ksnprintf(cbuf, sizeof cbuf, "%u%%", s_cpu);
    int mn = fmt_mem_pair(used_mb, tot_mb, mbuf, sizeof mbuf);

    i32 bar_x0 = 78;

    i32 val_w = gfx_text_w(&font_ui_sm, mbuf, mn);
    if (val_w < 68) {
        val_w = 68;
    }

    i32 bar_x1 = W - 16 - val_w - 12;
    i32 bar_w = bar_x1 > bar_x0 + 20 ? bar_x1 - bar_x0 : 20;

    /* CPU row */
    i32 ry1 = y + 8;
    gfx_text(&s, NULL, 16, ry1, &font_ui_sm, "CPU", 3, C_SUBTEXT, -1);
    i32 by1 = ry1 + font_ui_sm.height / 2;
    gfx_round(&s, NULL, rect(bar_x0, by1 - 2, bar_x0 + bar_w, by1 + 2), 2, C_SURFACE1);
    {
        u32 ccol = s_cpu >= 80u ? C_RED : s_cpu >= 50u ? C_PEACH : C_BLUE;

        i32 cfw = (i32)((s_cpu * (u32)bar_w) / 100u);
        if (s_cpu > 0u && cfw < 4) {
            cfw = 4;
        }

        if (cfw > bar_w) {
            cfw = bar_w;
        }

        if (cfw > 0) {
            gfx_round(&s, NULL, rect(bar_x0, by1 - 2, bar_x0 + cfw, by1 + 2), 2, ccol);
        }
    }
    gfx_text(&s, NULL, W - 16 - gfx_text_w(&font_ui_sm, cbuf, cn), ry1, &font_ui_sm, cbuf, cn,
             C_TEXT, -1);

    /* Memory row */
    i32 ry2 = y + 30;
    gfx_text(&s, NULL, 16, ry2, &font_ui_sm, "Memory", 6, C_SUBTEXT, -1);
    i32 by2 = ry2 + font_ui_sm.height / 2;
    gfx_round(&s, NULL, rect(bar_x0, by2 - 2, bar_x0 + bar_w, by2 + 2), 2, C_SURFACE1);
    {
        u32 mcol = mem_pct >= 85u ? C_RED : mem_pct >= 70u ? C_PEACH : C_LAVENDER;

        i32 mfw = (i32)((mem_pct * (u32)bar_w) / 100u);
        if (mem_pct > 0u && mfw < 4) {
            mfw = 4;
        }

        if (mfw > bar_w) {
            mfw = bar_w;
        }

        if (mfw > 0) {
            gfx_round(&s, NULL, rect(bar_x0, by2 - 2, bar_x0 + mfw, by2 + 2), 2, mcol);
        }
    }
    gfx_text(&s, NULL, W - 16 - gfx_text_w(&font_ui_sm, mbuf, mn), ry2, &font_ui_sm, mbuf, mn,
             C_TEXT, -1);

    wm_damage_all(s_status_pop);
}

static void status_pop_set_vol_from_x(i32 mx)
{
    i32 tw = s_st_track_r.x1 - s_st_track_r.x0;
    if (tw <= 0) {
        return;
    }

    i32 rel = mx - s_st_track_r.x0;
    if (rel < 0) {
        rel = 0;
    }

    if (rel > tw) {
        rel = tw;
    }

    u32 v = (u32)((rel * 100 + tw / 2) / tw);
    if (audio_get_master_mute() && v > 0u) {
        audio_set_master_mute(0);
    }

    audio_set_master_vol(v);
}

static void status_pop_event(Window *w, const WmEvent *e)
{
    (void)w;
    int hpart = 0, hdev = -1;

    if (rect_has(s_st_net_r, e->x, e->y)) {
        hpart = 1;
    } else if (rect_has(s_st_mute_r, e->x, e->y)) {
        hpart = 2;
    } else if (rect_has(s_st_dev_hdr_r, e->x, e->y)) {
        hpart = 3;
    } else if (rect_has(s_st_shot_r, e->x, e->y)) {
        hpart = 4;
    } else if (rect_has(s_st_rec_r, e->x, e->y)) {
        hpart = 5;
    } else if (rect_has(s_st_mon_r, e->x, e->y)) {
        hpart = 6;
    } else if (rect_has(s_st_test_r, e->x, e->y)) {
        hpart = 7;
    } else if (rect_has(s_st_cfg_r, e->x, e->y)) {
        hpart = 8;
    }

    for (int i = 0; i < s_st_ndevs; i++) {
        if (rect_has(s_st_dev_r[i], e->x, e->y)) {
            hdev = i;
        }
    }

    switch (e->type) {
    case WE_MOUSE_MOVE:
        if (s_st_drag) {
            status_pop_set_vol_from_x(e->x);
            break;
        }

        if (hpart != s_st_hover_part || hdev != s_st_hover_dev) {
            s_st_hover_part = hpart;
            s_st_hover_dev = hdev;
            status_pop_draw();
        }

        break;
    case WE_MOUSE_LEAVE:
        if (!s_st_drag && (s_st_hover_part != 0 || s_st_hover_dev != -1)) {
            s_st_hover_part = 0;
            s_st_hover_dev = -1;
            status_pop_draw();
        }

        break;
    case WE_MOUSE_DOWN:
        if (e->button != 0) {
            break;
        }

        if (rect_has(s_st_track_r, e->x, e->y)) {
            if (audio_has_device()) {
                s_st_drag = 1;
                status_pop_set_vol_from_x(e->x);
            }
        } else if (hpart == 1) {
            NetSummary ns;
            net_summary(&ns);
            int is_wifi = net_is_wifi(&ns);
            status_pop_close();
            menu_launch_app("C:\\PetraOS\\system\\settings.exe", is_wifi ? "--wifi" : "--network",
                            "Settings", e->injected);
        } else if (hpart == 2) {
            if (audio_has_device()) {
                audio_set_master_mute(!audio_get_master_mute());
                desktop_save_audio_cfg();
            }
        } else if (hpart == 3) {
            s_st_dev_open = !s_st_dev_open;
            s_st_hover_dev = -1;
            status_pop_draw();
        } else if (hpart == 4) {
            status_pop_close();
            s_shot_defer = 2;
            wm_request_frame();
        } else if (hpart == 5) {
            status_pop_close();
            desktop_toggle_record(0);
        } else if (hpart == 6) {
            status_pop_close();
            menu_launch_app("C:\\PetraOS\\system\\monitor.exe", "", "Resource Monitor",
                            e->injected);
        } else if (hpart == 7) {
            if (audio_has_device()) {
                audio_beep(523, 220);
            }
        } else if (hpart == 8) {
            status_pop_close();
            menu_launch_app("C:\\PetraOS\\system\\settings.exe", "--sound", "Settings",
                            e->injected);
        } else if (hdev >= 0 && hdev < s_st_ndevs) {
            if (audio_select_backend(s_st_dev_id[hdev])) {
                desktop_save_audio_cfg();
            }
        }

        break;
    case WE_MOUSE_UP:
        if (e->button == 0 && s_st_drag) {
            s_st_drag = 0;
            desktop_save_audio_cfg();
            status_pop_draw();
        }

        break;
    case WE_MOUSE_WHEEL:
        if (audio_has_device()) {
            i32 cur = (i32)audio_get_master_vol();
            cur += e->button * 5;

            if (cur < 0) {
                cur = 0;
            }

            if (cur > 100) {
                cur = 100;
            }

            if (e->button > 0 && audio_get_master_mute()) {
                audio_set_master_mute(0);
            }

            audio_set_master_vol((u32)cur);
            desktop_save_audio_cfg();
        }

        break;
    case WE_KEY:
        if (e->down && e->vk == VK_ESCAPE) {
            status_pop_close();
        }

        break;
    case WE_FOCUS:
        if (!e->down) {
            status_pop_close();
        }

        break;
    case WE_DESTROY:
        s_status_pop = NULL;
        s_st_drag = 0;
        s_st_dev_open = 0;
        panel_changed();
        break;
    }
}

static void status_pop_toggle(void)
{
    if (s_status_pop) {
        status_pop_close();
        return;
    }

    if (s_menu) {
        menu_close();
    }

    if (s_tx_pop) {
        tx_pop_close();
    }

    if (s_pal) {
        pal_close();
    }

    s_st_drag = 0;
    s_st_dev_open = 0;
    s_st_hover_part = 0;
    s_st_hover_dev = -1;

    i32 mh = status_pop_calc_h(0);

    i32 mx = g_scr_w - STPOP_W - 8;
    if (mx < 8) {
        mx = 8;
    }

    i32 my = g_scr_h - PANEL_H - mh - 8;
    if (my < 6) {
        my = 6;
    }

    s_status_pop = wm_create("", mx, my, STPOP_W, mh, WF_POPUP | WF_TOPMOST | WF_NOLIST | WF_GLASS,
                             status_pop_event, NULL, NULL);
    if (!s_status_pop) {
        return;
    }

    status_pop_draw();
    wm_show(s_status_pop, 1);
    wm_focus(s_status_pop);
    panel_changed();
}
