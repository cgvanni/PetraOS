/* browser_edit.c -- hit testing, text selection, text fields and forms.
 */
#include "browser_int.h"

#define CLIP_TEXT_MAX 65535 /* the clipboard of PetraOS holds 64 KB */

/* ------------------------------------------------------------------ hit testing & editing helpers
 */

int hit_run(BrowserTab *t, int mx, int my)
{
    int top_y = chrome_top_h();
    if (!t || my < top_y || my >= g_ch - STATUS_H || mx >= g_cw - BDOC_SCROLL_W) {
        return -1;
    }

    int dy = my - top_y + t->scroll_y;
    for (int i = t->doc.nruns - 1; i >= 0; i--) {
        const Run *r = &t->doc.runs[i];
        if (r->style == ST_PRE_BG || r->style == ST_BOX_BG || r->style == ST_BOX_BORDER ||
            r->style == ST_HR || r->style == ST_QUOTE_BAR) {
            continue;
        }

        if (mx >= r->x && mx < r->x + r->w && dy >= r->y && dy < r->y + r->h) {
            return i;
        }
    }
    return -1;
}

int url_pos_from_x(BrowserTab *t, int mx)
{
    HDC dc = GetDC(g_hwnd);
    int tx0 = g_sec_rect.right + 8;
    int tx_w = g_url_rect.right - tx0 - 8;
    int cur_px = bdoc_measure_text(dc, g_fonts.body, t->url_edit, t->url_cur);
    int scroll_px = (cur_px > tx_w - 16) ? (cur_px - tx_w + 16) : 0;
    int target = mx - tx0 + scroll_px;
    int pos = 0;

    if (target > 0) {
        for (int i = 1; i <= t->url_len; i++) {
            int w = bdoc_measure_text(dc, g_fonts.body, t->url_edit, i);
            if (w >= target) {
                int prev_w = bdoc_measure_text(dc, g_fonts.body, t->url_edit, i - 1);
                pos = (target - prev_w < w - target) ? i - 1 : i;
                break;
            }

            pos = i;
        }
    }

    if (dc) {
        ReleaseDC(g_hwnd, dc);
    }

    return pos;
}

void url_delete_sel(BrowserTab *t)
{
    int a = t->url_sel_a < t->url_sel_b ? t->url_sel_a : t->url_sel_b;

    int b = t->url_sel_a < t->url_sel_b ? t->url_sel_b : t->url_sel_a;
    if (b <= a) {
        return;
    }

    memmove(t->url_edit + a, t->url_edit + b, (size_t)(t->url_len - b + 1));
    t->url_len -= (b - a);
    t->url_cur = t->url_sel_a = t->url_sel_b = a;
}

void paste_into_url(BrowserTab *t)
{
    char clip[BNET_MAX_URL];

    int n = ui_clip_get(g_hwnd, clip, (int)sizeof clip);
    if (n <= 0) {
        return;
    }

    url_delete_sel(t);
    for (int i = 0; i < n && t->url_len < (int)sizeof t->url_edit - 1; i++) {
        if ((unsigned char)clip[i] < 32) {
            continue;
        }

        memmove(t->url_edit + t->url_cur + 1, t->url_edit + t->url_cur,
                (size_t)(t->url_len - t->url_cur + 1));
        t->url_edit[t->url_cur++] = clip[i];
        t->url_len++;
    }
    t->url_sel_a = t->url_sel_b = t->url_cur;
    mark_dirty(DIRTY_TOOLBAR);
}

/* Selected text of the page in Latin-1 (release with free()), NULL if there is none. */
static char *page_selected_text(BrowserTab *t, size_t *len)
{
    *len = 0;

    if (tab_use_lh(t)) {
        return blh_sel_text(t->lh, len);
    }

    if (!t->sel_active) {
        return NULL;
    }

    int lo = t->sel_r0 < t->sel_r1 ? t->sel_r0 : t->sel_r1;
    int hi = t->sel_r0 < t->sel_r1 ? t->sel_r1 : t->sel_r0;
    char *buf = NULL;
    size_t cap = 0;
    int prev_y = -1;
    for (int i = lo; i <= hi && i < t->doc.nruns; i++) {
        const Run *r = &t->doc.runs[i];
        if (r->len <= 0) {
            continue;
        }

        if (*len > 0) {
            const char *sep = (r->y != prev_y) ? "\n" : " ";
            bnet_append_buf(&buf, len, &cap, sep, 1, CLIP_TEXT_MAX);
        }

        bnet_append_buf(&buf, len, &cap, bdoc_run_text(&t->doc, r), (size_t)r->len, CLIP_TEXT_MAX);
        prev_y = r->y;
    }
    return buf;
}

/* Copies the selected text and clears the selection, as the terminal does. Returns 0 if
 * nothing is selected. */
int copy_page_selection(BrowserTab *t)
{
    size_t n = 0;

    char *txt = page_selected_text(t, &n);
    if (!txt || n == 0) {
        free(txt);
        return 0;
    }

    if (n > CLIP_TEXT_MAX) {
        n = CLIP_TEXT_MAX;
    }

    ui_clip_set(g_hwnd, txt, (int)n);
    free(txt);
    snprintf(t->status_text, sizeof t->status_text, "Copied %zu characters", n);
    clear_page_selection(t);
    mark_dirty(DIRTY_STATUS);
    return 1;
}

