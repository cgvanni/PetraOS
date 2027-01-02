/* input.c -- PS/2 keyboard and mouse (i8042), serial input, and the
 * consoles' input queues.
 *
 * The IRQ handlers decode raw bytes into InputEvents. Once the desktop runs
 * they go to the window manager, which sends keystrokes for a terminal back
 * through input_push() into the queue of that terminal's console; before
 * that (and for the serial port, always) characters go straight into the
 * queue of console 0.
 */
#include "gui.h"

#define ST_AUX               0x20 /* the waiting byte is from the mouse */
#define I8042_CMD_CTL_RCTR   0x20
#define I8042_CMD_CTL_WCTR   0x60
#define I8042_CMD_AUX_ENABLE 0xA8
#define I8042_CMD_KBD_ENABLE 0xAE
#define I8042_CMD_AUX_SEND   0xD4
#define I8042_CTR_KBDDIS     0x10
#define I8042_CTR_AUXDIS     0x20

u8 g_keydown[256];

/* ------------------------------------------------------ console queue */

#define IN_BUF_CAP  4096u
#define IN_BUF_MASK (IN_BUF_CAP - 1u)
#define RL_HIST_MAX 64
#define RL_LINE_MAX 512

typedef struct RlHistory {
    char items[RL_HIST_MAX][RL_LINE_MAX];
    int count;
} RlHistory;

/* The input side of one console. Console 0's is static (it is fed before
   mm_init); the others are allocated by input_open. */
typedef struct ConIn {
    u8 buf[IN_BUF_CAP]; /* also the sched_block channel of its readers */
    u32 head, tail;
    int in_readline;
    volatile int ctrl_c; /* set by input_ctrl_c when no process was killed */
    int hung_up;         /* its terminal closes: every read returns -1 */
    struct Process *fg;  /* the process its shell waits for */
    RlHistory shell_hist, app_hist;
    u32 app_hist_owner;
} ConIn;
#define CONIN_PAGES ((sizeof(ConIn) + PAGE_SIZE - 1) / PAGE_SIZE)

static ConIn s_in0;
static ConIn *s_in[MAX_CONSOLES] = {&s_in0};

static ConIn *in_of(int id) { return id >= 0 && id < MAX_CONSOLES ? s_in[id] : NULL; }

/* The caller's console always has an input queue: con_open makes it before
   the console, con_close frees it after. */
static ConIn *in_cur(void) { return s_in[con_current_id()]; }

int input_open(int id)
{
    if (id <= 0 || id >= MAX_CONSOLES || s_in[id]) {
        return 0;
    }

    ConIn *in = pages_alloc(CONIN_PAGES, 1);
    if (!in) {
        return 0;
    }

    s_in[id] = in;
    return 1;
}

void input_close(int id)
{
    ConIn *in = id > 0 ? in_of(id) : NULL;
    if (!in) {
        return;
    }

    s_in[id] = NULL;
    pages_free(in, CONIN_PAGES);
}

int input_in_readline(int id)
{
    ConIn *in = in_of(id);
    return in ? in->in_readline : 0;
}

void input_push(int id, char c)
{
    ConIn *in = in_of(id);
    if (!in) {
        return;
    }

    u32 next = (in->head + 1u) & IN_BUF_MASK;
    if (next == in->tail) {
        return; /* full: drop */
    }

    in->buf[in->head] = (u8)c;
    in->head = next;
    sched_wake(in->buf);
}

/* Like a tty interrupt: discards type-ahead, kills the program the shell is
   waiting for, or interrupts the shell's own line editor. */
void input_ctrl_c(int id)
{
    ConIn *in = in_of(id);
    if (!in) {
        return;
    }

    in->tail = in->head;

    if (in->fg) {
        int prev = con_select(id);
        kprintf("^C\n");
        con_select(prev);
        proc_kill(in->fg, STATUS_CONTROL_C_EXIT);
    } else {
        in->ctrl_c = 1;
        sched_wake(in->buf);
    }
}

void input_hangup(int id)
{
    ConIn *in = in_of(id);
    if (!in) {
        return;
    }

    in->hung_up = 1;
    in->ctrl_c = 1;
    sched_wake(in->buf);
}

int input_hung_up(int id)
{
    ConIn *in = in_of(id);
    return in ? in->hung_up : 0;
}

int input_interrupted(void) { return in_cur()->ctrl_c; }

void input_clear_interrupt(void)
{
    ConIn *in = in_cur();
    if (!in->hung_up) {
        in->ctrl_c = 0;
    }
}

