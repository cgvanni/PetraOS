/* user32_misc.c -- user32.dll: menus, hooks, monitors, cursors, scroll bars, character case and
 * other small functions.
 */
#include "gui32_int.h"
#include "gpudev.h"
#include "dev.h"

#define WM_ENABLE 0x00A

/* --- USER32 extensions --- */

u64 GetWindowTextW(u64 *a)
{
    Win *w = win_live(a[0]);
    return w ? win_get_text_buf(w, a[1], (i32)a[2], 1) : 0;
}

u64 GetCapture(u64 *a)
{
    (void)a;
    GuiProc *gp = gp_cur();
    return gp ? gp->capture_hwnd : 0;
}

u64 GetCursor(u64 *a)
{
    (void)a;
    return H_CURSOR;
}

u64 GetCursorInfo(u64 *a)
{
    if (!uok(a[0], sizeof(WinCursorInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)a[0];
    if (cb < sizeof(WinCursorInfo) || !uok(a[0], cb, 1)) {
        return 0;
    }

    u8 *p = (u8 *)a[0];
    i32 mx = 0, my = 0;
    wm_cursor_pos(&mx, &my);
    *(u32 *)(p + 4) = CURSOR_SHOWING;
    *(u64 *)(p + 8) = H_CURSOR;
    *(i32 *)(p + 16) = mx;
    *(i32 *)(p + 20) = my;
    return 1;
}

u64 CreateCursor(u64 *a)
{
    (void)a;
    return H_CURSOR;
}

u64 CreateIcon(u64 *a)
{
    (void)a;
    return H_ICON;
}

u64 LoadImageW(u64 *a) { return ((u32)a[2] == IMAGE_CURSOR) ? H_CURSOR : H_ICON; }

static int icon_alloc_bitmaps(u64 *hmask_out, u64 *hcolor_out)
{
    u64 hm = 0, hc = 0;

    Obj *om = obj_alloc(GOBJ_BITMAP, &hm);
    if (!om) {
        return 0;
    }

    if (!gfx_alloc(&om->surf, 16, 16)) {
        om->type = GOBJ_FREE;
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    gfx_fill(&om->surf, NULL, rect(0, 0, 16, 16), 0);

    Obj *oc = obj_alloc(GOBJ_BITMAP, &hc);
    if (!oc) {
        gfx_free(&om->surf);
        om->type = GOBJ_FREE;
        return 0;
    }

    if (!gfx_alloc(&oc->surf, 16, 16)) {
        oc->type = GOBJ_FREE;
        gfx_free(&om->surf);
        om->type = GOBJ_FREE;
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    gfx_fill(&oc->surf, NULL, rect(0, 0, 16, 16), 0);

    *hmask_out = hm;
    *hcolor_out = hc;
    return 1;
}

/* ICONINFO (32 bytes on x64): fIcon 0, xHotspot 4, yHotspot 8, hbmMask 16, hbmColor 24. */
u64 GetIconInfo(u64 *a)
{
    if (!a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(a[1], sizeof(WinIconInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 hm = 0, hc = 0;
    if (!icon_alloc_bitmaps(&hm, &hc)) {
        return 0;
    }

    u8 info[sizeof(WinIconInfo)];
    memset(info, 0, sizeof info);
    *(u32 *)(info + 0) = 1;
    *(u32 *)(info + 4) = 0;
    *(u32 *)(info + 8) = 0;
    *(u64 *)(info + 16) = hm;
    *(u64 *)(info + 24) = hc;
    memcpy((void *)a[1], info, sizeof info);
    return 1;
}

/* ICONINFOEXA (560 bytes) / ICONINFOEXW (1080 bytes) on x64:
   cbSize 0, fIcon 4, xHotspot 8, yHotspot 12, hbmMask 16, hbmColor 24,
   wResID 32, szModName 34, szResName 294/554. */
static u64 get_icon_info_ex(u64 *a, int wide)
{
    u32 min_cb = wide ? (u32)sizeof(WinIconInfoExW) : (u32)sizeof(WinIconInfoExA);

    if (!a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(a[1], 4, 0)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)a[1];
    if (cb < min_cb || cb > 4096u) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(a[1], cb, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 hm = 0, hc = 0;
    if (!icon_alloc_bitmaps(&hm, &hc)) {
        return 0;
    }

    u8 *p = (u8 *)a[1];
    memset(p + 4, 0, cb - 4);
    *(u32 *)(p + 4) = 1;
    *(u32 *)(p + 8) = 0;
    *(u32 *)(p + 12) = 0;
    *(u64 *)(p + 16) = hm;
    *(u64 *)(p + 24) = hc;
    return 1;
}

u64 GetIconInfoExA(u64 *a) { return get_icon_info_ex(a, 0); }

u64 GetIconInfoExW(u64 *a) { return get_icon_info_ex(a, 1); }

u64 CopyImage(u64 *a)
{
    u32 type = (u32)a[1];

    if (!a[0]) {
        return 0;
    }

    if (type == IMAGE_ICON) {
        return H_ICON;
    }

    if (type == IMAGE_CURSOR) {
        return H_CURSOR;
    }

    if (type == IMAGE_BITMAP) {
        Obj *src = obj_get(a[0], GOBJ_BITMAP);
        if (!src || !src->surf.px || src->surf.w <= 0 || src->surf.h <= 0) {
            return a[0];
        }

        if (src->dib_uva && !uok(src->dib_uva, (u64)src->surf.w * (u64)src->surf.h * 4ull, 0)) {
            return fail(ERROR_NOACCESS);
        }

        i32 w = (i32)a[2] > 0 ? (i32)a[2] : src->surf.w;
        i32 h = (i32)a[3] > 0 ? (i32)a[3] : src->surf.h;

        if (w > MAX_BITMAP) {
            w = MAX_BITMAP;
        }

        if (h > MAX_BITMAP) {
            h = MAX_BITMAP;
        }

        u64 hb = 0;

        Obj *dst = obj_alloc(GOBJ_BITMAP, &hb);
        if (!dst) {
            return 0;
        }

        if (!gfx_alloc(&dst->surf, w, h)) {
            dst->type = GOBJ_FREE;
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        gfx_fill(&dst->surf, NULL, rect(0, 0, w, h), 0);
        i32 cw = w < src->surf.w ? w : src->surf.w;
        i32 ch = h < src->surf.h ? h : src->surf.h;
        gfx_blit(&dst->surf, NULL, 0, 0, &src->surf, rect(0, 0, cw, ch));

        if ((u32)a[4] & LR_COPYDELETEORG) {
            u64 d[1] = {a[0]};
            DeleteObject(d);
        }

        return hb;
    }

    return 0;
}

u64 DrawIconEx(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 GetDesktopWindow(u64 *a)
{
    (void)a;
    return HWND_DESKTOP_WIN;
}

u64 EnableWindow(u64 *a)
{
    Win *w = win_mine(a[0]);
    if (!w) {
        return 0;
    }

    int was_disabled = w->disabled;
    int en = (u32)a[1] != 0;
    w->disabled = !en;

    if (en) {
        w->style &= ~WS_DISABLED;
    } else {
        w->style |= WS_DISABLED;
    }

    if (was_disabled != w->disabled) {
        win_call_proc(w, WM_ENABLE, en ? 1 : 0, 0, 1);

        if (w->used && w->is_child) {
            invalidate(w, win_client(w), 1);
        }
    }

    return (u64)was_disabled;
}

u64 IsWindowEnabled(u64 *a)
{
    Win *w = win_get(a[0]);
    return w && !w->disabled;
}

u64 BringWindowToTop(u64 *a)
{
    Win *w = win_live(a[0]);
    if (!w) {
        return 0;
    }

    if (!w->is_child && w->wm) {
        wm_raise(w->wm);
    } else if (w->is_child) {
        invalidate(w, win_client(w), 1);
    }

    return 1;
}

u64 GetParent(u64 *a)
{
    Win *w = win_get(a[0]);
    return w ? w->parent : 0;
}

u64 SetParent(u64 *a)
{
    Win *w = win_mine(a[0]);
    if (!w) {
        return 0;
    }

    GuiProc *gp = gp_cur();
    u64 old = w->parent;

    if (a[1] && a[1] != HWND_DESKTOP_WIN) {
        Win *np = win_mine(a[1]);
        if (!np || np == w || win_is_descendant(np, w)) {
            return 0;
        }

        if (!w->is_child && w->wm) {
            Surface s = wm_client(w->wm);
            w->child_rc = rect_wh(0, 0, s.w, s.h);
            wm_destroy(w->wm);
            w->wm = NULL;
        }

        if (!w->is_child && gp) {
            gp->child_cnt++;
        }

        w->is_child = 1;
        w->style |= WS_CHILD;
        w->parent = a[1];

        if (w->visible) {
            invalidate(w, win_client(w), 1);
        }
    } else {
        w->parent = 0;
    }

    return old;
}

u64 GetAncestor(u64 *a)
{
    Win *w = win_get(a[0]);
    if (!w) {
        return 0;
    }

    u32 flags = (u32)a[1];
    if (flags == GA_PARENT) {
        return w->parent;
    }

    Win *root = win_root(w);
    return root ? hwnd_of(root) : a[0]; /* GA_ROOT / GA_ROOTOWNER */
}

u64 IsChild(u64 *a)
{
    Win *par = win_get(a[0]), *ch = win_get(a[1]);
    return par && ch && win_is_descendant(ch, par);
}

u64 GetWindow(u64 *a)
{
    Win *w = win_get(a[0]);
    u32 cmd = (u32)a[1];

    if (!w) {
        return 0;
    }

    int idx = (int)(w - g_wins);
    switch (cmd) {
    case GW_HWNDFIRST:
        for (int i = 0; i < MAX_GUI_WIN; i++) {
            if (g_wins[i].used && g_wins[i].owner == w->owner && g_wins[i].parent == w->parent &&
                g_wins[i].is_child == w->is_child) {
                return hwnd_of(&g_wins[i]);
            }
        }
        return 0;
    case GW_HWNDLAST:
        for (int i = MAX_GUI_WIN - 1; i >= 0; i--) {
            if (g_wins[i].used && g_wins[i].owner == w->owner && g_wins[i].parent == w->parent &&
                g_wins[i].is_child == w->is_child) {
                return hwnd_of(&g_wins[i]);
            }
        }
        return 0;
    case GW_HWNDNEXT:
        for (int i = idx + 1; i < MAX_GUI_WIN; i++) {
            if (g_wins[i].used && g_wins[i].owner == w->owner && g_wins[i].parent == w->parent &&
                g_wins[i].is_child == w->is_child) {
                return hwnd_of(&g_wins[i]);
            }
        }
        return 0;
    case GW_HWNDPREV:
        for (int i = idx - 1; i >= 0; i--) {
            if (g_wins[i].used && g_wins[i].owner == w->owner && g_wins[i].parent == w->parent &&
                g_wins[i].is_child == w->is_child) {
                return hwnd_of(&g_wins[i]);
            }
        }
        return 0;
    case GW_OWNER: return w->is_child ? 0 : w->parent;
    case GW_CHILD:
        for (int i = 0; i < MAX_GUI_WIN; i++) {
            if (g_wins[i].used && g_wins[i].is_child && g_wins[i].parent == a[0]) {
                return hwnd_of(&g_wins[i]);
            }
        }
        return 0;
    }
    return 0;
}

u64 GetTopWindow(u64 *a)
{
    if (!a[0]) {
        for (int i = 0; i < MAX_GUI_WIN; i++) {
            if (g_wins[i].used && !g_wins[i].is_child && g_wins[i].wm) {
                return hwnd_of(&g_wins[i]);
            }
        }
        return 0;
    }

    u64 b[2] = {a[0], GW_CHILD};
    return GetWindow(b);
}

u64 GetNextWindow(u64 *a) { return GetWindow(a); }

u64 GetWindowThreadProcessId(u64 *a)
{
    Win *w = win_get(a[0]);
    if (!w) {
        return 0;
    }

    if (a[1]) {
        if (!uok(a[1], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        *(u32 *)a[1] = w->owner ? w->owner->pid : g_proc->pid;
    }

    return w->tid ? w->tid : g_thread->tid;
}

u64 IsZoomed(u64 *a)
{
    Win *w = win_get(a[0]);
    return w && w->wm && w->wm->maximized;
}

u64 IsHungAppWindow(u64 *a)
{
    (void)a;
    return 0;
}

u64 WindowFromPoint(u64 *a)
{
    i32 x = (i32)(u32)a[0], y = (i32)(u32)(a[0] >> 32);
    Window *m = wm_window_at(x, y);

    Win *w = m && m->handler == win_event ? m->user : NULL;
    if (w && w->used && w->wm == m) {
        Rect c = wm_client_rect(m);
        if (rect_has(c, x, y)) {
            Win *ch = win_child_at(w, x - c.x0, y - c.y0, NULL, NULL);
            return hwnd_of(ch);
        }

        return hwnd_of(w);
    }

    return 0;
}

u64 MapWindowPoints(u64 *a)
{
    u32 cnt = (u32)a[3];
    if (cnt > 65536 || !uok(a[2], (u64)cnt * 8, 1)) {
        return 0;
    }

    u64 hf = (a[0] == HWND_DESKTOP_WIN) ? 0 : a[0];
    u64 ht = (a[1] == HWND_DESKTOP_WIN) ? 0 : a[1];
    Win *wf = hf ? win_get(hf) : NULL;

    Win *wt = ht ? win_get(ht) : NULL;
    if ((hf && !wf) || (ht && !wt)) {
        return 0;
    }

    i32 fx = 0, fy = 0, tx = 0, ty = 0;

    if (wf) {
        win_screen_origin(wf, &fx, &fy);
    }

    if (wt) {
        win_screen_origin(wt, &tx, &ty);
    }

    i32 dx = fx - tx, dy = fy - ty;
    i32 *pts = (i32 *)a[2];
    for (u32 i = 0; i < cnt; i++) {
        pts[2 * i] = crd(pts[2 * i] + dx);
        pts[2 * i + 1] = crd(pts[2 * i + 1] + dy);
    }
    return (u64)(u16)dx | ((u64)(u16)dy << 16);
}

static u64 child_win_from_pt(u64 hwnd_par, u64 pt_val, u32 flags)
{
    Win *par = win_get(hwnd_par);
    if (!par) {
        return 0;
    }

    i32 x = (i32)(u32)pt_val, y = (i32)(u32)(pt_val >> 32);
    if (!rect_has(win_client(par), x, y)) {
        return 0;
    }

    for (int i = MAX_GUI_WIN - 1; i >= 0; i--) {
        Win *c = &g_wins[i];
        if (!c->used || !c->is_child || c->parent != hwnd_par) {
            continue;
        }

        if ((flags & CWP_SKIPINVISIBLE) && !c->visible) {
            continue;
        }

        if ((flags & CWP_SKIPDISABLED) && c->disabled) {
            continue;
        }

        if ((flags & CWP_SKIPTRANSPARENT) && (c->exstyle & WS_EX_TRANSPARENT)) {
            continue;
        }

        if (rect_has(c->child_rc, x, y)) {
            return hwnd_of(c);
        }
    }
    return hwnd_par;
}

u64 ChildWindowFromPoint(u64 *a) { return child_win_from_pt(a[0], a[1], 0); }

u64 ChildWindowFromPointEx(u64 *a) { return child_win_from_pt(a[0], a[1], (u32)a[2]); }

static u64 find_window_ex(u64 hwnd_par, u64 hwnd_after, u64 cls_arg, u64 title_arg, int wide)
{
    char cls_name[256];
    char win_name[128];
    int match_cls = 0, match_title = 0;

    if (cls_arg) {
        if (cls_arg < 0x10000) {
            Class *c = class_find(gp_cur(), cls_arg, wide);
            if (!c) {
                return 0;
            }

            kstrlcpy(cls_name, c->name, sizeof cls_name);
        } else {
            if (w32_ucopy(cls_arg, wide, cls_name, sizeof cls_name) == -1) {
                return fail(ERROR_NOACCESS);
            }
        }

        match_cls = 1;
    }

    if (title_arg) {
        if (w32_ucopy(title_arg, wide, win_name, sizeof win_name) == -1) {
            return fail(ERROR_NOACCESS);
        }

        match_title = 1;
    }

    int start = 0;

    if (hwnd_after) {
        Win *aw = win_get(hwnd_after);
        if (!aw || aw->owner != g_proc) {
            return 0;
        }

        start = (int)(aw - g_wins) + 1;
    }

    int msg_only_scope = (hwnd_par == (u64)(i64)HWND_MESSAGE);
    for (int i = start; i < MAX_GUI_WIN; i++) {
        Win *w = &g_wins[i];
        if (!w->used || w->owner != g_proc) {
            continue;
        }

        if (msg_only_scope) {
            if (!w->msg_only) {
                continue;
            }
        } else if (hwnd_par) {
            if (!w->is_child || w->parent != hwnd_par) {
                continue;
            }
        } else {
            if (w->is_child || w->msg_only) {
                continue;
            }
        }

        if (match_cls && kstricmp(w->class_name, cls_name) != 0) {
            continue;
        }

        if (match_title) {
            const char *t = (w->builtin_ctrl == CTRL_EDIT && w->ctrl_pages)
                                ? ((const EditState *)w->ctrl_pages)->buf
                                : w->text;
            if (kstricmp(t, win_name) != 0) {
                continue;
            }
        }

        return hwnd_of(w);
    }
    return 0;
}

u64 FindWindowA(u64 *a) { return find_window_ex(0, 0, a[0], a[1], 0); }

u64 FindWindowW(u64 *a) { return find_window_ex(0, 0, a[0], a[1], 1); }

u64 FindWindowExA(u64 *a) { return find_window_ex(a[0], a[1], a[2], a[3], 0); }

u64 FindWindowExW(u64 *a) { return find_window_ex(a[0], a[1], a[2], a[3], 1); }

u64 EnumWindows(u64 *a)
{
    if (!a[0]) {
        return 0;
    }

    for (int i = 0; i < MAX_GUI_WIN; i++) {
        if (!g_wins[i].used || g_wins[i].is_child || !g_wins[i].wm) {
            continue;
        }

        if (!call_user(a[0], HWND_BASE + 4ull * (u64)i, a[1], 0, 0)) {
            break;
        }
    }
    return 1;
}

u64 EnumChildWindows(u64 *a)
{
    if (!a[1]) {
        return 0;
    }

    u64 par = a[0];
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        if (!g_wins[i].used || !g_wins[i].is_child) {
            continue;
        }

        if (par && g_wins[i].parent != par) {
            continue;
        }

        if (!call_user(a[1], HWND_BASE + 4ull * (u64)i, a[2], 0, 0)) {
            break;
        }
    }
    return 1;
}

static u64 get_class_name(u64 *a, int wide)
{
    Win *w = win_get(a[0]);

    i32 cap = (i32)a[2];
    if (!w || cap <= 0 || !uok(a[1], (u64)cap << wide, 1)) {
        return 0;
    }

    const char *nm = w->class_name[0] ? w->class_name : "PetraWindow";

    u32 n = (u32)kstrlen(nm);
    if (n >= (u32)cap) {
        n = (u32)cap - 1;
    }

    if (wide) {
        for (u32 i = 0; i < n; i++) {
            ((u16 *)a[1])[i] = (u8)nm[i];
        }
        ((u16 *)a[1])[n] = 0;
    } else {
        memcpy((void *)a[1], nm, n);
        ((char *)a[1])[n] = 0;
    }

    return n;
}

u64 GetClassNameA(u64 *a) { return get_class_name(a, 0); }

u64 GetClassNameW(u64 *a) { return get_class_name(a, 1); }

u64 RealGetWindowClassW(u64 *a) { return get_class_name(a, 1); }

static Class *win_class_of(const Win *w)
{
    GuiProc *gp = w->owner ? w->owner->gui_state : NULL;
    for (int i = 0; gp && i < MAX_CLASS; i++) {
        if (gp->classes[i].used && !kstricmp(gp->classes[i].name, w->class_name)) {
            return &gp->classes[i];
        }
    }
    return builtin_class_find(w->class_name, 0);
}

static u64 class_long(u64 *a, int set)
{
    Win *w = win_mine(a[0]);
    if (!w) {
        return 0;
    }

    Class *c = win_class_of(w);
    if (!c) {
        return fail(ERROR_INVALID_INDEX);
    }

    i32 idx = (i32)a[1];
    u64 old = 0, v = a[2];
    int can_set = set && !c->builtin_ctrl;

    if (idx >= 0 && (idx & 7) == 0 && idx < 32) {
        old = c->extra[idx / 8];

        if (can_set) {
            c->extra[idx / 8] = v;
        }

        return old;
    }

    switch (idx) {
    case GCL_STYLE:
        old = c->style;

        if (can_set) {
            c->style = (u32)v;
            for (int i = 0; i < MAX_GUI_WIN; i++) {
                if (g_wins[i].used && g_wins[i].owner == w->owner &&
                    !kstricmp(g_wins[i].class_name, c->name)) {
                    g_wins[i].cls_style = (u32)v;
                }
            }
        }

        break;
    case GCLP_WNDPROC:
        old = c->wndproc;

        if (can_set) {
            c->wndproc = v;
        }

        break;
    case GCL_CBCLSEXTRA: old = (u32)c->cb_cls_extra; break;
    case GCL_CBWNDEXTRA: old = (u32)c->cb_wnd_extra; break;
    case GCLP_HMODULE:
        old = c->hinst ? c->hinst : g_mods[0].base;

        if (can_set) {
            c->hinst = v;
        }

        break;
    case GCLP_HICON:
        old = c->hicon;

        if (can_set) {
            c->hicon = v;
        }

        break;
    case GCLP_HCURSOR:
        old = c->hcursor;

        if (can_set) {
            c->hcursor = v;
        }

        break;
    case GCLP_HBRBACKGROUND:
        old = c->hbr;

        if (can_set) {
            c->hbr = v;
            c->has_bg = brush_of(v, &c->bg);
        }

        break;
    case GCLP_HICONSM:
        old = c->hiconsm;

        if (can_set) {
            c->hiconsm = v;
        }

        break;
    default: return fail(ERROR_INVALID_INDEX);
    }
    return old;
}

u64 GetClassLongPtrA(u64 *a) { return class_long(a, 0); }

u64 GetClassLongPtrW(u64 *a) { return class_long(a, 0); }

u64 SetClassLongPtrA(u64 *a) { return class_long(a, 1); }

u64 SetClassLongPtrW(u64 *a) { return class_long(a, 1); }

u64 GetClassInfoW(u64 *a)
{
    GuiProc *gp = gp_cur();

    if (!a[1] || !uok(a[2], sizeof(WinWndClass), 1)) {
        return 0;
    }

    Class *c = class_find(gp, a[1], 1);
    if (!c) {
        return 0;
    }

    memset((void *)a[2], 0, sizeof(WinWndClass));
    *(u32 *)(a[2] + 0) = c->style;
    *(u64 *)(a[2] + 8) = c->wndproc;
    *(i32 *)(a[2] + 16) = c->cb_cls_extra;
    *(i32 *)(a[2] + 20) = c->cb_wnd_extra;
    *(u64 *)(a[2] + 24) = c->hinst ? c->hinst : g_mods[0].base;
    *(u64 *)(a[2] + 32) = c->hicon;
    *(u64 *)(a[2] + 40) = c->hcursor;
    *(u64 *)(a[2] + 48) = c->hbr;
    return 1;
}

/* GetClassInfoExW(hinst, lpszClass, lpwcx): WNDCLASSEXW is 80 bytes on x64. */
u64 GetClassInfoExW(u64 *a)
{
    GuiProc *gp = gp_cur();

    if (!a[1] || !a[2] || !uok(a[2], sizeof(WinWndClassEx), 1)) {
        return 0;
    }

    Class *c = class_find(gp, a[1], 1);
    if (!c) {
        return 0;
    }

    u8 raw[sizeof(WinWndClassEx)];
    memset(raw, 0, sizeof raw);
    *(u32 *)(raw + 0) = sizeof(WinWndClassEx);
    *(u32 *)(raw + 4) = c->style;
    *(u64 *)(raw + 8) = c->wndproc;
    *(i32 *)(raw + 16) = c->cb_cls_extra;
    *(i32 *)(raw + 20) = c->cb_wnd_extra;
    *(u64 *)(raw + 24) = c->hinst ? c->hinst : g_mods[0].base;
    *(u64 *)(raw + 32) = c->hicon;
    *(u64 *)(raw + 40) = c->hcursor;
    *(u64 *)(raw + 48) = c->hbr;
    *(u64 *)(raw + 72) = c->hiconsm;
    memcpy((void *)a[2], raw, sizeof raw);
    return 1;
}

/* DDE lParam packing helpers (used for single-instance shell open messages). */
#define MAX_DDE_LPARAM 32
typedef char
    dde_handles_fit[(H_DDE0 >= H_PIPE_END && H_DDE0 + MAX_DDE_LPARAM <= H_DDE_END) ? 1 : -1];
typedef struct DdeSlot {
    int used;
    u64 lo, hi;
} DdeSlot;
static DdeSlot s_dde_slots[MAX_DDE_LPARAM];

u64 PackDDElParam(u64 *a)
{
    for (int i = 0; i < MAX_DDE_LPARAM; i++) {
        if (!s_dde_slots[i].used) {
            s_dde_slots[i].used = 1;
            s_dde_slots[i].lo = a[1];
            s_dde_slots[i].hi = a[2];
            return H_DDE0 + (u64)i;
        }
    }
    return 0;
}

u64 UnpackDDElParam(u64 *a)
{
    u64 h = a[1];
    if (h >= H_DDE0 && h < H_DDE0 + MAX_DDE_LPARAM) {
        DdeSlot *s = &s_dde_slots[h - H_DDE0];
        if (!s->used) {
            return 0;
        }

        if (a[2]) {
            if (!uok(a[2], 8, 1)) {
                return 0;
            }

            *(u64 *)a[2] = s->lo;
        }

        if (a[3]) {
            if (!uok(a[3], 8, 1)) {
                return 0;
            }

            *(u64 *)a[3] = s->hi;
        }

        return 1;
    }

    if (a[2]) {
        if (!uok(a[2], 8, 1)) {
            return 0;
        }

        *(u64 *)a[2] = h & 0xFFFFu;
    }

    if (a[3]) {
        if (!uok(a[3], 8, 1)) {
            return 0;
        }

        *(u64 *)a[3] = (h >> 16) & 0xFFFFu;
    }

    return 1;
}

u64 ReuseDDElParam(u64 *a)
{
    u64 h = a[0];
    if (h >= H_DDE0 && h < H_DDE0 + MAX_DDE_LPARAM && s_dde_slots[h - H_DDE0].used) {
        s_dde_slots[h - H_DDE0].lo = a[3];
        s_dde_slots[h - H_DDE0].hi = a[4];
        return h;
    }

    u64 b[3] = {a[2], a[3], a[4]};
    return PackDDElParam(b);
}

u64 FreeDDElParam(u64 *a)
{
    u64 h = a[1];
    if (h >= H_DDE0 && h < H_DDE0 + MAX_DDE_LPARAM) {
        s_dde_slots[h - H_DDE0].used = 0;
    }

    return 1;
}

u64 UnregisterClassW(u64 *a)
{
    GuiProc *gp = gp_cur();
    char nm[256];

    if (!gp || !a[0]) {
        return 0;
    }

    if (a[0] >= ATOM_BASE && a[0] < ATOM_BASE + MAX_CLASS) {
        gp->classes[a[0] - ATOM_BASE].used = 0;
        return 1;
    }

    if (w32_ucopy(a[0], 1, nm, sizeof nm) < 0) {
        return 0;
    }

    for (int i = 0; i < MAX_CLASS; i++) {
        if (gp->classes[i].used && !kstricmp(gp->classes[i].name, nm)) {
            gp->classes[i].used = 0;
            return 1;
        }
    }
    return 0;
}

/* --- CharUpper / CharLower --- */

u16 char_case_u16(u16 c, int up)
{
    if (up) {
        if (c >= 'a' && c <= 'z') {
            return (u16)(c - 32);
        }

        if ((c >= 0xE0 && c <= 0xF6) || (c >= 0xF8 && c <= 0xFE)) {
            return (u16)(c - 32);
        }
    } else {
        if (c >= 'A' && c <= 'Z') {
            return (u16)(c + 32);
        }

        if ((c >= 0xC0 && c <= 0xD6) || (c >= 0xD8 && c <= 0xDE)) {
            return (u16)(c + 32);
        }
    }

    return c;
}

static u64 char_case_str(u64 p, int wide, int up)
{
    if ((p >> 16) == 0) { /* single character encoded in low 16 bits */
        u16 ch = wide ? (u16)p : (u8)p;
        return char_case_u16(ch, up);
    }

    for (u64 i = 0; i < 65536; i++) {
        u64 addr = p + (i << wide);
        if (!uok(addr, 1ull << wide, 1)) {
            return p;
        }

        if (wide) {
            u16 c = *(u16 *)addr;
            if (!c) {
                break;
            }

            *(u16 *)addr = char_case_u16(c, up);
        } else {
            u8 c = *(u8 *)addr;
            if (!c) {
                break;
            }

            *(u8 *)addr = (u8)char_case_u16(c, up);
        }
    }
    return p;
}

static u64 char_case_buff(u64 p, u32 len, int wide, int up)
{
    if (!p || !len) {
        return 0;
    }

    if (!uok(p, (u64)len << wide, 1)) {
        return 0;
    }

    for (u32 i = 0; i < len; i++) {
        if (wide) {
            ((u16 *)p)[i] = char_case_u16(((u16 *)p)[i], up);
        } else {
            ((u8 *)p)[i] = (u8)char_case_u16(((u8 *)p)[i], up);
        }
    }
    return len;
}

u64 CharUpperA(u64 *a) { return char_case_str(a[0], 0, 1); }

u64 CharUpperW(u64 *a) { return char_case_str(a[0], 1, 1); }

u64 CharLowerA(u64 *a) { return char_case_str(a[0], 0, 0); }

u64 CharLowerW(u64 *a) { return char_case_str(a[0], 1, 0); }

u64 CharUpperBuffA(u64 *a) { return char_case_buff(a[0], (u32)a[1], 0, 1); }

u64 CharUpperBuffW(u64 *a) { return char_case_buff(a[0], (u32)a[1], 1, 1); }

u64 CharLowerBuffA(u64 *a) { return char_case_buff(a[0], (u32)a[1], 0, 0); }

u64 CharLowerBuffW(u64 *a) { return char_case_buff(a[0], (u32)a[1], 1, 0); }

static u64 char_oem_copy(u64 src, u64 dst, u32 maxc, int src_wide, int dst_wide)
{
    if (!src || !dst) {
        return 0;
    }

    if (maxc == ~0u) {
        for (u64 i = 0; i < 65536; i++) {
            u64 sa = src + (i << src_wide), da = dst + (i << dst_wide);
            if (!uok(sa, 1ull << src_wide, 0) || !uok(da, 1ull << dst_wide, 1)) {
                return 0;
            }

            u16 c = src_wide ? *(const u16 *)sa : *(const u8 *)sa;

            if (dst_wide) {
                *(u16 *)da = c;
            } else {
                *(u8 *)da = c < 0x100 ? (u8)c : '?';
            }

            if (!c) {
                return 1;
            }
        }
        return 1;
    }

    if (!uok(src, (u64)maxc << src_wide, 0) || !uok(dst, (u64)maxc << dst_wide, 1)) {
        return 0;
    }

    for (u32 i = 0; i < maxc; i++) {
        u16 c = src_wide ? ((const u16 *)src)[i] : ((const u8 *)src)[i];

        if (dst_wide) {
            ((u16 *)dst)[i] = c;
        } else {
            ((u8 *)dst)[i] = c < 0x100 ? (u8)c : '?';
        }
    }
    return 1;
}

u64 CharToOemA(u64 *a) { return char_oem_copy(a[0], a[1], ~0u, 0, 0); }

u64 CharToOemW(u64 *a) { return char_oem_copy(a[0], a[1], ~0u, 1, 0); }

u64 OemToCharA(u64 *a) { return char_oem_copy(a[0], a[1], ~0u, 0, 0); }

u64 OemToCharW(u64 *a) { return char_oem_copy(a[0], a[1], ~0u, 0, 1); }

u64 CharToOemBuffA(u64 *a) { return char_oem_copy(a[0], a[1], (u32)a[2], 0, 0); }

u64 CharToOemBuffW(u64 *a) { return char_oem_copy(a[0], a[1], (u32)a[2], 1, 0); }

u64 OemToCharBuffA(u64 *a) { return char_oem_copy(a[0], a[1], (u32)a[2], 0, 0); }

u64 OemToCharBuffW(u64 *a) { return char_oem_copy(a[0], a[1], (u32)a[2], 0, 1); }

/* --- Scrollbar state APIs --- */

static ScrollState *win_scroll_slot(Win *w, i32 bar)
{
    if (bar == SB_HORZ) {
        return &w->sb[0];
    }

    if (bar == SB_VERT) {
        return &w->sb[1];
    }

    if (bar == SB_CTL) {
        return &w->sb[(w->style & SBS_VERT) ? 1 : 0];
    }

    return NULL;
}

u64 SetScrollInfo(u64 *a)
{
    Win *w = win_mine(a[0]);

    ScrollState *sb = w ? win_scroll_slot(w, (i32)a[1]) : NULL;
    if (!sb || !uok(a[2], sizeof(WinScrollInfo), 0)) {
        return 0;
    }

    WinScrollInfo si;
    memcpy(&si, (const void *)a[2], sizeof(WinScrollInfo));

    u32 mask = si.mask;
    if (mask & SIF_RANGE) {
        sb->min = si.min_pos;
        sb->max = si.max_pos;
    }

    if (mask & SIF_PAGE) {
        sb->page = (i32)si.page;
    }

    if (mask & SIF_POS) {
        sb->pos = si.pos;
        sb->track_pos = sb->pos;
    }

    i32 max_pos = sb->max - (sb->page > 1 ? sb->page - 1 : 0);
    if (max_pos < sb->min) {
        max_pos = sb->min;
    }

    if (sb->pos < sb->min) {
        sb->pos = sb->min;
    }

    if (sb->pos > max_pos) {
        sb->pos = max_pos;
    }

    if ((u32)a[3] && w->is_child) {
        invalidate(w, win_client(w), 1);
    }

    return (u64)(i64)sb->pos;
}

u64 GetScrollInfo(u64 *a)
{
    Win *w = win_mine(a[0]);

    ScrollState *sb = w ? win_scroll_slot(w, (i32)a[1]) : NULL;
    if (!sb || !uok(a[2], sizeof(WinScrollInfo), 1)) {
        return 0;
    }

    WinScrollInfo *si = (WinScrollInfo *)a[2];

    u32 mask = si->mask;
    if (mask & SIF_RANGE) {
        si->min_pos = sb->min;
        si->max_pos = sb->max;
    }

    if (mask & SIF_PAGE) {
        si->page = (u32)sb->page;
    }

    if (mask & SIF_POS) {
        si->pos = sb->pos;
    }

    if (mask & SIF_TRACKPOS) {
        si->track_pos = sb->track_pos;
    }

    return 1;
}

enum {
    SCROLLBAR_DEFAULT_THICKNESS = 16,
    SCROLLBAR_MIN_THUMB_SIZE = 8,
    ACCEL_MAX_ENTRIES = 4096,
    ACCEL_NOTIFICATION_SHIFT = 16,
    ACCEL_NOTIFICATION_CODE = 1,
    DWP_MAX_ENTRIES = 1024,
    TABLE_FULL_LOG_INTERVAL_MS = 5000,
};

typedef char accel_handles_fit[(H_ACCEL0 >= H_DDE_END &&
                                H_ACCEL0 + GUI_HANDLE_STEP * MAX_ACCEL_TABLES <= H_ACCEL_END)
                                   ? 1
                                   : -1];
typedef char dwp_handles_fit
    [(H_DWP0 >= H_ACCEL_END && H_DWP0 + GUI_HANDLE_STEP * MAX_DWP_BATCHES <= H_DWP_END) ? 1 : -1];

static WinRect scroll_bar_rect(const Win *window, u32 object_id, int is_horizontal,
                               i32 *bar_length_out)
{
    i32 origin_x = 0;
    i32 origin_y = 0;
    win_screen_origin(window, &origin_x, &origin_y);
    Rect client_rect = win_client(window);
    i32 client_width = client_rect.x1 - client_rect.x0;
    i32 client_height = client_rect.y1 - client_rect.y0;
    WinRect bar_rect;

    if (object_id == OBJID_CLIENT) {
        bar_rect.left = origin_x;
        bar_rect.right = origin_x + client_width;
        bar_rect.top = origin_y;
        bar_rect.bottom = origin_y + client_height;
        *bar_length_out = is_horizontal ? client_width : client_height;
    } else if (is_horizontal) {
        bar_rect.left = origin_x;
        bar_rect.right = origin_x + client_width;
        bar_rect.top = origin_y + client_height;
        bar_rect.bottom = origin_y + client_height + SCROLLBAR_DEFAULT_THICKNESS;
        *bar_length_out = client_width;
    } else {
        bar_rect.left = origin_x + client_width;
        bar_rect.right = origin_x + client_width + SCROLLBAR_DEFAULT_THICKNESS;
        bar_rect.top = origin_y;
        bar_rect.bottom = origin_y + client_height;
        *bar_length_out = client_height;
    }

    return bar_rect;
}

static void scroll_thumb_bounds(const ScrollState *scroll_state, i32 bar_length, i32 *thumb_top_out,
                                i32 *thumb_bottom_out)
{
    i32 track_length = bar_length - 2 * SCROLLBAR_DEFAULT_THICKNESS;

    if (track_length < SCROLLBAR_MIN_THUMB_SIZE) {
        track_length = SCROLLBAR_MIN_THUMB_SIZE;
    }

    i32 span = scroll_state->max - scroll_state->min + 1;
    i32 thumb_size = track_length;
    i32 thumb_offset = 0;

    if (span > 0) {
        i32 max_scroll = 0;

        if (scroll_state->page > 0 && scroll_state->page < span) {
            thumb_size = (i32)((i64)track_length * scroll_state->page / span);
            if (thumb_size < SCROLLBAR_MIN_THUMB_SIZE) {
                thumb_size = SCROLLBAR_MIN_THUMB_SIZE;
            }

            max_scroll = span - scroll_state->page;
        } else if (scroll_state->page == 0) {
            thumb_size = SCROLLBAR_DEFAULT_THICKNESS < track_length ? SCROLLBAR_DEFAULT_THICKNESS
                                                                    : track_length;
            max_scroll = scroll_state->max - scroll_state->min;
        }

        if (max_scroll > 0) {
            i32 clamped_position = scroll_state->pos - scroll_state->min;
            if (clamped_position < 0) {
                clamped_position = 0;
            }

            if (clamped_position > max_scroll) {
                clamped_position = max_scroll;
            }

            thumb_offset = (i32)((i64)(track_length - thumb_size) * clamped_position / max_scroll);
        }
    }

    *thumb_top_out = SCROLLBAR_DEFAULT_THICKNESS + thumb_offset;
    *thumb_bottom_out = *thumb_top_out + thumb_size;
}

u64 GetScrollBarInfo(u64 *a)
{
    Win *window = win_mine(a[0]);
    u32 object_id = (u32)a[1];
    u64 info_va = a[2];

    if (!window || !uok(info_va, sizeof(WinScrollBarInfo), 1)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    WinScrollBarInfo info;
    memcpy(&info, (const void *)info_va, sizeof info);

    if (info.cb_size != sizeof(WinScrollBarInfo)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    int is_horizontal = 0;
    int is_visible = 0;
    ScrollState *scroll_state = NULL;

    if (object_id == OBJID_HSCROLL) {
        is_horizontal = 1;
        scroll_state = &window->sb[0];
        is_visible = ((window->style & WS_HSCROLL) != 0) && scroll_state->visible;
    } else if (object_id == OBJID_VSCROLL) {
        scroll_state = &window->sb[1];
        is_visible = ((window->style & WS_VSCROLL) != 0) && scroll_state->visible;
    } else if (object_id == OBJID_CLIENT) {
        is_horizontal = (window->style & SBS_VERT) == 0;
        scroll_state = &window->sb[is_horizontal ? 0 : 1];
        is_visible = window->visible;
    } else {
        return fail(ERROR_INVALID_PARAMETER);
    }

    memset(&info, 0, sizeof info);
    info.cb_size = (u32)sizeof(WinScrollBarInfo);
    info.dxy_line_button = SCROLLBAR_DEFAULT_THICKNESS;

    i32 bar_length = 0;
    info.rc_scroll_bar = scroll_bar_rect(window, object_id, is_horizontal, &bar_length);
    scroll_thumb_bounds(scroll_state, bar_length, &info.xy_thumb_top, &info.xy_thumb_bottom);

    if (!is_visible) {
        info.rgstate[0] = STATE_SYSTEM_INVISIBLE;
    }

    memcpy((void *)info_va, &info, sizeof info);
    return 1;
}

u64 SetScrollPos(u64 *a)
{
    Win *w = win_mine(a[0]);

    ScrollState *sb = w ? win_scroll_slot(w, (i32)a[1]) : NULL;
    if (!sb) {
        return 0;
    }

    i32 old = sb->pos, pos = (i32)a[2];

    if (pos < sb->min) {
        pos = sb->min;
    }

    if (pos > sb->max) {
        pos = sb->max;
    }

    sb->pos = sb->track_pos = pos;

    if ((u32)a[3] && w->is_child) {
        invalidate(w, win_client(w), 1);
    }

    return (u64)(i64)old;
}

u64 GetScrollPos(u64 *a)
{
    Win *w = win_mine(a[0]);
    ScrollState *sb = w ? win_scroll_slot(w, (i32)a[1]) : NULL;
    return sb ? (u64)(i64)sb->pos : 0;
}

u64 SetScrollRange(u64 *a)
{
    Win *w = win_mine(a[0]);

    ScrollState *sb = w ? win_scroll_slot(w, (i32)a[1]) : NULL;
    if (!sb) {
        return 0;
    }

    sb->min = (i32)a[2];
    sb->max = (i32)a[3];

    if (sb->pos < sb->min) {
        sb->pos = sb->min;
    }

    if (sb->pos > sb->max) {
        sb->pos = sb->max;
    }

    if ((u32)a[4] && w->is_child) {
        invalidate(w, win_client(w), 1);
    }

    return 1;
}

u64 GetScrollRange(u64 *a)
{
    Win *w = win_mine(a[0]);

    ScrollState *sb = w ? win_scroll_slot(w, (i32)a[1]) : NULL;
    if (!sb || !uok(a[2], 4, 1) || !uok(a[3], 4, 1)) {
        return 0;
    }

    *(i32 *)a[2] = sb->min;
    *(i32 *)a[3] = sb->max;
    return 1;
}

u64 ShowScrollBar(u64 *a)
{
    Win *w = win_mine(a[0]);
    if (!w) {
        return 0;
    }

    i32 bar = (i32)a[1], show = (u32)a[2] != 0;
    if (bar == SB_HORZ || bar == SB_BOTH) {
        w->sb[0].visible = show;
    }

    if (bar == SB_VERT || bar == SB_BOTH) {
        w->sb[1].visible = show;
    }

    if (bar == SB_CTL) {
        w->visible = show;

        if (show) {
            win_mark_dirty(w);
        }
    }

    return 1;
}

/* ------------------------------------------- more of user32 */

static u64 char_next(u64 p, int wide)
{
    if (!p || !uok(p, 1ull << wide, 0)) {
        return p;
    }

    u16 c = wide ? *(const u16 *)p : *(const u8 *)p;
    return c ? p + (1ull << wide) : p;
}

static u64 char_prev(u64 start, u64 cur, int wide)
{
    u64 step = 1ull << wide;
    return (cur > start && (cur - start) >= step) ? (cur - step) : start;
}

u64 CharNextA(u64 *a) { return char_next(a[0], 0); }

u64 CharNextW(u64 *a) { return char_next(a[0], 1); }

u64 CharPrevA(u64 *a) { return char_prev(a[0], a[1], 0); }

u64 CharPrevW(u64 *a) { return char_prev(a[0], a[1], 1); }

u64 CheckMenuItem(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetSubMenu(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetMenuItemCount(u64 *a)
{
    (void)a;
    return 0;
}

u64 CheckRadioButton(u64 *a)
{
    u64 hdlg = a[0];
    u32 id_first = (u32)a[1], id_last = (u32)a[2], id_check = (u32)a[3];

    if (!win_mine(hdlg)) {
        return 0;
    }

    u64 hs[64];
    u32 chk[64];
    int n = 0;
    for (int i = 0; i < MAX_GUI_WIN && n < 64; i++) {
        Win *c = &g_wins[i];
        if (!c->used || !c->is_child || c->parent != hdlg) {
            continue;
        }

        u32 cid = (u32)c->ctrl_id;
        if (cid >= id_first && cid <= id_last) {
            hs[n] = hwnd_of(c);
            chk[n] = (cid == id_check) ? 1u : 0u;
            n++;
        }
    }
    for (int i = 0; i < n; i++) {
        u64 sm[4] = {hs[i], BM_SETCHECK, chk[i], 0};
        send_message(sm, 1);
    }
    return 1;
}

static void xor_dot_px(const Target *t, i32 x, i32 y)
{
    if (((x + y) & 1) != 0 || !rect_has(t->clip, x, y)) {
        return;
    }

    i32 py = t->bottom_up ? (t->s.h - 1 - y) : y;
    if (py < 0 || py >= t->s.h) {
        return;
    }

    t->s.px[(i64)py * t->s.pitch + x] ^= 0x00FFFFFFu;
}

u64 DrawFocusRect(u64 *a)
{
    Target t;
    DC *dc;
    Rect r;

    if (!(dc = draw_dc(a[0], &t)) || t.bpp == 8 || !get_rect(a[1], &r)) {
        return 0;
    }

    r = trect_of(dc, &t, r);
    if (!rect_empty(r)) {
        i32 x0 = r.x0 > t.clip.x0 ? r.x0 : t.clip.x0;
        i32 x1 = r.x1 < t.clip.x1 ? r.x1 : t.clip.x1;
        for (i32 x = x0; x < x1; x++) {
            xor_dot_px(&t, x, r.y0);

            if (r.y1 - 1 > r.y0) {
                xor_dot_px(&t, x, r.y1 - 1);
            }
        }
        i32 y0 = (r.y0 + 1) > t.clip.y0 ? (r.y0 + 1) : t.clip.y0;
        i32 y1 = (r.y1 - 1) < t.clip.y1 ? (r.y1 - 1) : t.clip.y1;
        for (i32 y = y0; y < y1; y++) {
            xor_dot_px(&t, r.x0, y);

            if (r.x1 - 1 > r.x0) {
                xor_dot_px(&t, r.x1 - 1, y);
            }
        }
        damage(&t, r);
    }

    return 1;
}

static void draw_edge_rect(Target *t, Rect r, u32 edge, u32 flags, i32 *dl_out, i32 *dt_out,
                           i32 *dr_out, i32 *db_out)
{
    i32 dl = 0, dt = 0, dr = 0, db = 0;
    u32 sides = flags & (BF_LEFT | BF_TOP | BF_RIGHT | BF_BOTTOM);
    int soft = (flags & BF_SOFT) != 0;
    int flat = (flags & BF_FLAT) != 0;
    int mono = (flags & BF_MONO) != 0;
    u32 hi = g_syscolor[COLOR_BTNHIGHLIGHT], lt = g_syscolor[COLOR_3DLIGHT],
        face = g_syscolor[COLOR_BTNFACE];
    u32 sh = g_syscolor[COLOR_BTNSHADOW], dk = g_syscolor[COLOR_3DDKSHADOW];

    for (int pass = 0; pass < 2; pass++) {
        u32 bits = pass == 0 ? (edge & BDR_OUTER) : ((edge >> 2) & (BDR_INNER >> 2));
        if (!bits || (pass == 1 && mono) || rect_empty(r)) {
            continue;
        }

        u32 tl, br;

        if (mono) {
            tl = br = 0x000000;
        } else if (flat) {
            tl = br = (pass == 0) ? sh : face;
        } else if (pass == 0) {
            if (bits & BDR_RAISEDOUTER) {
                tl = soft ? hi : lt;
                br = dk;
            } else {
                tl = soft ? dk : sh;
                br = hi;
            }
        } else {
            if (bits & (BDR_RAISEDINNER >> 2)) {
                tl = soft ? lt : hi;
                br = sh;
            } else {
                tl = soft ? sh : dk;
                br = lt;
            }
        }

        if (sides & BF_TOP) {
            gfx_fill(&t->s, &t->clip, rect(r.x0, r.y0, r.x1, r.y0 + 1), tl);
        }

        if (sides & BF_LEFT) {
            gfx_fill(&t->s, &t->clip, rect(r.x0, r.y0, r.x0 + 1, r.y1), tl);
        }

        if (sides & BF_BOTTOM) {
            gfx_fill(&t->s, &t->clip, rect(r.x0, r.y1 - 1, r.x1, r.y1), br);
        }

        if (sides & BF_RIGHT) {
            gfx_fill(&t->s, &t->clip, rect(r.x1 - 1, r.y0, r.x1, r.y1), br);
        }

        if (sides & BF_TOP) {
            r.y0++;
            dt++;
        }

        if (sides & BF_LEFT) {
            r.x0++;
            dl++;
        }

        if (sides & BF_BOTTOM) {
            r.y1--;
            db++;
        }

        if (sides & BF_RIGHT) {
            r.x1--;
            dr++;
        }
    }

    if ((flags & BF_MIDDLE) && !rect_empty(r)) {
        gfx_fill(&t->s, &t->clip, r, face);
    }

    if (dl_out) {
        *dl_out = dl;
    }

    if (dt_out) {
        *dt_out = dt;
    }

    if (dr_out) {
        *dr_out = dr;
    }

    if (db_out) {
        *db_out = db;
    }
}

u64 DrawEdge(u64 *a)
{
    Target t;
    DC *dc;
    Rect rc;

    if (!(dc = draw_dc(a[0], &t)) || t.bpp == 8 || !get_rect(a[1], &rc)) {
        return 0;
    }

    u32 edge = (u32)a[2], flags = (u32)a[3];
    Rect dr = trect_of(dc, &t, rc);
    i32 dl = 0, dt = 0, dr_in = 0, db = 0;
    draw_edge_rect(&t, dr, edge, flags, &dl, &dt, &dr_in, &db);

    if (flags & BF_ADJUST) {
        rc.x0 += dl;
        rc.y0 += dt;
        rc.x1 -= dr_in;
        rc.y1 -= db;

        if (!put_rect(a[1], rc)) {
            return fail(ERROR_NOACCESS);
        }
    }

    damage(&t, dr);
    return 1;
}

u64 DrawFrameControl(u64 *a)
{
    Target t;
    DC *dc;
    Rect rc;

    if (!(dc = draw_dc(a[0], &t)) || t.bpp == 8 || !get_rect(a[1], &rc)) {
        return 0;
    }

    u32 type = (u32)a[2], state = (u32)a[3];

    Rect r = trect_of(dc, &t, rc);
    if (rect_empty(r)) {
        return 1;
    }

    int inactive = (state & DFCS_INACTIVE) != 0;
    int pushed = (state & DFCS_PUSHED) != 0;
    int checked = (state & DFCS_CHECKED) != 0;
    u32 eflags = (BF_LEFT | BF_TOP | BF_RIGHT | BF_BOTTOM) | ((state & DFCS_FLAT) ? BF_FLAT : 0u) |
                 ((state & DFCS_MONO) ? BF_MONO : 0u);
    u32 fg = inactive ? C_OVERLAY0 : 0x000000;
    i32 cx = (r.x0 + r.x1) / 2, cy = (r.y0 + r.y1) / 2;
    i32 w = r.x1 - r.x0, h = r.y1 - r.y0;

    i32 d = (w < h ? w : h) / 4;
    if (d < 2) {
        d = 2;
    }

    if (type == DFC_BUTTON) {
        u32 sub = state & 0x1Fu;
        if (sub == DFCS_BUTTONPUSH) {
            gfx_fill(&t.s, &t.clip, r, pushed ? 0xBCC0CC : g_syscolor[COLOR_BTNFACE]);
            draw_edge_rect(&t, r, pushed ? EDGE_SUNKEN : EDGE_RAISED, eflags, NULL, NULL, NULL,
                           NULL);
        } else if (sub == DFCS_BUTTONRADIO || sub == DFCS_BUTTONRADIOMASK) {
            gfx_ellipse(&t.s, &t.clip, r,
                        (pushed || inactive) ? g_syscolor[COLOR_BTNFACE] : 0xFFFFFF, 1, 0x5C5F77,
                        1);

            if (checked && w > 6 && h > 6) {
                gfx_ellipse(&t.s, &t.clip, rect_grow(r, -3), fg, 1, 0, 0);
            }
        } else { /* DFCS_BUTTONCHECK / 3STATE */
            gfx_fill(&t.s, &t.clip, r, (pushed || inactive) ? g_syscolor[COLOR_BTNFACE] : 0xFFFFFF);
            draw_edge_rect(&t, r, EDGE_SUNKEN, eflags, NULL, NULL, NULL, NULL);

            if (checked) {
                gfx_line(&t.s, &t.clip, r.x0 + 3, cy, cx - 1, r.y1 - 4, 2, fg);
                gfx_line(&t.s, &t.clip, cx - 1, r.y1 - 4, r.x1 - 4, r.y0 + 3, 2, fg);
            }
        }
    } else if (type == DFC_SCROLL) {
        gfx_fill(&t.s, &t.clip, r, pushed ? 0xBCC0CC : g_syscolor[COLOR_BTNFACE]);
        draw_edge_rect(&t, r, pushed ? EDGE_SUNKEN : EDGE_RAISED, eflags, NULL, NULL, NULL, NULL);
        u32 sub = state & 0x1Fu;
        i32 ox = pushed ? 1 : 0, oy = pushed ? 1 : 0;

        if (sub == DFCS_SCROLLUP) {
            gfx_line(&t.s, &t.clip, cx - d + ox, cy + d / 2 + oy, cx + ox, cy - d / 2 + oy, 1, fg);
            gfx_line(&t.s, &t.clip, cx + ox, cy - d / 2 + oy, cx + d + ox, cy + d / 2 + oy, 1, fg);
        } else if (sub == DFCS_SCROLLDOWN) {
            gfx_line(&t.s, &t.clip, cx - d + ox, cy - d / 2 + oy, cx + ox, cy + d / 2 + oy, 1, fg);
            gfx_line(&t.s, &t.clip, cx + ox, cy + d / 2 + oy, cx + d + ox, cy - d / 2 + oy, 1, fg);
        } else if (sub == DFCS_SCROLLLEFT) {
            gfx_line(&t.s, &t.clip, cx + d / 2 + ox, cy - d + oy, cx - d / 2 + ox, cy + oy, 1, fg);
            gfx_line(&t.s, &t.clip, cx - d / 2 + ox, cy + oy, cx + d / 2 + ox, cy + d + oy, 1, fg);
        } else if (sub == DFCS_SCROLLRIGHT) {
            gfx_line(&t.s, &t.clip, cx - d / 2 + ox, cy - d + oy, cx + d / 2 + ox, cy + oy, 1, fg);
            gfx_line(&t.s, &t.clip, cx + d / 2 + ox, cy + oy, cx - d / 2 + ox, cy + d + oy, 1, fg);
        }
    } else if (type == DFC_CAPTION) {
        gfx_fill(&t.s, &t.clip, r, pushed ? 0xBCC0CC : g_syscolor[COLOR_BTNFACE]);
        draw_edge_rect(&t, r, pushed ? EDGE_SUNKEN : EDGE_RAISED, eflags, NULL, NULL, NULL, NULL);

        u32 sub = state & 0x0Fu;
        if (sub == DFCS_CAPTIONCLOSE) {
            gfx_line(&t.s, &t.clip, cx - d, cy - d, cx + d, cy + d, 1, fg);
            gfx_line(&t.s, &t.clip, cx + d, cy - d, cx - d, cy + d, 1, fg);
        } else if (sub == DFCS_CAPTIONMIN) {
            gfx_fill(&t.s, &t.clip, rect(cx - d, cy + d - 1, cx + d + 1, cy + d + 1), fg);
        } else if (sub == DFCS_CAPTIONMAX || sub == DFCS_CAPTIONRESTORE) {
            gfx_frame(&t.s, &t.clip, rect(cx - d, cy - d, cx + d + 1, cy + d + 1), fg);
        }
    } else {
        gfx_fill(&t.s, &t.clip, r, g_syscolor[COLOR_BTNFACE]);
        draw_edge_rect(&t, r, pushed ? EDGE_SUNKEN : EDGE_RAISED, eflags, NULL, NULL, NULL, NULL);
    }

    if (state & DFCS_ADJUSTRECT) {
        rc = rect_grow(rc, -2);
        if (!put_rect(a[1], rc)) {
            return fail(ERROR_NOACCESS);
        }
    }

    damage(&t, r);
    return 1;
}

typedef struct TableFullLogState {
    int logged;
    u64 last_tick;
    u32 suppressed;
} TableFullLogState;

static void log_table_full(const char *table_name, u32 limit, TableFullLogState *state)
{
    if (!state->logged || g_ticks - state->last_tick >= TABLE_FULL_LOG_INTERVAL_MS) {
        kprintf("user32: %s table full (%u)%s\n", table_name, limit,
                state->suppressed ? " (rate-limited)" : "");
        state->logged = 1;
        state->last_tick = g_ticks;
        state->suppressed = 0;
    } else {
        state->suppressed++;
    }
}

static int gui_handle_slot(u64 handle, u64 base, u32 slot_count, u32 *slot_out)
{
    if (handle < base || handle >= base + GUI_HANDLE_STEP * (u64)slot_count) {
        return 0;
    }

    u64 offset = handle - base;
    if ((offset % GUI_HANDLE_STEP) != 0) {
        return 0;
    }

    *slot_out = (u32)(offset / GUI_HANDLE_STEP);
    return 1;
}

static AccelTable *accel_find(GuiProc *gui_process, u64 handle)
{
    u32 slot = 0;

    if (!gui_process || !gui_handle_slot(handle, H_ACCEL0, MAX_ACCEL_TABLES, &slot)) {
        return NULL;
    }

    if (!gui_process->accel_tables[slot].used) {
        return NULL;
    }

    return &gui_process->accel_tables[slot];
}

static int accel_find_free_slot(const GuiProc *gui_process, u32 *slot_out)
{
    for (u32 slot = 0; slot < MAX_ACCEL_TABLES; slot++) {
        if (!gui_process->accel_tables[slot].used) {
            *slot_out = slot;
            return 1;
        }
    }

    return 0;
}

static u64 create_accel_table(u64 entries_va, i32 entry_count)
{
    GuiProc *gui_process = gp_get();

    if (!gui_process || entry_count <= 0 || entry_count > ACCEL_MAX_ENTRIES) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    usize byte_size = (usize)entry_count * sizeof(WinAccel);
    if (!entries_va || !uok(entries_va, (u64)byte_size, 0)) {
        return fail(ERROR_NOACCESS);
    }

    u32 slot = 0;
    if (!accel_find_free_slot(gui_process, &slot)) {
        static TableFullLogState s_accel_full_log;
        log_table_full("accelerator", MAX_ACCEL_TABLES, &s_accel_full_log);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    u32 page_count = (u32)((byte_size + PAGE_SIZE - 1u) / PAGE_SIZE);
    WinAccel *entries = (WinAccel *)pages_alloc(page_count, 1);

    if (!entries) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    memcpy(entries, (const void *)entries_va, byte_size);
    gui_process->accel_tables[slot].used = 1;
    gui_process->accel_tables[slot].count = (u32)entry_count;
    gui_process->accel_tables[slot].page_count = page_count;
    gui_process->accel_tables[slot].entries = entries;
    return H_ACCEL0 + GUI_HANDLE_STEP * (u64)slot;
}

u64 CreateAcceleratorTableA(u64 *a) { return create_accel_table(a[0], (i32)a[1]); }

u64 CreateAcceleratorTableW(u64 *a) { return create_accel_table(a[0], (i32)a[1]); }

u64 DestroyAcceleratorTable(u64 *a)
{
    GuiProc *gui_process = gp_cur();
    AccelTable *table = accel_find(gui_process, a[0]);

    if (!table) {
        return 0;
    }

    if (table->entries) {
        pages_free(table->entries, table->page_count);
    }

    memset(table, 0, sizeof *table);
    return 1;
}

u64 LoadAcceleratorsA(u64 *a)
{
    (void)a;
    return 0;
}

u64 LoadAcceleratorsW(u64 *a)
{
    (void)a;
    return 0;
}

static int accel_entry_matches(const WinAccel *entry, const WinMsg *message, int ctrl_down,
                               int shift_down, int alt_down)
{
    int is_virtual_key = (entry->fvirt & FVIRTKEY) != 0;
    int want_ctrl = (entry->fvirt & FCONTROL) != 0;
    int want_shift = (entry->fvirt & FSHIFT) != 0;
    int want_alt = (entry->fvirt & FALT) != 0;

    if (is_virtual_key) {
        if (message->message != WM_KEYDOWN && message->message != WM_SYSKEYDOWN) {
            return 0;
        }

        if ((u16)message->wparam != entry->key) {
            return 0;
        }

        return (want_ctrl == ctrl_down) && (want_shift == shift_down) && (want_alt == alt_down);
    }

    if (message->message != WM_CHAR && message->message != WM_SYSCHAR) {
        return 0;
    }

    return ((u16)message->wparam == entry->key) && (want_alt == alt_down);
}

static u64 translate_accelerator(u64 *a, int wide)
{
    GuiProc *gui_process = gp_cur();
    Win *window = win_mine(a[0]);
    AccelTable *table = accel_find(gui_process, a[1]);

    if (!window || !table || !a[2] || !uok(a[2], sizeof(WinMsg), 0)) {
        return 0;
    }

    WinMsg message;
    memcpy(&message, (const void *)a[2], sizeof message);

    if (message.message != WM_KEYDOWN && message.message != WM_SYSKEYDOWN &&
        message.message != WM_CHAR && message.message != WM_SYSCHAR) {
        return 0;
    }

    int ctrl_down = key_state_is_down(gui_process, VK_CONTROL);
    int shift_down = key_state_is_down(gui_process, VK_SHIFT);
    int alt_down = key_state_is_down(gui_process, VK_MENU);

    for (u32 i = 0; i < table->count; i++) {
        if (!accel_entry_matches(&table->entries[i], &message, ctrl_down, shift_down, alt_down)) {
            continue;
        }

        u16 command_id = table->entries[i].cmd;
        u64 wparam = ((u64)ACCEL_NOTIFICATION_CODE << ACCEL_NOTIFICATION_SHIFT) | (u64)command_id;
        u64 send_args[4] = {a[0], WM_COMMAND, wparam, 0};

        if (wide) {
            SendMessageW(send_args);
        } else {
            SendMessageA(send_args);
        }

        return 1;
    }

    return 0;
}

u64 TranslateAcceleratorA(u64 *a) { return translate_accelerator(a, 0); }

u64 TranslateAcceleratorW(u64 *a) { return translate_accelerator(a, 1); }

static DwpBatch *dwp_find(GuiProc *gui_process, u64 handle)
{
    u32 slot = 0;

    if (!gui_process || !gui_handle_slot(handle, H_DWP0, MAX_DWP_BATCHES, &slot)) {
        return NULL;
    }

    if (!gui_process->dwp_batches[slot].used || gui_process->dwp_batches[slot].committing) {
        return NULL;
    }

    return &gui_process->dwp_batches[slot];
}

static int dwp_find_free_slot(const GuiProc *gui_process, u32 *slot_out)
{
    for (u32 slot = 0; slot < MAX_DWP_BATCHES; slot++) {
        if (!gui_process->dwp_batches[slot].used) {
            *slot_out = slot;
            return 1;
        }
    }

    return 0;
}

static u32 dwp_capacity(u32 page_count)
{
    return (u32)(((usize)page_count * PAGE_SIZE) / sizeof(DwpEntry));
}

static void dwp_release_batch(DwpBatch *batch)
{
    if (batch->entries) {
        pages_free(batch->entries, batch->page_count);
    }

    memset(batch, 0, sizeof *batch);
}

static int dwp_grow_batch(DwpBatch *batch)
{
    if (batch->count >= DWP_MAX_ENTRIES) {
        return 0;
    }

    u32 new_page_count = batch->page_count * 2u;
    DwpEntry *new_entries = (DwpEntry *)pages_alloc(new_page_count, 1);

    if (!new_entries) {
        return 0;
    }

    memcpy(new_entries, batch->entries, (usize)batch->count * sizeof(DwpEntry));
    pages_free(batch->entries, batch->page_count);
    batch->entries = new_entries;
    batch->page_count = new_page_count;
    batch->capacity = dwp_capacity(new_page_count);
    return 1;
}

u64 BeginDeferWindowPos(u64 *a)
{
    GuiProc *gui_process = gp_get();
    i32 requested_count = (i32)a[0];

    if (!gui_process || requested_count < 0 || requested_count > DWP_MAX_ENTRIES) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u32 slot = 0;
    if (!dwp_find_free_slot(gui_process, &slot)) {
        static TableFullLogState s_dwp_full_log;
        log_table_full("DeferWindowPos", MAX_DWP_BATCHES, &s_dwp_full_log);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    usize min_bytes = (usize)(requested_count > 0 ? requested_count : 1) * sizeof(DwpEntry);
    u32 page_count = (u32)((min_bytes + PAGE_SIZE - 1u) / PAGE_SIZE);
    DwpEntry *entries = (DwpEntry *)pages_alloc(page_count, 1);

    if (!entries) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    gui_process->dwp_batches[slot].used = 1;
    gui_process->dwp_batches[slot].count = 0;
    gui_process->dwp_batches[slot].page_count = page_count;
    gui_process->dwp_batches[slot].capacity = dwp_capacity(page_count);
    gui_process->dwp_batches[slot].entries = entries;
    return H_DWP0 + GUI_HANDLE_STEP * (u64)slot;
}

u64 DeferWindowPos(u64 *a)
{
    GuiProc *gui_process = gp_cur();
    DwpBatch *batch = dwp_find(gui_process, a[0]);

    if (!batch) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!win_live(a[1])) {
        dwp_release_batch(batch);
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    if (batch->count >= batch->capacity && !dwp_grow_batch(batch)) {
        dwp_release_batch(batch);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    DwpEntry *entry = &batch->entries[batch->count++];
    entry->hwnd = a[1];
    entry->insert_after = a[2];
    entry->x = A32(3);
    entry->y = A32(4);
    entry->width = A32(5);
    entry->height = A32(6);
    entry->flags = (u32)a[7];
    return a[0];
}

u64 EndDeferWindowPos(u64 *a)
{
    GuiProc *gui_process = gp_cur();
    DwpBatch *batch = dwp_find(gui_process, a[0]);

    if (!batch) {
        return fail(ERROR_INVALID_HANDLE);
    }

    /* Keep entries attached to the slot while SetWindowPos callbacks run so
       process exit (dwp_cleanup) still frees the pages if a callback exits. */
    batch->committing = 1;
    DwpEntry *entries = batch->entries;
    u32 count = batch->count;
    u64 all_ok = 1;

    for (u32 i = 0; i < count; i++) {
        if (!win_live(entries[i].hwnd)) {
            all_ok = 0;
            continue;
        }

        u64 swp_args[7] = {
            entries[i].hwnd,        entries[i].insert_after,    (u64)(i64)entries[i].x,
            (u64)(i64)entries[i].y, (u64)(i64)entries[i].width, (u64)(i64)entries[i].height,
            (u64)entries[i].flags};

        if (!SetWindowPos(swp_args)) {
            all_ok = 0;
        }
    }

    dwp_release_batch(batch);
    return all_ok;
}

void accel_cleanup(GuiProc *gui_process)
{
    if (!gui_process) {
        return;
    }

    for (u32 slot = 0; slot < MAX_ACCEL_TABLES; slot++) {
        if (gui_process->accel_tables[slot].used && gui_process->accel_tables[slot].entries) {
            pages_free(gui_process->accel_tables[slot].entries,
                       gui_process->accel_tables[slot].page_count);
            memset(&gui_process->accel_tables[slot], 0, sizeof gui_process->accel_tables[slot]);
        }
    }
}

void dwp_cleanup(GuiProc *gui_process)
{
    if (!gui_process) {
        return;
    }

    for (u32 slot = 0; slot < MAX_DWP_BATCHES; slot++) {
        if (gui_process->dwp_batches[slot].used) {
            dwp_release_batch(&gui_process->dwp_batches[slot]);
        }
    }
}

u64 SetActiveWindow(u64 *a)
{
    u64 old = focus_hwnd(1);

    if (!a[0]) {
        return old;
    }

    Win *w = win_live(a[0]);
    if (!w) {
        return 0;
    }

    Win *root = win_root(w);
    if (root && root->wm) {
        wm_focus(root->wm);
    }

    return old;
}

u64 SetThreadDpiAwarenessContext(u64 *a) { return a[0] ? a[0] : 1; }

u64 SystemParametersInfoForDpi(u64 *a) { return SystemParametersInfoW(a); }

u64 NotifyWinEvent(u64 *a)
{
    (void)a;
    return 0;
}

u64 SetWinEventHook(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 UnhookWinEvent(u64 *a)
{
    (void)a;
    return 0;
}

u64 CreateIconFromResource(u64 *a)
{
    (void)a;
    return H_ICON;
}

u64 CreateIconFromResourceEx(u64 *a)
{
    (void)a;
    return H_ICON;
}

u64 LoadBitmapA(u64 *a)
{
    (void)a;
    return 0;
}

u64 LoadBitmapW(u64 *a)
{
    (void)a;
    return 0;
}

u64 LoadCursorFromFileA(u64 *a)
{
    (void)a;
    return H_CURSOR;
}

u64 LoadCursorFromFileW(u64 *a)
{
    (void)a;
    return H_CURSOR;
}

u64 GetLastInputInfo(u64 *a)
{
    if (!uok(a[0], sizeof(WinLastInputInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 *p = (u32 *)a[0];
    p[0] = (u32)sizeof(WinLastInputInfo);
    p[1] = (u32)(time_us() / 1000);
    return 1;
}

u64 GetMessagePos(u64 *a)
{
    (void)a;
    i32 mx = 0, my = 0;
    wm_cursor_pos(&mx, &my);
    return (u64)(((u32)(u16)my << 16) | (u16)mx);
}

u64 ScrollWindowEx(u64 *a)
{
    Win *w = win_mine(a[0]);
    if (!w) {
        return 0;
    }

    i32 dx = A32(1), dy = A32(2);
    Rect cr = win_client(w);

    Rect r = cr, clip = cr;
    if (a[3] && !get_rect(a[3], &r)) {
        return fail(ERROR_NOACCESS);
    }

    if (a[4] && !get_rect(a[4], &clip)) {
        return fail(ERROR_NOACCESS);
    }

    r = rect_and(r, cr);
    clip = rect_and(clip, cr);

    Rect src = rect_and(r, clip);
    if ((dx || dy) && !rect_empty(src)) {
        i32 ox = 0, oy = 0;
        Rect wclip;

        Win *root = win_in_root(w, &ox, &oy, &wclip);
        if (root && root->wm) {
            Surface s = wm_client(root->wm);
            Rect sclip = rect_and(rect_move(clip, ox, oy), wclip);
            Rect ssrc = rect_move(src, ox, oy);
            gfx_blit(&s, &sclip, ssrc.x0 + dx, ssrc.y0 + dy, &s, ssrc);
            wm_damage(root->wm, sclip);
        }
    }

    Rect upd = src;

    if ((dx || dy) && !rect_empty(src)) {
        Rect moved = rect_and(rect_move(src, dx, dy), clip);
        if (!rect_empty(moved) && dx == 0) {
            upd = dy > 0 ? rect(src.x0, src.y0, src.x1, moved.y0)
                         : rect(src.x0, moved.y1, src.x1, src.y1);
        } else if (!rect_empty(moved) && dy == 0) {
            upd = dx > 0 ? rect(src.x0, src.y0, moved.x0, src.y1)
                         : rect(moved.x1, src.y0, src.x1, src.y1);
        }
    }

    if (!rect_empty(upd)) {
        invalidate(w, upd, 1);
    }

    if (a[6]) {
        put_rect(a[6], upd);
    }

    if (a[5]) {
        Obj *o = obj_get(a[5], GOBJ_RGN);
        if (o) {
            rgn_set_rect(o, upd);
        }
    }

    return SIMPLEREGION;
}

u64 ScrollWindow(u64 *a)
{
    Win *window = win_mine(a[0]);
    if (!window) {
        return 0;
    }

    if ((a[3] && !uok(a[3], sizeof(WinRect), 0)) || (a[4] && !uok(a[4], sizeof(WinRect), 0))) {
        return fail(ERROR_NOACCESS);
    }

    i32 delta_x = A32(1);
    i32 delta_y = A32(2);

    if (!a[3] && (delta_x || delta_y)) {
        for (int i = 0; i < MAX_GUI_WIN; i++) {
            Win *child = &g_wins[i];
            if (child->used && child->is_child && child->parent == a[0]) {
                child->child_rc = rect_move(child->child_rc, delta_x, delta_y);
            }
        }
    }

    u64 scroll_args[8] = {a[0], a[1], a[2], a[3], a[4], 0, 0, SW_INVALIDATE | SW_ERASE};
    return ScrollWindowEx(scroll_args) != 0 ? 1 : 0;
}

static u64 vk_key_scan(u32 ch)
{
    if (ch >= 'a' && ch <= 'z') {
        return (u64)(ch - 32);
    }

    if (ch >= 'A' && ch <= 'Z') {
        return (u64)(0x100u | ch);
    }

    if (ch >= '0' && ch <= '9') {
        return (u64)ch;
    }

    switch (ch) {
    case ' ': return VK_SPACE;
    case '\r': return VK_RETURN;
    case '\t': return VK_TAB;
    case '\b': return VK_BACK;
    case 0x1B: return VK_ESCAPE;
    case ';': return VK_OEM_1;
    case ':': return 0x100 | VK_OEM_1;
    case '=': return VK_OEM_PLUS;
    case '+': return 0x100 | VK_OEM_PLUS;
    case ',': return VK_OEM_COMMA;
    case '<': return 0x100 | VK_OEM_COMMA;
    case '-': return VK_OEM_MINUS;
    case '_': return 0x100 | VK_OEM_MINUS;
    case '.': return VK_OEM_PERIOD;
    case '>': return 0x100 | VK_OEM_PERIOD;
    case '/': return VK_OEM_2;
    case '?': return 0x100 | VK_OEM_2;
    case '`': return VK_OEM_3;
    case '~': return 0x100 | VK_OEM_3;
    case '[': return VK_OEM_4;
    case '{': return 0x100 | VK_OEM_4;
    case '\\': return VK_OEM_5;
    case '|': return 0x100 | VK_OEM_5;
    case ']': return VK_OEM_6;
    case '}': return 0x100 | VK_OEM_6;
    case '\'': return VK_OEM_7;
    case '"': return 0x100 | VK_OEM_7;
    case ')': return 0x130;
    case '!': return 0x131;
    case '@': return 0x132;
    case '#': return 0x133;
    case '$': return 0x134;
    case '%': return 0x135;
    case '^': return 0x136;
    case '&': return 0x137;
    case '*': return 0x138;
    case '(': return 0x139;
    }
    return (u64)(i64)-1;
}

u64 VkKeyScanA(u64 *a) { return vk_key_scan((u8)a[0]); }

u64 VkKeyScanW(u64 *a) { return vk_key_scan((u16)a[0]); }

/* --- icons, menus, text --- */

u64 ExitWindowsEx(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

/* MsgWaitForMultipleObjects(nCount, pHandles, fWaitAll, dwMilliseconds, dwWakeMask). */
u64 MsgWaitForMultipleObjects(u64 *a)
{
    u64 ex[5] = {a[0], a[1], a[3], a[4], a[2] ? 1u : 0u};
    return MsgWaitForMultipleObjectsEx(ex);
}

static int is_char_alpha(u32 c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= 0xC0u && c <= 0xFFu && c != 0xD7u && c != 0xF7u);
}

static int is_char_alnum(u32 c) { return is_char_alpha(c) || (c >= '0' && c <= '9'); }

u64 IsCharAlphaA(u64 *a) { return is_char_alpha((u8)a[0]) ? 1 : 0; }

u64 IsCharAlphaW(u64 *a) { return is_char_alpha((u16)a[0]) ? 1 : 0; }

u64 IsCharAlphaNumericA(u64 *a) { return is_char_alnum((u8)a[0]) ? 1 : 0; }

u64 IsCharAlphaNumericW(u64 *a) { return is_char_alnum((u16)a[0]) ? 1 : 0; }

u64 FlashWindow(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetLastActivePopup(u64 *a) { return a[0]; }

u64 GetComboBoxInfo(u64 *a)
{
    (void)a;
    return 0;
}

u64 LoadMenuA(u64 *a)
{
    (void)a;
    return 0;
}

u64 LoadMenuW(u64 *a)
{
    (void)a;
    return 0;
}

u64 DeleteMenu(u64 *a)
{
    (void)a;
    return 1;
} /* WinRAR */

u64 GetMenuItemID(u64 *a)
{
    (void)a;
    return (u64)(u32)-1;
}

u64 GetMenuState(u64 *a)
{
    (void)a;
    return (u64)(u32)-1;
}

u64 InsertMenuItemW(u64 *a)
{
    (void)a;
    return 1;
} /* WinRAR */

u64 SetProcessDefaultLayout(u64 *a)
{
    (void)a;
    return 1;
} /* WinRAR */

u64 WaitForInputIdle(u64 *a)
{
    (void)a;
    return 0;
} /* WinRAR */

u64 keybd_event(u64 *a)
{
    (void)a;
    return 0;
}

/* --- more of user32 --- */

u64 GetMessageTime(u64 *a)
{
    (void)a;
    return (u32)(time_us() / 1000ull);
}

u64 InSendMessage(u64 *a)
{
    (void)a;
    return 0;
}

u64 InSendMessageEx(u64 *a)
{
    (void)a;
    return 0;
}

u64 ReplyMessage(u64 *a)
{
    (void)a;
    return 0;
}

u64 SendNotifyMessageW(u64 *a) { return SendMessageW(a); }

u64 WindowFromDC(u64 *a)
{
    DC *dc = dc_get(a[0]);
    if (!dc) {
        return 0;
    }

    if (dc->kind == DC_NULL) {
        return HWND_DESKTOP_WIN;
    }

    Win *w = dc_win(dc);
    return w ? hwnd_of(w) : 0;
}

u64 EnumThreadWindows(u64 *a) /* (dwThreadId, lpfn, lParam) */
{
    u64 ew[2] = {a[1], a[2]};
    return EnumWindows(ew);
}

u64 EnumDisplayDevicesA(u64 *a) /* DISPLAY_DEVICEA = 424 bytes */
{
    u32 idx = (u32)a[1];
    if (idx != 0 || !uok(a[2], sizeof(WinDisplayDeviceA), 1)) {
        return 0;
    }

    u8 *d = (u8 *)a[2];

    u32 cb = *(const u32 *)d;
    if (cb < (u32)sizeof(WinDisplayDeviceA)) {
        return 0;
    }

    memset(d + WIN_OFF(WinDisplayDeviceA, device_name), 0,
           sizeof(WinDisplayDeviceA) - WIN_OFF(WinDisplayDeviceA, device_name));
    kstrlcpy((char *)(d + WIN_OFF(WinDisplayDeviceA, device_name)), "\\\\.\\DISPLAY1", 32);
    kstrlcpy((char *)(d + WIN_OFF(WinDisplayDeviceA, device_string)), "PetraOS GOP Display", 128);
    *(u32 *)(d + WIN_OFF(WinDisplayDeviceA, state_flags)) =
        DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_PRIMARY_DEVICE;
    return 1;
}

u64 EnumDisplaySettingsA(u64 *a) /* DEVMODEA = 156 bytes */
{
    u32 mode = (u32)a[1];
    const GpuDisplayOps *disp = gpudev_display();
    u32 hz = disp->hz();

    if (mode != ENUM_CURRENT_SETTINGS && mode != ENUM_REGISTRY_SETTINGS) {
        u32 rates[16];

        int nr = disp->get_rates(rates, 16);
        if (nr <= 0 || mode >= (u32)nr) {
            return 0;
        }

        hz = rates[mode];
    }

    if (!uok(a[2], sizeof(WinDevModeA), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u8 dm[sizeof(WinDevModeA)];
    memset(dm, 0, sizeof dm);
    *(u16 *)(dm + WIN_OFF(WinDevModeA, size)) = (u16)sizeof(WinDevModeA); /* dmSize */
    *(u32 *)(dm + 40) = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    *(u32 *)(dm + 104) = 32;           /* dmBitsPerPel */
    *(u32 *)(dm + 108) = (u32)g_scr_w; /* dmPelsWidth */
    *(u32 *)(dm + 112) = (u32)g_scr_h; /* dmPelsHeight */
    *(u32 *)(dm + 120) = hz;           /* dmDisplayFrequency */
    memcpy((void *)a[2], dm, sizeof dm);
    return 1;
}

/* DwmGetCompositionTimingInfo(hwnd, pTimingInfo): packed DWM_TIMING_INFO = 292 bytes */
u64 DwmGetCompositionTimingInfo(u64 *a)
{
    u64 p = a[1];
    if (!p || !uok(p, 4, 0)) {
        return E_INVALIDARG;
    }

    u32 cb = *(const u32 *)p;
    if (cb < (u32)sizeof(WinDwmTimingInfo) || !uok(p, sizeof(WinDwmTimingInfo), 1)) {
        return E_INVALIDARG;
    }

    u32 hz = gpudev_display()->hz();
    if (!hz) {
        hz = 60u;
    }

    u64 period = (1000000ull + (u64)hz / 2ull) / (u64)hz; /* QPC freq = 1 MHz */
    u64 qpc = win32_qpc_now();
    u64 cref = period ? (qpc / period) : 0ull;
    u64 vblank = cref * period; /* most recent vblank <= QPC(): never yields negative latency */
    u8 ti[sizeof(WinDwmTimingInfo)];
    memset(ti, 0, sizeof ti);
    *(u32 *)(ti + 0) = (u32)sizeof(WinDwmTimingInfo); /* cbSize */
    *(u32 *)(ti + 4) = hz;                            /* rateRefresh.uiNumerator */
    *(u32 *)(ti + 8) = 1u;                            /* rateRefresh.uiDenominator */
    memcpy(ti + 12, &period, 8);                      /* qpcRefreshPeriod (packed, unaligned u64) */
    *(u32 *)(ti + 20) = hz;                           /* rateCompose.uiNumerator */
    *(u32 *)(ti + 24) = 1u;                           /* rateCompose.uiDenominator */
    memcpy(ti + 28, &vblank, 8);                      /* qpcVBlank */
    memcpy(ti + 36, &cref, 8);                        /* cRefresh */
    *(u32 *)(ti + 44) = (u32)cref;                    /* cDXRefresh */
    memcpy(ti + 48, &vblank, 8);                      /* qpcCompose */
    memcpy(ti + 56, &cref, 8);                        /* cFrame */
    *(u32 *)(ti + 64) = (u32)cref;                    /* cDXPresent */
    memcpy(ti + 68, &cref, 8);                        /* cRefreshFrame */
    memcpy((void *)p, ti, sizeof ti);
    return S_OK;
}

u64 GetGUIThreadInfo(u64 *a) /* (idThread, GUITHREADINFO * = 72 B on x64) */
{
    if (!a[1] || !uok(a[1], sizeof(WinGuiThreadInfo), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 cb = *(const u32 *)a[1];
    if (cb < (u32)sizeof(WinGuiThreadInfo)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u8 gti[sizeof(WinGuiThreadInfo)];
    memset(gti, 0, sizeof gti);
    *(u32 *)(gti + 0) = (u32)sizeof(WinGuiThreadInfo);
    u64 fg = GetForegroundWindow(a);
    *(u64 *)(gti + 8) = fg;  /* hwndActive */
    *(u64 *)(gti + 16) = fg; /* hwndFocus */
    memcpy((void *)a[1], gti, sizeof gti);
    return 1;
}

u64 GetKeyboardLayoutNameW(u64 *a)
{
    if (!a[0] || !uok(a[0], KL_NAMELENGTH * 2, 1)) {
        return fail(ERROR_NOACCESS);
    }

    static const u16 us[KL_NAMELENGTH] = {'0', '0', '0', '0', '0', '4', '0', '9', 0};
    memcpy((void *)a[0], us, sizeof us);
    return 1;
}

u64 GetKeyboardLayoutNameA(u64 *a)
{
    if (!a[0] || !uok(a[0], KL_NAMELENGTH, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[0], "00000409", KL_NAMELENGTH);
    return 1;
}

u64 CopyIcon(u64 *a) { return a[0] ? a[0] : fail(ERROR_INVALID_PARAMETER); }

u64 SetKeyboardState(u64 *a)
{
    if (!a[0] || !uok(a[0], 256, 0)) {
        return fail(ERROR_NOACCESS);
    }

    return ks_set((const u8 *)a[0]) ? 1 : fail(ERROR_NOT_ENOUGH_MEMORY);
}

u64 ActivateKeyboardLayout(u64 *a)
{
    (void)a;
    return 0x04090409ull;
}

u64 LoadKeyboardLayoutA(u64 *a)
{
    (void)a;
    return 0x04090409ull;
}

u64 UnloadKeyboardLayout(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetClassLongA(u64 *a) { return GetClassLongPtrA(a); }
u64 GetClassLongW(u64 *a) { return GetClassLongPtrW(a); }
u64 SetClassLongA(u64 *a) { return SetClassLongPtrA(a); }
u64 SetClassLongW(u64 *a) { return SetClassLongPtrW(a); }

u64 GetWindowInfo(u64 *a)
{
    extern u64 GetWindowRect(u64 *), GetClientRect(u64 *), ClientToScreen(u64 *);

    Win *w = win_get(a[0]);
    if (!w || !a[1] || !uok(a[1], sizeof(WinWindowInfo), 1)) {
        return 0;
    }

    u8 *p = (u8 *)a[1];
    memset(p, 0, sizeof(WinWindowInfo));
    *(u32 *)(p + 0) = (u32)sizeof(WinWindowInfo);
    u64 ra[2] = {a[0], a[1] + WIN_OFF(WinWindowInfo, rc_window)};
    GetWindowRect(ra);
    ra[1] = a[1] + WIN_OFF(WinWindowInfo, rc_client);
    GetClientRect(ra);
    ClientToScreen(ra);
    ra[1] = a[1] + WIN_OFF(WinWindowInfo, rc_client) + 8;
    ClientToScreen(ra);
    *(u32 *)(p + 36) = w->style;
    *(u32 *)(p + 40) = w->exstyle;
    *(u32 *)(p + 44) = WS_ACTIVECAPTION;
    return 1;
}

u64 GetWindowRgn(u64 *a)
{
    (void)a;
    return 0;
} /* ERROR: no custom window rgn */

u64 GetWindowRgnBox(u64 *a)
{
    (void)a;
    return 0;
}

u64 AnimateWindow(u64 *a)
{
    (void)a;
    return 0;
}

u64 SetSysColors(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 DdeInitializeW(u64 *a)
{
    (void)a;
    return DMLERR_NOTPROCESSED;
}

/* DdeInitialize fails, so there is nothing to release. */
u64 DdeUninitialize(u64 *a)
{
    (void)a;
    return 0;
}

u64 DdeCreateStringHandleA(u64 *a)
{
    (void)a;
    return 0;
}

u64 DdeFreeStringHandle(u64 *a)
{
    (void)a;
    return 0;
}

u64 DdeCmpStringHandles(u64 *a)
{
    (void)a;
    return 0;
}

u64 DdeNameService(u64 *a)
{
    (void)a;
    return 0;
}

u64 DdeQueryStringW(u64 *a)
{
    (void)a;
    return 0;
}

u64 DdeCreateDataHandle(u64 *a)
{
    (void)a;
    return 0;
}

u64 DdeAccessData(u64 *a)
{
    (void)a;
    return 0;
}

u64 DdeUnaccessData(u64 *a)
{
    (void)a;
    return 0;
}

/* ------------------------------------------- scancodes & raw input */

/* US-QWERTY VK <-> PS/2 Set-1 scancode mapping (0xE0xx = extended key). */
static const struct {
    u8 vk;
    u16 sc;
} s_vk_sc[] = {
    {VK_BACK, 0x000E},      {VK_TAB, 0x000F},       {VK_RETURN, 0x001C},     {VK_SHIFT, 0x002A},
    {VK_LSHIFT, 0x002A},    {VK_RSHIFT, 0x0036},    {VK_CONTROL, 0x001D},    {VK_LCONTROL, 0x001D},
    {VK_RCONTROL, 0xE01D},  {VK_MENU, 0x0038},      {VK_LMENU, 0x0038},      {VK_RMENU, 0xE038},
    {VK_CAPITAL, 0x003A},   {VK_ESCAPE, 0x0001},    {VK_SPACE, 0x0039},      {VK_PRIOR, 0xE049},
    {VK_NEXT, 0xE051},      {VK_END, 0xE04F},       {VK_HOME, 0xE047},       {VK_LEFT, 0xE04B},
    {VK_UP, 0xE048},        {VK_RIGHT, 0xE04D},     {VK_DOWN, 0xE050},       {VK_SNAPSHOT, 0xE037},
    {VK_INSERT, 0xE052},    {VK_DELETE, 0xE053},    {'0', 0x000B},           {'1', 0x0002},
    {'2', 0x0003},          {'3', 0x0004},          {'4', 0x0005},           {'5', 0x0006},
    {'6', 0x0007},          {'7', 0x0008},          {'8', 0x0009},           {'9', 0x000A},
    {'A', 0x001E},          {'B', 0x0030},          {'C', 0x002E},           {'D', 0x0020},
    {'E', 0x0012},          {'F', 0x0021},          {'G', 0x0022},           {'H', 0x0023},
    {'I', 0x0017},          {'J', 0x0024},          {'K', 0x0025},           {'L', 0x0026},
    {'M', 0x0032},          {'N', 0x0031},          {'O', 0x0018},           {'P', 0x0019},
    {'Q', 0x0010},          {'R', 0x0013},          {'S', 0x001F},           {'T', 0x0014},
    {'U', 0x0016},          {'V', 0x002F},          {'W', 0x0011},           {'X', 0x002D},
    {'Y', 0x0015},          {'Z', 0x002C},          {VK_LWIN, 0xE05B},       {VK_RWIN, 0xE05C},
    {VK_APPS, 0xE05D},      {VK_NUMPAD0, 0x0052},   {VK_NUMPAD1, 0x004F},    {VK_NUMPAD2, 0x0050},
    {VK_NUMPAD3, 0x0051},   {VK_NUMPAD4, 0x004B},   {VK_NUMPAD5, 0x004C},    {VK_NUMPAD6, 0x004D},
    {VK_NUMPAD7, 0x0047},   {VK_NUMPAD8, 0x0048},   {VK_NUMPAD9, 0x0049},    {VK_MULTIPLY, 0x0037},
    {VK_ADD, 0x004E},       {VK_SUBTRACT, 0x004A},  {VK_DECIMAL, 0x0053},    {VK_DIVIDE, 0xE035},
    {VK_F1, 0x003B},        {VK_F2, 0x003C},        {VK_F3, 0x003D},         {VK_F4, 0x003E},
    {VK_F5, 0x003F},        {VK_F6, 0x0040},        {VK_F7, 0x0041},         {VK_F8, 0x0042},
    {VK_F9, 0x0043},        {VK_F10, 0x0044},       {VK_F11, 0x0057},        {VK_F12, 0x0058},
    {VK_NUMLOCK, 0x0045},   {VK_SCROLL, 0x0046},    {VK_OEM_1, 0x0027},      {VK_OEM_PLUS, 0x000D},
    {VK_OEM_COMMA, 0x0033}, {VK_OEM_MINUS, 0x000C}, {VK_OEM_PERIOD, 0x0034}, {VK_OEM_2, 0x0035},
    {VK_OEM_3, 0x0029},     {VK_OEM_4, 0x001A},     {VK_OEM_5, 0x002B},      {VK_OEM_6, 0x001B},
    {VK_OEM_7, 0x0028},
};

u32 win_vk_to_scancode(u32 vk)
{
    for (usize i = 0; i < sizeof s_vk_sc / sizeof s_vk_sc[0]; i++) {
        if (s_vk_sc[i].vk == vk) {
            return s_vk_sc[i].sc;
        }
    }
    return 0;
}

static u32 scancode_to_vk(u32 sc, int ex)
{
    if (!ex) {
        if (sc == 0x002A || sc == 0x0036) {
            return VK_SHIFT;
        }

        if (sc == 0x001D || sc == 0xE01D) {
            return VK_CONTROL;
        }

        if (sc == 0x0038 || sc == 0xE038) {
            return VK_MENU;
        }

        sc &= 0xFFu;
    } else {
        if (sc == 0x002A) {
            return VK_LSHIFT;
        }

        if (sc == 0x0036) {
            return VK_RSHIFT;
        }

        if (sc == 0x001D) {
            return VK_LCONTROL;
        }

        if (sc == 0xE01D) {
            return VK_RCONTROL;
        }

        if (sc == 0x0038) {
            return VK_LMENU;
        }

        if (sc == 0xE038) {
            return VK_RMENU;
        }
    }

    for (usize i = 0; i < sizeof s_vk_sc / sizeof s_vk_sc[0]; i++) {
        if (s_vk_sc[i].sc == sc) {
            return s_vk_sc[i].vk;
        }
    }
    return 0;
}

static u64 map_virtual_key(u32 code, u32 map_type)
{
    switch (map_type) {
    case MAPVK_VK_TO_VSC: return win_vk_to_scancode(code) & 0xFFu;
    case MAPVK_VSC_TO_VK: return scancode_to_vk(code, 0);
    case MAPVK_VK_TO_CHAR: { /* unshifted uppercase ASCII */
        char ch = vk_to_ascii_us(code, 0);
        if (ch >= 'a' && ch <= 'z') {
            ch -= 32;
        }

        return (u8)ch;
    }
    case MAPVK_VSC_TO_VK_EX: return scancode_to_vk(code, 1);
    case MAPVK_VK_TO_VSC_EX: return win_vk_to_scancode(code);
    }
    return 0;
}

u64 MapVirtualKeyA(u64 *a) { return map_virtual_key((u32)a[0], (u32)a[1]); }
u64 MapVirtualKeyW(u64 *a) { return map_virtual_key((u32)a[0], (u32)a[1]); }
u64 MapVirtualKeyExA(u64 *a) { return map_virtual_key((u32)a[0], (u32)a[1]); }
u64 MapVirtualKeyExW(u64 *a) { return map_virtual_key((u32)a[0], (u32)a[1]); }

u64 RegisterRawInputDevices(u64 *a) /* (pRawInputDevices, uiNumDevices, cbSize) */
{
    GuiProc *gp = gp_get();

    u32 n = (u32)a[1], cb = (u32)a[2];
    if (!gp || !a[0] || cb < (u32)sizeof(WinRawInputDevice) || !uok(a[0], (u64)n * cb, 0)) {
        return 0;
    }

    for (u32 i = 0; i < n; i++) {
        const u8 *d = (const u8 *)a[0] + (u64)i * cb;
        u16 page = *(const u16 *)(d + 0), usage = *(const u16 *)(d + 2);
        u32 flags = *(const u32 *)(d + 4);
        u64 target = *(const u64 *)(d + 8);

        if (page == HID_USAGE_PAGE_GENERIC && usage == HID_USAGE_GENERIC_MOUSE) {
            if (flags & RIDEV_REMOVE) {
                gp->raw_mouse_en = 0;
                gp->raw_mouse_hwnd = 0;
            } else {
                gp->raw_mouse_en = 1;
                gp->raw_mouse_hwnd = target;
            }
        }
    }
    return 1;
}

u64 GetRawInputData(u64 *a) /* (hRawInput, uiCommand, pData, pcbSize, cbSizeHeader) */
{
    GuiProc *gp = gp_cur();
    u64 h = a[0];
    u32 cmd = (u32)a[1];

    if (!gp || !uok(a[3], 4, 1) || h <= 0x70000ull) {
        return 0xFFFFFFFFu;
    }

    u32 seq = (u32)(h - 0x70000ull);

    const RawEv *re = &gp->raw[seq % MAX_RAW];
    if (re->seq != seq) {
        return 0xFFFFFFFFu;
    }

    u32 need = (cmd == RID_HEADER) ? (u32)sizeof(WinRawInputHeader) : (u32)sizeof(WinRawInput);

    if (!a[2]) {
        *(u32 *)a[3] = need;
        return 0;
    }

    u32 cap = *(const u32 *)a[3];
    if (cap < need) {
        *(u32 *)a[3] = need;
        return 0xFFFFFFFFu;
    }

    if (!uok(a[2], need, 1)) {
        return 0xFFFFFFFFu;
    }

    u8 buf[sizeof(WinRawInput)];
    memset(buf, 0, sizeof buf);
    *(u32 *)(buf + 0) = 0;                        /* RIM_TYPEMOUSE */
    *(u32 *)(buf + 4) = (u32)sizeof(WinRawInput); /* dwSize */
    *(u64 *)(buf + 8) = 1;                        /* hDevice */

    if (need >= (u32)sizeof(WinRawInput)) {
        *(u16 *)(buf + 24) = 0;             /* MOUSE_MOVE_RELATIVE */
        *(u16 *)(buf + 28) = re->btn_flags; /* usButtonFlags */
        *(u16 *)(buf + 30) = re->btn_data;  /* usButtonData */
        *(i32 *)(buf + 36) = re->dx;        /* lLastX */
        *(i32 *)(buf + 40) = re->dy;        /* lLastY */

        if (gp->raw_unread_seq == seq) {
            gp->raw_unread_seq = 0;
        }
    }

    memcpy((void *)a[2], buf, need);
    *(u32 *)a[3] = need;
    return need;
}

u64 GetRawInputDeviceList(u64 *a) /* (pRawInputDeviceList, puiNumDevices, cbSize) */
{
    u32 cb = (u32)a[2];
    if (cb < (u32)sizeof(WinRawInputDeviceList) || !a[1] || !uok(a[1], 4, 1)) {
        return 0xFFFFFFFFu;
    }

    if (!a[0]) {
        *(u32 *)a[1] = 2;
        return 0;
    }

    u32 cap = *(const u32 *)a[1];
    if (cap < 2) {
        *(u32 *)a[1] = 2;
        w32_set_err(ERROR_INSUFFICIENT_BUFFER);
        return 0xFFFFFFFFu;
    }

    if (!uok(a[0], 2ull * cb, 1)) {
        return 0xFFFFFFFFu;
    }

    u8 *p = (u8 *)a[0];
    memset(p, 0, 2ull * cb);
    *(u64 *)(p + 0) = 1;      /* mouse hDevice */
    *(u32 *)(p + 8) = 0;      /* RIM_TYPEMOUSE */
    *(u64 *)(p + cb + 0) = 2; /* keyboard hDevice */
    *(u32 *)(p + cb + 8) = RIM_TYPEKEYBOARD;
    *(u32 *)a[1] = 2;
    return 2;
}

u64 GetRawInputDeviceInfoW(u64 *a) /* (hDevice, uiCommand, pData, pcbSize) */
{
    u64 hdev = a[0];
    u32 cmd = (u32)a[1];

    if ((hdev != 1 && hdev != 2) || !a[3] || !uok(a[3], 4, 1)) {
        return 0xFFFFFFFFu;
    }

    if (cmd == RIDI_DEVICENAME) {
        const char *name = (hdev == 1)
                               ? "\\\\?\\ROOT#MOUSE#0000#{378de44c-56ef-11d1-bc8c-00a0c91405dd}"
                               : "\\\\?\\ROOT#KEYBOARD#0000#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}";
        u32 chars = (u32)kstrlen(name) + 1;

        if (!a[2]) {
            *(u32 *)a[3] = chars;
            return 0;
        }

        u32 cap = *(const u32 *)a[3];
        if (cap < chars) {
            *(u32 *)a[3] = chars;
            return 0xFFFFFFFFu;
        }

        if (!uok(a[2], (u64)chars * 2, 1)) {
            return 0xFFFFFFFFu;
        }

        u16 *out = (u16 *)a[2];
        for (u32 i = 0; i < chars; i++) {
            out[i] = (u8)name[i];
        }
        *(u32 *)a[3] = chars;
        return chars;
    }

    if (cmd == RIDI_DEVICEINFO) {
        if (!a[2]) {
            *(u32 *)a[3] = (u32)sizeof(WinRidDeviceInfo);
            return 0;
        }

        u32 cap = *(const u32 *)a[3];
        if (cap < (u32)sizeof(WinRidDeviceInfo)) {
            *(u32 *)a[3] = (u32)sizeof(WinRidDeviceInfo);
            return 0xFFFFFFFFu;
        }

        if (!uok(a[2], sizeof(WinRidDeviceInfo), 1)) {
            return 0xFFFFFFFFu;
        }

        u8 info[sizeof(WinRidDeviceInfo)];
        memset(info, 0, sizeof info);
        *(u32 *)(info + 0) = (u32)sizeof(WinRidDeviceInfo); /* cbSize */

        if (hdev == 1) {
            *(u32 *)(info + 4) = 0;    /* RIM_TYPEMOUSE */
            *(u32 *)(info + 8) = 1;    /* dwId */
            *(u32 *)(info + 12) = 3;   /* dwNumberOfButtons */
            *(u32 *)(info + 16) = 200; /* dwSampleRate */
        } else {
            *(u32 *)(info + 4) = RIM_TYPEKEYBOARD;
            *(u32 *)(info + 8) = 4;    /* dwType (enhanced 101/102) */
            *(u32 *)(info + 16) = 1;   /* dwKeyboardMode (set 1) */
            *(u32 *)(info + 20) = 12;  /* dwNumberOfFunctionKeys */
            *(u32 *)(info + 24) = 3;   /* dwNumberOfIndicators */
            *(u32 *)(info + 28) = 104; /* dwNumberOfKeysTotal */
        }

        memcpy((void *)a[2], info, sizeof(WinRidDeviceInfo));
        *(u32 *)a[3] = (u32)sizeof(WinRidDeviceInfo);
        return sizeof(WinRidDeviceInfo);
    }

    if (cmd == RIDI_PREPARSEDDATA) {
        *(u32 *)a[3] = 0;
        return 0;
    }

    return 0xFFFFFFFFu;
}

/* ------------------------------------------- Kernel-Native Computer Use */

int g_agent_ui_enabled;

typedef struct UiJsonBuf {
    char *buf;
    usize len;
    usize cap;
} UiJsonBuf;

static void ujb_ch(UiJsonBuf *j, char c)
{
    if (j->buf && j->len + 1 < j->cap) {
        j->buf[j->len] = c;
    }

    j->len++;
}

static void ujb_raw(UiJsonBuf *j, const char *s)
{
    while (*s) {
        ujb_ch(j, *s++);
    }
}

static void ujb_str(UiJsonBuf *j, const char *s)
{
    ujb_ch(j, '"');

    if (s) {
        for (; *s; s++) {
            unsigned char c = (unsigned char)*s;
            if (c == '"') {
                ujb_ch(j, '\\');
                ujb_ch(j, '"');
            } else if (c == '\\') {
                ujb_ch(j, '\\');
                ujb_ch(j, '\\');
            } else if (c == '\n') {
                ujb_ch(j, '\\');
                ujb_ch(j, 'n');
            } else if (c == '\r') {
                ujb_ch(j, '\\');
                ujb_ch(j, 'r');
            } else if (c == '\t') {
                ujb_ch(j, '\\');
                ujb_ch(j, 't');
            } else if (c < 0x20) {
                char hb[8];
                ksnprintf(hb, sizeof hb, "\\u%04x", (unsigned)c);
                ujb_raw(j, hb);
            } else {
                ujb_ch(j, (char)c);
            }
        }
    }

    ujb_ch(j, '"');
}

static void ujb_i32(UiJsonBuf *j, i32 v)
{
    char nb[24];
    ksnprintf(nb, sizeof nb, "%d", v);
    ujb_raw(j, nb);
}

static void ujb_u64_hex(UiJsonBuf *j, u64 v)
{
    char nb[24];
    ksnprintf(nb, sizeof nb, "\"0x%llX\"", v);
    ujb_raw(j, nb);
}

static void ujb_rect(UiJsonBuf *j, Rect r)
{
    ujb_ch(j, '[');
    ujb_i32(j, r.x0);
    ujb_ch(j, ',');
    ujb_i32(j, r.y0);
    ujb_ch(j, ',');
    ujb_i32(j, r.x1);
    ujb_ch(j, ',');
    ujb_i32(j, r.y1);
    ujb_ch(j, ']');
}

static const char *ctrl_type_name(int c)
{
    switch (c) {
    case CTRL_STATIC: return "STATIC";
    case CTRL_BUTTON: return "BUTTON";
    case CTRL_EDIT: return "EDIT";
    case CTRL_LISTBOX: return "LISTBOX";
    case CTRL_SCROLLBAR: return "SCROLLBAR";
    case CTRL_DIALOG: return "DIALOG";
    default: return "WINDOW";
    }
}

static int ui_win_is_privileged(const Win *w)
{
    if (!w) {
        return 1;
    }

    if (!w->owner || w->owner->trust_caps != 0) {
        return 1;
    }

    const Win *root = w->is_child ? win_root((Win *)w) : w;
    if (root && root->wm && (root->wm->flags & WF_SYSTEM_PANEL)) {
        return 1;
    }

    return 0;
}

static int ui_caller_may_cross_proc(void)
{
    if (!g_proc) {
        return 1; /* kernel shell */
    }

    /* The chat (Petra AI) asks the user for each action itself, in a window that no program can
       click, because a program with a trust capability gets no synthetic input. */
    if (proc_has_trust_cap(g_proc, TRUST_CAP_AGENT) && !g_proc->tx_id) {
        return 1;
    }

    return g_agent_ui_enabled || g_proc->ui_agent_ok || dev_allow_hw();
}

enum UiInputKind {
    UI_IN_MOVE = 1,
    UI_IN_LDOWN = 2,
    UI_IN_LUP = 3,
    UI_IN_CLICK = 4,
    UI_IN_RCLICK = 5,
    UI_IN_KEYDOWN = 6,
    UI_IN_KEYUP = 7,
    UI_IN_CHAR = 8,
    UI_IN_TERM_TEXT = 9,
    UI_IN_HW_KEYDOWN = 10,
    UI_IN_HW_KEYUP = 11,
    UI_IN_CLOSE = 12,
    UI_IN_DBLCLICK = 13,
};

#define UI_TREE_TERMINALS 1u
#define UI_TREE_HIDDEN    2u

enum {
    UI_ITEM_TEXT = 't',
    UI_ITEM_EDIT = 'e',
    UI_ITEM_BUTTON = 'b',
};

/* Dialogs that the kernel draws for a program have no Win: their handle is made of the serial. */
#define UI_DIALOG_BASE 0xD1A00000u
#define UI_DIALOG_MASK 0xFFFFFu

static u64 ui_dialog_hwnd(u32 serial) { return (u64)UI_DIALOG_BASE + (serial & UI_DIALOG_MASK); }

static int ui_is_dialog_hwnd(u64 h)
{
    return h >= UI_DIALOG_BASE && h <= UI_DIALOG_BASE + UI_DIALOG_MASK;
}

static Window *ui_dialog_at(int i, u32 *serial, UiItemFn item, void *ctx)
{
    return i < UI_MSGBOXES ? gui_msgbox_ui(i, serial, item, ctx)
                           : gui_filedlg_ui(i - UI_MSGBOXES, serial, item, ctx);
}

static Window *ui_dialog_get(u64 h)
{
    u32 serial;
    for (int i = 0; i < UI_MSGBOXES + UI_FILEDLGS; i++) {
        Window *w = ui_dialog_at(i, &serial, NULL, NULL);
        if (w && h == ui_dialog_hwnd(serial)) {
            return w;
        }
    }
    return NULL;
}

typedef struct UiDlgCtx {
    UiJsonBuf *j;
    Rect cr;
    int texts, n;
} UiDlgCtx;

static void ui_dialog_item(void *ctx, char kind, const char *s, i32 n, Rect r)
{
    UiDlgCtx *c = ctx;
    char buf[160];

    int is_text = (kind == UI_ITEM_TEXT);
    if (c->texts ? !is_text : is_text) {
        return;
    }

    if (c->n++) {
        ujb_ch(c->j, ',');
    }

    if (n > (i32)sizeof buf - 1) {
        n = (i32)sizeof buf - 1;
    }

    memcpy(buf, s, (usize)n);
    buf[n] = 0;

    if (!c->texts) {
        ujb_raw(c->j, "{\"hwnd\":\"0x0\",\"type\":");
        ujb_str(c->j, kind == UI_ITEM_EDIT ? "EDIT" : "BUTTON");
        ujb_ch(c->j, ',');
    } else {
        ujb_ch(c->j, '{');
    }

    ujb_raw(c->j, "\"text\":");
    ujb_str(c->j, buf);
    ujb_raw(c->j, ",\"screen\":");
    ujb_rect(c->j, rect_move(r, c->cr.x0, c->cr.y0));
    ujb_ch(c->j, '}');
}

static int ui_dialog_allowed(const Window *w)
{
    if (!w->owner || w->owner->trust_caps != 0) {
        return 0; /* a question of the system itself */
    }

    return w->owner == g_proc || ui_caller_may_cross_proc();
}

static int ui_dialog_send_click(u64 h, i32 x, i32 y)
{
    static const struct {
        int type;
        u32 buttons;
    } steps[3] = {
        {WE_MOUSE_MOVE, 0},
        {WE_MOUSE_DOWN, 1},
        {WE_MOUSE_UP, 0},
    };
    for (int i = 0; i < 3; i++) {
        Window *w = ui_dialog_get(h);
        if (!w) {
            return 0; /* the previous event closed the dialog */
        }

        WmEvent e;
        memset(&e, 0, sizeof e);
        e.type = steps[i].type;
        e.x = x;
        e.y = y;
        e.buttons = steps[i].buttons;
        e.injected = 1;
        w->handler(w, &e);
    }
    return 1;
}

/* Input for such a dialog, as the window manager would send it. */
static u64 ui_dialog_input(u64 h, u32 kind, i64 p1, i64 p2)
{
    static u8 mods;
    WmEvent e;

    Window *w = ui_dialog_get(h);
    if (!w) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    if (!ui_dialog_allowed(w) || (g_proc && g_proc->tx_id && w->owner != g_proc)) {
        return fail(ERROR_ACCESS_DENIED);
    }

    memset(&e, 0, sizeof e);
    e.injected = 1;

    if (kind == UI_IN_CLICK || kind == UI_IN_DBLCLICK) {
        if (ui_dialog_send_click(h, (i32)p1, (i32)p2) && kind == UI_IN_DBLCLICK) {
            ui_dialog_send_click(h, (i32)p1, (i32)p2);
        }
    } else if (kind == UI_IN_KEYDOWN || kind == UI_IN_HW_KEYDOWN) {
        if (p1 == VK_SHIFT) {
            mods |= MOD_SHIFT;
        } else if (p1 == VK_CONTROL) {
            mods |= MOD_CTRL;
        } else {
            e.type = WE_KEY;
            e.down = 1;
            e.vk = (u8)p1;
            e.ch = (u8)p2;
            e.mods = kind == UI_IN_HW_KEYDOWN ? mods : 0;
            w->handler(w, &e);
        }
    } else if (kind == UI_IN_HW_KEYUP) {
        if (p1 == VK_SHIFT) {
            mods &= (u8)~MOD_SHIFT;
        }

        if (p1 == VK_CONTROL) {
            mods &= (u8)~MOD_CTRL;
        }
    } else if (kind == UI_IN_CHAR) {
        e.type = WE_KEY;
        e.down = 1;
        e.ch = (u8)p1;

        if (p1 >= 32 && p1 < 127) {
            w->handler(w, &e);
        }
    } else if (kind == UI_IN_CLOSE) {
        e.type = WE_CLOSE;
        w->handler(w, &e);
    }

    w32_set_err(0);
    return 1;
}

static usize ui_tree_serialize(u32 flags, char *dst, usize cap)
{
    UiJsonBuf jb = {dst, 0, cap};
    int allow_cross = ui_caller_may_cross_proc();
    int incl_hidden = (flags & UI_TREE_HIDDEN) != 0;
    Window *foc = wm_focused();

    ujb_raw(&jb, "{\"screen\":{\"w\":");
    ujb_i32(&jb, g_scr_w);
    ujb_raw(&jb, ",\"h\":");
    ujb_i32(&jb, g_scr_h);
    ujb_raw(&jb, "},\"windows\":[");

    int nwin = 0;
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        Win *w = &g_wins[i];
        if (!w->used || w->destroying || w->is_child || w->msg_only) {
            continue;
        }

        if (!incl_hidden && (!w->wm || !w->wm->visible)) {
            continue;
        }

        if (g_proc && w->owner != g_proc) {
            if (!allow_cross || ui_win_is_privileged(w)) {
                continue;
            }
        }

        if (nwin++) {
            ujb_ch(&jb, ',');
        }

        Rect wr = w->wm ? w->wm->r : rect(0, 0, 0, 0);
        Rect cr = w->wm ? wm_client_rect(w->wm) : rect(0, 0, 0, 0);
        u64 wh = hwnd_of(w);

        ujb_raw(&jb, "{\"hwnd\":");
        ujb_u64_hex(&jb, wh);
        ujb_raw(&jb, ",\"pid\":");
        ujb_i32(&jb, w->owner ? (i32)w->owner->pid : 0);
        ujb_raw(&jb, ",\"title\":");
        ujb_str(&jb, w->wm ? w->wm->title : w->text);
        ujb_raw(&jb, ",\"class\":");
        ujb_str(&jb, w->class_name);
        ujb_raw(&jb, ",\"focused\":");
        ujb_raw(&jb, (w->wm && w->wm == foc) ? "true" : "false");

        if (w->owner && (w->owner->net_blocked || w->owner->pipe_private)) {
            ujb_raw(&jb, ",\"private\":true"); /* it has read protected content */
        }

        ujb_raw(&jb, ",\"rect\":");
        ujb_rect(&jb, wr);
        ujb_raw(&jb, ",\"client\":");
        ujb_rect(&jb, cr);
        ujb_raw(&jb, ",\"controls\":[");

        int nctrl = 0;
        for (int j = 0; j < MAX_GUI_WIN; j++) {
            Win *c = &g_wins[j];
            if (!c->used || c->destroying || !c->is_child || c->owner != w->owner) {
                continue;
            }

            if (win_root(c) != w) {
                continue;
            }

            if (!incl_hidden && !c->visible) {
                continue;
            }

            if (nctrl++) {
                ujb_ch(&jb, ',');
            }

            i32 sx = 0, sy = 0;
            win_screen_origin(c, &sx, &sy);
            i32 cw = c->child_rc.x1 - c->child_rc.x0;
            i32 ch = c->child_rc.y1 - c->child_rc.y0;
            const char *ctext = c->text;

            if (win_is_password_edit(c)) {
                ctext = "****";
            } else if (c->builtin_ctrl == CTRL_EDIT && c->ctrl_pages) {
                ctext = ((const EditState *)c->ctrl_pages)->buf;
            }

            ujb_raw(&jb, "{\"hwnd\":");
            ujb_u64_hex(&jb, hwnd_of(c));
            ujb_raw(&jb, ",\"id\":");
            ujb_i32(&jb, (i32)c->ctrl_id);
            ujb_raw(&jb, ",\"type\":");
            ujb_str(&jb, ctrl_type_name(c->builtin_ctrl));
            ujb_raw(&jb, ",\"class\":");
            ujb_str(&jb, c->class_name);
            ujb_raw(&jb, ",\"text\":");
            ujb_str(&jb, ctext);
            ujb_raw(&jb, ",\"enabled\":");
            ujb_raw(&jb, c->disabled ? "false" : "true");
            ujb_raw(&jb, ",\"rect\":");
            ujb_rect(&jb, c->child_rc);
            ujb_raw(&jb, ",\"screen\":");
            ujb_rect(&jb, rect_wh(sx, sy, cw, ch));
            ujb_ch(&jb, '}');
        }

        ujb_raw(&jb, "],\"texts\":[");
        int ntxt = 0;
        for (i32 k = 0; k < w->text_log.n; k++) {
            const GdiTextRun *tr = &w->text_log.run[k];

            if (ntxt++) {
                ujb_ch(&jb, ',');
            }

            ujb_raw(&jb, "{\"text\":");
            ujb_str(&jb, tr->text);
            ujb_raw(&jb, ",\"rect\":");
            ujb_rect(&jb, tr->r);
            ujb_raw(&jb, ",\"screen\":");
            ujb_rect(&jb, rect_move(tr->r, cr.x0, cr.y0));
            ujb_ch(&jb, '}');
        }
        ujb_raw(&jb, "]}");
    }
    for (int i = 0; i < UI_MSGBOXES + UI_FILEDLGS; i++) {
        u32 serial;

        Window *w = ui_dialog_at(i, &serial, NULL, NULL);
        if (!w || !w->visible || (g_proc && !ui_dialog_allowed(w))) {
            continue;
        }

        UiDlgCtx c = {&jb, wm_client_rect(w), 0, 0};

        if (nwin++) {
            ujb_ch(&jb, ',');
        }

        ujb_raw(&jb, "{\"hwnd\":");
        ujb_u64_hex(&jb, ui_dialog_hwnd(serial));
        ujb_raw(&jb, ",\"pid\":");
        ujb_i32(&jb, w->owner ? (i32)w->owner->pid : 0);
        ujb_raw(&jb, ",\"title\":");
        ujb_str(&jb, w->title);
        ujb_raw(&jb, ",\"class\":\"#32770\",\"focused\":");
        ujb_raw(&jb, w == foc ? "true" : "false");

        if (w->owner && (w->owner->net_blocked || w->owner->pipe_private)) {
            ujb_raw(&jb, ",\"private\":true");
        }

        ujb_raw(&jb, ",\"rect\":");
        ujb_rect(&jb, w->r);
        ujb_raw(&jb, ",\"client\":");
        ujb_rect(&jb, c.cr);
        ujb_raw(&jb, ",\"controls\":[");
        ui_dialog_at(i, &serial, ui_dialog_item, &c);
        ujb_raw(&jb, "],\"texts\":[");
        c.texts = 1;
        c.n = 0;
        ui_dialog_at(i, &serial, ui_dialog_item, &c);
        ujb_raw(&jb, "]}");
    }
    ujb_raw(&jb, "]");

    if ((flags & UI_TREE_TERMINALS) && allow_cross) {
        ujb_raw(&jb, ",\"terminals\":[");
        int nterm = 0;

        char *tbuf = pages_alloc(2, 0);
        if (tbuf) {
            for (int cid = 0; cid < MAX_CONSOLES; cid++) {
                if (!con_is_open(cid)) {
                    continue;
                }

                if (nterm++) {
                    ujb_ch(&jb, ',');
                }

                char ttitle[128];
                con_title_of(cid, ttitle, sizeof ttitle);
                con_read_text(cid, tbuf, 8192, 40);
                ujb_raw(&jb, "{\"id\":");
                ujb_i32(&jb, cid);
                ujb_raw(&jb, ",\"title\":");
                ujb_str(&jb, ttitle);
                ujb_raw(&jb, ",\"text\":");
                ujb_str(&jb, tbuf);
                ujb_ch(&jb, '}');
            }
            pages_free(tbuf, 2);
        }

        ujb_ch(&jb, ']');
    }

    ujb_ch(&jb, '}');

    if (jb.buf && jb.cap > 0) {
        jb.buf[jb.len < jb.cap ? jb.len : jb.cap - 1] = 0;
    }

    return jb.len;
}

/* PetraUiTreeQuery(u32 flags, char *out_buf, u32 cap) -> bytes needed/written */
u64 PetraUiTreeQuery(u64 *a)
{
    u32 flags = (u32)a[0];
    u64 ubuf = a[1];

    u32 cap = (u32)a[2];
    if (!ubuf || !cap) {
        return ui_tree_serialize(flags, NULL, 0);
    }

    if (cap > 262144u) {
        cap = 262144u;
    }

    if (!uok(ubuf, cap, 1)) {
        return fail(ERROR_NOACCESS);
    }

    usize pages = ((usize)cap + PAGE_SIZE - 1) / PAGE_SIZE;

    char *kbuf = pages_alloc(pages, 0);
    if (!kbuf) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    usize total = ui_tree_serialize(flags, kbuf, cap);
    usize copy = total < (usize)cap - 1 ? total : (usize)cap - 1;
    memcpy((void *)ubuf, kbuf, copy);
    ((char *)ubuf)[copy] = 0;
    pages_free(kbuf, pages);
    w32_set_err(0);
    return copy;
}

/* PetraUiSendInput(u64 hwnd, u32 kind, i64 p1, i64 p2) -> 1 on success, 0 on failure.
   Delivers targeted virtual input directly to a window/control without moving the
   physical cursor or stealing focus. Enforces strict UIPI (never targets trust_caps!=0
   or WF_SYSTEM_PANEL, never sets Q_LOCAL or in_hw_input). */
u64 PetraUiSendInput(u64 *a)
{
    u64 target_h = a[0];
    u32 kind = (u32)a[1];
    i64 p1 = (i64)a[2];
    i64 p2 = (i64)a[3];

    if (kind == UI_IN_TERM_TEXT) {
        /* Targeted terminal text input: requires explicit opt-in, never from a tx sandbox, and
         * marks injected. */
        int cid = (int)target_h;
        u32 len = (u32)p2;

        if (g_proc && g_proc->tx_id != 0) {
            return fail(ERROR_ACCESS_DENIED);
        }

        if (!g_agent_ui_enabled && !dev_allow_hw()) {
            return fail(ERROR_ACCESS_DENIED);
        }

        if (!con_is_open(cid) || len == 0 || len > 1024u || !uok((u64)p1, len, 0)) {
            return fail(ERROR_INVALID_PARAMETER);
        }

        dev_note_inject();
        const char *s = (const char *)(u64)p1;
        for (u32 i = 0; i < len; i++) {
            input_push(cid, s[i]);
        }
        w32_set_err(0);
        return 1;
    }

    if (ui_is_dialog_hwnd(target_h)) {
        return ui_dialog_input(target_h, kind, p1, p2);
    }

    Win *w = win_get(target_h);
    if (!w || !w->used || w->destroying) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    /* Strict UIPI: never allow synthetic automation against privileged/system windows,
       and never let a sandboxed tx process drive another process's window. */
    if (ui_win_is_privileged(w)) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (w->owner != g_proc && ((g_proc && g_proc->tx_id != 0) || !ui_caller_may_cross_proc())) {
        return fail(ERROR_ACCESS_DENIED);
    }

    GuiProc *tgp = (GuiProc *)w->owner->gui_state;
    if (!tgp) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    i32 x = (i32)p1, y = (i32)p2;
    Win *dst = w;

    if (((kind >= (u32)UI_IN_MOVE && kind <= (u32)UI_IN_RCLICK) || kind == UI_IN_DBLCLICK) &&
        !w->is_child) {
        /* Hit-test visible enabled child controls at client (x, y) */
        for (int i = MAX_GUI_WIN - 1; i >= 0; i--) {
            Win *c = &g_wins[i];
            if (!c->used || c->destroying || !c->is_child || !c->visible || c->disabled) {
                continue;
            }

            if (c->parent != target_h) {
                continue;
            }

            if (rect_has(c->child_rc, x, y)) {
                dst = c;
                x -= c->child_rc.x0;
                y -= c->child_rc.y0;
                break;
            }
        }
    }

    if (kind >= (u32)UI_IN_KEYDOWN && kind <= (u32)UI_IN_HW_KEYUP && !w->is_child &&
        tgp->focus_hwnd) { /* keys go where the keyboard would */
        Win *fw = win_get(tgp->focus_hwnd);
        if (fw && fw->used && !fw->destroying && fw->is_child && !fw->disabled &&
            win_root(fw) == w) {
            dst = fw;
        }
    }

    u64 dh = hwnd_of(dst);
    u64 lp = make_lp(x, y);
    switch (kind) {
    case UI_IN_MOVE: post_tid(tgp, dst->tid, dh, WM_MOUSEMOVE, 0, lp, 0, Q_MERGE); break;
    case UI_IN_LDOWN: post_tid(tgp, dst->tid, dh, WM_LBUTTONDOWN, MK_LBUTTON, lp, 0, Q_BACK); break;
    case UI_IN_LUP: post_tid(tgp, dst->tid, dh, WM_LBUTTONUP, 0, lp, 0, Q_BACK); break;
    case UI_IN_CLICK:
        post_tid(tgp, dst->tid, dh, WM_MOUSEMOVE, 0, lp, 0, Q_MERGE);
        post_tid(tgp, dst->tid, dh, WM_LBUTTONDOWN, MK_LBUTTON, lp, 0, Q_BACK);
        post_tid(tgp, dst->tid, dh, WM_LBUTTONUP, 0, lp, 0, Q_BACK);
        break;
    case UI_IN_DBLCLICK:
        post_tid(tgp, dst->tid, dh, WM_MOUSEMOVE, 0, lp, 0, Q_MERGE);
        post_tid(tgp, dst->tid, dh, WM_LBUTTONDOWN, MK_LBUTTON, lp, 0, Q_BACK);
        post_tid(tgp, dst->tid, dh, WM_LBUTTONUP, 0, lp, 0, Q_BACK);
        post_tid(tgp, dst->tid, dh,
                 (dst->cls_style & CS_DBLCLKS) || dst->builtin_ctrl == CTRL_LISTBOX
                     ? WM_LBUTTONDBLCLK
                     : WM_LBUTTONDOWN,
                 MK_LBUTTON, lp, 0, Q_BACK);
        post_tid(tgp, dst->tid, dh, WM_LBUTTONUP, 0, lp, 0, Q_BACK);
        break;
    case UI_IN_CLOSE: post_tid(tgp, dst->tid, dh, WM_CLOSE, 0, 0, 0, Q_BACK); break;
    case UI_IN_RCLICK:
        post_tid(tgp, dst->tid, dh, WM_MOUSEMOVE, 0, lp, 0, Q_MERGE);
        post_tid(tgp, dst->tid, dh, WM_RBUTTONDOWN, MK_RBUTTON, lp, 0, Q_BACK);
        post_tid(tgp, dst->tid, dh, WM_RBUTTONUP, 0, lp, 0, Q_BACK);
        break;
    case UI_IN_KEYDOWN:
        post_tid(tgp, dst->tid, dh, WM_KEYDOWN, (u64)(u8)p1, 1ull, (u8)p2, Q_BACK);
        break;
    case UI_IN_KEYUP:
        post_tid(tgp, dst->tid, dh, WM_KEYUP, (u64)(u8)p1, 0xC0000001ull, 0, Q_BACK);
        break;
    case UI_IN_HW_KEYDOWN: /* a key held down for a shortcut: GetKeyState of the target sees it */
        post_tid(tgp, dst->tid, dh, WM_KEYDOWN, (u64)(u8)p1, 1ull, (u8)p2, Q_BACK | Q_HW);
        break;
    case UI_IN_HW_KEYUP: /* and its release */
        post_tid(tgp, dst->tid, dh, WM_KEYUP, (u64)(u8)p1, 0xC0000001ull, 0, Q_BACK | Q_HW);
        break;
    case UI_IN_CHAR: post_tid(tgp, dst->tid, dh, WM_CHAR, (u64)(u32)p1, 1ull, 0, Q_BACK); break;
    default: return fail(ERROR_INVALID_PARAMETER);
    }
    w32_set_err(0);
    return 1;
}

void ui_agent_cmd(const char *arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) {
        arg++;
    }

    if (arg && kstrnicmp(arg, "ui", 2) == 0 && (arg[2] == 0 || arg[2] == ' ' || arg[2] == '\t')) {
        const char *sub = arg + 2;
        while (*sub == ' ' || *sub == '\t') {
            sub++;
        }

        if (kstricmp(sub, "on") == 0) {
            g_agent_ui_enabled = 1;
            kprintf(
                "agent: cross-process Computer Use UI automation ENABLED (UIPI still enforced)\n");
            return;
        }

        if (kstricmp(sub, "off") == 0) {
            g_agent_ui_enabled = 0;
            kprintf("agent: cross-process Computer Use UI automation DISABLED\n");
            return;
        }

        kprintf("agent: Computer Use UI automation is %s\n", g_agent_ui_enabled ? "ON" : "OFF");
        return;
    }

    kprintf("usage: agent ui [on|off|status]\n");
}

void ui_tree_dump_cmd(void)
{
    char *kbuf = pages_alloc(16, 0);
    if (!kbuf) {
        kprintf("uitree: out of memory\n");
        return;
    }

    ui_tree_serialize(UI_TREE_TERMINALS, kbuf, 16u * PAGE_SIZE);
    kprintf("%s\n", kbuf);
    pages_free(kbuf, 16);
}

u64 MapDialogRect(u64 *a) /* (hDlg, lpRect) */
{
    (void)a;

    if (!a[1] || !uok(a[1], sizeof(WinRect), 1)) {
        return 0;
    }

    WinRect *r = (WinRect *)a[1];
    r->left = (r->left * 8) / 4;
    r->right = (r->right * 8) / 4;
    r->top = (r->top * 16) / 8;
    r->bottom = (r->bottom * 16) / 8;
    return 1;
}

u64 GetNextDlgTabItem(u64 *a);
u64 TextOutW(u64 *a);

u64 GetNextDlgGroupItem(u64 *a) { return GetNextDlgTabItem(a); }

u64 CopyAcceleratorTableW(u64 *a)
{
    GuiProc *gui_process = gp_cur();
    AccelTable *table = accel_find(gui_process, a[0]);

    if (!table) {
        return 0;
    }

    if (!a[1]) {
        return table->count;
    }

    i32 max_entries = (i32)a[2];
    if (max_entries <= 0) {
        return 0;
    }

    u32 to_copy = table->count < (u32)max_entries ? table->count : (u32)max_entries;
    usize byte_size = (usize)to_copy * sizeof(WinAccel);

    if (!uok(a[1], (u64)byte_size, 1)) {
        return fail(ERROR_NOACCESS);
    }

    memcpy((void *)a[1], table->entries, byte_size);
    return to_copy;
}

u64 SetWindowContextHelpId(u64 *a)
{
    (void)a;
    return 1;
}

u64 SetMenuItemBitmaps(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetMenuCheckMarkDimensions(u64 *a)
{
    (void)a;
    return (13ull << 16) | 13ull;
}

u64 GrayStringW(u64 *a)
{
    (void)a;
    return 0;
}

u64 TabbedTextOutW(
    u64 *a) /* (hdc, x, y, lpString, chCount, nTabPositions, lpnTabStopPositions, nTabOrigin) */
{
    u64 ta[5] = {a[0], a[1], a[2], a[3], a[4]};
    TextOutW(ta);
    return 0;
}

u64 WinHelpW(u64 *a)
{
    (void)a;
    return 0;
}
