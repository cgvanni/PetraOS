/* user32_message.c -- user32.dll: message queue, key state, painting messages, timers, system
 * metrics.
 */
#include "gui32_int.h"

#define ERROR_NOT_ENOUGH_QUOTA 1816
#define WM_TIMER               0x113
#define WM_MBUTTONUP           0x208

/* ------------------------------------------------------ message queue */

/* RECK-8 / CAPGPU-7: per-thread message generation lives directly on Thread
   (no fixed global table to fill or evict). */
static Thread *wait_gen_thread(GuiProc *gp, u32 tid)
{
    if (!tid) {
        return NULL;
    }

    if (g_thread && g_thread->tid == tid) {
        return g_thread;
    }

    Process *p = gp ? gp->owner : g_proc;
    if (!p) {
        return NULL;
    }

    for (int i = 0; i < MAX_PROC_THREADS; i++) {
        Thread *t = p->threads[i];
        if (t && t->tid == tid) {
            return t;
        }
    }
    return NULL;
}

static void wait_gen_bump(GuiProc *gp, u32 tid)
{
    Thread *t = wait_gen_thread(gp, tid);
    if (t) {
        t->msg_gen++;
    }
}

static void wait_gen_mark_seen(Thread *t)
{
    if (t) {
        if (t->msg_gen == 0ull) {
            t->msg_gen = 1ull;
        }

        t->msg_seen_gen = t->msg_gen;
    }
}

void q_remove(GuiProc *gp, u32 i)
{
    if (i == 0) {
        gp->qhead = (gp->qhead + 1) % MAX_MSG;
        gp->qn--;
        return;
    }

    for (; i + 1 < gp->qn; i++) {
        *q_at(gp, i) = *q_at(gp, i + 1);
    }
    gp->qn--;
}

static void msg_set(Msg *m, u64 hwnd, u32 msg, u64 wp, u64 lp)
{
    memset(m, 0, sizeof *m);
    m->hwnd = hwnd;
    m->msg = msg;
    m->wp = wp;
    m->lp = lp;
    m->time = now_ms();
    wm_cursor_pos(&m->x, &m->y);
}

int post_tid(GuiProc *gp, u32 tid, u64 hwnd, u32 msg, u64 wp, u64 lp, u8 ch, int how)
{
    Msg *m = NULL;
    int hw = (how & Q_HW) != 0;
    int local_hw = (how & Q_LOCAL) != 0;
    how &= ~(Q_HW | Q_LOCAL);

    if (!gp) {
        return 0;
    }

    if (!tid && hwnd) {
        Win *w = win_get(hwnd);
        if (w) {
            tid = w->tid;
        }
    }

    if (!tid && g_thread) {
        tid = g_thread->tid;
    }

    if (how == Q_MERGE && gp->qn) {
        /* Scan back past interleaved WM_INPUT entries so WM_MOUSEMOVE still coalesces. */
        u32 lim = gp->qn < 4 ? gp->qn : 4;
        for (u32 k = 1; k <= lim; k++) {
            Msg *cand = q_at(gp, gp->qn - k);
            if (cand->hwnd == hwnd && cand->msg == msg && cand->tid == tid) {
                m = cand;
                break;
            }

            if (cand->msg != WM_INPUT) {
                break;
            }
        }
    }

    if (!m) {
        if (gp->qn == MAX_MSG) {
            /* Never drop key/button release or close messages while mouse moves sit in the queue.
             */
            if (msg == WM_KEYUP || msg == WM_SYSKEYUP || msg == WM_LBUTTONUP ||
                msg == WM_RBUTTONUP || msg == WM_MBUTTONUP || msg == WM_CLOSE || msg == WM_QUIT) {
                for (u32 i = 0; i < gp->qn; i++) {
                    u32 cm = q_at(gp, i)->msg;
                    if (cm == WM_MOUSEMOVE || cm == WM_INPUT) {
                        q_remove(gp, i);
                        break;
                    }
                }
            }

            if (gp->qn == MAX_MSG) {
                limit_full(gp->owner, LIM_MSGS, MAX_MSG);
                return 0;
            }
        }

        if (how == Q_FRONT) {
            gp->qhead = (gp->qhead + MAX_MSG - 1) % MAX_MSG;
        }

        m = q_at(gp, how == Q_FRONT ? 0 : gp->qn);
        gp->qn++;
        limit_used(gp->owner, LIM_MSGS, gp->qn, MAX_MSG);
    }

    msg_set(m, hwnd, msg, wp, lp);
    m->tid = tid;
    m->ch = ch;
    m->hw = (u8)hw;
    m->local_hw = (u8)local_hw;
    wait_gen_bump(gp, tid);
    gp_wake(gp);
    return 1;
}

/* ---------------------------------------------------------- key state */

/* GetKeyState and GetKeyboardState (ntdll.dll) read the calling thread's key
   state at TEB_KEY_STATE in its TEB, without a system call. As in Windows the
   state changes only when the thread takes keyboard or mouse-button input
   from its queue (msg_next), and it is set from the asynchronous state of the
   input page when a window of the thread is activated, so that a key released
   while another window had the focus does not stay held. gp->ks[] is the
   kernel's copy; the kernel writes the TEB and never reads it. */

/* A window of thread tid was activated. */
void ks_activate(GuiProc *gp, u32 tid)
{
    for (int i = 0; i < MAX_PROC_THREADS; i++) {
        if (gp->ks_tid[i] == tid) {
            wm_key_snapshot(gp->ks[i]);
            gp->ks_full[i] = 1;
        }
    }
}

/* The current thread's key state, created from the input page on its first
   use and copied to the TEB when it changed as a whole. NULL for a thread
   without a TEB slot. */