void input_set_fg(struct Process *p) { in_cur()->fg = p; }

void input_proc_exit(struct Process *p)
{
    for (int i = 0; i < MAX_CONSOLES; i++) {
        if (s_in[i] && s_in[i]->fg == p) {
            s_in[i]->fg = NULL;
        }
    }
}

int input_trygetc(void)
{
    ConIn *in = in_cur();
    if (in->head == in->tail) {
        return -1;
    }

    int c = in->buf[in->tail];
    in->tail = (in->tail + 1u) & IN_BUF_MASK;
    return c;
}

int input_peek(u32 i)
{
    ConIn *in = in_cur();
    if (i >= ((in->head - in->tail) & IN_BUF_MASK)) {
        return -1;
    }

    return in->buf[(in->tail + i) & IN_BUF_MASK];
}

u32 input_count(void)
{
    ConIn *in = in_cur();
    return (in->head - in->tail) & IN_BUF_MASK;
}

void input_flush(void)
{
    ConIn *in = in_cur();
    in->tail = in->head;
}

int input_getc(void)
{
    for (;;) {
        proc_check_kill();

        ConIn *in = in_cur(); /* again after a wait: proc_console_close may move the caller */
        if (in->ctrl_c || in->hung_up) {
            return -1;
        }

        int c = input_trygetc();
        if (c >= 0) {
            return c;
        }

        sched_block(in->buf, 0);
        proc_check_kill();
    }
}

static InputTabCb s_tab_cb;

void input_set_tab_cb(InputTabCb cb) { s_tab_cb = cb; }

static void rl_sync_origin(u32 *start_y, u64 *base_scroll)
{
    u64 sc = con_scroll_count();
    if (sc > *base_scroll) {
        u64 d = sc - *base_scroll;
        *start_y = (d <= *start_y) ? (*start_y - (u32)d) : 0;
        *base_scroll = sc;
    }
}

static void rl_redraw(u32 start_x, u32 *start_y, u64 *base_scroll, const char *buf, usize len,
                      usize cur, usize *drawn_len)
{
    u32 cols = 80, rows = 25;
    con_get_size(&cols, &rows);

    if (!cols) {
        cols = 80;
    }

    if (!rows) {
        rows = 25;
    }

    rl_sync_origin(start_y, base_scroll);

    if (*start_y >= rows) {
        *start_y = rows - 1;
    }

    /* Move back to the prompt's input start and render the new line cleanly. */
    con_set_cursor(start_x, *start_y);

    if (len) {
        con_write(buf, len);
    }

    rl_sync_origin(start_y, base_scroll);

    /* Erase any trailing characters left over from a longer previous line. */
    if (*drawn_len > len) {
        usize erase = *drawn_len - len;
        u32 cx = 0, cy = 0;
        con_get_cursor(&cx, &cy);
        u32 rem_rows = (cy < rows) ? (rows - 1 - cy) : 0;

        usize max_cells = (usize)rem_rows * cols + (cols - cx);
        if (max_cells > 0 && erase >= max_cells) {
            erase = max_cells - 1;
        }

        for (usize i = 0; i < erase; i++) {
            con_putc(' ');
        }
        rl_sync_origin(start_y, base_scroll);
    }

    u32 cx = (u32)((start_x + cur) % cols);

    u32 cy = *start_y + (u32)((start_x + cur) / cols);
    if (cy >= rows) {
        cy = rows - 1;
    }

    con_set_cursor(cx, cy);
    *drawn_len = len;
}

static char s_rl_paste_buf[1024];

static int rl_is_word(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '_';
}

static void rl_update_sel(u32 sx, u32 sy, i64 sel_anchor, usize cur)
{
    if (sel_anchor < 0 || (usize)sel_anchor == cur) {
        if (con_has_sel() == CON_SEL_LINE) {
            con_clear_sel();
        }

        return;
    }

    u32 cols = 80, rows = 25;
    con_get_size(&cols, &rows);

    if (!cols) {
        cols = 80;
    }

    usize a = (usize)sel_anchor < cur ? (usize)sel_anchor : cur;
    usize b = (usize)sel_anchor < cur ? cur : (usize)sel_anchor;
    u64 base = con_live_abs_row(sy);
    u64 r0 = base + (u64)((sx + a) / cols);
    u32 c0 = (u32)((sx + a) % cols);
    u64 r1 = base + (u64)((sx + b) / cols);
    u32 c1 = (u32)((sx + b) % cols);
    con_set_sel(CON_SEL_LINE, r0, c0, r1, c1);
}

