/* win32_console.c -- kernel32.dll: standard handles, console output, ReadFile and WriteFile for
 * consoles.
 *
 * Known gaps:
 *   - SetConsoleCtrlHandler(NULL, TRUE) ignore state is not inherited across CreateProcess.
 *   - CTRL_LOGOFF_EVENT and CTRL_SHUTDOWN_EVENT are not generated.
 */
#include "win32_int.h"

/* ------------------------------------------------------------ ConPTY */
#define MAX_PCON          64
#define MAX_PCON_PER_PROC 32
typedef struct PseudoConsole {
    int used;
    u32 gen; /* monotonic generation (CON-8) */
    struct Process *owner;
    u64 h_in_dup;  /* duplicated read-end handle in owner */
    u64 h_out_dup; /* duplicated write-end handle in owner */
    u16 cols, rows;
    u8 in_buf[256]; /* unread / incomplete UTF-8 carry buffer (CON-9) */
    u16 in_head;
    u16 in_len;
    u16 surr_pend; /* pending low surrogate if caller buffer ended mid-pair */
} PseudoConsole;

static PseudoConsole s_pcons[MAX_PCON];
static u32 s_pcon_gen;

static int pcon_slot(u64 h)
{
    if (h < H_PCON0 || ((h - H_PCON0) & 3)) {
        return -1;
    }

    u64 idx = (h - H_PCON0) / 4;
    if (idx >= MAX_PCON || !s_pcons[idx].used) {
        return -1;
    }

    return (int)idx;
}

int w32_proc_is_ancestor(const Process *anc, const Process *desc)
{
    if (!anc || !desc) {
        return 0;
    }

    u32 cur = desc->parent_pid;
    for (int depth = 0; depth < MAX_PROCS && cur != 0u; depth++) {
        if (cur == anc->pid) {
            return 1;
        }

        Process *p = proc_by_pid(cur);
        if (!p) {
            break;
        }

        cur = p->parent_pid;
    }
    return 0;
}

/* Run registered SetConsoleCtrlHandler routines for g_proc in LIFO order.
   Returns 1 if a handler handled the event (returned non-zero) or CTRL_C_EVENT is ignored. */
static int run_ctrl_handlers_self(u32 ev)
{
    Process *p = g_proc;
    if (!p || p->exiting || p->killed) {
        return 1;
    }

    if (ev == CTRL_C_EVENT && p->w.ctrl_c_ignored) {
        return 1;
    }

    u32 nh = p->w.n_ctrl_handlers;
    if (!nh) {
        return 0;
    }

    u64 hs[ARRAY_LEN(p->w.ctrl_handlers)];

    if (nh > (u32)ARRAY_LEN(hs)) {
        nh = (u32)ARRAY_LEN(hs);
    }

    memcpy(hs, p->w.ctrl_handlers, (usize)nh * sizeof(u64));
    for (u32 i = nh; i > 0; i--) {
        if (p->exiting || p->killed) {
            proc_check_kill();
            return 1;
        }

        u64 ret = user_call(hs[i - 1], (u64)ev, 0, 0, 0);
        if ((u32)ret != 0) {
            return 1;
        }
    }
    return 0;
}

static void ctrl_dispatch_thread(void *arg)
{
    u32 ev = (u32)(usize)arg;
    proc_check_kill();

    if (g_proc && g_proc->ntls) {
        proc_tls_attach();
    }

    proc_check_kill();

    if (!run_ctrl_handlers_self(ev)) {
        proc_kill(g_proc, STATUS_CONTROL_C_EXIT);
        proc_check_kill();
    }

    proc_thread_exit(0);
}

int w32_deliver_ctrl_event(Process *p, u32 ev)
{
    if (!p || (p->state != P_RUNNING && p->state != P_LOADING) || p->exiting || p->killed) {
        return 0;
    }

    if (ev == CTRL_C_EVENT && p->w.ctrl_c_ignored) {
        return 1;
    }

    if (p->w.n_ctrl_handlers == 0 || p->state != P_RUNNING || !p->as) {
        proc_kill(p, STATUS_CONTROL_C_EXIT);

        if (p == g_proc) {
            proc_check_kill();
        }

        return 1;
    }

    if (p == g_proc) {
        if (!run_ctrl_handlers_self(ev)) {
            proc_kill(p, STATUS_CONTROL_C_EXIT);
            proc_check_kill();
        }

        return 1;
    }

    /* Cross-process delivery: create a suspended user thread in target process p
       with a real slot, TEB, TLS, and user stack, then point its entry function at
       ctrl_dispatch_thread before resuming it. No blocking occurs while cpu->proc
       and CR3 temporarily reference p. */
    Cpu *cpu = this_cpu();
    Process *saved_proc = cpu->proc;
    u64 *saved_as = cpu->as;
    u64 saved_fill_va = g_thread->fill_va;
    u64 saved_fill_len = g_thread->fill_len;
    g_thread->fill_va = 0;
    g_thread->fill_len = 0;

    cpu->proc = p;
    as_switch(p->as);
    u32 tid = proc_thread_create(0, 0, 0x40000ull, 1);

    Thread *ct = tid ? proc_thread_by_tid(tid) : NULL;
    if (ct) {
        u64 top = THREAD_STACK_TOP(ct->slot);
        ct->fn = ctrl_dispatch_thread;
        ct->arg = (void *)(usize)ev;
        ct->user_rsp = p->is_wow64 ? (u64)(u32)(top - 0x40ull) : (top - 0x40ull);
    }

    cpu->proc = saved_proc;
    as_switch(saved_as);
    g_thread->fill_va = saved_fill_va;
    g_thread->fill_len = saved_fill_len;

    if (!ct) {
        static int s_ctrl_thr_logged;
        static u64 s_ctrl_thr_tick;
        static u32 s_ctrl_thr_sup;

        if (!s_ctrl_thr_logged || g_ticks - s_ctrl_thr_tick >= 5000u) {
            kprintf("console: ctrl handler thread creation failed for %s (pid %u)%s\n", p->name,
                    p->pid, s_ctrl_thr_sup ? " (rate-limited)" : "");
            s_ctrl_thr_logged = 1;
            s_ctrl_thr_tick = g_ticks;
            s_ctrl_thr_sup = 0;
        } else {
            s_ctrl_thr_sup++;
        }

        return 0;
    }

    sched_resume(ct);
    return 1;
}

