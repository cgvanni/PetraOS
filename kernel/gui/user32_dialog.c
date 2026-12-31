/* user32_dialog.c -- user32.dll: dialog boxes.
 *
 * Known gaps:
 *   - Dialog-template child items using app-registered window classes are
 *     instantiated directly without sending WM_NCCREATE or WM_CREATE.
 */
#include "gui32_int.h"

#define WS_TABSTOP 0x00010000u

/* ----------------------------------------------------- Dialog Manager */

u64 GetDialogBaseUnits(u64 *a)
{
    (void)a;
    return (u64)(u16)font_mono.advance | ((u64)(u16)font_mono.height << 16);
}

u64 GetDlgCtrlID(u64 *a)
{
    Win *w = win_get(a[0]);
    return w ? (u64)(i32)w->ctrl_id : 0;
}

u64 GetDlgItem(u64 *a)
{
    u64 hdlg = a[0];
    u32 id = (u32)a[1];

    if (!win_get(hdlg)) {
        return 0;
    }

    for (int i = 0; i < MAX_GUI_WIN; i++) {
        Win *c = &g_wins[i];
        if (c->used && c->is_child && c->parent == hdlg && (u32)c->ctrl_id == id) {
            return hwnd_of(c);
        }
    }
    return 0;
}

static u64 set_dlg_item_text(u64 *a, int wide)
{
    u64 gi[2] = {a[0], a[1]};

    u64 h = GetDlgItem(gi);
    if (!h) {
        return 0;
    }

    u64 st[2] = {h, a[2]};
    return set_window_text(st, wide);
}

u64 SetDlgItemTextA(u64 *a) { return set_dlg_item_text(a, 0); }

u64 SetDlgItemTextW(u64 *a) { return set_dlg_item_text(a, 1); }

static u64 get_dlg_item_text(u64 *a, int wide)
{
    u64 gi[2] = {a[0], a[1]};
    u64 h = GetDlgItem(gi);
    Win *w = h ? win_live(h) : NULL;
    return w ? win_get_text_buf(w, a[2], (i32)a[3], wide) : 0;
}

u64 GetDlgItemTextA(u64 *a) { return get_dlg_item_text(a, 0); }

u64 GetDlgItemTextW(u64 *a) { return get_dlg_item_text(a, 1); }

u64 SetDlgItemInt(u64 *a)
{
    u64 gi[2] = {a[0], a[1]};
    u64 h = GetDlgItem(gi);

    Win *w = h ? win_live(h) : NULL;
    if (!w) {
        return 0;
    }

    char buf[32];

    if ((u32)a[3]) {
        ksnprintf(buf, sizeof buf, "%d", (i32)a[2]);
    } else {
        ksnprintf(buf, sizeof buf, "%u", (u32)a[2]);
    }

    if (w->builtin_ctrl == CTRL_EDIT && w->ctrl_pages) {
        EditState *es = (EditState *)w->ctrl_pages;
        es->len = (u32)kstrlcpy(es->buf, buf, EDIT_CAP + 1);
        es->caret = es->sel_start = es->sel_end = es->len;
    } else {
        kstrlcpy(w->text, buf, sizeof w->text);

        if (w->wm) {
            wm_set_title(w->wm, buf);
        }
    }

    invalidate(w, win_client(w), 1);
    return 1;
}

u64 GetDlgItemInt(u64 *a)
{
    u64 gi[2] = {a[0], a[1]};
    u64 h = GetDlgItem(gi);
    Win *w = h ? win_live(h) : NULL;
    int ok = 0;
    i64 val = 0;

    if (w) {
        const char *s = (w->builtin_ctrl == CTRL_EDIT && w->ctrl_pages)
                            ? ((const EditState *)w->ctrl_pages)->buf
                            : w->text;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        int neg = 0, is_signed = (u32)a[3] != 0;

        if (is_signed && *s == '-') {
            neg = 1;
            s++;
        } else if (*s == '+') {
            s++;
        }

        if (*s >= '0' && *s <= '9') {
            ok = 1;
            while (*s >= '0' && *s <= '9') {
                val = val * 10 + (*s - '0');
                s++;
            }

            if (neg) {
                val = -val;
            }
        }
    }

    if (a[2] && uok(a[2], 4, 1)) {
        *(u32 *)a[2] = ok ? 1u : 0u;
    }

    return (u64)(u32)val;
}