static void rl_move_cur(u32 sx, u32 *sy, u64 *base_scroll, usize next_cur, int keep_sel,
                        i64 *sel_anchor, usize *cur)
{
    u32 cols = 80, rows = 25;
    rl_sync_origin(sy, base_scroll);
    con_get_size(&cols, &rows);

    if (!cols) {
        cols = 80;
    }

    if (!rows) {
        rows = 25;
    }

    if (keep_sel) {
        if (*sel_anchor < 0) {
            *sel_anchor = (i64)*cur;
        }
    } else {
        *sel_anchor = -1;
    }

    *cur = next_cur;
    u32 cx = (u32)((sx + *cur) % cols);

    u32 cy = *sy + (u32)((sx + *cur) / cols);
    if (cy >= rows) {
        cy = rows - 1;
    }

    con_set_cursor(cx, cy);
    rl_update_sel(sx, *sy, *sel_anchor, *cur);
}

static int rl_del_sel(char *buf, usize *n, usize *cur, i64 *sel_anchor)
{
    if (*sel_anchor < 0 || (usize)*sel_anchor == *cur) {
        *sel_anchor = -1;

        if (con_has_sel() == CON_SEL_LINE) {
            con_clear_sel();
        }

        return 0;
    }

    usize a = (usize)*sel_anchor < *cur ? (usize)*sel_anchor : *cur;

    usize b = (usize)*sel_anchor < *cur ? *cur : (usize)*sel_anchor;
    if (b < *n) {
        memmove(buf + a, buf + b, *n - b);
    }

    *n -= (b - a);
    *cur = a;
    *sel_anchor = -1;

    if (con_has_sel() == CON_SEL_LINE) {
        con_clear_sel();
    }

    return 1;
}