/* Finds the link under the mouse and applies the :hover styles. On a long page this takes
 * longer than the time between two mouse messages, so the next search waits four times as long. */
void update_page_hover(BrowserTab *t)
{
    int top_y = chrome_top_h(), view_h = g_ch - top_y - STATUS_H, redraw = 0;
    char hurl[BNET_MAX_URL] = "";
    double t0 = bnet_now_ms();

    if (g_hover_y >= top_y && g_hover_y < top_y + view_h && g_hover_x < g_cw - BDOC_SCROLL_W) {
        redraw =
            blh_mouse_move(t->lh, g_hover_x, g_hover_y - top_y + t->scroll_y, hurl, sizeof hurl);
    }

    double t1 = bnet_now_ms();
    g_hover_next_ms = t1 + 4.0 * (t1 - t0);

    if (strcmp(hurl, t->hover_url) != 0) {
        scpy(t->hover_url, hurl, sizeof t->hover_url);
        mark_dirty(DIRTY_STATUS);
    }

    if (redraw) {
        mark_dirty(DIRTY_PAGE);
    }
}

/* A click on a link or an element with a script, when the button is released. */
void activate_page_hit(BrowserTab *t, const BlhHit *hit)
{
    if (hit->kind == BLH_HIT_JS_ELEM && t->js &&
        bjs_dispatch_click(t->js, hit->elem_id, hit->bjs_id, hit->onclick)) {
        tab_sync_from_js(t);
        return;
    }

    if ((hit->kind != BLH_HIT_JS_ELEM && hit->kind != BLH_HIT_LINK) || !hit->href[0]) {
        return;
    }

    int ctrl_held = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (ctrl_held && g_ntabs < MAX_TABS && !browser_is_allow_untrusted_url(hit->href)) {
        tab_create(hit->href);
    } else {
        navigate_tab(t, hit->href, NAV_PAGE_CLICK, 1, 0, NULL, 0, NULL);
    }
}

void submit_form_idx(BrowserTab *t, int form_idx)
{
    char target[BNET_MAX_URL], post_buf[4096];
    int is_post = 0;

    int ok = tab_use_lh(t)
                 ? blh_build_form_submit(t->lh, form_idx, t->cur_url, target, sizeof target,
                                         post_buf, sizeof post_buf, &is_post)
                 : bdoc_build_form_submit(&t->doc, form_idx, t->cur_url, target, sizeof target,
                                          post_buf, sizeof post_buf, &is_post);
    if (ok) {
        navigate_tab(t, target, NAV_FORM, 1, is_post, is_post ? post_buf : NULL,
                     is_post ? strlen(post_buf) : 0, NULL);
    }
}

void handle_button(int id)
{
    BrowserTab *t = cur_tab();
    if (!t) {
        return;
    }

    if (id == ID_BACK && t->hist_pos > 0) {
        t->hist_scroll[t->hist_pos] = t->scroll_y;
        t->hist_pos--;
        int target_s = t->hist_scroll[t->hist_pos];
        navigate_tab(t, t->hist[t->hist_pos], NAV_INTERNAL, 0, 0, NULL, 0, NULL);
        t->scroll_y = target_s;
    } else if (id == ID_FWD && t->hist_pos + 1 < t->hist_len) {
        t->hist_scroll[t->hist_pos] = t->scroll_y;
        t->hist_pos++;
        int target_s = t->hist_scroll[t->hist_pos];
        navigate_tab(t, t->hist[t->hist_pos], NAV_INTERNAL, 0, 0, NULL, 0, NULL);
        t->scroll_y = target_s;
    } else if (id == ID_RELOAD) {
        if (t->loading) {
            tab_bump_req_gen(t);
            t->loading = 0;
            t->load_pct = 0;
            scpy(t->status_text, "Stopped", sizeof t->status_text);
            mark_dirty(DIRTY_TOOLBAR | DIRTY_STATUS);
        } else {
            navigate_tab(t, t->cur_url, NAV_INTERNAL, 0, 0, NULL, 0, NULL);
        }
    } else if (id == ID_HOME) {
        navigate_tab(t, "about:home", NAV_INTERNAL, 1, 0, NULL, 0, NULL);
    } else if (id == ID_GO) {
        g_url_focus = 0;
        navigate_tab(t, t->url_edit, NAV_TYPED, 1, 0, NULL, 0, NULL);
    } else if (id == ID_SRC) {
        t->view_src = !t->view_src;
        t->scroll_y = 0;
        relayout_tab(t, 1);

        /* No pictures are requested for a page that is built while its source is shown. */
        if (tab_use_lh(t) && t->imgs_left == 0) {
            start_tab_images(t);
        }
    } else if (id == ID_THEME) {
        g_light_page = !g_light_page;
        relayout_all_tabs();
        mark_dirty(DIRTY_ALL);
    }
}