u64 SendDlgItemMessageA(u64 *a)
{
    u64 gi[2] = {a[0], a[1]};

    u64 h = GetDlgItem(gi);
    if (!h) {
        return 0;
    }

    u64 sm[4] = {h, a[2], a[3], a[4]};
    return send_message(sm, 0);
}

u64 SendDlgItemMessageW(u64 *a)
{
    u64 gi[2] = {a[0], a[1]};

    u64 h = GetDlgItem(gi);
    if (!h) {
        return 0;
    }

    u64 sm[4] = {h, a[2], a[3], a[4]};
    return send_message(sm, 1);
}

u64 CheckDlgButton(u64 *a)
{
    u64 sm[5] = {a[0], a[1], BM_SETCHECK, a[2], 0};
    SendDlgItemMessageW(sm);
    return 1;
}

u64 IsDlgButtonChecked(u64 *a)
{
    u64 sm[5] = {a[0], a[1], BM_GETCHECK, 0, 0};
    return SendDlgItemMessageW(sm);
}

u64 GetNextDlgTabItem(u64 *a)
{
    u64 hdlg = a[0], hctl = a[1];
    int prev = (u32)a[2] != 0;
    u64 list[64];
    int n = 0, cur = -1;
    for (int i = 0; i < MAX_GUI_WIN && n < 64; i++) {
        Win *c = &g_wins[i];
        if (!c->used || !c->is_child || c->parent != hdlg) {
            continue;
        }

        if (!c->visible || c->disabled || !(c->style & WS_TABSTOP)) {
            continue;
        }

        u64 ch = hwnd_of(c);
        if (ch == hctl) {
            cur = n;
        }

        list[n++] = ch;
    }

    if (!n) {
        return 0;
    }

    if (cur < 0) {
        return list[0];
    }

    return prev ? list[(cur + n - 1) % n] : list[(cur + 1) % n];
}

u64 DefDlgProcA(u64 *a)
{
    Win *w = win_mine(a[0]);
    return w ? def_dlg_proc_impl(w, (u32)a[1], a[2], a[3], 0) : 0;
}

u64 DefDlgProcW(u64 *a)
{
    Win *w = win_mine(a[0]);
    return w ? def_dlg_proc_impl(w, (u32)a[1], a[2], a[3], 1) : 0;
}

static u64 is_dialog_msg(u64 *a, int wide)
{
    Win *dlg = win_mine(a[0]);
    if (!dlg || !uok(a[1], sizeof(WinMsg), 0)) {
        return 0;
    }

    u64 m[6];
    memcpy(m, (const void *)a[1], sizeof(WinMsg));

    Win *mw = win_get(m[0]);
    if (!mw || (mw != dlg && !win_is_descendant(mw, dlg))) {
        return 0;
    }

    u32 msg = (u32)m[1];
    if (msg == WM_KEYDOWN) {
        u32 vk = (u32)m[2];
        if (vk == VK_TAB) {
            u64 nt[3] = {a[0], GetFocus(a), g_keydown[VK_SHIFT] ? 1 : 0};

            u64 next = GetNextDlgTabItem(nt);
            if (next) {
                u64 sf[1] = {next};
                SetFocus(sf);
            }

            return 1;
        }

        if (vk == VK_ESCAPE) {
            win_call_proc(dlg, WM_COMMAND, IDCANCEL, 0, wide);
            return 1;
        }

        if (vk == VK_RETURN) { /* IDOK unless multiline EDIT */
            int multi_edit = mw && mw->builtin_ctrl == CTRL_EDIT && (mw->style & ES_MULTILINE);
            if (!multi_edit) {
                win_call_proc(dlg, WM_COMMAND, IDOK, 0, wide);
                return 1;
            }
        }
    }

    u64 tm[1] = {a[1]};
    TranslateMessage(tm);
    dispatch_message(tm, wide);
    return 1;
}

u64 IsDialogMessageA(u64 *a) { return is_dialog_msg(a, 0); }