static u8 *ks_cur(GuiProc *gp)
{
    Thread *t = g_thread;

    int s = t->slot;
    if (!t->teb || s < 0 || s >= MAX_PROC_THREADS) {
        return NULL;
    }

    if (gp->ks_tid[s] != t->tid) {
        gp->ks_tid[s] = t->tid;
        wm_key_snapshot(gp->ks[s]);
        gp->ks_full[s] = 1;
    }

    if (gp->ks_full[s] && uok(t->teb + TEB_KEY_STATE, 256, 1)) {
        memcpy((void *)(t->teb + TEB_KEY_STATE), gp->ks[s], 256);
        gp->ks_full[s] = 0;
    }

    return gp->ks[s];
}

/* SetKeyboardState: replaces the current thread's key state. */
int ks_set(const u8 *state)
{
    GuiProc *gp = gp_get();

    u8 *ks = gp ? ks_cur(gp) : NULL;
    if (!ks) {
        return 0;
    }

    memcpy(ks, state, 256);
    gp->ks_full[g_thread->slot] = 1;
    return ks_cur(gp) != NULL;
}

int key_state_is_down(GuiProc *gui_process, u8 vk)
{
    u8 *key_state = gui_process ? ks_cur(gui_process) : NULL;

    if (key_state) {
        return (key_state[vk] & KEY_STATE_DOWN_MASK) != 0;
    }

    return g_keydown[vk] != 0;
}

/* The current thread took m from its queue: input from the keyboard or a
   mouse button sets the key's held bit; a press that finds it up flips the
   toggle bit. */
static void ks_take(GuiProc *gp, const Msg *m)
{
    u32 vk;
    int down;

    if (!m->hw) {
        return;
    }

    switch (m->msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        vk = (u8)m->wp;
        down = 1;
        break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        vk = (u8)m->wp;
        down = 0;
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        vk = VK_LBUTTON;
        down = 1;
        break;
    case WM_LBUTTONUP:
        vk = VK_LBUTTON;
        down = 0;
        break;
    case WM_RBUTTONDOWN:
        vk = VK_RBUTTON;
        down = 1;
        break;
    case WM_RBUTTONUP:
        vk = VK_RBUTTON;
        down = 0;
        break;
    case WM_MBUTTONDOWN:
        vk = VK_MBUTTON;
        down = 1;
        break;
    case WM_MBUTTONUP:
        vk = VK_MBUTTON;
        down = 0;
        break;
    default: return;
    }

    u8 *ks = ks_cur(gp);
    if (!ks) {
        return;
    }

    u8 b = ks[vk];
    b = down ? (u8)(((b & 0x80) ? b : b ^ 1) | 0x80) : (u8)(b & ~0x80);
    ks[vk] = b;

    u64 at = g_thread->teb + TEB_KEY_STATE + vk;
    if (uok(at, 1, 1)) {
        *(u8 *)at = b;
    }

    /* Mirror generic Shift/Ctrl/Alt into left/right specific VKs (VK_LSHIFT..VK_RMENU). */
    u32 lr = 0;

    if (vk == VK_SHIFT) {
        lr = VK_LSHIFT;
    } else if (vk == VK_CONTROL) {
        lr = (m->lp & ((u64)KF_EXTENDED << 16)) ? VK_RCONTROL : VK_LCONTROL;
    } else if (vk == VK_MENU) {
        lr = (m->lp & ((u64)KF_EXTENDED << 16)) ? VK_RMENU : VK_LMENU;
    }

    if (lr) {
        ks[lr] = b;

        u64 lat = g_thread->teb + TEB_KEY_STATE + lr;
        if (uok(lat, 1, 1)) {
            *(u8 *)lat = b;
        }
    }
}

/* ----------------------------------------------------------- messages */

static int msg_in_range(u32 msg, u32 lo, u32 hi)
{
    if (!lo && !hi) {
        return 1;
    }

    return msg >= lo && msg <= hi;
}

static int gp_take_quit(GuiProc *gp, u32 tid, int remove, u32 *code_out)
{
    if (!gp->quit_cnt) {
        return 0;
    }

    for (int i = 0; i < MAX_QUIT; i++) {
        if (gp->quits[i].used && gp->quits[i].tid == tid) {
            if (code_out) {
                *code_out = gp->quits[i].code;
            }

            if (remove) {
                gp->quits[i].used = 0;
                gp->quit_cnt--;
            }

            return 1;
        }
    }
    return 0;
}

/* The next message for the current thread, in the order Windows uses:
   queued messages, WM_QUIT, WM_PAINT, timers. Respects hwnd & min/max filter. */
int msg_next(GuiProc *gp, u64 filter, u32 lo, u32 hi, int remove, Msg *m)
{
    u32 tid = g_thread->tid;
    caret_tick(gp);
    mouse_track_poll_hover(gp);
    ks_cur(gp);
    for (u32 i = 0; i < gp->qn; i++) {
        Msg *q = q_at(gp, i);
        if (q->tid != tid) {
            continue;
        }

        if (filter && q->hwnd != filter && q->msg != WM_QUIT) {
            continue;
        }

        if (q->msg != WM_QUIT && !msg_in_range(q->msg, lo, hi)) {
            continue;
        }

        *m = *q;

        if (remove) {
            q_remove(gp, i);
            ks_take(gp, m);
        }

        return 1;
    }

    u32 qcode = 0;
    if (gp->quit_cnt && msg_in_range(WM_QUIT, lo, hi) && gp_take_quit(gp, tid, remove, &qcode)) {
        msg_set(m, 0, WM_QUIT, qcode, 0);
        m->tid = tid;
        return 1;
    }

    if (gp->any_dirty && msg_in_range(WM_PAINT, lo, hi)) {
        int any_other = 0;
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < MAX_GUI_WIN; i++) { /* top-level first, then child controls */
                Win *w = &g_wins[i];
                if (!w->used || w->owner != g_proc || w->msg_only || (w->is_child != pass)) {
                    continue;
                }

                if (!needs_paint(w)) {
                    continue;
                }

                if (w->tid != tid || (filter && hwnd_of(w) != filter)) {
                    any_other = 1;
                    continue;
                }

                msg_set(m, hwnd_of(w), WM_PAINT, 0, 0);
                m->tid = tid;
                return 1;
            }
        }

        if (!any_other && !filter) {
            gp->any_dirty = 0;
        }
    }

    if (gp->timer_cnt && msg_in_range(WM_TIMER, lo, hi)) {
        u64 now = time_us();
        for (int i = 0; i < MAX_TIMER; i++) {
            Timer *t = &gp->timers[i];
            if (!t->used || t->tid != tid || t->due > now || (filter && t->hwnd != filter)) {
                continue;
            }

            msg_set(m, t->hwnd, WM_TIMER, t->id, t->proc);
            m->tid = tid;

            if (remove) {
                t->due = now + t->period; /* a late timer does not fire twice */
            }

            return 1;
        }
    }

    return 0;
}