static void pcon_kill_attached(u64 pid_tag, u32 gen, struct Process *skip)
{
    if (!pid_tag) {
        return;
    }

    for (int i = 0; i < MAX_PROCS; i++) {
        Process *p = g_procs[i];
        if (p && p != skip && (p->state == P_RUNNING || p->state == P_LOADING) && !p->exiting &&
            p->w.pcon_id == pid_tag && p->w.pcon_gen == gen) {
            proc_kill(p, STATUS_CONTROL_C_EXIT);
        }
    }
}

/* CON-8: called immediately when 0x03 (Ctrl+C) is written to a ConPTY input pipe,
   even if no process is currently reading stdin (e.g. a shell blocked in WaitForSingleObject
   waiting for a child). Delivers CTRL_C_EVENT to leaf processes attached to this ConPTY
   and returns 1 if any process was signalled (caller consumes 0x03). */
int pcon_on_ctrl_c_write(int slot, u32 gen)
{
    if (slot < 0 || slot >= MAX_PCON || !s_pcons[slot].used || s_pcons[slot].gen != gen) {
        return 0;
    }

    u64 pid_tag = (u64)slot + 1ull;
    Process *owner = s_pcons[slot].owner;
    Process *targets[MAX_PROCS];
    int ntargets = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        Process *p = g_procs[i];
        if (!p || p == owner || (p->state != P_RUNNING && p->state != P_LOADING) || p->exiting) {
            continue;
        }

        if (p->w.pcon_id != pid_tag || p->w.pcon_gen != gen) {
            continue;
        }

        if (!(p->w.mode_in & ENABLE_PROCESSED_INPUT)) {
            continue;
        }

        /* CON-4: skip any process that is an ancestor of another live attached process
           on this ConPTY so shells stay alive while their foreground child is interrupted. */
        int has_attached_desc = 0;
        for (int j = 0; j < MAX_PROCS; j++) {
            Process *c = g_procs[j];
            if (!c || c == p || c == owner || (c->state != P_RUNNING && c->state != P_LOADING) ||
                c->exiting) {
                continue;
            }

            if (c->w.pcon_id != pid_tag || c->w.pcon_gen != gen) {
                continue;
            }

            if (w32_proc_is_ancestor(p, c)) {
                has_attached_desc = 1;
                break;
            }
        }

        if (has_attached_desc) {
            continue;
        }

        targets[ntargets++] = p;
    }
    int delivered = 0;
    int deliver_self = 0;
    for (int i = 0; i < ntargets; i++) {
        if (targets[i] == g_proc) {
            deliver_self = 1;
            continue;
        }

        if (w32_deliver_ctrl_event(targets[i], CTRL_C_EVENT)) {
            delivered = 1;
        }
    }

    if (deliver_self && w32_deliver_ctrl_event(g_proc, CTRL_C_EVENT)) {
        delivered = 1;
    }

    return delivered;
}

/* Handle Ctrl+C (0x03) received on a ConPTY input pipe when ENABLE_PROCESSED_INPUT is set. */
static void pcon_handle_ctrl_c(u64 pid_tag, u32 gen)
{
    if (!pid_tag || !g_proc) {
        return;
    }

    int delivered_child = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        Process *p = g_procs[i];
        if (p && p != g_proc && (p->state == P_RUNNING || p->state == P_LOADING) && !p->exiting &&
            p->w.pcon_id == pid_tag && p->w.pcon_gen == gen && !w32_proc_is_ancestor(p, g_proc)) {
            if (w32_deliver_ctrl_event(p, CTRL_C_EVENT)) {
                delivered_child = 1;
            }
        }
    }

    if (!delivered_child) {
        w32_deliver_ctrl_event(g_proc, CTRL_C_EVENT);
    }
}

void pcon_proc_exit(struct Process *p)
{
    for (int i = 0; i < MAX_PCON; i++) {
        if (s_pcons[i].used && s_pcons[i].owner == p) {
            u64 pid_tag = (u64)i + 1ull;
            u32 gen = s_pcons[i].gen;
            /* Pipe handles are closed by file32_proc_exit(p); clear slot & end attached procs. */
            memset(&s_pcons[i], 0, sizeof s_pcons[i]);
            pcon_kill_attached(pid_tag, gen, p);
        }
    }
}

int pcon_lookup_pipes(struct Process *owner, u64 hpcon, u64 *h_in, u64 *h_out, u64 *pcon_id,
                      u32 *pcon_gen)
{
    int idx = pcon_slot(hpcon);
    if (idx < 0 || s_pcons[idx].owner != owner) {
        return 0;
    }

    if (h_in) {
        *h_in = s_pcons[idx].h_in_dup;
    }

    if (h_out) {
        *h_out = s_pcons[idx].h_out_dup;
    }

    if (pcon_id) {
        *pcon_id = (u64)idx + 1ull;
    }

    if (pcon_gen) {
        *pcon_gen = s_pcons[idx].gen;
    }

    return 1;
}

static int is_pcon_in(u64 h)
{
    return g_proc && h == g_proc->w.std_in && file32_pipe_get_pcon(h) >= 0;
}

static int is_pcon_out(u64 h)
{
    return g_proc && h != g_proc->w.std_in && file32_pipe_get_pcon(h) >= 0;
}

/* CreatePseudoConsole(COORD size, HANDLE hInput, HANDLE hOutput, DWORD dwFlags, HPCON *phPC) ->
 * HRESULT */