u64 IsDialogMessageW(u64 *a) { return is_dialog_msg(a, 1); }

u64 EndDialog(u64 *a)
{
    Win *w = win_mine(a[0]);
    if (!w) {
        return 0;
    }

    w->dlg_ended = 1;
    w->dlg_result = (i64)a[1];

    if (w->owner && w->owner->gui_state) {
        sched_wake(w->owner->gui_state);
    }

    return 1;
}

/* Parse sz_Or_Ord field in DLGTEMPLATE: returns 1 on success, advances *pp. */
static int dlg_read_sz_or_ord(u64 *pp, char *out, usize cap, u16 *ord_out)
{
    u64 p = *pp;
    if (!uok(p, 2, 0)) {
        return 0;
    }

    u16 w0 = *(const u16 *)p;

    if (ord_out) {
        *ord_out = 0;
    }

    if (out && cap) {
        out[0] = 0;
    }

    if (w0 == 0) {
        *pp = p + 2;
        return 1;
    }

    if (w0 == 0xFFFFu) {
        if (!uok(p, 4, 0)) {
            return 0;
        }

        if (ord_out) {
            *ord_out = *(const u16 *)(p + 2);
        }

        *pp = p + 4;
        return 1;
    }

    usize n = 0;
    for (;;) {
        if (!uok(p, 2, 0)) {
            return 0;
        }

        u16 c = *(const u16 *)p;
        p += 2;

        if (!c) {
            break;
        }

        if (out && n + 1 < cap) {
            out[n++] = c < 0x100 ? (char)c : '?';
        }
    }

    if (out && cap) {
        out[n] = 0;
    }

    *pp = p;
    return 1;
}