static u64 wait_min_us(u64 current_best_us, u64 candidate_us)
{
    if (candidate_us == 0u) {
        return current_best_us;
    }

    if (current_best_us == 0u || candidate_us < current_best_us) {
        return candidate_us;
    }

    return current_best_us;
}

u64 timer_wait(const GuiProc *gui_process) /* ticks until next timer/caret/hover wake, 0 = none */
{
    u64 best_us = 0u;

    if (gui_process->timer_cnt) {
        u64 now = time_us();
        u32 tid = g_thread->tid;

        for (int i = 0; i < MAX_TIMER; i++) {
            const Timer *timer = &gui_process->timers[i];

            if (!timer->used || timer->tid != tid) {
                continue;
            }

            u64 wait_us = timer->due > now ? timer->due - now : 1u;
            best_us = wait_min_us(best_us, wait_us);
        }
    }

    best_us = wait_min_us(best_us, caret_next_wait_us(gui_process));
    best_us = wait_min_us(best_us, mouse_track_next_wait_us(gui_process));

    if (!best_us) {
        return 0u;
    }

    u64 tick_us = 1000000ull / HZ;
    u64 ticks = (best_us + tick_us - 1u) / tick_us;
    return ticks ? ticks : 1u;
}

/* GetMessage(msg, hwnd, min, max) and PeekMessage(msg, hwnd, min, max, flags).
   MSG: hwnd 0, message 8, wParam 16, lParam 24, time 32, pt 36; 48 bytes. */
static u64 get_message(u64 *a, int wait)
{
    GuiProc *gp = gp_get();
    u64 pm = a[0], filter = a[1], *o = (u64 *)pm;
    u32 lo = (u32)a[2], hi = (u32)a[3];
    int remove = wait || ((u32)a[4] & 1); /* PM_REMOVE */
    Msg m;

    if (!gp || !uok(pm, sizeof(WinMsg), 1)) {
        w32_set_err(gp ? ERROR_NOACCESS : ERROR_NOT_ENOUGH_MEMORY);
        return wait ? (u32)-1 : 0;
    }

    int blocked = 0;
    for (;;) {
        if (gp_flush_pos(gp)) {
            blocked = 1;
        }

        if (msg_next(gp, filter, lo, hi, remove, &m)) {
            break;
        }

        if (!wait) {
            wait_gen_mark_seen(g_thread);
            return 0;
        }

        proc_check_kill();
        blocked = 1;
        sched_block(gp, timer_wait(gp));
        proc_check_kill();
    }
    wait_gen_mark_seen(g_thread);

    if (blocked && !uok(pm, sizeof(WinMsg), 1)) {
        w32_set_err(ERROR_NOACCESS);
        return (u32)-1;
    }

    if (m.local_hw && (m.msg == WM_LBUTTONDOWN || m.msg == WM_LBUTTONDBLCLK ||
                       m.msg == WM_KEYDOWN || m.msg == WM_SYSKEYDOWN)) {
        g_thread->last_hw_hwnd = m.hwnd;
        g_thread->last_hw_msg = m.msg;
        g_thread->last_hw_wp = m.wp;
        g_thread->last_hw_lp = m.lp;
        g_thread->last_hw_us = time_us();
    }

    if (m.msg == WM_KEYDOWN || m.msg == WM_SYSKEYDOWN) {
        gp->key_hwnd = m.hwnd;
        gp->key_vk = (u8)m.wp;
        gp->key_ch = m.ch;
    } else if (remove && m.msg == WM_INPUT && gp->raw_unread_seq &&
               m.lp == 0x70000ull + (u64)gp->raw_unread_seq) {
        gp->raw_unread_seq = 0;
    }

    o[0] = m.hwnd;
    o[1] = m.msg;
    o[2] = m.wp;
    o[3] = m.lp;
    o[4] = m.time | (u64)(u32)m.x << 32;
    o[5] = (u32)m.y;
    return wait ? m.msg != WM_QUIT : 1;
}

u64 GetMessageA(u64 *a) { return get_message(a, 1); }

u64 GetMessageW(u64 *a) { return get_message(a, 1); }

u64 PeekMessageA(u64 *a) { return get_message(a, 0); }

u64 PeekMessageW(u64 *a) { return get_message(a, 0); }

u64 WaitMessage(u64 *a)
{
    (void)a;
    GuiProc *gp = gp_get();
    Msg m;

    if (!gp) {
        w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }

    u32 tid = g_thread->tid;
    for (;;) {
        gp_flush_pos(gp);

        if (gp_take_quit(gp, tid, 0, NULL)) {
            return 1;
        }

        if (g_thread->msg_seen_gen == 0ull) {
            if (msg_next(gp, 0, 0, 0, 0, &m)) {
                return 1;
            }
        } else if (g_thread->msg_gen != g_thread->msg_seen_gen) {
            return 1;
        }

        u64 gen0 = g_thread->msg_gen;
        int had_dirty = gp->any_dirty;
        u64 tw = timer_wait(gp);
        proc_check_kill();
        int woken = sched_block(gp, tw);
        proc_check_kill();
        gp_flush_pos(gp);

        if (gp_take_quit(gp, tid, 0, NULL)) {
            return 1;
        }

        if (g_thread->msg_gen != g_thread->msg_seen_gen || g_thread->msg_gen != gen0) {
            return 1;
        }

        if (!woken && tw != 0ull) {
            return 1;
        }

        if (!had_dirty && gp->any_dirty) {
            return 1;
        }
    }
}