u64 CreatePseudoConsole(u64 *a)
{
    u16 cols = (u16)(a[0] & 0xFFFFu);
    u16 rows = (u16)((a[0] >> 16) & 0xFFFFu);
    u64 h_in = a[1], h_out = a[2], phpc = a[4];

    if (!phpc || !uok(phpc, 8, 1)) {
        return E_INVALIDARG;
    }

    if (!cols) {
        cols = 80;
    }

    if (!rows) {
        rows = 25;
    }

    if (!file32_is_pipe(h_in) || !file32_is_pipe(h_out)) {
        return E_INVALIDARG;
    }

    int slot = -1;
    u32 proc_cnt = 0;
    for (int i = 0; i < MAX_PCON; i++) {
        if (!s_pcons[i].used) {
            if (slot < 0) {
                slot = i;
            }
        } else if (s_pcons[i].owner == g_proc) {
            proc_cnt++;
        }
    }

    if (proc_cnt >= MAX_PCON_PER_PROC) {
        kprintf("conpty: per-process cap (%u) reached by %s (pid %u)\n", MAX_PCON_PER_PROC,
                g_proc ? g_proc->name : "?", g_proc ? g_proc->pid : 0);
        return E_OUTOFMEMORY;
    }

    if (slot < 0) {
        kprintf("conpty: global table full (%u)\n", MAX_PCON);
        return E_OUTOFMEMORY;
    }

    if (!file32_dup(h_in)) {
        return E_OUTOFMEMORY;
    }

    if (!file32_dup(h_out)) {
        file32_close(h_in);
        return E_OUTOFMEMORY;
    }

    u32 gen = ++s_pcon_gen;
    if (!gen) {
        gen = ++s_pcon_gen;
    }

    /* Tag actual ConPTY pipes so descendant capture pipes are never mistaken for consoles (CON-9),
       and tag the input KernelPipe so writes of 0x03 deliver Ctrl+C immediately (CON-8). */
    file32_pipe_set_pcon(h_in, slot);
    file32_pipe_set_pcon(h_out, slot);
    file32_pipe_set_pcon_in(h_in, slot, gen);
    memset(&s_pcons[slot], 0, sizeof s_pcons[slot]);
    s_pcons[slot].used = 1;
    s_pcons[slot].gen = gen;
    s_pcons[slot].owner = g_proc;
    s_pcons[slot].h_in_dup = h_in;
    s_pcons[slot].h_out_dup = h_out;
    s_pcons[slot].cols = cols;
    s_pcons[slot].rows = rows;
    *(u64 *)phpc = H_PCON0 + (u64)slot * 4ull;
    return S_OK;
}

/* ResizePseudoConsole(HPCON hPC, COORD size) -> HRESULT */
u64 ResizePseudoConsole(u64 *a)
{
    int slot = pcon_slot(a[0]);
    if (slot < 0 || s_pcons[slot].owner != g_proc) {
        return E_INVALIDARG;
    }

    u16 cols = (u16)(a[1] & 0xFFFFu);
    u16 rows = (u16)((a[1] >> 16) & 0xFFFFu);

    if (cols) {
        s_pcons[slot].cols = cols;
    }

    if (rows) {
        s_pcons[slot].rows = rows;
    }

    return S_OK;
}

/* ReleasePseudoConsole(HPCON hPC) -> HRESULT:
   Relinquish parent's duplicated pipe handles so conout hits EOF naturally
   as soon as the last child attached to this pseudo console exits. */
u64 ReleasePseudoConsole(u64 *a)
{
    int slot = pcon_slot(a[0]);
    if (slot < 0 || s_pcons[slot].owner != g_proc) {
        return E_INVALIDARG;
    }

    u64 hin = s_pcons[slot].h_in_dup, hout = s_pcons[slot].h_out_dup;
    s_pcons[slot].h_in_dup = 0;
    s_pcons[slot].h_out_dup = 0;

    if (hin) {
        file32_close(hin);
    }

    if (hout) {
        file32_close(hout);
    }

    return S_OK;
}

/* ClosePseudoConsole(HPCON hPC) -> void */
u64 ClosePseudoConsole(u64 *a)
{
    int slot = pcon_slot(a[0]);
    if (slot < 0 || s_pcons[slot].owner != g_proc) {
        return 0;
    }

    u64 pid_tag = (u64)slot + 1ull;
    u32 gen = s_pcons[slot].gen;
    u64 hin = s_pcons[slot].h_in_dup, hout = s_pcons[slot].h_out_dup;
    memset(&s_pcons[slot], 0, sizeof s_pcons[slot]);

    if (hin) {
        file32_close(hin);
    }

    if (hout) {
        file32_close(hout);
    }

    /* Terminate all running/loading processes attached to this pseudo console (CON-8). */
    pcon_kill_attached(pid_tag, gen, g_proc);
    return 0;
}

/* ------------------------------------------------------------ console */

u64 GetStdHandle(u64 *a)
{
    switch ((u32)a[0]) {
    case STD_INPUT_HANDLE: return g_proc->w.std_in;
    case STD_OUTPUT_HANDLE: return g_proc->w.std_out;
    case STD_ERROR_HANDLE: return g_proc->w.std_err;
    }
    return fail_h(ERROR_INVALID_HANDLE);
}

u64 SetStdHandle(u64 *a)
{
    switch ((u32)a[0]) {
    case STD_INPUT_HANDLE: g_proc->w.std_in = a[1]; return 1;
    case STD_OUTPUT_HANDLE: g_proc->w.std_out = a[1]; return 1;
    case STD_ERROR_HANDLE: g_proc->w.std_err = a[1]; return 1;
    }
    return fail(ERROR_INVALID_PARAMETER);
}

/* ReadFile(h, buf, n, &read, overlapped) and ReadConsoleA/W(h, buf, n, &read, ctl) */
u64 ReadFile(u64 *a)
{
    u64 h = a[0], buf = a[1], pn = a[3];
    u32 n = (u32)a[2], got;

    /* vm_user_fill: the buffer's committed pages get their memory with the BKL
       released while they are zeroed (nothing is held yet) */
    if (!vm_user_fill(buf, n, 1) || !opt_ok(pn, 4)) {
        return fail(ERROR_NOACCESS);
    }

    if (h == H_NUL) {
        if (pn) {
            *(u32 *)pn = 0;
        }

        return 1;
    }

    if (h == H_STDIN) {
        got = n ? file32_read_stdin(buf, n, 0) : 0;
    } else {
        return file32_read(a);
    }

    if (pn && uok(pn, 4, 1)) {
        *(u32 *)pn = got;
    }

    return 1;
}