static u64 dlg_create_from_template(u64 hinst, u64 tmpl, u64 hwnd_parent, u64 dlg_proc,
                                    u64 init_param, int force_show)
{
    if (!tmpl || !uok(tmpl, sizeof(WinDlgTemplate), 0)) {
        return 0;
    }

    u16 ver = *(const u16 *)tmpl, sig = *(const u16 *)(tmpl + 2);
    int is_ex = (ver == 1 && sig == 0xFFFFu);
    u32 style, exstyle, cdit;
    i16 dx, dy, dcx, dcy;
    u64 p;

    if (is_ex) {
        if (!uok(tmpl, 26, 0)) {
            return 0;
        }

        exstyle = *(const u32 *)(tmpl + 8);
        style = *(const u32 *)(tmpl + 12);
        cdit = *(const u16 *)(tmpl + 16);
        dx = *(const i16 *)(tmpl + 18);
        dy = *(const i16 *)(tmpl + 20);
        dcx = *(const i16 *)(tmpl + 22);
        dcy = *(const i16 *)(tmpl + 24);
        p = tmpl + 26;
    } else {
        style = *(const u32 *)(tmpl + 0);
        exstyle = *(const u32 *)(tmpl + 4);
        cdit = *(const u16 *)(tmpl + 8);
        dx = *(const i16 *)(tmpl + 10);
        dy = *(const i16 *)(tmpl + 12);
        dcx = *(const i16 *)(tmpl + 14);
        dcy = *(const i16 *)(tmpl + 16);
        p = tmpl + sizeof(WinDlgTemplate);
    }

    char cls_name[64], title[128], tmp[64];
    u16 cls_ord = 0;

    if (!dlg_read_sz_or_ord(&p, tmp, sizeof tmp, NULL)) {
        return 0; /* menu */
    }

    if (!dlg_read_sz_or_ord(&p, cls_name, sizeof cls_name, &cls_ord)) {
        return 0; /* class */
    }

    if (!dlg_read_sz_or_ord(&p, title, sizeof title, NULL)) {
        return 0; /* title */
    }

    if (style & 0x40u) { /* DS_SETFONT / DS_SHELLFONT */
        u64 skip = is_ex ? 6 : 2;
        if (!uok(p, skip, 0)) {
            return 0;
        }

        p += skip;

        if (!dlg_read_sz_or_ord(&p, tmp, sizeof tmp, NULL)) {
            return 0; /* typeface */
        }
    }

    i32 bx = font_mono.advance, by = font_mono.height;
    i32 px = dx ? (i32)dx * bx / 4 : -1;
    i32 py = dy ? (i32)dy * by / 8 : -1;
    i32 pw = (i32)dcx * bx / 4 + NC_LEFT + NC_RIGHT;
    i32 ph = (i32)dcy * by / 8 + NC_TOP + NC_BOTTOM;

    if (pw < 80) {
        pw = 80;
    }

    if (ph < 60) {
        ph = 60;
    }

    /* Create dialog window using built-in #32770 class (atom 0x8002). */
    u32 win_style = (style & ~WS_VISIBLE);

    if (!(style & WS_CHILD)) {
        win_style |= WS_CAPTION;
    }

    u64 ca[12] = {exstyle,      WC_DIALOG,    0,           win_style, (u64)(i64)px, (u64)(i64)py,
                  (u64)(i64)pw, (u64)(i64)ph, hwnd_parent, 0,         hinst,        0};
    u64 hdlg = create_window(ca, 1);

    Win *dlg = hdlg ? win_mine(hdlg) : NULL;
    if (!dlg) {
        return 0;
    }

    dlg->is_dlg = 1;
    dlg->dlg_proc = dlg_proc;
    dlg->bg = g_syscolor[COLOR_BTNFACE];

    {
        GuiProc *gp = gp_cur();
        if (gp && gp->cbt_hook_fn && (!gp->cbt_hook_tid || gp->cbt_hook_tid == g_thread->tid) &&
            !g_proc->is_wow64) {
            typedef struct CbtCreateWndBlock {
                u64 lpcs;
                u64 hwnd_insert_after;
                WinCreateStruct create_struct;
            } CbtCreateWndBlock;

            enum {
                CBT_HOOK_TEB_SCRATCH_OFF = 0x1E80,
                HCBT_CREATEWND_CODE = 3,
            };

            u64 cbt_va = proc_teb() + CBT_HOOK_TEB_SCRATCH_OFF;
            if (uok(cbt_va, sizeof(CbtCreateWndBlock), 1)) {
                CbtCreateWndBlock *cbt_block = (CbtCreateWndBlock *)cbt_va;
                memset(cbt_block, 0, sizeof *cbt_block);
                cbt_block->lpcs = (u64)&cbt_block->create_struct;
                cbt_block->create_struct.instance = hinst;
                cbt_block->create_struct.parent = hwnd_parent;
                cbt_block->create_struct.cy = ph;
                cbt_block->create_struct.cx = pw;
                cbt_block->create_struct.y = py;
                cbt_block->create_struct.x = px;
                cbt_block->create_struct.style = (i32)win_style;
                cbt_block->create_struct.class_name = WC_DIALOG;
                cbt_block->create_struct.ex_style = exstyle;
                u64 hook_fn = gp->cbt_hook_fn;
                u32 dlg_serial = dlg->serial;

                if (uok(hook_fn, 1, 0)) {
                    user_call(hook_fn, HCBT_CREATEWND_CODE, hdlg, cbt_va, 0);
                }

                if (!dlg->used || dlg->serial != dlg_serial) {
                    return 0;
                }
            }
        }
    }

    if (dlg->wm) {
        dlg->wm->bg = dlg->bg;
        wm_set_title(dlg->wm, title);
        Surface s = wm_client(dlg->wm);
        gfx_fill(&s, NULL, rect(0, 0, s.w, s.h), dlg->bg);
    }

    kstrlcpy(dlg->text, title, sizeof dlg->text);

    if (cdit > 64) {
        cdit = 64;
    }

    for (u32 i = 0; i < cdit; i++) {
        p = (p + 3ull) & ~3ull;
        u32 istyle, iex, iid;
        i16 ix, iy, icx, icy;

        if (is_ex) {
            if (!uok(p, 24, 0)) {
                break;
            }

            iex = *(const u32 *)(p + 4);
            istyle = *(const u32 *)(p + 8);
            ix = *(const i16 *)(p + 12);
            iy = *(const i16 *)(p + 14);
            icx = *(const i16 *)(p + 16);
            icy = *(const i16 *)(p + 18);
            iid = *(const u32 *)(p + 20);
            p += 24;
        } else {
            if (!uok(p, sizeof(WinDlgItemTemplate), 0)) {
                break;
            }

            istyle = *(const u32 *)(p + 0);
            iex = *(const u32 *)(p + 4);
            ix = *(const i16 *)(p + 8);
            iy = *(const i16 *)(p + 10);
            icx = *(const i16 *)(p + 12);
            icy = *(const i16 *)(p + 14);
            iid = *(const u16 *)(p + 16);
            p += sizeof(WinDlgItemTemplate);
        }

        char icls[64], ititle[128];

        u16 iord = 0;
        if (!dlg_read_sz_or_ord(&p, icls, sizeof icls, &iord)) {
            break;
        }

        if (!dlg_read_sz_or_ord(&p, ititle, sizeof ititle, NULL)) {
            break;
        }

        if (!uok(p, 2, 0)) {
            break;
        }

        u16 extra = *(const u16 *)p;
        p += 2 + extra;

        const char *cname = icls;

        if (iord == 0x0080) {
            cname = "BUTTON";
        } else if (iord == 0x0081) {
            cname = "EDIT";
        } else if (iord == 0x0082) {
            cname = "STATIC";
        } else if (iord == 0x0083) {
            cname = "LISTBOX";
        } else if (iord == 0x0084) {
            cname = "SCROLLBAR";
        } else if (iord == 0x0085) {
            cname = "COMBOBOX";
        }

        /* Allocate child control directly using resolved Class (app classes first). */
        GuiProc *gp = gp_cur();
        Class *ctrl_class = class_find_name(gp, cname);
        int class_known = (ctrl_class != NULL);

        if (!ctrl_class) {
            if (kstrnicmp(cname, "RichEdit", 8) == 0) {
                ctrl_class = builtin_class_find("EDIT", 0);
            } else {
                ctrl_class = builtin_class_find("STATIC", 0);
            }
        }

        if (!ctrl_class) {
            continue;
        }

        i32 ctrl_height = (i32)icy * by / 8;
        win_resolve_combo(cname, istyle, &ctrl_class, &ctrl_height);

        Win *cw = NULL;
        for (int k = 0; k < MAX_GUI_WIN && !cw; k++) {
            if (!g_wins[k].used) {
                cw = &g_wins[k];
            }
        }

        if (!cw) {
            continue;
        }

        memset(cw, 0, sizeof *cw);
        cw->used = 1;
        cw->is_child = 1;

        if (gp) {
            gp->child_cnt++;
        }

        cw->visible = 1;
        cw->disabled = (istyle & WS_DISABLED) != 0;
        cw->builtin_ctrl = ctrl_class->builtin_ctrl;
        cw->serial = ++g_serial;
        cw->tid = g_thread->tid;
        cw->owner = g_proc;
        cw->parent = hdlg;
        cw->ctrl_id = iid;
        cw->hinst = hinst;
        cw->wndproc = ctrl_class->wndproc;
        cw->style = istyle | WS_CHILD | WS_VISIBLE;
        cw->exstyle = iex;
        cw->has_bg = ctrl_class->has_bg;
        cw->bg = ctrl_class->bg;
        cw->background_brush = ctrl_class->hbr;
        cw->child_rc = rect_wh((i32)ix * bx / 4, (i32)iy * by / 8, (i32)icx * bx / 4, ctrl_height);
        kstrlcpy(cw->class_name, class_known ? cname : ctrl_class->name, sizeof cw->class_name);
        kstrlcpy(cw->text, ititle, sizeof cw->text);
        ctrl_init_state(cw, ititle);
        cw->invalid = win_client(cw);
    }

    u64 nt[3] = {hdlg, 0, 0};
    u64 first_ctl = GetNextDlgTabItem(nt);
    u32 ser = dlg->serial;
    u64 want_focus = win_call_proc(dlg, WM_INITDIALOG, first_ctl, init_param, 1);

    if (!dlg->used || dlg->serial != ser) {
        return 0;
    }

    if (want_focus && first_ctl) {
        u64 sf[1] = {first_ctl};
        SetFocus(sf);
    }

    if ((force_show || (style & WS_VISIBLE)) && dlg->wm) {
        wm_show(dlg->wm, 1);
        wm_focus(dlg->wm);
        invalidate(dlg, win_client(dlg), 1);
    } else if (dlg->is_child && (force_show || (style & WS_VISIBLE))) {
        dlg->visible = 1;

        Win *parent_win = win_mine(dlg->parent);
        if (parent_win) {
            invalidate(parent_win, dlg->child_rc, 1);
        }
    }

    return hdlg;
}