static i64 readline_impl(char *buf, usize cap, ConIn *in, RlHistory *hist, int use_tab)
{
    usize n = 0, cur = 0, drawn = 0;
    i64 sel_anchor = -1;
    u32 sx = 0, sy = 0, cols = 80, rows = 25;
    int hpos = hist->count;
    con_get_cursor(&sx, &sy);
    con_get_size(&cols, &rows);
    u64 base_scroll = con_scroll_count();
    in->in_readline++;
    for (;;) {
        int c = input_getc();
        if (c < 0 || c == '\n') {
            if (con_has_sel() == CON_SEL_LINE) {
                con_clear_sel();
            }

            in->in_readline--;

            if (cap) {
                buf[n] = 0;
            }

            if (c < 0) {
                return -1;
            }

            if (n > 0 && n < RL_LINE_MAX &&
                (hist->count == 0 || kstrcmp(hist->items[hist->count - 1], buf) != 0)) {
                if (hist->count < RL_HIST_MAX) {
                    kstrlcpy(hist->items[hist->count++], buf, RL_LINE_MAX);
                } else {
                    memmove(hist->items[0], hist->items[1], (RL_HIST_MAX - 1) * RL_LINE_MAX);
                    kstrlcpy(hist->items[RL_HIST_MAX - 1], buf, RL_LINE_MAX);
                }
            }

            rl_sync_origin(&sy, &base_scroll);
            con_get_size(&cols, &rows);

            if (cur < n && cols > 0) {
                u32 end_cx = (u32)((sx + n) % cols);

                u32 end_cy = sy + (u32)((sx + n) / cols);
                if (end_cy >= rows) {
                    end_cy = rows - 1;
                }

                con_set_cursor(end_cx, end_cy);
            }

            con_putc('\n');
            return (i64)n;
        }

        if (c == '\t' && use_tab && s_tab_cb) {
            int listed = 0;
            sel_anchor = -1;

            if (con_has_sel() == CON_SEL_LINE) {
                con_clear_sel();
            }

            if (cap) {
                buf[n] = 0;
            }

            if (s_tab_cb(buf, cap, &n, &cur, &listed)) {
                if (listed) {
                    con_get_cursor(&sx, &sy);
                    base_scroll = con_scroll_count();
                    drawn = 0;
                }

                rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
            }

            continue;
        }

        if (c == KEY_UP || c == KEY_DOWN) { /* Up / Down history */
            if (!hist->count) {
                continue;
            }

            if (c == KEY_UP) {
                if (hpos > 0) {
                    hpos--;
                } else {
                    continue;
                }
            } else {
                if (hpos < hist->count) {
                    hpos++;
                } else if (n == 0) {
                    continue; /* already empty at newest */
                }
            }

            sel_anchor = -1;

            if (con_has_sel() == CON_SEL_LINE) {
                con_clear_sel();
            }

            const char *src = hpos < hist->count ? hist->items[hpos] : "";

            n = kstrlen(src);
            if (cap && n >= cap) {
                n = cap - 1;
            }

            memcpy(buf, src, n);
            cur = n;
            rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
        } else if (c == KEY_LEFT || c == KEY_SLEFT) {
            int keep = (c == KEY_SLEFT);
            if (!keep && sel_anchor >= 0 && (usize)sel_anchor != cur) {
                usize a = (usize)sel_anchor < cur ? (usize)sel_anchor : cur;
                rl_move_cur(sx, &sy, &base_scroll, a, 0, &sel_anchor, &cur);
            } else if (cur > 0) {
                rl_move_cur(sx, &sy, &base_scroll, cur - 1, keep, &sel_anchor, &cur);
            } else if (!keep && sel_anchor >= 0) {
                rl_move_cur(sx, &sy, &base_scroll, cur, 0, &sel_anchor, &cur);
            }
        } else if (c == KEY_RIGHT || c == KEY_SRIGHT) {
            int keep = (c == KEY_SRIGHT);
            if (!keep && sel_anchor >= 0 && (usize)sel_anchor != cur) {
                usize b = (usize)sel_anchor < cur ? cur : (usize)sel_anchor;
                rl_move_cur(sx, &sy, &base_scroll, b, 0, &sel_anchor, &cur);
            } else if (cur < n) {
                rl_move_cur(sx, &sy, &base_scroll, cur + 1, keep, &sel_anchor, &cur);
            } else if (!keep && sel_anchor >= 0) {
                rl_move_cur(sx, &sy, &base_scroll, cur, 0, &sel_anchor, &cur);
            }
        } else if (c == KEY_CLEFT || c == KEY_CSLEFT) {
            usize p = cur;
            while (p > 0 && !rl_is_word(buf[p - 1])) {
                p--;
            }
            while (p > 0 && rl_is_word(buf[p - 1])) {
                p--;
            }
            rl_move_cur(sx, &sy, &base_scroll, p, c == KEY_CSLEFT, &sel_anchor, &cur);
        } else if (c == KEY_CRIGHT || c == KEY_CSRIGHT) {
            usize p = cur;
            while (p < n && rl_is_word(buf[p])) {
                p++;
            }
            while (p < n && !rl_is_word(buf[p])) {
                p++;
            }
            rl_move_cur(sx, &sy, &base_scroll, p, c == KEY_CSRIGHT, &sel_anchor, &cur);
        } else if (c == KEY_HOME || c == KEY_SHOME) {
            rl_move_cur(sx, &sy, &base_scroll, 0, c == KEY_SHOME, &sel_anchor, &cur);
        } else if (c == KEY_END || c == KEY_SEND) {
            rl_move_cur(sx, &sy, &base_scroll, n, c == KEY_SEND, &sel_anchor, &cur);
        } else if (c == KEY_SEL_ALL) {
            if (n > 0) {
                sel_anchor = 0;
                rl_move_cur(sx, &sy, &base_scroll, n, 1, &sel_anchor, &cur);
            }
        } else if (c == 0x1B) { /* Esc: clear line selection */
            if (sel_anchor >= 0) {
                sel_anchor = -1;
                rl_update_sel(sx, sy, sel_anchor, cur);
            }
        } else if (c == KEY_COPY || c == KEY_CUT) {
            if (sel_anchor >= 0 && (usize)sel_anchor != cur) {
                usize a = (usize)sel_anchor < cur ? (usize)sel_anchor : cur;
                usize b = (usize)sel_anchor < cur ? cur : (usize)sel_anchor;
                clip_set_text(buf + a, (u32)(b - a));

                if (c == KEY_CUT) {
                    rl_del_sel(buf, &n, &cur, &sel_anchor);
                    rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
                }
            }
        } else if (c == KEY_PASTE) {
            u32 pn = clip_get_text(s_rl_paste_buf, (u32)sizeof s_rl_paste_buf);
            /* Trim trailing CR/LF so pasted single-line commands do not auto-run. */
            while (pn > 0 && (s_rl_paste_buf[pn - 1] == '\n' || s_rl_paste_buf[pn - 1] == '\r')) {
                pn--;
            }
            u32 clean = 0;
            for (u32 i = 0; i < pn; i++) {
                char ch = s_rl_paste_buf[i];
                if (ch == '\r') {
                    continue;
                }

                if (ch == '\n' || ch == '\t') {
                    ch = ' ';
                }

                if (ch >= 32 && ch < 127) {
                    s_rl_paste_buf[clean++] = ch;
                }
            }

            if (clean > 0) {
                rl_del_sel(buf, &n, &cur, &sel_anchor);
                usize avail = (cap > 1 + n) ? (cap - 1 - n) : 0;

                usize ins = clean < avail ? (usize)clean : avail;
                if (ins > 0) {
                    if (cur < n) {
                        memmove(buf + cur + ins, buf + cur, n - cur);
                    }

                    memcpy(buf + cur, s_rl_paste_buf, ins);
                    n += ins;
                    cur += ins;
                }

                rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
            }
        } else if (c == KEY_DEL) { /* Delete */
            if (rl_del_sel(buf, &n, &cur, &sel_anchor)) {
                rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
            } else if (cur < n) {
                memmove(buf + cur, buf + cur + 1, n - cur - 1);
                n--;
                rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
            }
        } else if (c == '\b') {
            if (rl_del_sel(buf, &n, &cur, &sel_anchor)) {
                rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
            } else if (cur > 0) {
                if (cur == n) {
                    n--;
                    cur--;
                    drawn = n;
                    con_write("\b \b", 3);
                    rl_sync_origin(&sy, &base_scroll);
                } else {
                    memmove(buf + cur - 1, buf + cur, n - cur);
                    n--;
                    cur--;
                    rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
                }
            }
        } else if (c >= 32 && c < 127) {
            int had_sel = rl_del_sel(buf, &n, &cur, &sel_anchor);

            if (n + 1 < cap) {
                if (!had_sel && cur == n) {
                    buf[n++] = (char)c;
                    cur = n;
                    drawn = n;
                    con_putc((char)c);
                    rl_sync_origin(&sy, &base_scroll);
                } else {
                    memmove(buf + cur + 1, buf + cur, n - cur);
                    buf[cur++] = (char)c;
                    n++;
                    rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
                }
            } else if (had_sel) {
                rl_redraw(sx, &sy, &base_scroll, buf, n, cur, &drawn);
            }
        }
    }
}