/* Encode one UTF-16 codepoint (combining surrogate pairs) into 1..4 UTF-8 bytes. */
static u32 utf16_encode_one_utf8(const u16 *w, u32 rem, u8 out[4], u32 *consumed)
{
    u32 cp = w[0];
    *consumed = 1;

    if (cp >= HIGH_SURROGATE_START && cp <= HIGH_SURROGATE_END) {
        if (rem >= 2 && w[1] >= LOW_SURROGATE_START && w[1] <= LOW_SURROGATE_END) {
            cp = 0x10000u +
                 (((cp - HIGH_SURROGATE_START) << 10) | ((u32)w[1] - LOW_SURROGATE_START));
            *consumed = 2;
        } else {
            cp = 0xFFFDu;
        }
    } else if (cp >= LOW_SURROGATE_START && cp <= LOW_SURROGATE_END) {
        cp = 0xFFFDu;
    }

    if (cp < 0x80u) {
        out[0] = (u8)cp;
        return 1;
    } else if (cp < 0x800u) {
        out[0] = (u8)(0xC0u | (cp >> 6));
        out[1] = (u8)(0x80u | (cp & 0x3Fu));
        return 2;
    } else if (cp < 0x10000u) {
        out[0] = (u8)(0xE0u | (cp >> 12));
        out[1] = (u8)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (u8)(0x80u | (cp & 0x3Fu));
        return 3;
    } else {
        out[0] = (u8)(0xF0u | (cp >> 18));
        out[1] = (u8)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (u8)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (u8)(0x80u | (cp & 0x3Fu));
        return 4;
    }
}

u64 ReadConsoleA(u64 *a)
{
    if (is_pcon_in(a[0])) {
        if (g_mode_in & ENABLE_PROCESSED_INPUT) {
            u64 buf = a[1], pn = a[3];

            u32 n = (u32)a[2];
            if ((n && !uok(buf, n, 1)) || !opt_ok(pn, 4)) {
                return fail(ERROR_NOACCESS);
            }

            if (!n) {
                if (pn) {
                    *(u32 *)pn = 0;
                }

                return 1;
            }

            u8 tmp[256];
            u32 want = n < sizeof tmp ? n : (u32)sizeof tmp;

            u32 raw = 0;
            if (!file32_pipe_read_kbuf(a[0], tmp, want, &raw)) {
                return fail(ERROR_BROKEN_PIPE);
            }

            int slot = file32_pipe_get_pcon(a[0]);
            u32 out_n = 0;
            int got_ctrl_c = 0;
            for (u32 i = 0; i < raw; i++) {
                if (tmp[i] == 0x03u) {
                    got_ctrl_c = 1;

                    if (slot >= 0 && slot < MAX_PCON && s_pcons[slot].used) {
                        pcon_handle_ctrl_c((u64)slot + 1ull, s_pcons[slot].gen);
                    }

                    continue;
                }

                tmp[out_n++] = tmp[i];
            }

            if (got_ctrl_c && out_n == 0) {
                if (pn && uok(pn, 4, 1)) {
                    *(u32 *)pn = 0;
                }

                return fail(ERROR_OPERATION_ABORTED);
            }

            if (out_n && !uok(buf, out_n, 1)) {
                return fail(ERROR_NOACCESS);
            }

            if (out_n) {
                memcpy((void *)buf, tmp, out_n);
            }

            if (pn && uok(pn, 4, 1)) {
                *(u32 *)pn = out_n;
            }

            return 1;
        }

        u64 b[5] = {a[0], a[1], a[2], a[3], 0};
        return file32_read(b);
    }

    return a[0] == H_STDIN ? ReadFile(a) : fail(ERROR_INVALID_HANDLE);
}

/* Decode UTF-8 bytes in src[0..src_len) into UTF-16 WCHARs in wout[0..wcap).
   Writes number of consumed bytes into *consumed_out. When at_eof != 0, trailing
   incomplete sequences emit U+FFFD instead of waiting for more bytes (CON-9). */
static u32 utf8_decode_to_utf16(const u8 *src, u32 src_len, u16 *wout, u32 wcap, u32 *consumed_out,
                                u16 *surr_out, int processed_in, int pcon_slot_id, u32 pcon_gen,
                                int at_eof, int *ctrl_c_out)
{
    u32 i = 0, wgot = 0;
    while (i < src_len && wgot < wcap) {
        u8 b = src[i];
        if (processed_in && b == 0x03u) {
            if (ctrl_c_out) {
                *ctrl_c_out = 1;
            }

            if (pcon_slot_id >= 0) {
                pcon_handle_ctrl_c((u64)pcon_slot_id + 1ull, pcon_gen);
            }

            i++;
            continue;
        }

        if (b < 0x80u) {
            wout[wgot++] = b;
            i++;
            continue;
        }

        u32 need = 0;

        if ((b & 0xE0u) == 0xC0u && b >= 0xC2u) {
            need = 2;
        } else if ((b & 0xF0u) == 0xE0u) {
            need = 3;
        } else if ((b & 0xF8u) == 0xF0u && b <= 0xF4u) {
            need = 4;
        }

        if (!need) {
            wout[wgot++] = 0xFFFDu;
            i++;
            continue;
        }

        u32 avail = src_len - i;
        u32 check = avail < need ? avail : need;
        int bad = 0;
        for (u32 k = 1; k < check; k++) {
            if ((src[i + k] & 0xC0u) != 0x80u) {
                bad = 1;
                break;
            }
        }

        if (bad) {
            wout[wgot++] = 0xFFFDu;
            i++;
            continue;
        }

        if (avail < need) {
            if (at_eof) {
                wout[wgot++] = 0xFFFDu;
                i += avail;
                continue;
            }

            break;
        }

        u32 cp = 0;

        if (need == 2) {
            cp = ((u32)(b & 0x1Fu) << 6) | (u32)(src[i + 1] & 0x3Fu);
        } else if (need == 3) {
            cp = ((u32)(b & 0x0Fu) << 12) | ((u32)(src[i + 1] & 0x3Fu) << 6) |
                 (u32)(src[i + 2] & 0x3Fu);
            if (cp < 0x800u || (cp >= HIGH_SURROGATE_START && cp <= LOW_SURROGATE_END)) {
                bad = 1;
            }
        } else {
            cp = ((u32)(b & 0x07u) << 18) | ((u32)(src[i + 1] & 0x3Fu) << 12) |
                 ((u32)(src[i + 2] & 0x3Fu) << 6) | (u32)(src[i + 3] & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) {
                bad = 1;
            }
        }

        if (bad) {
            wout[wgot++] = 0xFFFDu;
            i++;
            continue;
        }

        i += need;

        if (cp <= 0xFFFFu) {
            wout[wgot++] = (u16)cp;
        } else {
            u32 v = cp - 0x10000u;
            u16 hi = (u16)(HIGH_SURROGATE_START + (v >> 10));
            u16 lo = (u16)(LOW_SURROGATE_START + (v & 0x3FFu));
            wout[wgot++] = hi;

            if (wgot < wcap) {
                wout[wgot++] = lo;
            } else if (surr_out) {
                *surr_out = lo;
            }
        }
    }

    if (consumed_out) {
        *consumed_out = i;
    }

    return wgot;
}