static u64 create_dlg_param(u64 *a, int wide, int force_show)
{
    u64 hinst = a[0], tmpl_id = a[1];
    u64 data_va = 0;
    u32 data_sz = 0;
    int is_name = tmpl_id >= 0x10000;
    char name[64] = "";

    if (is_name && w32_ucopy(tmpl_id, wide, name, sizeof name) < 0) {
        return 0;
    }

    if (!pe_find_rsrc(hinst, RT_DIALOG, is_name, name, (u32)tmpl_id, &data_va, &data_sz)) {
        return 0;
    }

    return dlg_create_from_template(hinst, data_va, a[2], a[3], a[4], force_show);
}

u64 CreateDialogParamA(u64 *a) { return create_dlg_param(a, 0, 0); }

u64 CreateDialogParamW(u64 *a) { return create_dlg_param(a, 1, 0); }

u64 CreateDialogIndirectParamA(u64 *a)
{
    return dlg_create_from_template(a[0], a[1], a[2], a[3], a[4], 0);
}

u64 CreateDialogIndirectParamW(u64 *a)
{
    return dlg_create_from_template(a[0], a[1], a[2], a[3], a[4], 0);
}

static u64 run_modal_dialog(u64 hdlg, int wide)
{
    Win *dlg = hdlg ? win_mine(hdlg) : NULL;

    GuiProc *gp = gp_cur();
    if (!dlg || !gp) {
        return (u64)(i64)-1;
    }

    u32 ser = dlg->serial;
    while (dlg->used && dlg->serial == ser && !dlg->dlg_ended) {
        Msg m;
        while (!msg_next(gp, 0, 0, 0, 1, &m)) {
            if (!dlg->used || dlg->serial != ser || dlg->dlg_ended) {
                break;
            }

            sched_block(gp, timer_wait(gp));
        }

        if (!dlg->used || dlg->serial != ser || dlg->dlg_ended) {
            break;
        }

        if (m.msg == WM_QUIT) {
            u64 pq[1] = {m.wp};
            PostQuitMessage(pq);
            break;
        }

        if (m.msg == WM_KEYDOWN || m.msg == WM_SYSKEYDOWN) {
            gp->key_hwnd = m.hwnd;
            gp->key_vk = (u8)m.wp;
            gp->key_ch = m.ch;
        }

        u64 msg_va = proc_teb() + TEB_SCRATCH_MSG;
        if (!uok(msg_va, sizeof(WinMsg), 1)) {
            break;
        }

        u64 *o = (u64 *)msg_va;
        o[0] = m.hwnd;
        o[1] = m.msg;
        o[2] = m.wp;
        o[3] = m.lp;
        o[4] = m.time | ((u64)(u32)m.x << 32);
        o[5] = (u32)m.y;
        u64 idm[2] = {hdlg, msg_va};

        if (!is_dialog_msg(idm, wide)) {
            u64 tm[1] = {msg_va};
            TranslateMessage(tm);
            dispatch_message(tm, wide);
        }
    }
    i64 res = (dlg->used && dlg->serial == ser) ? dlg->dlg_result : 0;

    if (dlg->used && dlg->serial == ser) {
        win_destroy(dlg);
    }

    return (u64)res;
}

u64 DialogBoxParamA(u64 *a) { return run_modal_dialog(create_dlg_param(a, 0, 1), 0); }

u64 DialogBoxParamW(u64 *a) { return run_modal_dialog(create_dlg_param(a, 1, 1), 1); }

u64 DialogBoxIndirectParamA(u64 *a)
{
    return run_modal_dialog(dlg_create_from_template(a[0], a[1], a[2], a[3], a[4], 1), 0);
}

u64 DialogBoxIndirectParamW(u64 *a)
{
    return run_modal_dialog(dlg_create_from_template(a[0], a[1], a[2], a[3], a[4], 1), 1);
}