/* WM_KEYDOWN -> WM_CHAR. The character came with the key event and was noted
   when the message was handed out; WM_CHAR goes to the front of the queue so
   it follows its WM_KEYDOWN directly. */
u64 TranslateMessage(u64 *a)
{
    GuiProc *gp = gp_cur();
    const WinMsg *m = (const WinMsg *)a[0];

    if (!gp || !uok(a[0], sizeof(WinMsg), 0)) {
        return 0;
    }

    u32 msg = m->message;
    if (msg < WM_KEYDOWN || msg > WM_SYSKEYUP || (msg & 3) > 1) {
        return 0; /* not a key message */
    }

    if (!(msg & 1) && gp->key_ch && m->hwnd == gp->key_hwnd && (u8)m->wparam == gp->key_vk) {
        post_ex(gp, m->hwnd, msg + 2, gp->key_ch, m->lparam, 0, Q_FRONT); /* WM_CHAR / WM_SYSCHAR */
        gp->key_ch = 0;
    }

    return 1;
}

u64 dispatch_message(u64 *a, int wide)
{
    const WinMsg *m = (const WinMsg *)a[0];

    if (!uok(a[0], sizeof(WinMsg), 0)) {
        return 0;
    }

    u64 hwnd = m->hwnd, wp = m->wparam, lp = m->lparam;

    u32 msg = m->message;
    if (msg == WM_TIMER && lp) {
        return call_user(lp, hwnd, WM_TIMER, wp, now_ms()); /* TIMERPROC */
    }

    Win *w = win_mine(hwnd);
    if (!w) {
        return 0;
    }

    /* Custom title-bar windows: query WM_NCHITTEST on client mouse messages when uncaptured
       and route non-client hits (HTCAPTION, HTCLOSE, HTMINBUTTON, HTMAXBUTTON, edges) to WM_NC*.
       For child HWNDs (e.g. Chromium's Chrome_RenderWidgetHostHWND), query the child first and
       walk up to the custom-frame top-level ancestor on HTTRANSPARENT (-1). */
    GuiProc *gp = gp_cur();
    if ((!gp || !gp->capture_hwnd) && msg >= WM_MOUSEMOVE && msg <= WM_RBUTTONUP) {
        Win *top = w->is_child ? win_root(w) : w;
        if (top && top->wm && (top->wm->flags & WF_CUSTOM_FRAME) &&
            !IS_BUILTIN_PROC(top->wndproc)) {
            i32 ox = 0, oy = 0;
            win_screen_origin(w, &ox, &oy);
            i32 sx = ox + (i16)(u16)lp, sy = oy + (i16)(u16)(lp >> 16);
            u64 slp = make_lp(sx, sy);
            u32 wser = w->serial, tser = top->serial;
            i32 ht = HTCLIENT;

            if (w->is_child) {
                if (!IS_BUILTIN_PROC(w->wndproc)) {
                    i32 cht = (i32)win_call_proc(w, WM_NCHITTEST, 0, slp, wide);

                    if (!w->used || w->serial != wser || !top->used || top->serial != tser) {
                        return 0;
                    }

                    if (cht == HTTRANSPARENT) {
                        ht = (i32)win_call_proc(top, WM_NCHITTEST, 0, slp, wide);

                        if (!top->used || top->serial != tser) {
                            return 0;
                        }
                    } else {
                        ht = cht;
                    }
                }
            } else {
                ht = (i32)win_call_proc(top, WM_NCHITTEST, 0, slp, wide);

                if (!top->used || top->serial != tser) {
                    return 0;
                }
            }

            if (ht > HTCLIENT) {
                u32 nc = WM_NCMOUSEMOVE + (msg - WM_MOUSEMOVE);
                return win_call_proc(top, nc, (u64)(u32)ht, slp, wide);
            }
        }
    }

    if (msg == WM_LBUTTONDBLCLK && !(w->cls_style & CS_DBLCLKS)) {
        msg = WM_LBUTTONDOWN;
    }

    int is_hw_dispatch = (g_thread->last_hw_msg != 0u && g_thread->last_hw_hwnd == hwnd &&
                          (g_thread->last_hw_msg == msg ||
                           (g_thread->last_hw_msg == WM_LBUTTONDBLCLK && msg == WM_LBUTTONDOWN)) &&
                          g_thread->last_hw_wp == wp && g_thread->last_hw_lp == lp &&
                          time_us() - g_thread->last_hw_us <= 2000000ull);
    if (is_hw_dispatch) {
        g_thread->last_hw_msg = 0u;
        g_thread->in_hw_input++;
    }

    u64 ret = win_call_proc(w, msg, wp, lp, wide);

    if (is_hw_dispatch && g_thread->in_hw_input) {
        g_thread->in_hw_input--;
    }

    return ret;
}

u64 DispatchMessageA(u64 *a) { return dispatch_message(a, 0); }

u64 DispatchMessageW(u64 *a) { return dispatch_message(a, 1); }

u64 PostQuitMessage(u64 *a)
{
    GuiProc *gp = gp_get();
    if (gp) {
        u32 tid = g_thread->tid;
        int free_i = -1;
        for (int i = 0; i < MAX_QUIT; i++) {
            if (gp->quits[i].used && gp->quits[i].tid == tid) {
                gp->quits[i].code = (u32)a[0];
                wait_gen_bump(gp, tid);
                gp_wake(gp);
                return 0;
            }

            if (!gp->quits[i].used && free_i < 0) {
                free_i = i;
            }
        }

        if (free_i >= 0) {
            gp->quits[free_i].used = 1;
            gp->quits[free_i].tid = tid;
            gp->quits[free_i].code = (u32)a[0];
            gp->quit_cnt++;
            wait_gen_bump(gp, tid);
            gp_wake(gp);
        }
    }

    return 0;
}

