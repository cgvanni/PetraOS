/* user32_resource.c -- user32.dll: strings and dialogs in the .rsrc section of a program,
 * wsprintfW.
 */
#include "gui32_int.h"

/* --- PE .rsrc walker (RT_STRING = 6, RT_DIALOG = 5) + LoadStringA/W --- */

static int rsrc_name_eq(u64 rsrc_va, u64 rsrc_sz, u32 name_off, const char *target)
{
    if ((u64)name_off + 2 > rsrc_sz) {
        return 0;
    }

    u16 slen = *(const u16 *)(rsrc_va + name_off);
    if ((u64)name_off + 2 + (u64)slen * 2 > rsrc_sz) {
        return 0;
    }

    usize tlen = kstrlen(target);
    if (slen != tlen) {
        return 0;
    }

    const u16 *ws = (const u16 *)(rsrc_va + name_off + 2);
    for (u16 i = 0; i < slen; i++) {
        u16 a = char_case_u16(ws[i], 0);

        u16 b = char_case_u16((u8)target[i], 0);
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

static int rsrc_dir_find(u64 rsrc_va, u64 rsrc_sz, u32 dir_off, int is_name, const char *name,
                         u32 id, u32 *out_off)
{
    if ((u64)dir_off + sizeof(WinImageResourceDir) > rsrc_sz) {
        return 0;
    }

    u16 n_named = *(const u16 *)(rsrc_va + dir_off + 12);
    u16 n_id = *(const u16 *)(rsrc_va + dir_off + 14);

    u64 total = (u64)n_named + n_id;
    if ((u64)dir_off + sizeof(WinImageResourceDir) + total * sizeof(WinImageResourceDirEntry) >
        rsrc_sz) {
        return 0;
    }

    const u8 *ent = (const u8 *)(rsrc_va + dir_off + sizeof(WinImageResourceDir));
    for (u64 i = 0; i < total; i++, ent += sizeof(WinImageResourceDirEntry)) {
        u32 key = *(const u32 *)(ent + 0);
        u32 off = *(const u32 *)(ent + 4);

        if (is_name) {
            if ((key & IMAGE_RESOURCE_NAME_IS_STRING) &&
                rsrc_name_eq(rsrc_va, rsrc_sz, key & 0x7FFFFFFFu, name)) {
                *out_off = off;
                return 1;
            }
        } else {
            if (!(key & IMAGE_RESOURCE_NAME_IS_STRING) && key == id) {
                *out_off = off;
                return 1;
            }
        }
    }
    return 0;
}

int pe_find_rsrc(u64 hinst, u32 type_id, int is_name, const char *name, u32 id, u64 *data_va,
                 u32 *data_sz)
{
    const Module *m = hinst ? pe_mod_by_base(hinst) : (g_nmods ? &g_mods[0] : NULL);
    if (!m || !m->base || m->size < sizeof(WinImageDosHeader)) {
        return 0;
    }

    u64 base = m->base;
    if (!uok(base, sizeof(WinImageDosHeader), 0) || *(const u16 *)base != 0x5A4Du) {
        return 0;
    }

    u32 lfa = *(const u32 *)(base + 60);
    if ((u64)lfa + WIN_OFF(WinImageNtHeaders64, optional_header) + 2 > m->size) {
        return 0;
    }

    if (!uok(base + lfa, WIN_OFF(WinImageNtHeaders64, optional_header) + 2, 0)) {
        return 0;
    }

    if (*(const u32 *)(base + lfa) != 0x00004550u) {
        return 0;
    }

    u64 opt_va = base + lfa + WIN_OFF(WinImageNtHeaders64, optional_header);
    u16 magic = *(const u16 *)opt_va;
    u32 rsrc_rva = 0, rsrc_sz = 0;

    if (magic == 0x020Bu) {
        u64 need = WIN_OFF(WinImageNtHeaders64, optional_header) + OPT64_FIXED + 24;
        if ((u64)lfa + need > m->size || !uok(base + lfa, need, 0)) {
            return 0;
        }

        const OptHdr64 *opt = (const OptHdr64 *)opt_va;
        if (opt->NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_RESOURCE) {
            return 0;
        }

        rsrc_rva = opt->Dir[IMAGE_DIRECTORY_ENTRY_RESOURCE].rva;
        rsrc_sz = opt->Dir[IMAGE_DIRECTORY_ENTRY_RESOURCE].size;
    } else if (magic == 0x010Bu) {
        u64 need = WIN_OFF(WinImageNtHeaders64, optional_header) + OPT32_FIXED + 24;
        if ((u64)lfa + need > m->size || !uok(base + lfa, need, 0)) {
            return 0;
        }

        const OptHdr32 *opt = (const OptHdr32 *)opt_va;
        if (opt->NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_RESOURCE) {
            return 0;
        }

        rsrc_rva = opt->Dir[IMAGE_DIRECTORY_ENTRY_RESOURCE].rva;
        rsrc_sz = opt->Dir[IMAGE_DIRECTORY_ENTRY_RESOURCE].size;
    } else {
        return 0;
    }

    if (!rsrc_rva || !rsrc_sz || (u64)rsrc_rva + rsrc_sz > m->size) {
        return 0;
    }

    u64 rsrc_va = base + rsrc_rva;
    if (!uok(rsrc_va, rsrc_sz, 0)) {
        return 0;
    }

    u32 off1 = 0, off2 = 0, off3 = 0;
    if (!rsrc_dir_find(rsrc_va, rsrc_sz, 0, 0, NULL, type_id, &off1)) {
        return 0;
    }

    if (!(off1 & IMAGE_RESOURCE_DATA_IS_DIRECTORY)) {
        return 0;
    }

    if (!rsrc_dir_find(rsrc_va, rsrc_sz, off1 & 0x7FFFFFFFu, is_name, name, id, &off2)) {
        return 0;
    }

    if (!(off2 & IMAGE_RESOURCE_DATA_IS_DIRECTORY)) {
        return 0;
    }

    /* Level 3 (Language): prefer 0x0409 (en-US), else take the first entry. */
    u32 l3 = off2 & 0x7FFFFFFFu;
    if (!rsrc_dir_find(rsrc_va, rsrc_sz, l3, 0, NULL, 0x0409u, &off3)) {
        if ((u64)l3 + 24 > rsrc_sz) {
            return 0;
        }

        u16 n_tot = (u16)(*(const u16 *)(rsrc_va + l3 + 12) + *(const u16 *)(rsrc_va + l3 + 14));
        if (!n_tot) {
            return 0;
        }

        off3 = *(const u32 *)(rsrc_va + l3 + 20);
    }

    if (off3 & IMAGE_RESOURCE_DATA_IS_DIRECTORY) {
        return 0;
    }

    if ((u64)off3 + sizeof(WinImageResourceDataEntry) > rsrc_sz) {
        return 0;
    }

    u32 d_rva = *(const u32 *)(rsrc_va + off3);

    u32 d_sz = *(const u32 *)(rsrc_va + off3 + 4);
    if ((u64)d_rva + d_sz > m->size || !uok(base + d_rva, d_sz, 0)) {
        return 0;
    }

    *data_va = base + d_rva;
    *data_sz = d_sz;
    return 1;
}

static u64 load_string(u64 *a, int wide)
{
    u64 hinst = a[0], buf = a[2];
    u32 uid = (u32)a[1];
    i32 cap = (i32)a[3];
    u64 data_va = 0;

    u32 data_sz = 0;
    if (!pe_find_rsrc(hinst, RT_STRING, 0, NULL, (uid >> 4) + 1u, &data_va, &data_sz)) {
        return 0;
    }

    u32 idx = uid & 15u;
    u64 pos = 0;
    for (u32 i = 0; i < idx; i++) {
        if (pos + 2 > data_sz) {
            return 0;
        }

        u16 slen = *(const u16 *)(data_va + pos);
        pos += 2 + (u64)slen * 2;

        if (pos > data_sz) {
            return 0;
        }
    }

    if (pos + 2 > data_sz) {
        return 0;
    }

    u16 slen = *(const u16 *)(data_va + pos);
    if (pos + 2 + (u64)slen * 2 > data_sz || slen == 0) {
        return 0;
    }

    u64 str_va = data_va + pos + 2;

    if (wide && cap == 0) {
        if (!uok(buf, 8, 1)) {
            return 0;
        }

        *(u64 *)buf = str_va;
        return slen;
    }

    if (cap <= 0 || !buf) {
        return 0;
    }

    u32 n = slen < (u32)(cap - 1) ? slen : (u32)(cap - 1);
    if (!uok(buf, ((u64)n + 1) << wide, 1)) {
        return fail(ERROR_NOACCESS);
    }

    const u16 *src = (const u16 *)str_va;

    if (wide) {
        memcpy((void *)buf, src, (usize)n * 2);
        ((u16 *)buf)[n] = 0;
    } else {
        for (u32 i = 0; i < n; i++) {
            ((char *)buf)[i] = src[i] < 0x100 ? (char)src[i] : '?';
        }
        ((char *)buf)[n] = 0;
    }

    return n;
}

u64 LoadStringA(u64 *a) { return load_string(a, 0); }

u64 LoadStringW(u64 *a) { return load_string(a, 1); }

/* --- wsprintfW / wvsprintfW --- */
#define WSPW_CAP 1024
static u16 s_wout[WSPW_CAP];
static u32 s_wlen;

static void wout_c(u16 c)
{
    if (s_wlen < WSPW_CAP - 1) {
        s_wout[s_wlen++] = c;
    }
}

static void wout_rep(u16 c, u64 n)
{
    while (n-- && s_wlen < WSPW_CAP - 1) {
        s_wout[s_wlen++] = c;
    }
}

typedef struct WFmtArgs {
    const u64 *k;
    u64 uva;
    u32 next;
} WFmtArgs;

static int wfmt_arg(WFmtArgs *fa, u64 *v)
{
    u32 i = fa->next++;

    if (fa->k) {
        *v = i < 10 ? fa->k[i] : 0;
        return 1;
    }

    if (!uok(fa->uva + 8ull * i, 8, 0)) {
        return 0;
    }

    *v = *(const u64 *)(fa->uva + 8ull * i);
    return 1;
}

static i64 wspw_format(u64 fmt_uva, WFmtArgs *fa)
{
    static u16 wf[WSPW_CAP], wstr[WSPW_CAP];
    u32 flen = 0;
    for (; flen < WSPW_CAP - 1; flen++) {
        if (!uok(fmt_uva + (u64)flen * 2, 2, 0)) {
            return -1;
        }

        u16 c = *(const u16 *)(fmt_uva + (u64)flen * 2);
        wf[flen] = c;

        if (!c) {
            break;
        }
    }
    wf[flen] = 0;
    s_wlen = 0;
    for (const u16 *p = wf; *p;) {
        int left = 0, zero = 0, alt = 0, size = 0;
        u32 width = 0, prec = WSPW_CAP;
        u64 v;
        u16 t;

        if (*p != '%') {
            wout_c(*p++);
            continue;
        }

        for (p++;; p++) {
            if (*p == '-') {
                left = 1;
            } else if (*p == '0') {
                zero = 1;
            } else if (*p == '#') {
                alt = 1;
            } else {
                break;
            }
        }
        for (; *p >= '0' && *p <= '9'; p++) {
            if (width < WSPW_CAP) {
                width = width * 10 + (u32)(*p - '0');
            }
        }

        if (*p == '.') {
            for (prec = 0, p++; *p >= '0' && *p <= '9'; p++) {
                if (prec < WSPW_CAP) {
                    prec = prec * 10 + (u32)(*p - '0');
                }
            }
        }

        if (*p == 'h') {
            size = 1;
            p++;
        } else if (*p == 'l' || *p == 'w') {
            size = 2;

            if (*++p == 'l') {
                size = 3;
                p++;
            }
        } else if (p[0] == 'I' && p[1] == '6' && p[2] == '4') {
            size = 3;
            p += 3;
        }

        if (!(t = *p)) {
            break;
        }

        p++;
        switch (t) {
        case '%': wout_c('%'); break;
        case 'c':
        case 'C': { /* In wsprintfW: %c is wide, %C/%hc is narrow */
            int is_wide = (t == 'c') ? (size != 1) : (size == 2);

            if (!wfmt_arg(fa, &v)) {
                return -1;
            }

            u16 ch = is_wide ? (u16)v : (u8)v;

            if (!left && width > 1) {
                wout_rep(' ', width - 1);
            }

            wout_c(ch);

            if (left && width > 1) {
                wout_rep(' ', width - 1);
            }

            break;
        }
        case 's':
        case 'S': { /* In wsprintfW: %s/%ls/%ws is wide, %S/%hs is narrow */
            int is_wide = (t == 's') ? (size != 1) : (size == 2);
            u32 lim = prec < WSPW_CAP - 1 ? prec : WSPW_CAP - 1;
            u32 n = 0;

            if (!wfmt_arg(fa, &v)) {
                return -1;
            }

            if (!v) {
                static const char nul[] = "(null)";
                for (; nul[n] && n < lim; n++) {
                    wstr[n] = (u8)nul[n];
                }
            } else {
                for (; n < lim; n++) {
                    if (!uok(v + ((u64)n << is_wide), 1ull << is_wide, 0)) {
                        return -1;
                    }

                    u16 c = is_wide ? *(const u16 *)(v + (u64)n * 2) : (u8) * (const u8 *)(v + n);
                    if (!c) {
                        break;
                    }

                    wstr[n] = c;
                }
            }

            if (!left && width > n) {
                wout_rep(' ', width - n);
            }

            for (u32 i = 0; i < n; i++) {
                wout_c(wstr[i]);
            }

            if (left && width > n) {
                wout_rep(' ', width - n);
            }

            break;
        }
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'p': {
            char spec[24], num[64], *q = spec;
            int is64 = size == 3 || t == 'p';
            char tc = (char)t;

            if (!wfmt_arg(fa, &v)) {
                return -1;
            }

            if (size == 1) {
                v = (tc == 'd' || tc == 'i') ? (u32)(i32)(i16)v : (u16)v;
            } else if (!is64) {
                v = (u32)v;
            }

            if (tc == 'p') {
                tc = 'X';
                left = 0;
                zero = 1;
                width = 16;
            }

            if (alt && v && (tc == 'x' || tc == 'X')) {
                wout_c('0');
                wout_c((u16)tc);
                width = width > 2 ? width - 2 : 0;
            }

            *q++ = '%';

            if (left) {
                *q++ = '-';
            }

            if (zero) {
                *q++ = '0';
            }

            if (width) {
                ksnprintf(q, 8, "%u", width);
                q += kstrlen(q);
            }

            if (is64) {
                *q++ = 'l';
                *q++ = 'l';
            }

            *q++ = tc;
            *q = 0;
            int nb = ksnprintf(num, sizeof num, spec, v);
            for (int i = 0; i < nb; i++) {
                wout_c((u8)num[i]);
            }
            break;
        }
        default: wout_c(t); break;
        }
    }
    s_wout[s_wlen] = 0;
    return (i64)s_wlen;
}

static u64 wspw_finish(u64 dst, i64 n)
{
    if (n < 0 || !uok(dst, ((u64)n + 1) * 2, 1)) {
        return 0;
    }

    memcpy((void *)dst, s_wout, ((usize)n + 1) * 2);
    return (u64)n;
}

u64 wsprintfW(u64 *a)
{
    WFmtArgs fa = {a + 2, 0, 0};
    return wspw_finish(a[0], wspw_format(a[1], &fa));
}

u64 wvsprintfW(u64 *a)
{
    WFmtArgs fa = {NULL, a[2], 0};
    return wspw_finish(a[0], wspw_format(a[1], &fa));
}

u64 GetUpdateRect(u64 *a)
{
    Win *w = win_live(a[0]);
    if (!w) {
        return 0;
    }

    int dirty = !rect_empty(w->invalid);

    if (a[1]) {
        put_rect(a[1], dirty ? w->invalid : rect(0, 0, 0, 0));
    }

    return dirty ? 1 : 0;
}

static void erase_update_background(u64 hwnd)
{
    Win *window = win_mine(hwnd);
    if (!window) {
        return;
    }

    DC *dc = NULL;
    u64 hdc = dc_alloc(DC_WINDOW, window, &dc);

    if (!hdc) {
        return;
    }

    Rect clip = rect_and(window->invalid, win_client(window));
    dc->clip = rect_empty(clip) ? rect(0, 0, 0, 0) : clip;
    dc->has_clip = 1;

    u64 erased = win_call_proc(window, WM_ERASEBKGND, hdc, 0, 1);
    dc_release(hdc, 0);

    if (erased) {
        Win *live_window = win_mine(hwnd);
        if (live_window) {
            live_window->erase = 0;
        }
    }
}

u64 GetUpdateRgn(u64 *a)
{
    u64 hwnd = a[0];
    u64 region_handle = a[1];
    Win *window = win_mine(hwnd);
    Obj *region = obj_get(region_handle, GOBJ_RGN);

    if (!window || !region) {
        return RGN_ERROR;
    }

    if (rect_empty(window->invalid)) {
        rgn_set_rect(region, rect(0, 0, 0, 0));
        return NULLREGION;
    }

    if (a[2] && window->erase) {
        erase_update_background(hwnd);
        window = win_mine(hwnd);
        region = obj_get(region_handle, GOBJ_RGN);

        if (!window || !region) {
            return RGN_ERROR;
        }

        if (rect_empty(window->invalid)) {
            rgn_set_rect(region, rect(0, 0, 0, 0));
            return NULLREGION;
        }
    }

    rgn_set_rect(region, window->invalid);
    return SIMPLEREGION;
}

/* The window stays rectangular. Pale Moon and DB Browser for SQLite shape their tooltips and
 * popups. */
u64 SetWindowRgn(u64 *a)
{
    (void)a;
    return 1;
}

/* SetLayeredWindowAttributes(hwnd, crKey, bAlpha, dwFlags): LWA_COLORKEY=1, LWA_ALPHA=2. */
u64 SetLayeredWindowAttributes(u64 *a)
{
    Win *w = win_live(a[0]);
    if (!w || w->is_child || !w->wm) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    if (!(w->exstyle & WS_EX_LAYERED)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 flags = (u32)a[3];
    w->wm->flags &= ~WF_ALPHA;
    w->wm->alpha = (flags & LWA_ALPHA) ? (u8)a[2] : 255u;
    w->wm->has_colorkey = (flags & LWA_COLORKEY) != 0;
    w->wm->colorkey = rgb((u32)a[1]);
    wm_damage_all(w->wm);
    return 1;
}

/* UpdateLayeredWindow(hwnd, hdcDst, pptDst, psize, hdcSrc, pptSrc, crKey, pblend, dwFlags)
   and UpdateLayeredWindowIndirect(hwnd, pULWInfo). Copies premultiplied 32-bit
   ARGB pixels from hdcSrc into the window's backing surface and enables WF_ALPHA
   per-pixel compositing in the window manager. */
static u64 update_layered_impl(u64 hwnd, u64 pptDst, u64 psize, u64 hdcSrc, u64 pptSrc, u32 crKey,
                               u64 pblend, u32 flags, u64 prcDirty)
{
    Win *w = win_live(hwnd);
    if (!w || w->is_child || !w->wm) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    if (!(w->exstyle & WS_EX_LAYERED)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    i32 dst_x = 0, dst_y = 0, has_dst = 0;
    i32 new_w = 0, new_h = 0, has_size = 0;
    i32 src_x = 0, src_y = 0;
    u32 sca = 255u, has_sa = 0;
    Rect dirty = rect(0, 0, 0, 0);
    int has_dirty = 0;

    if (pptDst) {
        if (!uok(pptDst, 8, 0)) {
            return fail(ERROR_NOACCESS);
        }

        i32 pt[2];
        memcpy(pt, (const void *)pptDst, 8);
        dst_x = crd(pt[0]);
        dst_y = crd(pt[1]);
        has_dst = 1;
    }

    if (psize) {
        if (!uok(psize, 8, 0)) {
            return fail(ERROR_NOACCESS);
        }

        i32 sz[2];
        memcpy(sz, (const void *)psize, 8);
        new_w = crd(sz[0]);

        new_h = crd(sz[1]);
        if (new_w <= 0 || new_h <= 0 || new_w > MAX_BITMAP || new_h > MAX_BITMAP) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        has_size = 1;
    }

    if (pptSrc) {
        if (!uok(pptSrc, 8, 0)) {
            return fail(ERROR_NOACCESS);
        }

        i32 pt[2];
        memcpy(pt, (const void *)pptSrc, 8);
        src_x = crd(pt[0]);
        src_y = crd(pt[1]);
    }

    if (pblend) {
        if (!uok(pblend, sizeof(WinBlendFunction), 0)) {
            return fail(ERROR_NOACCESS);
        }

        u8 bf[sizeof(WinBlendFunction)];
        memcpy(bf, (const void *)pblend, sizeof(WinBlendFunction));
        sca = bf[WIN_OFF(WinBlendFunction, source_constant_alpha)];
        has_sa = bf[WIN_OFF(WinBlendFunction, alpha_format)] & AC_SRC_ALPHA;
    }

    if (prcDirty) {
        if (!get_rect(prcDirty, &dirty)) {
            return fail(ERROR_NOACCESS);
        }

        has_dirty = 1;
    }

    Window *m = w->wm;

    i32 cur_w = m->r.x1 - m->r.x0, cur_h = m->r.y1 - m->r.y0;
    if (has_size && (flags & ULW_EX_NORESIZE) && (new_w != cur_w || new_h != cur_h)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (has_dst) {
        wm_move(m, dst_x, dst_y);
    }

    if (has_size && (new_w != cur_w || new_h != cur_h)) {
        i32 cw = new_w, ch = new_h;

        if (m->flags & WF_DECOR) {
            cw -= NC_LEFT + NC_RIGHT;
            ch -= NC_TOP + NC_BOTTOM;

            if (cw < 1) {
                cw = 1;
            }

            if (ch < 1) {
                ch = 1;
            }
        }

        wm_resize(m, cw, ch);
    }

    /* UpdateLayeredWindow does not generate WM_MOVE/WM_SIZE/WM_PAINT. */
    w->pos_dirty = 0;

    if (hdcSrc) {
        Target src;

        DC *sdc = draw_dc(hdcSrc, &src);
        if (!sdc || src.bpp != 32) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        int gained_alpha = !(m->flags & WF_ALPHA) || m->alpha != 255u;
        m->flags |= WF_ALPHA;
        m->alpha = 255u;
        m->has_colorkey = 0;
        Surface dst = m->surf;
        i32 sx0 = tx_of(sdc, &src, src_x);
        i32 sy0 = ty_of(sdc, &src, src_y);
        Rect ur = has_dirty ? rect_and(dirty, rect(0, 0, dst.w, dst.h)) : rect(0, 0, dst.w, dst.h);
        int use_alpha = (flags & ULW_ALPHA) != 0;
        int use_key = (flags & ULW_COLORKEY) != 0;
        u32 key = rgb(crKey);

        for (i32 y = ur.y0; y < ur.y1; y++) {
            i32 sy = sy0 + y;

            if (src.bottom_up) {
                sy = src.s.h - 1 - sy;
            }

            u32 *dr = dst.px + (i64)y * dst.pitch;

            if (sy < 0 || sy >= src.s.h) {
                for (i32 x = ur.x0; x < ur.x1; x++) {
                    dr[x] = 0;
                }
                continue;
            }

            const u32 *sr = src.s.px + (i64)sy * src.s.pitch;

            if (use_alpha && !use_key && has_sa && sca == 255u) {
                i32 x0 = ur.x0, x1 = ur.x1;
                if (sx0 + x0 < 0) {
                    i32 fill_end = -sx0 < x1 ? -sx0 : x1;
                    for (i32 x = x0; x < fill_end; x++) {
                        dr[x] = 0;
                    }
                    x0 = fill_end;
                }

                if (sx0 + x1 > src.s.w) {
                    i32 fill_start = src.s.w - sx0 > x0 ? src.s.w - sx0 : x0;
                    for (i32 x = fill_start; x < x1; x++) {
                        dr[x] = 0;
                    }
                    x1 = fill_start;
                }

                if (x0 < x1) {
                    __movsd((unsigned long *)(dr + x0), (const unsigned long *)(sr + sx0 + x0),
                            (usize)(x1 - x0));
                }

                continue;
            }

            for (i32 x = ur.x0; x < ur.x1; x++) {
                i32 sx = sx0 + x;
                if (sx < 0 || sx >= src.s.w) {
                    dr[x] = 0;
                    continue;
                }

                u32 sp = sr[sx];
                if (use_key && (sp & 0xFFFFFFu) == key) {
                    dr[x] = 0;
                    continue;
                }

                if (use_alpha) {
                    if (has_sa) {
                        u32 a_ = (((sp >> 24) & 0xFFu) * sca + 127u) / 255u;
                        u32 r_ = (((sp >> 16) & 0xFFu) * sca + 127u) / 255u;
                        u32 g_ = (((sp >> 8) & 0xFFu) * sca + 127u) / 255u;
                        u32 b_ = ((sp & 0xFFu) * sca + 127u) / 255u;
                        dr[x] = (a_ << 24) | (r_ << 16) | (g_ << 8) | b_;
                    } else if (sca == 255u) {
                        dr[x] = 0xFF000000u | (sp & 0xFFFFFFu);
                    } else {
                        u32 r_ = (((sp >> 16) & 0xFFu) * sca + 127u) / 255u;
                        u32 g_ = (((sp >> 8) & 0xFFu) * sca + 127u) / 255u;
                        u32 b_ = ((sp & 0xFFu) * sca + 127u) / 255u;
                        dr[x] = (sca << 24) | (r_ << 16) | (g_ << 8) | b_;
                    }
                } else {
                    dr[x] = 0xFF000000u | (sp & 0xFFFFFFu);
                }
            }
        }
        w->invalid = rect(0, 0, 0, 0);
        w->erase = 0;

        if (gained_alpha || !has_dirty || (m->flags & WF_DECOR)) {
            wm_damage_all(m);
        } else {
            wm_damage(m, ur);
        }
    } else if (pblend && (flags & ULW_ALPHA)) {
        m->alpha = (u8)sca;
        wm_damage_all(m);
    }

    return 1;
}

u64 UpdateLayeredWindow(u64 *a)
{
    return update_layered_impl(a[0], a[2], a[3], a[4], a[5], (u32)a[6], a[7], (u32)a[8], 0);
}

/* UPDATELAYEREDWINDOWINFO (x64, 80 bytes): cbSize 0, hdcDst 8, pptDst 16, psize 24,
   hdcSrc 32, pptSrc 40, crKey 48, pblend 56, dwFlags 64, prcDirty 72. */
u64 UpdateLayeredWindowIndirect(u64 *a)
{
    if (!a[1] || !uok(a[1], sizeof(WinUpdateLayeredWindowInfo), 0)) {
        return fail(ERROR_NOACCESS);
    }

    u8 raw[sizeof(WinUpdateLayeredWindowInfo)];
    memcpy(raw, (const void *)a[1], sizeof raw);

    if (*(const u32 *)(raw + 0) != (u32)sizeof(WinUpdateLayeredWindowInfo)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    return update_layered_impl(a[0], *(const u64 *)(raw + 16), *(const u64 *)(raw + 24),
                               *(const u64 *)(raw + 32), *(const u64 *)(raw + 40),
                               *(const u32 *)(raw + 48), *(const u64 *)(raw + 56),
                               *(const u32 *)(raw + 64), *(const u64 *)(raw + 72));
}

u64 FlashWindowEx(u64 *a)
{
    (void)a;
    return 0;
}

/* Not connected. DB Browser for SQLite calls it before SetForegroundWindow, which needs no
 * connection here. */
u64 AttachThreadInput(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetQueueStatus(u64 *a)
{
    GuiProc *gp = gp_cur();
    u32 flags = (u32)a[0];
    Msg dm;

    if (!gp) {
        return 0;
    }

    if (msg_next(gp, 0, 0, 0, 0, &dm) || gp_has_pos_dirty(gp, g_thread->tid)) {
        return (flags & 0xFFFFu) | ((flags & 0xFFFFu) << 16);
    }

    return 0;
}

u64 GetMessageExtraInfo(u64 *a)
{
    (void)a;
    return 0;
}

u64 PostThreadMessageW(u64 *a)
{
    GuiProc *gp = gp_get();
    if (!gp) {
        return 0;
    }

    post_tid(gp, (u32)a[0], 0, (u32)a[1], a[2], a[3], 0, Q_BACK);
    return 1;
}

/* There are no integrity levels, so every message passes. */
u64 ChangeWindowMessageFilterEx(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetDoubleClickTime(u64 *a)
{
    (void)a;
    return 500;
}

u64 GetCaretBlinkTime(u64 *a)
{
    (void)a;
    return 530;
}

/* The caret is not drawn. Pale Moon and DB Browser for SQLite draw their own and set this one for
   screen readers. */
u64 CreateCaret(u64 *a)
{
    (void)a;
    return 1;
}

u64 DestroyCaret(u64 *a)
{
    (void)a;
    return 1;
}

u64 ShowCaret(u64 *a)
{
    (void)a;
    return 1;
}

u64 HideCaret(u64 *a)
{
    (void)a;
    return 1;
}

u64 SetCaretPos(u64 *a)
{
    (void)a;
    return 1;
}

u64 ToUnicode(u64 *a) { return ToUnicodeEx(a); }

u64 ToAscii(u64 *a)
{
    u32 vk = (u32)a[0];

    if (!uok(a[3], 2, 1)) {
        return 0;
    }

    int shift = g_keydown[VK_SHIFT] != 0;

    if (a[2] && uok(a[2], 256, 0)) {
        const u8 *ks = (const u8 *)a[2];
        shift = ((ks[VK_SHIFT] | ks[VK_LSHIFT] | ks[VK_RSHIFT]) & 0x80) != 0;
    }

    char ch = vk_to_ascii_us(vk, shift);
    if (!ch) {
        return 0;
    }

    *(u16 *)a[3] = (u8)ch;
    return 1;
}

u64 GetKeyboardLayoutList(u64 *a)
{
    i32 n = (i32)a[0];
    if (n > 0 && a[1]) {
        if (!uok(a[1], 8, 1)) {
            return 0;
        }

        *(u64 *)a[1] = 0x04090409ull;
    }

    return 1;
}

u64 CharNextExA(u64 *a)
{
    u64 p = a[1];
    if (!p || !uok(p, 1, 0)) {
        return p;
    }

    return *(const u8 *)p ? p + 1 : p;
}