i64 input_readline(char *buf, usize cap)
{
    ConIn *in = in_cur();
    return readline_impl(buf, cap, in, &in->shell_hist, 1);
}

i64 input_readline_app(char *buf, usize cap, u32 owner_id)
{
    ConIn *in = in_cur();
    if (owner_id != in->app_hist_owner) {
        in->app_hist_owner = owner_id;
        in->app_hist.count = 0;
    }

    return readline_impl(buf, cap, in, &in->app_hist, 0);
}

/* ------------------------------------------------------------ i8042 */

static int wait_write(void)
{
    for (int i = 0; i < 100000; i++) {
        if (!(__inbyte(KBD_STATUS) & ST_IN_FULL)) {
            return 1;
        }
    }
    return 0;
}

static int wait_read(void)
{
    for (int i = 0; i < 100000; i++) {
        if (__inbyte(KBD_STATUS) & ST_OUT_FULL) {
            return 1;
        }
    }
    return 0;
}

static void flush(void)
{
    /* bounded: a missing controller reads 0xFF and looks permanently full */
    for (int i = 0; i < 64 && (__inbyte(KBD_STATUS) & ST_OUT_FULL); i++) {
        __inbyte(KBD_DATA);
    }
}

static int command(u8 cmd)
{
    if (!wait_write()) {
        return 0;
    }

    __outbyte(KBD_STATUS, cmd);
    return 1;
}

/* Send a byte to the mouse and return its reply (0xFA = ACK), or -1. */
static int mouse_cmd(u8 b)
{
    if (!command(I8042_CMD_AUX_SEND) || !wait_write()) {
        return -1; /* D4: next data byte goes to port 2 */
    }

    __outbyte(KBD_DATA, b);
    return wait_read() ? __inbyte(KBD_DATA) : -1;
}

static int s_mouse_bytes; /* packet size: 0 no mouse, 3 plain, 4 with wheel */

