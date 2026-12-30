/* browser.c -- the browser window: window procedure and start.
 */
#include "browser_int.h"

#define IDT_JS_TIMER   1
#define IDT_SEL_SCROLL 3 /* scrolls while the mouse selects text outside the page area */
#define IDT_HOVER      4 /* looks for the link under the mouse after it was moved */
#define IDT_RELAYOUT   5 /* lays the page out for a new window size */

/* ------------------------------------------------------------------ window proc */

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    BrowserTab *t = cur_tab();
    switch (msg) {
    case WM_SIZE:
        g_cw = (int)(short)LOWORD(lp);
        g_ch = (int)(short)HIWORD(lp);

        if (g_cw < 200) {
            g_cw = 200;
        }

        if (g_ch < 140) {
            g_ch = 140;
        }

        for (int i = 0; i < g_ntabs; i++) {
            g_tabs[i]->layout_stale = 1;
        }

        if (g_ntabs > 0) {
            SetTimer(hwnd, IDT_RELAYOUT, 100, NULL); /* once, at the end of a resize */
        }

        mark_dirty(DIRTY_ALL);
        return 0;

    case WM_PAINT: paint(hwnd); return 0;

    case WM_FETCH_STATUS: {
        StatusMsg *sm = (StatusMsg *)lp;
        if (sm) {
            BrowserTab *bt = find_tab_by_id(sm->tab_id);
            if (bt && bt->req_gen == sm->gen && bt->loading) {
                scpy(bt->status_text, sm->text, sizeof bt->status_text);

                if (sm->pct > bt->load_pct) {
                    bt->load_pct = sm->pct;
                }

                if (bt == cur_tab()) {
                    mark_dirty(DIRTY_TOOLBAR | DIRTY_STATUS);
                }
            }

            free(sm);
        }

        return 0;
    }

    case WM_FETCH_DONE: {
        FetchDoneMsg *dm = (FetchDoneMsg *)lp;
        int tid = (int)((wp >> 16) & 0xFFFFu);
        LONG gen_lo = (LONG)(wp & 0xFFFFu);

        BrowserTab *bt = find_tab_by_id(tid);
        if (!bt || (bt->req_gen & 0xFFFF) != gen_lo) {
            free_fetch_done_msg(dm);
            return 0;
        }

        handle_fetch_done(bt, dm);
        return 0;
    }

    case WM_BUILD_DONE: {
        BuildTask *m = (BuildTask *)lp;

        BrowserTab *bt = find_tab_by_id(m->tab_id);
        if (bt && bt->build_gen == m->gen) {
            handle_build_done(bt, m);
        }

        free_build_task(m);
        return 0;
    }

    case WM_TIMER:
        if (wp == IDT_RELAYOUT) {
            KillTimer(hwnd, IDT_RELAYOUT);

            if (t && t->layout_stale) {
                relayout_tab(t, 1);
            }
        } else if (wp == IDT_HOVER) {
            KillTimer(hwnd, IDT_HOVER);

            if (t && tab_use_lh(t) && !g_page_sel_drag) {
                update_page_hover(t);
            }
        } else if (wp == IDT_SEL_SCROLL) {
            int top_y = chrome_top_h(), bottom = g_ch - STATUS_H;

            int over = g_drag_y < top_y ? g_drag_y - top_y
                                        : (g_drag_y >= bottom ? g_drag_y - bottom + 1 : 0);
            if (!g_page_sel_drag || !over || !t || !tab_use_lh(t)) {
                KillTimer(hwnd, IDT_SEL_SCROLL);
            } else {
                t->scroll_y += over < -48 ? -48 : over > 48 ? 48 : over;
                scroll_clamp(t);
                drag_page_selection(t, g_drag_x, g_drag_y);
                mark_dirty(DIRTY_STATUS);
            }
        } else if (wp == IDT_IMG_LAYOUT) {
            KillTimer(hwnd, IDT_IMG_LAYOUT);
            for (int i = 0; i < g_ntabs; i++) {
                if (g_tabs[i]->img_layout_due) {
                    tab_layout_images(g_tabs[i]);
                }
            }
        } else if (wp == IDT_JS_TIMER && t && t->js && !t->loading && !t->building &&
                   !t->view_src && bnet_now_ms() >= t->js_resume_ms) {
            /* The pause of four times their duration keeps the window usable while scripts run
             * constantly. A changed document is built by another thread (start_build()). */
            double t0 = bnet_now_ms();

            if (bjs_tick_timers(t->js)) {
                tab_sync_from_js(t);
            }

            double t1 = bnet_now_ms();
            t->js_resume_ms = t1 + 4.0 * (t1 - t0);
        }

        return 0;

    case WM_IMG_READY: {
        ImgReadyMsg *m = (ImgReadyMsg *)lp;
        if (m) {
            BrowserTab *bt = find_tab_by_id(m->tab_id);
            if (bt && bt->img_gen == m->img_gen) {
                if (tab_use_lh(bt)) {
                    int changes_layout = 0;

                    if (m->ok && m->im.px) {
                        changes_layout = blh_image_set_pixels(bt->lh, m->img_idx, m->im.px, m->im.w,
                                                              m->im.h, m->im.alpha);
                        m->im.px = NULL;
                    } else {
                        blh_image_set_state(bt->lh, m->img_idx, BLH_IMG_FAILED);
                    }

                    tab_image_delivered(bt, changes_layout);

                    if (bt == cur_tab()) {
                        mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
                    }
                } else if (m->img_idx >= 0 && m->img_idx < bt->doc.nimgs) {
                    DocImage *dst = &bt->doc.imgs[m->img_idx];

                    if (m->ok) {
                        bdoc_free_image_pixels(dst);
                        dst->w = m->im.w;
                        dst->h = m->im.h;
                        dst->alpha = m->im.alpha;
                        dst->px = m->im.px;
                        dst->state = IMG_READY;
                        m->im.px = NULL;
                    } else {
                        dst->state = IMG_FAILED;
                    }

                    relayout_tab(bt, 1);
                }
            }

            bdoc_free_image_pixels(&m->im);
            free(m);
        }

        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (!t) {
            return 0;
        }

        int delta = (short)HIWORD(wp);
        t->scroll_y -= (delta > 0 ? 72 : -72);
        scroll_clamp(t);
        mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
        return 0;
    }

    case WM_MOUSEMOVE: {
        int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);

        if (g_sb_drag && t) {
            int top_y = chrome_top_h(), view_h = g_ch - top_y - STATUS_H;
            int dh = tab_doc_h(t), max_s = dh - view_h;

            if (max_s > 0 && view_h > 40) {
                int th = (view_h * view_h) / dh;
                if (th < 24) {
                    th = 24;
                }

                int dy = my - g_sb_drag_y;
                t->scroll_y = g_sb_drag_scroll + (int)(((long long)dy * max_s) / (view_h - th));
                scroll_clamp(t);
                mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            }

            return 0;
        }

        if (g_find_open && ui_edit_mousemove(&g_find_edit, hwnd, g_fonts.body, mx)) {
            mark_dirty(DIRTY_PAGE);
            return 0;
        }

        if (g_url_drag && t && g_url_focus) {
            t->url_cur = t->url_sel_b = url_pos_from_x(t, mx);
            mark_dirty(DIRTY_TOOLBAR);
            return 0;
        }

        if (g_page_sel_drag && t && tab_use_lh(t)) {
            if (!g_press_moved && abs(mx - g_press_x) <= 4 && abs(my - g_press_y) <= 4) {
                return 0;
            }

            int top_y = chrome_top_h();
            g_press_moved = 1;
            g_drag_x = mx;
            g_drag_y = my;
            drag_page_selection(t, mx, my);

            if (my < top_y || my >= g_ch - STATUS_H) {
                SetTimer(hwnd, IDT_SEL_SCROLL, 50, NULL);
            } else {
                KillTimer(hwnd, IDT_SEL_SCROLL);
            }

            return 0;
        }

        if (g_page_sel_drag && t) {
            int ri = hit_run(t, mx, my);
            if (ri >= 0 && ri != t->sel_r1) {
                t->sel_r1 = ri;
                t->sel_active = 1;
                mark_dirty(DIRTY_PAGE);
            }

            return 0;
        }

        int hb = -1;
        for (int i = 0; i < g_nbtns; i++) {
            if (pt_in(&g_btns[i].r, mx, my)) {
                hb = i;
                break;
            }
        }

        if (hb != g_hover_btn) {
            g_hover_btn = hb;
            mark_dirty(DIRTY_TOOLBAR);
        }

        if (t) {
            if (tab_use_lh(t)) {
                g_hover_x = mx;
                g_hover_y = my;

                double wait = g_hover_next_ms - bnet_now_ms();
                if (wait <= 0.0) {
                    update_page_hover(t);
                } else {
                    SetTimer(hwnd, IDT_HOVER, (UINT)wait + 1, NULL);
                }
            } else {
                int ri = hit_run(t, mx, my);

                int hl = (ri >= 0) ? t->doc.runs[ri].link_idx : -1;
                if (hl != t->hover_link) {
                    t->hover_link = hl;
                    mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
                }
            }
        }

        return 0;
    }

    case WM_LBUTTONDOWN: {
        int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);

        if (!t) {
            return 0;
        }

        /* Tab bar clicks */
        if (g_ntabs > 1 && my < TABBAR_H) {
            int tw = (g_cw - 36) / g_ntabs;
            if (tw > 200) {
                tw = 200;
            }

            if (tw < 70) {
                tw = 70;
            }

            for (int i = 0; i < g_ntabs; i++) {
                RECT tr = {4 + i * tw, 3, 4 + (i + 1) * tw - 2, TABBAR_H};
                if (pt_in(&tr, mx, my)) {
                    if (mx >= tr.right - 20) {
                        tab_close(i);
                    } else {
                        tab_switch(i);
                    }

                    return 0;
                }
            }

            RECT plus = {4 + g_ntabs * tw + 2, 4, 4 + g_ntabs * tw + 26, TABBAR_H - 2};
            if (g_ntabs < MAX_TABS && pt_in(&plus, mx, my)) {
                tab_create("about:home");
            }

            return 0;
        }

        /* Toolbar buttons */
        for (int i = 0; i < g_nbtns; i++) {
            if (pt_in(&g_btns[i].r, mx, my)) {
                if (g_btns[i].enabled) {
                    handle_button(g_btns[i].id);
                }

                return 0;
            }
        }

        /* Security badge pill */
        if (pt_in(&g_sec_rect, mx, my)) {
            g_url_focus = 0;
            show_cert_page(t);
            return 0;
        }

        /* Address bar */
        if (pt_in(&g_url_rect, mx, my)) {
            static DWORD s_url_click_ms;
            static int s_url_click_pos = -1;
            t->focus_ctrl = -1;

            if (!g_url_focus) {
                g_url_focus = 1;
                t->url_sel_a = 0;
                t->url_sel_b = t->url_cur = t->url_len;
                s_url_click_ms = 0;
            } else {
                int pos = url_pos_from_x(t, mx);
                int sh = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

                DWORD now = GetTickCount();
                if (!sh && now - s_url_click_ms < 450 && pos >= s_url_click_pos - 1 &&
                    pos <= s_url_click_pos + 1) {
                    int a, b;
                    ui_word_bounds(t->url_edit, t->url_len, pos, &a, &b);
                    t->url_sel_a = a;
                    t->url_sel_b = t->url_cur = b;
                    s_url_click_ms = 0;
                } else {
                    t->url_cur = pos;

                    if (sh) {
                        t->url_sel_b = pos;
                    } else {
                        t->url_sel_a = t->url_sel_b = pos;
                    }

                    s_url_click_ms = now;
                    s_url_click_pos = pos;
                    g_url_drag = 1;
                    SetCapture(hwnd);
                }
            }

            mark_dirty(DIRTY_TOOLBAR);
            return 0;
        }

        if (g_find_open && ui_edit_mousedown(&g_find_edit, hwnd, g_fonts.body, mx, my,
                                             (GetKeyState(VK_SHIFT) & 0x8000) != 0)) {
            g_url_focus = 0;
            t->focus_ctrl = -1;
            mark_dirty(DIRTY_TOOLBAR | DIRTY_PAGE);
            return 0;
        }

        g_url_focus = 0;
        int top_y = chrome_top_h(), view_h = g_ch - top_y - STATUS_H;

        /* Scrollbar click/drag */
        int dh = tab_doc_h(t);
        if (mx >= g_cw - BDOC_SCROLL_W && my >= top_y && my < top_y + view_h && dh > view_h) {
            int th = (view_h * view_h) / dh;
            if (th < 24) {
                th = 24;
            }

            int max_s = dh - view_h;

            int ty = top_y + (int)(((long long)t->scroll_y * (view_h - th)) / (max_s ? max_s : 1));
            if (my < ty) {
                t->scroll_y -= (view_h - 40);
                scroll_clamp(t);
                mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            } else if (my > ty + th) {
                t->scroll_y += (view_h - 40);
                scroll_clamp(t);
                mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            } else {
                g_sb_drag = 1;
                g_sb_drag_y = my;
                g_sb_drag_scroll = t->scroll_y;
                SetCapture(hwnd);
                mark_dirty(DIRTY_PAGE);
            }

            return 0;
        }

        /* Page hit testing */
        clear_page_selection(t);

        if (tab_use_lh(t)) {
            if (my >= top_y && my < top_y + view_h && mx < g_cw - BDOC_SCROLL_W) {
                BlhHit hit;
                memset(&hit, 0, sizeof hit);
                blh_mouse_click(t->lh, mx, my - top_y + t->scroll_y, &hit);

                if (hit.kind == BLH_HIT_INPUT) {
                    t->focus_ctrl = hit.ctrl_idx;
                    mark_dirty(DIRTY_TOOLBAR | DIRTY_PAGE);
                    return 0;
                }

                if (hit.kind == BLH_HIT_CHECKBOX) {
                    t->focus_ctrl = -1;
                    blh_ctrl_toggle_check(t->lh, hit.ctrl_idx);
                    mark_dirty(DIRTY_PAGE);
                    return 0;
                }

                if (hit.kind == BLH_HIT_SUBMIT) {
                    t->focus_ctrl = -1;

                    if (t->js && (hit.bjs_id[0] || hit.onclick[0] || hit.elem_id[0])) {
                        if (bjs_dispatch_click(t->js, hit.elem_id, hit.bjs_id, hit.onclick)) {
                            tab_sync_from_js(t);
                            return 0;
                        }
                    }

                    if (hit.form_idx >= 0) {
                        submit_form_idx(t, hit.form_idx);
                    }

                    return 0;
                }

                /* A link opens when the button is released, unless the mouse was moved to select
                 * text. */
                DWORD now = GetTickCount();
                int again = g_press_tab == t->id && now - g_press_tick <= 400 &&
                            abs(mx - g_press_x) <= 4 && abs(my - g_press_y) <= 4;
                g_press_hit = hit;
                g_press_tab = t->id;
                g_press_x = mx;
                g_press_y = my;
                g_press_tick = again ? now - 1000 : now;
                g_press_moved = 0;

                if (again && !hit.href[0]) {
                    blh_sel_word(t->lh, mx, my - top_y + t->scroll_y);
                } else {
                    blh_sel_start(t->lh, mx, my - top_y + t->scroll_y);
                }

                g_page_sel_drag = 1;
                SetCapture(hwnd);
            }

            t->focus_ctrl = -1;
            mark_dirty(DIRTY_TOOLBAR | DIRTY_PAGE);
            return 0;
        }

        int ri = hit_run(t, mx, my);
        if (ri >= 0) {
            const Run *r = &t->doc.runs[ri];
            if (r->style == ST_INPUT) {
                t->focus_ctrl = r->ctrl_idx;
                mark_dirty(DIRTY_TOOLBAR | DIRTY_PAGE);
                return 0;
            }

            if (r->style == ST_CHECKBOX && r->ctrl_idx >= 0 && r->ctrl_idx < t->doc.nctrls) {
                t->doc.ctrls[r->ctrl_idx].checked = !t->doc.ctrls[r->ctrl_idx].checked;
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (r->style == ST_SUBMIT) {
                t->focus_ctrl = -1;
                submit_form_idx(t, r->form_idx);
                return 0;
            }

            if (r->link_idx >= 0 && r->link_idx < t->doc.nlinks) {
                t->focus_ctrl = -1;
                int ctrl_held = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                char dst[BNET_MAX_URL];
                scpy(dst, t->doc.links[r->link_idx].url, sizeof dst);

                if (ctrl_held && g_ntabs < MAX_TABS && !browser_is_allow_untrusted_url(dst)) {
                    tab_create(dst);
                } else {
                    navigate_tab(t, dst, NAV_PAGE_CLICK, 1, 0, NULL, 0, NULL);
                }

                return 0;
            }

            t->focus_ctrl = -1;
            t->sel_r0 = t->sel_r1 = ri;
            g_page_sel_drag = 1;
            SetCapture(hwnd);
        } else {
            t->focus_ctrl = -1;
        }

        mark_dirty(DIRTY_TOOLBAR | DIRTY_PAGE);
        return 0;
    }

    case WM_LBUTTONUP:
        if (ui_edit_mouseup(&g_find_edit)) {
            mark_dirty(DIRTY_PAGE);
            return 0;
        }

        if (g_sb_drag || g_url_drag || g_page_sel_drag) {
            int clicked =
                g_page_sel_drag && !g_press_moved && t && tab_use_lh(t) && g_press_tab == t->id;
            KillTimer(hwnd, IDT_SEL_SCROLL);
            g_sb_drag = g_url_drag = g_page_sel_drag = 0;
            ReleaseCapture();
            mark_dirty(DIRTY_PAGE);

            if (clicked) {
                activate_page_hit(t, &g_press_hit);
            }
        }

        return 0;

    case WM_MBUTTONDOWN: {
        int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);

        if (!t || g_ntabs >= MAX_TABS) {
            return 0;
        }

        if (tab_use_lh(t)) {
            int top_y = chrome_top_h(), view_h = g_ch - top_y - STATUS_H;
            if (my >= top_y && my < top_y + view_h && mx < g_cw - BDOC_SCROLL_W) {
                BlhHit hit;
                memset(&hit, 0, sizeof hit);
                blh_mouse_click(t->lh, mx, my - top_y + t->scroll_y, &hit);

                if (hit.href[0]) {
                    tab_create(hit.href);
                }
            }

            return 0;
        }

        int ri = hit_run(t, mx, my);
        if (ri >= 0 && t->doc.runs[ri].link_idx >= 0) {
            tab_create(t->doc.links[t->doc.runs[ri].link_idx].url);
        }

        return 0;
    }

    case WM_RBUTTONDOWN: {
        int mx = (int)(short)LOWORD(lp), my = (int)(short)HIWORD(lp);

        if (!t) {
            return 0;
        }

        if (pt_in(&g_url_rect, mx, my)) {
            if (!g_url_focus) {
                t->url_sel_a = 0;
                t->url_sel_b = t->url_cur = t->url_len;
            }

            g_url_focus = 1;
            t->focus_ctrl = -1;
            paste_into_url(t);
            mark_dirty(DIRTY_TOOLBAR | DIRTY_PAGE);
            return 0;
        }

        if (copy_page_selection(t)) {
            return 0;
        }

        if (tab_use_lh(t)) {
            int top_y = chrome_top_h(), view_h = g_ch - top_y - STATUS_H;
            if (my >= top_y && my < top_y + view_h && mx < g_cw - BDOC_SCROLL_W) {
                BlhHit hit;
                memset(&hit, 0, sizeof hit);
                blh_mouse_click(t->lh, mx, my - top_y + t->scroll_y, &hit);

                if (hit.kind == BLH_HIT_INPUT) {
                    g_url_focus = 0;
                    t->focus_ctrl = hit.ctrl_idx;
                    paste_into_ctrl(t);
                    mark_dirty(DIRTY_TOOLBAR | DIRTY_PAGE);
                } else if (hit.href[0]) {
                    ui_clip_set(hwnd, hit.href, (int)strlen(hit.href));
                    snprintf(t->status_text, sizeof t->status_text, "Copied link: %s", hit.href);
                    mark_dirty(DIRTY_STATUS);
                }
            }

            return 0;
        }

        int ri = hit_run(t, mx, my);
        if (ri >= 0 && t->doc.runs[ri].link_idx >= 0) {
            const char *u = t->doc.links[t->doc.runs[ri].link_idx].url;
            ui_clip_set(hwnd, u, (int)strlen(u));
            snprintf(t->status_text, sizeof t->status_text, "Copied link: %s", u);
            mark_dirty(DIRTY_STATUS);
        }

        return 0;
    }

    case WM_CHAR: {
        if (!t) {
            return 0;
        }

        unsigned ch = (unsigned)wp;
        if (ch < 32 || ch == 127) {
            return 0;
        }

        if (g_find_open && !g_url_focus && t->focus_ctrl < 0) {
            if (ui_edit_char(&g_find_edit, wp)) {
                find_recompute(t);

                if (g_find_cur >= 0) {
                    scroll_to_run(t, g_find_hits[g_find_cur]);
                }

                mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            }

            return 0;
        }

        if (g_url_focus) {
            url_delete_sel(t);

            if (t->url_len < (int)sizeof t->url_edit - 1) {
                memmove(t->url_edit + t->url_cur + 1, t->url_edit + t->url_cur,
                        (size_t)(t->url_len - t->url_cur + 1));
                t->url_edit[t->url_cur++] = (char)ch;
                t->url_len++;
                t->url_sel_a = t->url_sel_b = t->url_cur;
                mark_dirty(DIRTY_TOOLBAR);
            }

            return 0;
        }

        if (tab_use_lh(t) && t->focus_ctrl >= 0 && t->focus_ctrl < blh_ctrl_count(t->lh)) {
            int sub_form = -1;
            if (blh_ctrl_key(t->lh, t->focus_ctrl, WM_CHAR, wp, &sub_form)) {
                mark_dirty(DIRTY_PAGE);
            }

            return 0;
        }

        if (t->focus_ctrl >= 0 && t->focus_ctrl < t->doc.nctrls) {
            FormCtrl *fc = &t->doc.ctrls[t->focus_ctrl];
            if (fc->val_len < (int)sizeof fc->value - 1) {
                memmove(fc->value + fc->val_cur + 1, fc->value + fc->val_cur,
                        (size_t)(fc->val_len - fc->val_cur + 1));
                fc->value[fc->val_cur++] = (char)ch;
                fc->val_len++;
                mark_dirty(DIRTY_PAGE);
            }

            return 0;
        }

        /* Vim-style / Space page scrolling when no input is focused */
        int view_h = g_ch - chrome_top_h() - STATUS_H;

        if (ch == ' ') {
            int sh = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            t->scroll_y += sh ? -(view_h - 60) : (view_h - 60);
            scroll_clamp(t);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
        } else if (ch == 'j') {
            t->scroll_y += 48;
            scroll_clamp(t);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
        } else if (ch == 'k') {
            t->scroll_y -= 48;
            scroll_clamp(t);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
        }

        return 0;
    }

    case WM_KEYDOWN: {
        if (!t) {
            return 0;
        }

        int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        int alt = (GetKeyState(VK_MENU) & 0x8000) != 0;

        /* Ctrl+Insert copies and Shift+Insert pastes, as Ctrl+C and Ctrl+V */
        if (wp == VK_INSERT && ctrl && !shift) {
            wp = 'C';
        } else if (wp == VK_INSERT && shift && !ctrl) {
            wp = 'V';
            ctrl = 1;
            shift = 0;
        }

        /* Global shortcuts */
        if ((ctrl && wp == 'L') || (alt && wp == 'D') || wp == VK_F6) {
            g_url_focus = 1;
            t->focus_ctrl = -1;
            t->url_sel_a = 0;
            t->url_sel_b = t->url_cur = t->url_len;
            mark_dirty(DIRTY_TOOLBAR | DIRTY_PAGE);
            return 0;
        }

        if (ctrl && wp == 'T') {
            tab_create("about:home");
            return 0;
        }

        if (ctrl && wp == 'W') {
            tab_close(g_cur_tab);
            return 0;
        }

        if (ctrl && wp == VK_TAB) {
            if (g_ntabs > 1) {
                tab_switch((g_cur_tab + (shift ? g_ntabs - 1 : 1)) % g_ntabs);
            }

            return 0;
        }

        if (ctrl && wp >= '1' && wp <= '8') {
            int idx = (int)(wp - '1');
            if (idx < g_ntabs) {
                tab_switch(idx);
            }

            return 0;
        }

        if (ctrl && wp == 'F') {
            if (!g_find_edit.buf) {
                ui_edit_init(&g_find_edit, g_find_q, (int)sizeof g_find_q, g_find_q);
            }

            g_find_open = 1;
            g_url_focus = 0;
            t->focus_ctrl = -1;

            if (g_find_edit.len > 0) {
                ui_edit_select_all(&g_find_edit);
            }

            find_recompute(t);
            mark_dirty(DIRTY_PAGE);
            return 0;
        }

        if (wp == VK_F3 && g_find_nhits > 0) {
            g_find_cur = (g_find_cur + (shift ? g_find_nhits - 1 : 1)) % g_find_nhits;
            scroll_to_run(t, g_find_hits[g_find_cur]);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            return 0;
        }

        if (wp == VK_F5 || (ctrl && wp == 'R')) {
            handle_button(ID_RELOAD);
            return 0;
        }

        if (ctrl && wp == 'U') {
            handle_button(ID_SRC);
            return 0;
        }

        if (ctrl && wp == 'D') {
            handle_button(ID_THEME);
            return 0;
        }

        if (ctrl && (wp == VK_OEM_PLUS || wp == VK_ADD)) {
            if (g_zoom < 1) {
                g_zoom++;
                create_fonts();
                relayout_all_tabs();
            }

            return 0;
        }

        if (ctrl && (wp == VK_OEM_MINUS || wp == VK_SUBTRACT)) {
            if (g_zoom > -1) {
                g_zoom--;
                create_fonts();
                relayout_all_tabs();
            }

            return 0;
        }

        if (ctrl && wp == '0') {
            if (g_zoom != 0) {
                g_zoom = 0;
                create_fonts();
                relayout_all_tabs();
            }

            return 0;
        }

        if (alt && wp == VK_LEFT) {
            handle_button(ID_BACK);
            return 0;
        }

        if (alt && wp == VK_RIGHT) {
            handle_button(ID_FWD);
            return 0;
        }

        if (alt && wp == VK_HOME) {
            handle_button(ID_HOME);
            return 0;
        }

        if (wp == VK_ESCAPE) {
            if (g_find_open) {
                g_find_open = 0;
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (t->loading) {
                handle_button(ID_RELOAD);
                return 0;
            }

            clear_page_selection(t);

            if (g_url_focus) {
                g_url_focus = 0;
                url_set_text(t, t->cur_url);
                mark_dirty(DIRTY_TOOLBAR);
                return 0;
            }

            return 0;
        }

        /* Find bar editing */
        if (g_find_open && !g_url_focus && t->focus_ctrl < 0) {
            int changed = 0;

            if (wp == VK_RETURN && g_find_nhits > 0) {
                g_find_cur = (g_find_cur + (shift ? g_find_nhits - 1 : 1)) % g_find_nhits;
                scroll_to_run(t, g_find_hits[g_find_cur]);
                mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
                return 0;
            }

            if (ui_edit_keydown(&g_find_edit, hwnd, wp, &changed)) {
                if (changed) {
                    find_recompute(t);

                    if (g_find_cur >= 0) {
                        scroll_to_run(t, g_find_hits[g_find_cur]);
                    }
                }

                mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
                return 0;
            }
        }

        /* Page selection */
        if (ctrl && !g_url_focus && t->focus_ctrl < 0) {
            if (wp == 'C') {
                if (!copy_page_selection(t)) {
                    scpy(t->status_text, "No text is selected", sizeof t->status_text);
                    mark_dirty(DIRTY_STATUS);
                }

                return 0;
            }

            if (wp == 'A') {
                if (tab_use_lh(t)) {
                    blh_sel_all(t->lh);
                } else if (t->doc.nruns > 0) {
                    t->sel_r0 = 0;
                    t->sel_r1 = t->doc.nruns - 1;
                    t->sel_active = 1;
                }

                mark_dirty(DIRTY_PAGE);
                return 0;
            }
        }

        /* Address bar editing */
        if (g_url_focus) {
            if (ctrl && wp == 'A') {
                t->url_sel_a = 0;
                t->url_sel_b = t->url_cur = t->url_len;
                mark_dirty(DIRTY_TOOLBAR);
                return 0;
            }

            if ((ctrl && (wp == 'C' || wp == 'X')) || (shift && wp == VK_DELETE)) {
                int a = t->url_sel_a < t->url_sel_b ? t->url_sel_a : t->url_sel_b;

                int b = t->url_sel_a < t->url_sel_b ? t->url_sel_b : t->url_sel_a;
                if (b > a) {
                    ui_clip_set(hwnd, t->url_edit + a, b - a);
                } else {
                    ui_clip_set(hwnd, t->url_edit, t->url_len);
                }

                if ((wp == 'X' || wp == VK_DELETE) && b > a) {
                    url_delete_sel(t);
                    mark_dirty(DIRTY_TOOLBAR);
                }

                return 0;
            }

            if (ctrl && wp == 'V') {
                paste_into_url(t);
                return 0;
            }

            if (wp == VK_RETURN) {
                g_url_focus = 0;
                navigate_tab(t, t->url_edit, NAV_TYPED, 1, 0, NULL, 0, NULL);
                return 0;
            }

            if (wp == VK_BACK) {
                if (t->url_sel_a != t->url_sel_b) {
                    url_delete_sel(t);
                } else if (t->url_cur > 0) {
                    int target = ctrl ? ui_word_left(t->url_edit, t->url_cur) : (t->url_cur - 1);
                    memmove(t->url_edit + target, t->url_edit + t->url_cur,
                            (size_t)(t->url_len - t->url_cur + 1));
                    t->url_len -= (t->url_cur - target);
                    t->url_cur = t->url_sel_a = t->url_sel_b = target;
                }

                mark_dirty(DIRTY_TOOLBAR);
                return 0;
            }

            if (wp == VK_DELETE) {
                if (t->url_sel_a != t->url_sel_b) {
                    url_delete_sel(t);
                } else if (t->url_cur < t->url_len) {
                    int target = ctrl ? ui_word_right(t->url_edit, t->url_len, t->url_cur)
                                      : (t->url_cur + 1);
                    memmove(t->url_edit + t->url_cur, t->url_edit + target,
                            (size_t)(t->url_len - target + 1));
                    t->url_len -= (target - t->url_cur);
                }

                mark_dirty(DIRTY_TOOLBAR);
                return 0;
            }

            if (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_HOME || wp == VK_END) {
                int np = t->url_cur;

                if (wp == VK_HOME) {
                    np = 0;
                } else if (wp == VK_END) {
                    np = t->url_len;
                } else if (wp == VK_LEFT) {
                    if (!shift && !ctrl && t->url_sel_a != t->url_sel_b) {
                        np = t->url_sel_a < t->url_sel_b ? t->url_sel_a : t->url_sel_b;
                    } else {
                        np = ctrl ? ui_word_left(t->url_edit, np) : (np > 0 ? np - 1 : 0);
                    }
                } else if (wp == VK_RIGHT) {
                    if (!shift && !ctrl && t->url_sel_a != t->url_sel_b) {
                        np = t->url_sel_a < t->url_sel_b ? t->url_sel_b : t->url_sel_a;
                    } else {
                        np = ctrl ? ui_word_right(t->url_edit, t->url_len, np)
                                  : (np < t->url_len ? np + 1 : t->url_len);
                    }
                }

                t->url_cur = np;

                if (shift) {
                    t->url_sel_b = np;
                } else {
                    t->url_sel_a = t->url_sel_b = np;
                }

                mark_dirty(DIRTY_TOOLBAR);
                return 0;
            }

            return 0;
        }

        /* Form input editing */
        if (tab_use_lh(t) && t->focus_ctrl >= 0 && t->focus_ctrl < blh_ctrl_count(t->lh)) {
            if (wp == VK_TAB) {
                int nc = blh_ctrl_count(t->lh), dir = shift ? -1 : 1;
                for (int k = 1; k <= nc; k++) {
                    int ni = (t->focus_ctrl + dir * k + nc) % nc;
                    if (blh_ctrl_is_text(t->lh, ni)) {
                        t->focus_ctrl = ni;
                        mark_dirty(DIRTY_PAGE);
                        break;
                    }
                }
                return 0;
            }

            if (ctrl && wp == 'V') {
                paste_into_ctrl(t);
                return 0;
            }

            int sub_form = -1;
            if (blh_ctrl_key(t->lh, t->focus_ctrl, WM_KEYDOWN, wp, &sub_form)) {
                if (sub_form >= 0) {
                    submit_form_idx(t, sub_form);
                } else {
                    mark_dirty(DIRTY_PAGE);
                }
            }

            return 0;
        }

        if (t->focus_ctrl >= 0 && t->focus_ctrl < t->doc.nctrls) {
            FormCtrl *fc = &t->doc.ctrls[t->focus_ctrl];

            if (wp == VK_RETURN) {
                submit_form_idx(t, fc->form_idx);
                return 0;
            }

            if (wp == VK_TAB) {
                int dir = shift ? -1 : 1;
                for (int k = 1; k <= t->doc.nctrls; k++) {
                    int ni = (t->focus_ctrl + dir * k + t->doc.nctrls) % t->doc.nctrls;
                    if (t->doc.ctrls[ni].kind == FC_TEXT || t->doc.ctrls[ni].kind == FC_PASSWORD) {
                        t->focus_ctrl = ni;
                        mark_dirty(DIRTY_PAGE);
                        break;
                    }
                }
                return 0;
            }

            if (wp == VK_BACK && fc->val_cur > 0) {
                int target = ctrl ? ui_word_left(fc->value, fc->val_cur) : (fc->val_cur - 1);
                memmove(fc->value + target, fc->value + fc->val_cur,
                        (size_t)(fc->val_len - fc->val_cur + 1));
                fc->val_len -= (fc->val_cur - target);
                fc->val_cur = target;
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (wp == VK_DELETE && fc->val_cur < fc->val_len) {
                int target =
                    ctrl ? ui_word_right(fc->value, fc->val_len, fc->val_cur) : (fc->val_cur + 1);
                memmove(fc->value + fc->val_cur, fc->value + target,
                        (size_t)(fc->val_len - target + 1));
                fc->val_len -= (target - fc->val_cur);
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (wp == VK_LEFT && fc->val_cur > 0) {
                fc->val_cur = ctrl ? ui_word_left(fc->value, fc->val_cur) : (fc->val_cur - 1);
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (wp == VK_RIGHT && fc->val_cur < fc->val_len) {
                fc->val_cur =
                    ctrl ? ui_word_right(fc->value, fc->val_len, fc->val_cur) : (fc->val_cur + 1);
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (wp == VK_HOME) {
                fc->val_cur = 0;
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (wp == VK_END) {
                fc->val_cur = fc->val_len;
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (ctrl && wp == 'C' && fc->val_len > 0) {
                ui_clip_set(hwnd, fc->value, fc->val_len);
                return 0;
            }

            if (ctrl && wp == 'X' && fc->val_len > 0) {
                ui_clip_set(hwnd, fc->value, fc->val_len);
                fc->value[0] = 0;
                fc->val_len = fc->val_cur = 0;
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            if (ctrl && wp == 'V') {
                char clip[512];
                int n = ui_clip_get(hwnd, clip, (int)sizeof clip);
                for (int i = 0; i < n && fc->val_len < (int)sizeof fc->value - 1; i++) {
                    if ((unsigned char)clip[i] < 32) {
                        continue;
                    }

                    memmove(fc->value + fc->val_cur + 1, fc->value + fc->val_cur,
                            (size_t)(fc->val_len - fc->val_cur + 1));
                    fc->value[fc->val_cur++] = clip[i];
                    fc->val_len++;
                }
                mark_dirty(DIRTY_PAGE);
                return 0;
            }

            return 0;
        }

        /* Page navigation */
        int view_h = g_ch - chrome_top_h() - STATUS_H;

        if (wp == VK_BACK) {
            handle_button(ID_BACK);
            return 0;
        }

        if (wp == VK_UP) {
            t->scroll_y -= 48;
            scroll_clamp(t);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            return 0;
        }

        if (wp == VK_DOWN) {
            t->scroll_y += 48;
            scroll_clamp(t);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            return 0;
        }

        if (wp == VK_PRIOR) {
            t->scroll_y -= (view_h - 40);
            scroll_clamp(t);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            return 0;
        }

        if (wp == VK_NEXT) {
            t->scroll_y += (view_h - 40);
            scroll_clamp(t);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            return 0;
        }

        if (wp == VK_HOME) {
            t->scroll_y = 0;
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            return 0;
        }

        if (wp == VK_END) {
            t->scroll_y = tab_doc_h(t);
            scroll_clamp(t);
            mark_dirty(DIRTY_PAGE | DIRTY_STATUS);
            return 0;
        }

        return 0;
    }

    case WM_DESTROY:
        InterlockedExchange(&g_shutting_down, 1);

        if (g_imgq_ev) {
            SetEvent(g_imgq_ev);
        }

        KillTimer(hwnd, IDT_JS_TIMER);
        KillTimer(hwnd, IDT_IMG_LAYOUT);
        KillTimer(hwnd, IDT_SEL_SCROLL);
        KillTimer(hwnd, IDT_HOVER);
        KillTimer(hwnd, IDT_RELAYOUT);
        bb_free();
        while (g_ntabs > 0) {
            tab_free_resources(g_tabs[--g_ntabs]);
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------ entry */

static const char *cmd_next_arg(const char *p, char *out, size_t cap)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (!*p) {
        out[0] = 0;
        return NULL;
    }

    size_t o = 0;

    if (*p == '"') {
        p++;
        while (*p && *p != '"' && o + 1 < cap) {
            out[o++] = *p++;
        }

        if (*p == '"') {
            p++;
        }
    } else {
        while (*p && *p != ' ' && *p != '\t' && o + 1 < cap) {
            out[o++] = *p++;
        }
    }

    out[o] = 0;
    return p;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmdLine, int nShow)
{
    (void)hPrev;
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    int dump = 0, cert_test = 0;
    const char *ct_args[16];
    char *ct_owned[16] = {0};
    int ct_n = 0;
    char start_url[BNET_MAX_URL] = "";
    const char *p = lpCmdLine ? lpCmdLine : "";
    char tok[BNET_MAX_URL];
    while ((p = cmd_next_arg(p, tok, sizeof tok)) != NULL) {
        if (strcmp(tok, "--test-cert") == 0) {
            cert_test = 1;
        } else if (strcmp(tok, "--dump") == 0) {
            dump = 1;
        } else if (strcmp(tok, "--js") == 0) {
            g_dump_js = 1;
            g_js_enabled = 1;
        } else if (strcmp(tok, "--no-js") == 0) {
            g_js_enabled = 0;
            g_dump_js = 0;
        } else if (strcmp(tok, "--insecure") == 0) {
            g_default_tls_flags |= TLS_OPT_INSECURE;
        } else if (strcmp(tok, "--tls13-only") == 0) {
            g_default_tls_flags |= TLS_OPT_NO_TLS12;
        } else if (strcmp(tok, "--no-ca") == 0) {
            g_default_tls_flags |= TLS_OPT_NO_CA;
        } else if (strcmp(tok, "--ca") == 0) {
            const char *np = cmd_next_arg(p, g_ca_path, sizeof g_ca_path);
            if (np) {
                p = np;
            }
        } else if (cert_test && ct_n < 16) {
            ct_owned[ct_n] = _strdup(tok);
            if (ct_owned[ct_n]) {
                ct_args[ct_n++] = ct_owned[ct_n];
            }
        } else if (!start_url[0]) {
            scpy(start_url, tok, sizeof start_url);
        }
    }

    if (cert_test) {
        int rc = run_cert_selftest(ct_n, ct_args);
        for (int i = 0; i < ct_n; i++) {
            free(ct_owned[i]);
        }
        bnet_close_idle();
        WSACleanup();
        return rc;
    }

    for (int i = 0; i < ct_n; i++) {
        free(ct_owned[i]);
    }

    if (dump) {
        int rc = dump_page(start_url, g_ca_path, g_default_tls_flags);
        bnet_close_idle();
        WSACleanup();
        return rc;
    }

    create_fonts();
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "PetraBrowserClass";
    RegisterClassA(&wc);

    RECT wr = {0, 0, g_cw, g_ch};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    g_hwnd = CreateWindowExA(0, "PetraBrowserClass", "Browser", WS_OVERLAPPEDWINDOW, 60, 30,
                             wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, hInst, NULL);
    if (!g_hwnd) {
        WSACleanup();
        return 1;
    }

    ShowWindow(g_hwnd, nShow ? nShow : SW_SHOWNORMAL);
    UpdateWindow(g_hwnd);

    if (bjs_available()) {
        SetTimer(g_hwnd, IDT_JS_TIMER, 100, NULL);
    }

    tab_create(start_url[0] ? start_url : "about:home");

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    DeleteObject(g_fonts.body);
    DeleteObject(g_fonts.bold);
    DeleteObject(g_fonts.h1);
    DeleteObject(g_fonts.h2);
    DeleteObject(g_fonts.mono);
    DeleteObject(g_fonts.small_f);
    bnet_close_idle();
    bfont_shutdown();
    WSACleanup();
    /* Not "return": that would run the destructors of the page engine's global objects while
     * other threads can still be building or releasing a page. */
    ExitProcess(0);
}