u64 ReadConsoleW(u64 *a)
{
    u64 buf = a[1], pn = a[3];
    u32 n = (u32)a[2], got = 0;

    if (is_pcon_in(a[0])) {
        if ((n && !uok(buf, (u64)n * 2ull, 1)) || !opt_ok(pn, 4)) {
            return fail(ERROR_NOACCESS);
        }

        if (!n) {
            if (pn) {
                *(u32 *)pn = 0;
            }

            return 1;
        }

        int slot = file32_pipe_get_pcon(a[0]);
        PseudoConsole *pc =
            (slot >= 0 && slot < MAX_PCON && s_pcons[slot].used) ? &s_pcons[slot] : NULL;
        u32 pgen = pc ? pc->gen : 0u;
        u16 wtmp[256];
        u32 wcap = n < 256u ? n : 256u;
        u32 wgot = 0;

        if (pc && pc->surr_pend) {
            wtmp[wgot++] = pc->surr_pend;
            pc->surr_pend = 0;
        }

        int proc_in = (g_mode_in & ENABLE_PROCESSED_INPUT) != 0;
        int got_ctrl_c = 0;
        while (wgot == 0) {
            u8 tmp[256];

            /* CON-9: always decode already-buffered bytes FIRST before reading more
               from the pipe, so leftover ASCII/UTF-8 bytes after an invalid sequence
               are returned immediately without stalling or dropping at EOF. */
            if (pc && pc->used && pc->gen == pgen && pc->in_len > 0) {
                u32 clen = pc->in_len;
                if (clen > (u32)sizeof tmp) {
                    clen = (u32)sizeof tmp;
                }

                memcpy(tmp, pc->in_buf + pc->in_head, clen);
                pc->in_head = 0;
                pc->in_len = 0;
                u32 cons = 0;
                u16 nsurr = 0;
                wgot = utf8_decode_to_utf16(tmp, clen, wtmp, wcap, &cons, &nsurr, proc_in, slot,
                                            pgen, 0, &got_ctrl_c);

                if (pc->used && pc->gen == pgen) {
                    u32 rem = clen - cons;
                    if (rem > (u32)sizeof pc->in_buf) {
                        rem = (u32)sizeof pc->in_buf;
                    }

                    if (rem) {
                        memcpy(pc->in_buf, tmp + cons, rem);
                    }

                    pc->in_head = 0;
                    pc->in_len = (u16)rem;

                    if (nsurr) {
                        pc->surr_pend = nsurr;
                    }
                }

                if (wgot > 0) {
                    break;
                }

                if (got_ctrl_c) {
                    if (pn && uok(pn, 4, 1)) {
                        *(u32 *)pn = 0;
                    }

                    return fail(ERROR_OPERATION_ABORTED);
                }
            }

            u32 pend =
                (pc && pc->used && pc->gen == pgen && pc->in_len <= 252u) ? (u32)pc->in_len : 0u;
            if (pend) {
                memcpy(tmp, pc->in_buf + pc->in_head, pend);
                pc->in_head = 0;
                pc->in_len = 0;
            }

            u32 max_read = (u32)(sizeof tmp) - pend;
            u32 want = pend ? 1u : (wcap < max_read ? wcap : max_read);

            u32 raw = 0;
            if (!file32_pipe_read_kbuf(a[0], tmp + pend, want, &raw)) {
                if (pend) {
                    u32 cons = 0;
                    u16 nsurr = 0;
                    wgot = utf8_decode_to_utf16(tmp, pend, wtmp, wcap, &cons, &nsurr, proc_in, slot,
                                                pgen, 1, &got_ctrl_c);

                    if (pc && pc->used && pc->gen == pgen && cons < pend) {
                        u32 rem = pend - cons;
                        memcpy(pc->in_buf, tmp + cons, rem);
                        pc->in_head = 0;
                        pc->in_len = (u16)rem;
                    }

                    if (pc && pc->used && pc->gen == pgen && nsurr) {
                        pc->surr_pend = nsurr;
                    }

                    if (wgot > 0) {
                        break;
                    }

                    if (got_ctrl_c) {
                        if (pn && uok(pn, 4, 1)) {
                            *(u32 *)pn = 0;
                        }

                        return fail(ERROR_OPERATION_ABORTED);
                    }
                }

                return fail(ERROR_BROKEN_PIPE);
            }

            u32 cons = 0;
            u16 nsurr = 0;
            u32 tot = pend + raw;
            wgot = utf8_decode_to_utf16(tmp, tot, wtmp, wcap, &cons, &nsurr, proc_in, slot, pgen, 0,
                                        &got_ctrl_c);

            if (pc && pc->used && pc->gen == pgen) {
                u32 rem = tot - cons;
                if (rem > sizeof pc->in_buf) {
                    rem = (u32)sizeof pc->in_buf;
                }

                if (rem) {
                    memcpy(pc->in_buf, tmp + cons, rem);
                }

                pc->in_head = 0;
                pc->in_len = (u16)rem;
                pc->surr_pend = nsurr;
            }

            if (got_ctrl_c && wgot == 0) {
                if (pn && uok(pn, 4, 1)) {
                    *(u32 *)pn = 0;
                }

                return fail(ERROR_OPERATION_ABORTED);
            }
        }

        if (!uok(buf, (u64)wgot * 2ull, 1)) {
            return fail(ERROR_NOACCESS);
        }

        memcpy((void *)buf, wtmp, (usize)wgot * 2u);

        if (pn && uok(pn, 4, 1)) {
            *(u32 *)pn = wgot;
        }

        return 1;
    }

    if (a[0] != H_STDIN) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!uok(buf, (u64)n * 2, 1) || !opt_ok(pn, 4)) {
        return fail(ERROR_NOACCESS);
    }

    if (n) {
        got = file32_read_stdin(buf, n, 1);
    }

    if (pn && uok(pn, 4, 1)) {
        *(u32 *)pn = got;
    }

    return 1;
}