void input_init(void)
{
    flush();

    if (!command(I8042_CMD_CTL_RCTR) || !wait_read()) {
        return; /* read config byte */
    }

    u8 cfg = __inbyte(KBD_DATA);
    cfg |= 0x43; /* IRQ1 + IRQ12 on, translate keyboard to set 1 */
    cfg &= (u8) ~(I8042_CTR_KBDDIS | I8042_CTR_AUXDIS); /* both clocks enabled */
    command(I8042_CMD_AUX_ENABLE);                      /* enable the second port */

    if (!command(I8042_CMD_CTL_WCTR) || !wait_write()) {
        return; /* write config byte */
    }

    __outbyte(KBD_DATA, cfg);
    command(I8042_CMD_KBD_ENABLE); /* enable the first port */
    flush();

    if (mouse_cmd(0xF6) == 0xFA) { /* defaults */
        /* The magic sample-rate sequence 200, 100, 80 turns on the wheel
           (IntelliMouse): the device ID then reads 3 and packets grow to 4 bytes. */
        static const u8 knock[6] = {0xF3, 200, 0xF3, 100, 0xF3, 80};
        for (int i = 0; i < 6; i++) {
            mouse_cmd(knock[i]);
        }
        s_mouse_bytes = 3;

        if (mouse_cmd(0xF2) == 0xFA && wait_read() && __inbyte(KBD_DATA) == 3) {
            s_mouse_bytes = 4;
        }

        mouse_cmd(0xF3); /* 200 reports per second */
        mouse_cmd(200);
        mouse_cmd(0xF4); /* start streaming */
    }

    flush();
}

/* -------------------------------------------------------- keyboard */

/* Scancode set 1 -> ASCII (US layout), make codes 0x00..0x53.
   0 = no character (modifiers, function keys). Keypad assumes NumLock on. */
static const char k_plain[0x54] = {
    0,    27,  '1', '2',  '3',  '4', '5',  '6',  /* 0x00 */
    '7',  '8', '9', '0',  '-',  '=', '\b', '\t', /* 0x08 */
    'q',  'w', 'e', 'r',  't',  'y', 'u',  'i',  /* 0x10 */
    'o',  'p', '[', ']',  '\n', 0,   'a',  's',  /* 0x18  0x1D = Ctrl */
    'd',  'f', 'g', 'h',  'j',  'k', 'l',  ';',  /* 0x20 */
    '\'', '`', 0,   '\\', 'z',  'x', 'c',  'v',  /* 0x28  0x2A = LShift */
    'b',  'n', 'm', ',',  '.',  '/', 0,    '*',  /* 0x30  0x36 = RShift */
    0,    ' ', 0,   0,    0,    0,   0,    0,    /* 0x38  Alt, Space, Caps, F1.. */
    0,    0,   0,   0,    0,    0,   0,    '7',  /* 0x40  ..F10, NumLock, ScrLock */
    '8',  '9', '-', '4',  '5',  '6', '+',  '1',  /* 0x48 */
    '2',  '3', '0', '.',                         /* 0x50 */
};
static const char k_shift[0x54] = {
    0,   27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')',  '_', '+', '\b', '\t', 'Q',
    'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', 0,   'A', 'S',  'D',  'F',
    'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0,   '|', 'Z', 'X',  'C', 'V', 'B',  'N',  'M',
    '<', '>', '?', 0,   '*', 0,   ' ', 0,   0,   0,   0,   0,    0,   0,   0,    0,    0,
    0,   0,   0,   '7', '8', '9', '-', '4', '5', '6', '+', '1',  '2', '3', '0',  '.',
};
/* Scancode -> Windows virtual-key code. */
static const u8 k_vk[0x59] = {
    0,    0x1B, '1',  '2',  '3',  '4',  '5',  '6',  /* 0x00 */
    '7',  '8',  '9',  '0',  0xBD, 0xBB, 0x08, 0x09, /* 0x08  - = Back Tab */
    'Q',  'W',  'E',  'R',  'T',  'Y',  'U',  'I',  /* 0x10 */
    'O',  'P',  0xDB, 0xDD, 0x0D, 0x11, 'A',  'S',  /* 0x18  [ ] Enter Ctrl */
    'D',  'F',  'G',  'H',  'J',  'K',  'L',  0xBA, /* 0x20  ; */
    0xDE, 0xC0, 0x10, 0xDC, 'Z',  'X',  'C',  'V',  /* 0x28  ' ` Shift \ */
    'B',  'N',  'M',  0xBC, 0xBE, 0xBF, 0x10, 0x6A, /* 0x30  , . / Shift KP* */
    0x12, 0x20, 0x14, 0x70, 0x71, 0x72, 0x73, 0x74, /* 0x38  Alt Space Caps F1..F5 */
    0x75, 0x76, 0x77, 0x78, 0x79, 0x90, 0x91, 0x67, /* 0x40  F6..F10 NumLock Scroll KP7 */
    0x68, 0x69, 0x6D, 0x64, 0x65, 0x66, 0x6B, 0x61, /* 0x48  KP8 KP9 KP- KP4 KP5 KP6 KP+ KP1 */
    0x62, 0x63, 0x60, 0x6E, 0,    0,    0,    0x7A, /* 0x50  KP2 KP3 KP0 KP. .. F11 */
    0x7B,                                           /* 0x58  F12 */
};