/* PostMessage(hwnd, msg, wp, lp); hwnd NULL = to this thread itself */
static u64 post_message(u64 *a)
{
    Win *w = win_get(a[0]);
    if (a[0] && !w) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    /* DISP-2 / CAPGPU-4 (UIPI): refuse cross-process message posting to privileged
       system windows (Settings, Recorder, etc.). */
    if (w && w->owner != g_proc && w->owner->trust_caps != 0) {
        return fail(ERROR_ACCESS_DENIED);
    }

    GuiProc *gp = w ? w->owner->gui_state : gp_get();

    u32 tid = w ? w->tid : g_thread->tid;
    if (!post_tid(gp, tid, a[0], (u32)a[1], a[2], a[3], 0, Q_BACK)) {
        return fail(ERROR_NOT_ENOUGH_QUOTA);
    }

    return 1;
}

/* Direct call only on the owning thread; cross-thread or cross-process is queued safely! */
u64 send_message(u64 *a, int wide)
{
    Win *w = win_get(a[0]);
    if (!w) {
        return fail(ERROR_INVALID_WINDOW_HANDLE);
    }

    if (w->owner != g_proc && w->owner->trust_caps != 0) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (w->owner == g_proc && w->tid == g_thread->tid) {
        return win_call_proc(w, (u32)a[1], a[2], a[3], wide);
    }

    post_tid(w->owner->gui_state, w->tid, a[0], (u32)a[1], a[2], a[3], 0, Q_BACK);
    return 0;
}

u64 PostMessageA(u64 *a) { return post_message(a); }

u64 PostMessageW(u64 *a) { return post_message(a); }

u64 SendMessageA(u64 *a) { return send_message(a, 0); }

u64 SendMessageW(u64 *a) { return send_message(a, 1); }

/* ------------------------------------------------------------ painting */

/* The common part of BeginPaint: a DC clipped to the update rectangle, the
   window validated, the background erased if that is still due. Returns the
   HDC, or 0 if there is none (anything can happen inside WM_ERASEBKGND). */
u64 paint_begin(Win *w, Rect *rc, int *not_erased)
{
    DC *dc;
    u64 hdc = dc_alloc(DC_WINDOW, w, &dc);
    u32 serial = w->serial;
    int erase = w->erase;

    *rc = rect_and(w->invalid, win_client(w));
    if (rect_empty(*rc)) {
        *rc = rect(0, 0, 0, 0);
    }

    w->invalid = rect(0, 0, 0, 0); /* first: the handler may invalidate again. Also */
    w->erase = 0;                  /* without a DC, or WM_PAINT would come for ever */
    *not_erased = 0;

    if (!hdc) {
        return 0;
    }

    caret_suspend_for_window(w);
    dc->clip = *rc;
    dc->has_clip = 1;
    dc->in_paint = 1;
    dc->batch_dmg = rect(0, 0, 0, 0);
    dc->batch_wm = NULL;

    if (erase) {
        *not_erased = !win_call_proc(w, WM_ERASEBKGND, hdc, 0, 1);

        if (!w->used || w->serial != serial || dc->kind != DC_WINDOW || dc->win != w) {
            if (w->used && w->serial == serial) {
                caret_on_end_paint(w);
            }

            return 0;
        }
    }

    return hdc;
}