#define CON_WRITE_CHUNK 16384u

/* WriteConsoleA/W(h, buf, n, &written, reserved); WriteFile has the same layout. */
static u64 write_console(u64 *a, int wide)
{
    u64 h = a[0], buf = a[1], pn = a[3];
    u32 n = (u32)a[2], done = 0;
    char tmp[256];

    if (!is_con_out(h)) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (!opt_ok(pn, 4)) {
        return fail(ERROR_NOACCESS);
    }

    while (done < n) {
        u32 chunk = n - done;
        if (chunk > CON_WRITE_CHUNK) {
            chunk = CON_WRITE_CHUNK;
        }

        u64 cva = buf + ((u64)done << wide);
        if (!vm_user_fill(cva, (u64)chunk << wide, 0)) {
            if (done && pn && vm_user_fill(pn, 4, 1)) {
                *(u32 *)pn = done;
            }

            return fail(ERROR_NOACCESS);
        }

        if (!wide) {
            con_write((const char *)cva, chunk);
        } else {
            const u16 *w = (const u16 *)cva;

            /* Never split a UTF-16 surrogate pair across a chunk boundary (FIXUSER-1/FONT-1). */
            if (done + chunk < n && chunk > 1 && w[chunk - 1] >= HIGH_SURROGATE_START &&
                w[chunk - 1] <= HIGH_SURROGATE_END) {
                chunk--;
            }

            for (u32 i = 0; i < chunk;) {
                u32 k = 0;
                while (i < chunk && k + 4 <= sizeof tmp) {
                    u8 enc[4];
                    u32 used = 0;
                    u32 nb = utf16_encode_one_utf8(w + i, chunk - i, enc, &used);
                    memcpy(tmp + k, enc, nb);
                    k += nb;
                    i += used;
                }

                if (k) {
                    con_write(tmp, k);
                }
            }
        }

        done += chunk;

        if (done < n) {
            sched_yield();
            proc_check_kill();
        }
    }

    if (pn && vm_user_fill(pn, 4, 1)) {
        *(u32 *)pn = done;
    }

    return 1;
}

u64 WriteConsoleA(u64 *a)
{
    if (is_pcon_out(a[0])) {
        u64 b[5] = {a[0], a[1], a[2], a[3], 0};
        return file32_write(b);
    }

    return write_console(a, 0);
}

u64 WriteConsoleW(u64 *a)
{
    if (is_pcon_out(a[0])) {
        u64 buf = a[1], pn = a[3];
        u32 n = (u32)a[2], done = 0;

        if (!opt_ok(pn, 4)) {
            return fail(ERROR_NOACCESS);
        }

        u8 tmp[512];
        u16 cp_end_byte[128];
        u16 cp_end_wchar[128];
        int broken = 0;
        while (done < n) {
            u32 rem = n - done;
            if (rem > 120u) {
                rem = 120u;
            }

            const u16 *w = (const u16 *)(buf + (u64)done * 2ull);
            if (!vm_user_fill((u64)w, (u64)rem * 2ull, 0)) {
                if (done && pn && uok(pn, 4, 1)) {
                    *(u32 *)pn = done;
                }

                return fail(ERROR_NOACCESS);
            }

            /* Avoid splitting a surrogate pair at the batch boundary. */
            if (done + rem < n && rem > 1 && w[rem - 1] >= HIGH_SURROGATE_START &&
                w[rem - 1] <= HIGH_SURROGATE_END) {
                rem--;
            }

            u32 k = 0, i = 0, ncp = 0;
            while (i < rem && k + 4 <= sizeof tmp && ncp < 128u) {
                u8 enc[4];
                u32 used = 0;
                u32 nb = utf16_encode_one_utf8(w + i, rem - i, enc, &used);
                memcpy(tmp + k, enc, nb);
                k += nb;
                i += used;
                cp_end_byte[ncp] = (u16)k;
                cp_end_wchar[ncp] = (u16)i;
                ncp++;
            }
            u32 wr = 0;

            int wok = file32_pipe_write_kbuf(a[0], tmp, k, &wr);
            if (!wok || wr == 0) {
                broken = 1;
                break;
            }

            if (wr == k) {
                done += i;
            } else {
                u32 wwritten = 0;
                for (u32 m = 0; m < ncp; m++) {
                    if (cp_end_byte[m] <= wr) {
                        wwritten = cp_end_wchar[m];
                    } else {
                        break;
                    }
                }
                done += wwritten;
                broken = 1;
                break;
            }
        }

        if (pn && uok(pn, 4, 1)) {
            *(u32 *)pn = done;
        }

        if (broken && done == 0 && n > 0) {
            return fail(ERROR_BROKEN_PIPE);
        }

        return 1;
    }

    return write_console(a, 1);
}

u64 WriteFile(u64 *a)
{
    if (a[0] == H_NUL) {
        if (a[3] && !uok(a[3], 4, 1)) {
            return fail(ERROR_NOACCESS);
        }

        if (a[3]) {
            *(u32 *)a[3] = (u32)a[2];
        }

        return 1;
    }

    return is_con(a[0]) ? write_console(a, 0) : file32_write(a);
}