static u8 ext_vk(u8 sc) /* E0-prefixed scancodes */
{
    switch (sc) {
    case 0x1C: return VK_RETURN;   /* keypad Enter */
    case 0x1D: return VK_CONTROL;  /* right Ctrl */
    case 0x35: return VK_DIVIDE;   /* keypad / */
    case 0x37: return VK_SNAPSHOT; /* PrintScreen */
    case 0x38: return VK_MENU;     /* right Alt */
    case 0x47: return VK_HOME;     /* Home */
    case 0x48: return VK_UP;       /* Up */
    case 0x49: return VK_PRIOR;    /* Page Up */
    case 0x4B: return VK_LEFT;     /* Left */
    case 0x4D: return VK_RIGHT;    /* Right */
    case 0x4F: return VK_END;      /* End */
    case 0x50: return VK_DOWN;     /* Down */
    case 0x51: return VK_NEXT;     /* Page Down */
    case 0x52: return VK_INSERT;   /* Insert */
    case 0x53: return VK_DELETE;   /* Delete */
    case 0x5B:
    case 0x5C: return 0x5B; /* Windows keys */
    case 0x5D: return 0x5D; /* Menu */
    }
    return 0;
}

static int s_caps, s_e0, s_skip;

/* Shared input delivery for PS/2 (i8042) and USB HID (xhci.c). */
void input_emit_event(const InputEvent *e)
{
    if (!e) {
        return;
    }

    if (e->type == EV_KEY) {
        if (!e->vk) {
            return;
        }

        InputEvent ev = *e;
        ev.repeat = (ev.down && g_keydown[ev.vk]) ? 1u : 0u;
        g_keydown[ev.vk] = ev.down;
        wm_input_key(ev.vk, ev.down);

        if (ev.vk == VK_SHIFT) {
            g_keydown[VK_LSHIFT] = ev.down;
            wm_input_key(VK_LSHIFT, ev.down);
        } else if (ev.vk == VK_CONTROL) {
            g_keydown[VK_LCONTROL] = ev.down;
            wm_input_key(VK_LCONTROL, ev.down);
        } else if (ev.vk == VK_MENU) {
            g_keydown[VK_LMENU] = ev.down;
            wm_input_key(VK_LMENU, ev.down);
        }

        if (ev.vk == 0x14 && ev.down) {
            s_caps ^= 1;
        }

        ev.mods = 0;

        if (g_keydown[VK_SHIFT]) {
            ev.mods |= MOD_SHIFT;
        }

        if (g_keydown[VK_CONTROL]) {
            ev.mods |= MOD_CTRL;
        }

        if (g_keydown[VK_MENU]) {
            ev.mods |= MOD_ALT;
        }

        if (g_keydown[VK_LWIN]) {
            ev.mods |= MOD_WIN;
        }

        char c = (char)ev.ch;

        int letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (s_caps && letter) {
            c ^= 0x20;
        }

        if (ev.mods & MOD_CTRL) {
            c = letter ? (char)(c & 0x1F) : 0;
        }

        if ((ev.mods & MOD_WIN) || ((ev.mods & (MOD_CTRL | MOD_ALT)) == (MOD_CTRL | MOD_ALT))) {
            c = 0;
        }

        ev.ch = (u8)c;

        if (g_gui) {
            wm_post_input(&ev);
        } else if (ev.down && c && !(ev.mods & MOD_ALT)) {
            if (c == 3) {
                input_ctrl_c(0);
            } else {
                input_push(0, c);
            }
        }
    } else if (e->type == EV_MOUSE) {
        if (g_gui) {
            wm_post_input(e);
        }
    }
}