/* BeginPaint(hwnd, ps). PAINTSTRUCT: hdc 0, fErase 8, rcPaint 12; 72 bytes. */
u64 BeginPaint(u64 *a)
{
    Win *w = win_mine(a[0]);
    u64 ps = a[1], hdc;
    Rect rc;
    int not_erased;

    if (!w) {
        return 0;
    }

    if (!uok(ps, sizeof(WinPaintStruct), 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (!(hdc = paint_begin(w, &rc, &not_erased))) {
        return 0;
    }

    text_log_begin_paint(&w->text_log, rc);

    if (!uok(ps, sizeof(WinPaintStruct), 1)) { /* user code has run since the first check */
        dc_release(hdc, 0);
        caret_on_end_paint(w);
        return fail(ERROR_NOACCESS);
    }

    memset((void *)ps, 0, sizeof(WinPaintStruct));
    *(u64 *)ps = hdc;
    *(u32 *)(ps + 8) = (u32)not_erased;
    memcpy((void *)(ps + 12), &rc, 16);
    return hdc;
}

static void paint_finish_window(Win *window)
{
    if (window && window->used) {
        win_paint_menu_bar_if_dirty(window);
        win_paint_nc_scrollbars(window);
        caret_on_end_paint(window);
    }
}

u64 EndPaint(u64 *a)
{
    Win *w = win_mine(a[0]);
    if (w) {
        text_log_end_paint(&w->text_log, win_client(w));
    }

    if (uok(a[1], 8, 0)) {
        dc_release(*(const u64 *)a[1], 0);
    }

    paint_finish_window(w);
    return 1;
}

u64 GetDC(u64 *a)
{
    Win *w = NULL;
    if (a[0] && a[0] != HWND_DESKTOP_WIN && !(w = win_drawable(a[0]))) {
        return 0;
    }

    return dc_alloc(w ? DC_WINDOW : DC_NULL, w, NULL);
}

u64 ReleaseDC(u64 *a) { return dc_release(a[1], 0); }

u64 DeleteDC(u64 *a) { return dc_release(a[0], 1); }

u64 CreateCompatibleDC(u64 *a) { return dc_alloc(DC_MEMORY, NULL, NULL); }

u64 InvalidateRect(u64 *a)
{
    Win *w = win_mine(a[0]);
    Rect r;

    if (!w) {
        return 0;
    }

    if (!a[1]) {
        r = win_client(w);
    } else if (!get_rect(a[1], &r)) {
        return fail(ERROR_NOACCESS);
    }

    invalidate(w, r, (u32)a[2] != 0);
    return 1;
}

/* The update region is one rectangle, so only a rectangle covering all of it
   can be taken out. */
u64 ValidateRect(u64 *a)
{
    Win *w = win_mine(a[0]);
    Rect r;

    if (!w) {
        return 0;
    }

    if (!a[1]) {
        r = w->invalid;
    } else if (!get_rect(a[1], &r)) {
        return fail(ERROR_NOACCESS);
    }

    if (r.x0 <= w->invalid.x0 && r.y0 <= w->invalid.y0 && r.x1 >= w->invalid.x1 &&
        r.y1 >= w->invalid.y1) {
        w->invalid = rect(0, 0, 0, 0);
        w->erase = 0;
    }

    return 1;
}

static void update_children(Win *parent, int depth)
{
    if (depth >= 16) {
        return;
    }

    u64 ph = hwnd_of(parent);
    for (int i = 0; i < MAX_GUI_WIN; i++) {
        Win *c = &g_wins[i];
        if (!c->used || !c->is_child || c->owner != parent->owner || c->parent != ph) {
            continue;
        }

        u32 ser = c->serial;

        if (needs_paint(c)) {
            win_call_proc(c, WM_PAINT, 0, 0, 1);
        }

        if (c->used && c->serial == ser) {
            update_children(c, depth + 1);
        }
    }
}

u64 UpdateWindow(u64 *a)
{
    Win *w = win_mine(a[0]);
    if (!w) {
        return 0;
    }

    u32 ser = w->serial;

    if (needs_paint(w)) {
        win_call_proc(w, WM_PAINT, 0, 0, 1);
    }

    if (w->used && w->serial == ser) {
        update_children(w, 0);
    }

    return 1;
}

static u64 send_menu_key_command(Win *window, u64 key_char, int wide)
{
    if (!window) {
        return 0;
    }

    Win *top = window->is_child ? win_root(window) : window;

    if (top && top->used && top->menu != 0u) {
        return win_call_proc(top, WM_SYSCOMMAND, SC_KEYMENU, key_char, wide);
    }

    return 0;
}

u64 def_window_proc(u64 *a, int wide)
{
    Win *w = win_get(a[0]);
    Target t;
    Rect rc;
    int ne;

    if (w && w->owner != g_proc) {
        w = NULL;
    }

    switch ((u32)a[1]) {
    case WM_NCCREATE: return 1;
    case WM_NCCALCSIZE:
        if (w && !w->is_child && decorated(w->style) && a[3] && uok(a[3], 16, 1)) {
            Rect r;
            memcpy(&r, (const void *)a[3], 16);
            r.x0 += NC_LEFT;
            r.y0 += NC_TOP;
            r.x1 -= NC_RIGHT;
            r.y1 -= NC_BOTTOM;

            if (r.x1 < r.x0) {
                r.x1 = r.x0;
            }

            if (r.y1 < r.y0) {
                r.y1 = r.y0;
            }

            memcpy((void *)a[3], &r, 16);
        }

        return 0;
    case WM_NCHITTEST:
        if (w && !w->is_child && w->wm) {
            i32 sx = (i16)(u16)a[3], sy = (i16)(u16)(a[3] >> 16);
            i32 bar_height = menu_bar_height(w);

            if (bar_height > 0) {
                Rect surface_rect = wm_client_rect(w->wm);
                Rect bar_screen = rect(surface_rect.x0, surface_rect.y0, surface_rect.x1,
                                       surface_rect.y0 + bar_height);

                if (rect_has(bar_screen, sx, sy)) {
                    return HTMENU;
                }
            }

            return rect_has(w->wm->r, sx, sy) ? HTCLIENT : HTNOWHERE;
        }

        return HTCLIENT;
    case WM_NCACTIVATE: return 1;
    case WM_NCLBUTTONDOWN:
        if (w && !w->is_child && w->wm) {
            u32 ht = (u32)a[2];
            if (ht == HTMENU) {
                menu_on_bar_click(w, lparam_x(a[3]), lparam_y(a[3]));
                return 0;
            }

            if (ht == HTCAPTION) {
                return win_call_proc(w, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, a[3], wide);
            }

            if (ht >= HTLEFT && ht <= HTBOTTOMRIGHT) {
                return win_call_proc(w, WM_SYSCOMMAND, SC_SIZE + (ht - HTLEFT + WMSZ_LEFT), a[3],
                                     wide);
            }
        }

        return 0;
    case WM_NCLBUTTONUP:
        if (w && !w->is_child && w->wm) {
            u32 ht = (u32)a[2];
            if (ht == HTMINBUTTON) {
                return win_call_proc(w, WM_SYSCOMMAND, SC_MINIMIZE, a[3], wide);
            }

            if (ht == HTMAXBUTTON) {
                return win_call_proc(w, WM_SYSCOMMAND, w->wm->maximized ? SC_RESTORE : SC_MAXIMIZE,
                                     a[3], wide);
            }

            if (ht == HTCLOSE) {
                return win_call_proc(w, WM_SYSCOMMAND, SC_CLOSE, a[3], wide);
            }
        }

        return 0;
    case WM_NCLBUTTONDBLCLK:
        if (w && !w->is_child && w->wm && (u32)a[2] == HTCAPTION && (w->wm->flags & WF_RESIZE)) {
            return win_call_proc(w, WM_SYSCOMMAND, w->wm->maximized ? SC_RESTORE : SC_MAXIMIZE,
                                 a[3], wide);
        }

        return 0;
    case WM_SYSCOMMAND:
        if (w && !w->is_child && w->wm) {
            u32 cmd = (u32)a[2] & 0xFFF0u, sub = (u32)a[2] & 0x0Fu;
            if (cmd == SC_MOVE) {
                wm_begin_drag(w->wm, 0, 0);
            } else if (cmd == SC_SIZE) {
                static const u8 emap[9] = {0, 1, 2, 4, 5, 6, 8, 9, 10};

                if (sub >= WMSZ_LEFT && sub <= WMSZ_BOTTOMRIGHT) {
                    wm_begin_drag(w->wm, 1, emap[sub]);
                }
            } else if (cmd == SC_MINIMIZE) {
                wm_minimize(w->wm);
            } else if (cmd == SC_MAXIMIZE) {
                if (!w->wm->maximized) {
                    wm_toggle_max(w->wm);
                    win_flush_pos_now(w);
                }
            } else if (cmd == SC_RESTORE) {
                if (w->wm->minimized) {
                    wm_show(w->wm, 1);
                    wm_focus(w->wm);
                } else if (w->wm->maximized) {
                    wm_toggle_max(w->wm);
                    win_flush_pos_now(w);
                }
            } else if (cmd == SC_CLOSE) {
                post_tid(w->owner->gui_state, w->tid, hwnd_of(w), WM_CLOSE, 0, 0, 0, Q_BACK);
            } else if (cmd == SC_KEYMENU) {
                menu_on_syskey(w, (u32)a[3]);
            }
        }

        return 0;
    case WM_SYSKEYDOWN:
        if (w && a[2] == VK_F10 && !(a[3] & ((u64)KF_REPEAT << LPARAM_HIGH_WORD_SHIFT))) {
            GuiProc *gui_process = gp_cur();

            if (gui_process) {
                gui_process->f10_menu_armed = 1;
            }
        }

        return 0;
    case WM_SYSCHAR: return send_menu_key_command(w, a[2], wide);
    case WM_SYSKEYUP:
        if (w) {
            GuiProc *gui_process = gp_cur();

            if (a[2] == VK_F10 && gui_process && gui_process->f10_menu_armed) {
                gui_process->f10_menu_armed = 0;
                gui_process->alt_menu_armed = 0;
                return send_menu_key_command(w, 0u, wide);
            } else if (a[2] == VK_MENU && gui_process && gui_process->alt_menu_armed) {
                gui_process->alt_menu_armed = 0;
                return send_menu_key_command(w, 0u, wide);
            }
        }

        return 0;
    case WM_CLOSE:
        if (w) {
            win_destroy(w);
        }

        break;
    case WM_SETTEXT: return w ? win_set_text_buf(w, a[3], wide) : 0;
    case WM_GETTEXT: return w ? win_get_text_buf(w, a[3], (i32)a[2], wide) : 0;
    case WM_GETTEXTLENGTH: return w ? win_get_text_len(w) : 0;
    case WM_ERASEBKGND: /* wParam: the DC, already clipped to what needs erasing */
        if (!w || !w->has_bg || !draw_dc(a[2], &t) || t.bpp == 8) {
            break;
        }

        gdi_fill_brush_rect(t.dc, &t, t.clip, w->background_brush, w->bg);
        damage(&t, t.clip);
        return 1;
    case WM_PAINT: /* BeginPaint + EndPaint: erase and validate */
        if (w) {
            u32 saved_serial = w->serial;
            dc_release(paint_begin(w, &rc, &ne), 0);

            if (w->used && w->serial == saved_serial) {
                paint_finish_window(w);
            }
        }

        break;
    case WM_WINDOWPOSCHANGED: /* -> WM_MOVE + WM_SIZE */
        if (w && a[3]) {
            u64 wpsz = IS_WOW64 ? sizeof(WinWindowPos32) : sizeof(WinWindowPos);
            u64 foff = IS_WOW64 ? WIN_OFF(WinWindowPos32, flags) : WIN_OFF(WinWindowPos, flags);

            if (!uok(a[3], wpsz, 0)) {
                break;
            }

            u32 f = *(const u32 *)(a[3] + foff);
            u32 ser = w->serial;

            if (!(f & SWP_NOMOVE)) {
                i32 ox = 0, oy = 0;
                win_screen_origin(w, &ox, &oy);
                win_call_proc(w, WM_MOVE, 0, make_lp(ox, oy), wide);
            }

            if (!(f & SWP_NOSIZE) && w->used && w->serial == ser) {
                Rect cr = win_client(w);
                u64 st = (w->wm && w->wm->maximized)   ? SIZE_MAXIMIZED
                         : (w->wm && w->wm->minimized) ? SIZE_MINIMIZED
                                                       : SIZE_RESTORED;
                win_call_proc(w, WM_SIZE, st, make_lp(cr.x1, cr.y1), wide);
            }
        }

        break;
    }
    return 0;
}

u64 DefWindowProcA(u64 *a) { return def_window_proc(a, 0); }

u64 DefWindowProcW(u64 *a) { return def_window_proc(a, 1); }

/* ------------------------------------------------------------- timers */

/* SetTimer(hwnd, id, ms, timerproc) */
u64 SetTimer(u64 *a)
{
    GuiProc *gp = gp_get();
    u64 hwnd = a[0], id = a[1], period_us = (u64)(u32)a[2] * 1000ull;
    Timer *t = NULL;
    Win *w = NULL;

    if (!gp) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if (hwnd && !(w = win_mine(hwnd))) {
        return 0;
    }

    u32 tid = w ? w->tid : g_thread->tid;
    for (int i = 0; i < MAX_TIMER; i++) { /* an existing timer is restarted */
        if (gp->timers[i].used && gp->timers[i].tid == tid && gp->timers[i].hwnd == hwnd &&
            gp->timers[i].id == id) {
            t = &gp->timers[i];
        }
    }

    if (!t && !hwnd) {
        id = 0x8000 + ++gp->timer_seq; /* no window: the system picks the id */
    }

    for (int i = 0; i < MAX_TIMER && !t; i++) {
        if (!gp->timers[i].used) {
            t = &gp->timers[i];
        }
    }

    if (!t) {
        limit_full(g_proc, LIM_TIMERS, MAX_TIMER);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    limit_used(g_proc, LIM_TIMERS, (u32)(t - gp->timers) + 1, MAX_TIMER);

    if (!t->used) {
        gp->timer_cnt++;
    }

    t->used = 1;
    t->tid = tid;
    t->hwnd = hwnd;
    t->id = id;
    t->proc = a[3];
    t->period = period_us >= 1000ull ? period_us : 1000ull;
    t->due = time_us() + t->period;
    gp_wake(gp);
    return id ? id : 1;
}

u64 KillTimer(u64 *a)
{
    GuiProc *gp = gp_cur();
    for (int i = 0; gp && i < MAX_TIMER; i++) {
        Timer *t = &gp->timers[i];
        if (!t->used || t->hwnd != a[0] || t->id != a[1]) {
            continue;
        }

        t->used = 0;

        if (gp->timer_cnt) {
            gp->timer_cnt--;
        }

        return 1;
    }
    return 0;
}

/* ----------------------------------------------------- system metrics */

u64 GetSystemMetrics(u64 *a)
{
    switch ((u32)a[0]) {
    case SM_CXSCREEN:
    case SM_CXFULLSCREEN:
    case SM_CXMAXIMIZED:
    case SM_CXVIRTUALSCREEN: return (u64)g_scr_w;
    case SM_CYSCREEN:
    case SM_CYVIRTUALSCREEN: return (u64)g_scr_h;
    case SM_CYFULLSCREEN: return (u64)(g_scr_h - PANEL_H - NC_TOP - NC_BOTTOM);
    case SM_CYMAXIMIZED: return (u64)(g_scr_h - PANEL_H);
    case SM_CYCAPTION: return NC_TOP - WM_BORDER; /* the frame is the rest */
    case SM_CYMENU: return MENU_BAR_HEIGHT;
    case SM_CXBORDER:
    case SM_CYBORDER:
    case SM_CXFRAME:
    case SM_CYFRAME: return WM_BORDER;
    case SM_CXVSCROLL:
    case SM_CYHSCROLL: return 16;
    case SM_CXICON:
    case SM_CYICON:
    case SM_CXCURSOR:
    case SM_CYCURSOR: return 32;
    case SM_MOUSEPRESENT:
    case SM_MOUSEWHEELPRESENT:
    case SM_CMONITORS: return 1;
    case SM_CMOUSEBUTTONS: return 3;
    }
    return 0;
}

u64 GetSysColor(u64 *a) { return (u32)a[0] < 31 ? rgb(g_syscolor[(u32)a[0]]) : 0; }

u64 GetSysColorBrush(u64 *a) { return (u32)a[0] < 31 ? (u32)a[0] + 1 : 0; }

/* Client rectangle -> window rectangle, the inverse of what CreateWindowEx does. */
static u64 adjust_rect(u64 rect_addr, u32 style, int has_menu)
{
    Rect r;

    if (!get_rect(rect_addr, &r)) {
        return fail(ERROR_NOACCESS);
    }

    if (decorated(style)) {
        r = rect(r.x0 - NC_LEFT, r.y0 - NC_TOP, r.x1 + NC_RIGHT, r.y1 + NC_BOTTOM);
    }

    if (has_menu) {
        r.y0 -= MENU_BAR_HEIGHT;
    }

    return put_rect(rect_addr, r) ? 1 : fail(ERROR_NOACCESS);
}

u64 AdjustWindowRect(u64 *a) { return adjust_rect(a[0], (u32)a[1], (u32)a[2] != 0u); }

u64 AdjustWindowRectEx(u64 *a) { return adjust_rect(a[0], (u32)a[1], (u32)a[2] != 0u); }

/* MessageBox(hwnd, text, caption, type). The strings are copied into the
   GuiProc: they must outlive this (blocked) call and nobody else's call can
   overwrite them there. */
static u64 message_box(u64 *a, int wide)
{
    GuiProc *gp = gp_get();
    if (!gp) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    gp->text[0] = 0;
    kstrlcpy(gp->cap, "Error", sizeof gp->cap);

    if ((a[1] && w32_ucopy(a[1], wide, gp->text, sizeof gp->text) == -1) ||
        (a[2] && w32_ucopy(a[2], wide, gp->cap, sizeof gp->cap) == -1)) {
        return fail(ERROR_NOACCESS);
    }

    return (u64)gui_msgbox(gp->cap, gp->text, (u32)a[3] & MB_TYPEMASK, g_proc);
}

u64 MessageBoxA(u64 *a) { return message_box(a, 0); }

u64 MessageBoxW(u64 *a) { return message_box(a, 1); }

/* MSGBOXPARAMSA/W (80 bytes on x64): cbSize 0, hwndOwner 8, hInstance 16,
   lpszText 24, lpszCaption 32, dwStyle 40. */
static u64 message_box_indirect(u64 p, int wide)
{
    if (!uok(p, WIN_OFF(WinMsgBoxParams, style) + 4, 0)) {
        return fail(ERROR_NOACCESS);
    }

    u8 raw[WIN_OFF(WinMsgBoxParams, style) + 4];
    memcpy(raw, (const void *)p, sizeof raw);

    if (*(const u32 *)(raw + 0) < (u32)(WIN_OFF(WinMsgBoxParams, style) + 4)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 text = *(const u64 *)(raw + 24);
    u64 cap = *(const u64 *)(raw + 32);
    u64 args[4] = {*(const u64 *)(raw + 8), text >= 0x10000 ? text : 0, cap >= 0x10000 ? cap : 0,
                   *(const u32 *)(raw + 40)};
    return message_box(args, wide);
}

u64 MessageBoxIndirectA(u64 *a) { return message_box_indirect(a[0], 0); }

u64 MessageBoxIndirectW(u64 *a) { return message_box_indirect(a[0], 1); }