u64 GetConsoleMode(u64 *a)
{
    if (!is_con(a[0]) && !is_pcon_in(a[0]) && !is_pcon_out(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    u32 m = (a[0] == H_STDIN || is_pcon_in(a[0])) ? g_mode_in : g_mode_out;
    return uput(a[1], &m, 4) ? 1 : fail(ERROR_NOACCESS);
}

/* The mode is remembered for GetConsoleMode but has no effect. */
u64 SetConsoleMode(u64 *a)
{
    if (!is_con(a[0]) && !is_pcon_in(a[0]) && !is_pcon_out(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (a[0] == H_STDIN || is_pcon_in(a[0])) {
        g_mode_in = (u32)a[1];
    } else {
        g_mode_out = (u32)a[1];
    }

    return 1;
}

u64 GetConsoleCP(u64 *a) { return g_cp_in; }

u64 GetConsoleOutputCP(u64 *a) { return g_cp_out; }

u64 SetConsoleCP(u64 *a)
{
    if (!(u32)a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    g_cp_in = (u32)a[0];
    return 1;
}

u64 SetConsoleOutputCP(u64 *a)
{
    if (!(u32)a[0]) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    g_cp_out = (u32)a[0];
    return 1;
}

u64 SetConsoleTitleA(u64 *a)
{
    char buf[128];

    if (ucopy(a[0], 0, buf, sizeof buf) < 0) {
        return fail(ERROR_NOACCESS);
    }

    con_set_title(buf);
    return 1;
}

u64 SetConsoleTitleW(u64 *a)
{
    char buf[128];

    if (ucopy(a[0], 1, buf, sizeof buf) < 0) {
        return fail(ERROR_NOACCESS);
    }

    con_set_title(buf);
    return 1;
}

u64 SetConsoleCtrlHandler(u64 *a)
{
    u64 fn = a[0];
    int add = (u32)a[1] != 0;

    if (!g_proc) {
        return 0;
    }

    if (fn == 0) {
        g_proc->w.ctrl_c_ignored = (u8)(add ? 1 : 0);
        return 1;
    }

    if (add) {
        u64 min_va = IS_WOW64 ? WOW64_USER_MIN : USER_MIN;
        if (fn < min_va || !uok(fn, 1, 0)) {
            return fail(ERROR_NOACCESS);
        }

        if (g_proc->w.n_ctrl_handlers >= (u32)ARRAY_LEN(g_proc->w.ctrl_handlers)) {
            static int s_ch_full_logged;
            static u64 s_ch_full_tick;
            static u32 s_ch_full_sup;

            if (!s_ch_full_logged || g_ticks - s_ch_full_tick >= 5000u) {
                kprintf("console: ctrl handler table full (%u) for %s (pid %u)%s\n",
                        (u32)ARRAY_LEN(g_proc->w.ctrl_handlers), g_proc->name, g_proc->pid,
                        s_ch_full_sup ? " (rate-limited)" : "");
                s_ch_full_logged = 1;
                s_ch_full_tick = g_ticks;
                s_ch_full_sup = 0;
            } else {
                s_ch_full_sup++;
            }

            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        g_proc->w.ctrl_handlers[g_proc->w.n_ctrl_handlers++] = fn;
        return 1;
    }

    for (u32 i = g_proc->w.n_ctrl_handlers; i > 0; i--) {
        if (g_proc->w.ctrl_handlers[i - 1] == fn) {
            u32 idx = i - 1;
            if (idx + 1 < g_proc->w.n_ctrl_handlers) {
                memmove(&g_proc->w.ctrl_handlers[idx], &g_proc->w.ctrl_handlers[idx + 1],
                        (usize)(g_proc->w.n_ctrl_handlers - 1u - idx) * sizeof(u64));
            }

            g_proc->w.n_ctrl_handlers--;
            g_proc->w.ctrl_handlers[g_proc->w.n_ctrl_handlers] = 0;
            return 1;
        }
    }
    return fail(ERROR_INVALID_PARAMETER);
}

u64 SetConsoleTextAttribute(u64 *a)
{
    if (!is_con_out(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    con_set_attr((u8)a[1]);
    return 1;
}

/* CONSOLE_SCREEN_BUFFER_INFO: dwSize, dwCursorPosition, wAttributes,
   srWindow, dwMaximumWindowSize = 11 16-bit fields, 22 bytes. */
u64 GetConsoleScreenBufferInfo(u64 *a)
{
    u32 cols = 80, rows = 25, x = 0, y = 0;

    if (is_pcon_out(a[0])) {
        int slot = file32_pipe_get_pcon(a[0]);
        if (slot >= 0 && slot < MAX_PCON && s_pcons[slot].used) {
            cols = s_pcons[slot].cols;
            rows = s_pcons[slot].rows;
        }

        u16 b[11] = {(u16)cols,
                     (u16)rows,
                     0,
                     0,
                     FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE,
                     0,
                     0,
                     (u16)(cols ? cols - 1 : 0),
                     (u16)(rows ? rows - 1 : 0),
                     (u16)cols,
                     (u16)rows};
        return uput(a[1], b, sizeof(WinConsoleScreenBufferInfo)) ? 1 : fail(ERROR_NOACCESS);
    }

    if (!is_con_out(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    con_get_size(&cols, &rows);
    con_get_cursor(&x, &y);
    u16 b[11] = {(u16)cols, (u16)rows,       (u16)x,          (u16)y,    con_get_attr(), 0,
                 0,         (u16)(cols - 1), (u16)(rows - 1), (u16)cols, (u16)rows};
    return uput(a[1], b, sizeof(WinConsoleScreenBufferInfo)) ? 1 : fail(ERROR_NOACCESS);
}

/* COORD by value: X in bits 0..15, Y in bits 16..31. */
u64 SetConsoleCursorPosition(u64 *a)
{
    u32 cols, rows;
    i16 x = (i16)(a[1] & 0xFFFF), y = (i16)((a[1] >> 16) & 0xFFFF);

    if (!is_con_out(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    con_get_size(&cols, &rows);

    if (x < 0 || y < 0 || (u32)x >= cols || (u32)y >= rows) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    con_set_cursor((u32)x, (u32)y);
    return 1;
}

/* -------------------------------------------------------------- files */

u64 GetFileType(u64 *a)
{
    if (is_con(a[0]) || a[0] == H_NUL) {
        return FILE_TYPE_CHAR;
    }

    if (file32_is_pipe(a[0])) {
        return FILE_TYPE_PIPE;
    }

    if (file32_is_file(a[0])) {
        return FILE_TYPE_DISK;
    }

    return fail(ERROR_INVALID_HANDLE); /* FILE_TYPE_UNKNOWN */
}

u64 FlushFileBuffers(u64 *a)
{
    if (is_con(a[0]) || a[0] == H_NUL || file32_is_pipe(a[0])) {
        return 1;
    }

    if (!file32_is_file(a[0])) {
        return fail(ERROR_INVALID_HANDLE);
    }

    return fs_sync() == FS_OK || !fs_mounted() ? 1 : fail(ERROR_IO_DEVICE);
}

u64 CloseHandle(u64 *a)
{
    if (a[0] >= H_SNAP0 && !((a[0] - H_SNAP0) & 3) && (a[0] - H_SNAP0) / 4 < MAX_SNAPS) {
        u64 slot = (a[0] - H_SNAP0) / 4;
        if (!s_snaps[slot].used || s_snaps[slot].owner != g_proc) {
            return fail(ERROR_INVALID_HANDLE);
        }

        s_snaps[slot].used = 0;
        s_snaps[slot].owner = NULL;
        return 1;
    }

    if (sync_close(a[0]) || a[0] == H_THREAD_SELF) {
        return 1; /* sync32.c's handles + H_PROC0; GetCurrentThread() */
    }

    if (a[0] >= 0x61000ull && a[0] < 0x68000ull) {
        return 1; /* dummy job/power/token pseudo-handles */
    }

    if (iocp_close(a[0])) {
        return 1;
    }

    if (file32_close(a[0])) {
        return 1;
    }

    return is_con(a[0]) || a[0] == H_NUL || a[0] == H_PROCESS ? 1 : fail(ERROR_INVALID_HANDLE);
}

#define PROCESS_DUP_HANDLE 0x0040u

static Process *resolve_proc_handle(u64 h)
{
    if (h == H_PROCESS) {
        return g_proc;
    }

    u32 pid = sync_get_proc_id(h);
    if (!pid) {
        return NULL;
    }

    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i] && g_procs[i]->pid == pid && g_procs[i]->state == P_RUNNING &&
            !g_procs[i]->exiting) {
            return g_procs[i];
        }
    }
    return NULL;
}

u64 DuplicateHandle(u64 *a)
{
    u64 src = a[1];
    u32 opts = (u32)a[6];
    u32 inherit = (u32)a[5] != 0 ? 1u : 0u;

    Process *src_p = resolve_proc_handle(a[0]);
    if (!src_p) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (src_p != g_proc && !(sync_proc_handle_access(a[0]) & PROCESS_DUP_HANDLE)) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (!a[3]) {
        if (opts & DUPLICATE_CLOSE_SOURCE) {
            if (src_p == g_proc) {
                u64 ch[1] = {src};
                CloseHandle(ch);
            } else {
                if (!proc_pin(src_p)) {
                    return fail(ERROR_INVALID_HANDLE);
                }

                file32_close_in(src_p, src);
                proc_unpin(src_p);
            }

            return 1;
        }

        return fail(ERROR_NOACCESS);
    }

    Process *dst_p = resolve_proc_handle(a[2]);
    if (!dst_p) {
        return fail(ERROR_INVALID_HANDLE);
    }

    if (dst_p != g_proc && !(sync_proc_handle_access(a[2]) & PROCESS_DUP_HANDLE)) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (!uok(a[3], 8, 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (src_p != g_proc || dst_p != g_proc) {
        int pin_src = (src_p != g_proc);
        int pin_dst = (dst_p != g_proc && dst_p != src_p);

        if (pin_src && !proc_pin(src_p)) {
            return fail(ERROR_INVALID_HANDLE);
        }

        if (pin_dst && !proc_pin(dst_p)) {
            if (pin_src) {
                proc_unpin(src_p);
            }

            return fail(ERROR_INVALID_HANDLE);
        }

        u64 dup_h = 0;

        int r = file32_dup_between(src_p, dst_p, src, (u32)a[4], opts, &dup_h);
        if (r > 0) {
            file32_set_handle_info_in(dst_p, dup_h, HANDLE_FLAG_INHERIT, inherit);

            if (!uok(a[3], 8, 1)) {
                file32_close_in(dst_p, dup_h);

                if (pin_dst) {
                    proc_unpin(dst_p);
                }

                if (pin_src) {
                    proc_unpin(src_p);
                }

                return fail(ERROR_NOACCESS);
            }

            *(u64 *)a[3] = dup_h;

            if (pin_dst) {
                proc_unpin(dst_p);
            }

            if (pin_src) {
                proc_unpin(src_p);
            }

            return 1;
        }

        if (r < 0) {
            if (pin_dst) {
                proc_unpin(dst_p);
            }

            if (pin_src) {
                proc_unpin(src_p);
            }

            return 0;
        }

        if (pin_dst) {
            proc_unpin(dst_p);
        }

        if (pin_src) {
            proc_unpin(src_p);
        }

        if (is_con(src) || src == H_NUL) {
            if (!uok(a[3], 8, 1)) {
                return fail(ERROR_NOACCESS);
            }

            *(u64 *)a[3] = src;
            return 1;
        }

        return fail(ERROR_INVALID_HANDLE);
    }

    if (src == H_PROCESS) {
        u64 ph = sync_open_proc_handle(g_proc->pid);
        if (!ph) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        *(u64 *)a[3] = ph;
        return 1;
    }

    if (src == H_THREAD_SELF) {
        u64 th = sync_dup_self_thread();
        if (!th) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        *(u64 *)a[3] = th;
        return 1;
    }

    u64 dup_h = src;

    int mr = file32_dup_map(src, (u32)a[4], opts, &dup_h);
    if (mr < 0) {
        return 0;
    }

    if (mr > 0) {
        file32_set_handle_info(dup_h, HANDLE_FLAG_INHERIT, inherit);
        *(u64 *)a[3] = dup_h;
        return 1;
    }

    /* Same-process pipes get a distinct handle slot so bInheritHandle never mutates the original.
     */
    if (file32_is_pipe(src)) {
        int pr = file32_dup_between(g_proc, g_proc, src, (u32)a[4], opts, &dup_h);
        if (pr < 0) {
            return 0;
        }

        if (pr > 0) {
            file32_set_handle_info(dup_h, HANDLE_FLAG_INHERIT, inherit);
            *(u64 *)a[3] = dup_h;
            return 1;
        }
    }

    if (!(opts & DUPLICATE_CLOSE_SOURCE)) {
        if (!file32_dup(src)) {
            sync_dup(src);
        }
    }

    if ((opts & DUPLICATE_CLOSE_SOURCE) || inherit) {
        file32_set_handle_info(src, HANDLE_FLAG_INHERIT, inherit);
    }

    *(u64 *)a[3] = src;
    return 1;
}