void kbd_irq(void)
{
    u8 st = __inbyte(KBD_STATUS);
    if (!(st & ST_OUT_FULL)) {
        return;
    }

    if (st & ST_AUX) { /* a mouse byte raised the wrong line: let its handler have it */
        mouse_irq();
        return;
    }

    u8 sc = __inbyte(KBD_DATA);
    if (s_skip) { /* rest of the Pause key sequence */
        s_skip--;
        return;
    }

    if (sc == 0xE1) { /* Pause: E1 1D 45 E1 9D C5 */
        s_skip = 5;
        return;
    }

    if (sc == 0xE0) {
        s_e0 = 1;
        return;
    }

    int e0 = s_e0, up = sc & 0x80;
    s_e0 = 0;
    sc &= 0x7F;

    if (e0 && (sc == 0x2A || sc == 0x36)) {
        return; /* fake shifts around extended keys */
    }

    InputEvent e = {EV_KEY};
    e.down = !up;

    e.vk = e0 ? ext_vk(sc) : sc < sizeof k_vk ? k_vk[sc] : 0;
    if (!e.vk) {
        return;
    }

    int shift = g_keydown[VK_SHIFT] != 0;
    char c = 0;

    if (e0) {
        c = sc == 0x1C ? '\n' : sc == 0x35 ? '/' : 0;
    } else if (sc < sizeof k_plain) {
        c = (shift ? k_shift : k_plain)[sc];
    }

    e.ch = (u8)c;
    input_emit_event(&e);
}

/* ----------------------------------------------------------- mouse */

void mouse_irq(void)
{
    static u8 pkt[4];
    static int n;

    u8 st = __inbyte(KBD_STATUS);
    if (!(st & ST_OUT_FULL)) {
        return;
    }

    u8 b = __inbyte(KBD_DATA);

    if (!(st & ST_AUX) || !s_mouse_bytes) {
        return;
    }

    if (n == 0 && !(b & 0x08)) {
        return; /* bit 3 of the first byte is always 1: resync */
    }

    pkt[n++] = b;

    if (n < s_mouse_bytes) {
        return;
    }

    n = 0;

    if (pkt[0] & 0xC0) {
        return; /* overflow: the deltas are garbage */
    }

    InputEvent e = {EV_MOUSE};
    e.buttons = pkt[0] & 7;
    e.dx = (i16)(pkt[1] - ((pkt[0] & 0x10) ? 256 : 0));
    e.dy = (i16) - (pkt[2] - ((pkt[0] & 0x20) ? 256 : 0)); /* PS/2 counts up as positive */

    if (s_mouse_bytes == 4) {
        e.wheel = (i16) - (i8)pkt[3]; /* positive = away from the user */
    }

    input_emit_event(&e);
}

/* --------------------------------------------------------- serial */

void input_poll_serial(void)
{
    static int last_cr;
    static int esc_st; /* 0=normal, 1=got ESC, 2=got ESC [ */
    xhci_poll();
    serial_tx_drain();
    /* bounded so a misbehaving UART cannot stall the timer interrupt */
    for (int i = 0; i < 64; i++) {
        int c = serial_getc();
        if (c < 0) {
            return;
        }

        if (esc_st == 1) {
            if (c == '[') {
                esc_st = 2;
                continue;
            }

            esc_st = 0;
        } else if (esc_st == 2) {
            esc_st = 0;

            if (c == 'A') {
                input_push(0, (char)KEY_UP);
                continue;
            } /* Up */

            if (c == 'B') {
                input_push(0, (char)KEY_DOWN);
                continue;
            } /* Down */

            if (c == 'C') {
                input_push(0, (char)KEY_RIGHT);
                continue;
            } /* Right */

            if (c == 'D') {
                input_push(0, (char)KEY_LEFT);
                continue;
            } /* Left */

            if (c == 'H') {
                input_push(0, (char)KEY_HOME);
                continue;
            } /* Home */

            if (c == 'F') {
                input_push(0, (char)KEY_END);
                continue;
            } /* End */
        }

        if (c == 0x1B) {
            esc_st = 1;
            continue;
        }

        int after_cr = last_cr;
        last_cr = c == '\r';

        if (c == 0x03) {
            input_ctrl_c(0);
        } else if (c == '\r') {
            input_push(0, '\n');
        } else if (c == '\n') {
            if (!after_cr) {
                input_push(0, '\n');
            }
        } /* "\r\n" is one Enter */
        else if (c == 0x7F) {
            input_push(0, '\b');
        } else {
            input_push(0, (char)c);
        }
    }
}
