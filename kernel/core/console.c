/* console.c -- COM1 serial port and the text console.
 *
 * The console is a grid of character cells. Writing only updates the grid
 * and marks cells dirty; pixels are produced by con_flush(), which the
 * terminal window calls once per frame (so a program that prints a thousand
 * lines costs a thousand cheap grid scrolls and one redraw). Before the
 * desktop runs, and for a panic, the grid is drawn straight to the
 * framebuffer after every write.
 *
 * Each terminal window has its own console (MAX_CONSOLES at most). The con_*
 * functions work on the console of the caller: the one con_select() chose,
 * else the console of the running process, else that of the running kernel
 * thread (Thread.con), else console 0. Console 0 is the first terminal: only
 * its text is mirrored to COM1, and kernel threads without a terminal (drivers,
 * the window manager) write to it.
 */
#include "gui.h"
#include "pe.h"
#include "bootscreen.h"

/* ------------------------------------------------------------ serial */

#define COM1                 0x3F8
#define UART_FCR             2
#define UART_LCR             3
#define UART_MCR             4
#define UART_LSR             5
#define UART_FCR_ENABLE_FIFO 0x01
#define UART_FCR_CLEAR_RCVR  0x02
#define UART_FCR_CLEAR_XMIT  0x04
#define UART_FCR_R_TRIG_11   0xC0
#define UART_LCR_WLEN8       0x03
#define UART_LCR_DLAB        0x80
#define UART_MCR_DTR         0x01
#define UART_MCR_RTS         0x02
#define UART_MCR_LOOP        0x10
#define UART_LSR_DR          0x01
#define UART_LSR_THRE        0x20
#define SER_TX_SZ            16384 /* power of two */
#define SER_TX_MASK          (SER_TX_SZ - 1)

static int s_serial_ok;    /* 0: no UART found (or it stopped responding) */
static int s_serial_panic; /* 1: panic path writes synchronously */
static char s_tx_buf[SER_TX_SZ];
static u32 s_tx_head, s_tx_tail;

void serial_init(void)
{
    __outbyte(COM1 + 1, 0x00);                 /* IER: no interrupts */
    __outbyte(COM1 + UART_LCR, UART_LCR_DLAB); /* LCR: DLAB on */
    __outbyte(COM1 + 0, 0x01);                 /* divisor 1 = 115200 baud */
    __outbyte(COM1 + 1, 0x00);
    __outbyte(COM1 + UART_LCR, UART_LCR_WLEN8); /* LCR: 8N1, DLAB off */
    __outbyte(COM1 + UART_FCR, UART_FCR_ENABLE_FIFO | UART_FCR_CLEAR_RCVR | UART_FCR_CLEAR_XMIT |
                                   UART_FCR_R_TRIG_11);

    /* Loopback self-test: an absent port reads 0xFF and fails it. */
    __outbyte(COM1 + UART_MCR, UART_MCR_LOOP); /* MCR: loopback */
    __outbyte(COM1 + 0, 0xAE);
    for (int i = 0; i < 100000 && !(__inbyte(COM1 + UART_LSR) & UART_LSR_DR); i++) {
    }

    if (__inbyte(COM1 + 0) != 0xAE) {
        return;
    }

    __outbyte(COM1 + UART_MCR, UART_MCR_DTR | UART_MCR_RTS); /* MCR: DTR + RTS, OUT2 off (no IRQ) */
    s_serial_ok = 1;
}

/* Write up to one 16-byte FIFO burst when THR is empty. Returns bytes sent. */
static int serial_fifo_burst(void)
{
    if (!(__inbyte(COM1 + UART_LSR) & UART_LSR_THRE)) {
        return 0;
    }

    int n = 0;
    while (s_tx_tail != s_tx_head && n < 16) {
        __outbyte(COM1, (u8)s_tx_buf[s_tx_tail++ & SER_TX_MASK]);
        n++;
    }
    return n;
}

/* Bounded synchronous flush of the TX ring (early boot, panic, or full ring). */
static int serial_sync_drain(int max_bursts)
{
    int bursts = 0;
    while (s_tx_tail != s_tx_head && (max_bursts <= 0 || bursts < max_bursts)) {
        int i;
        for (i = 0; !(__inbyte(COM1 + UART_LSR) & UART_LSR_THRE); i++) {
            if (i == 100000) {
                s_serial_ok = 0;
                return 0;
            }
        }
        serial_fifo_burst();
        bursts++;
    }
    return 1;
}

void serial_tx_drain(void)
{
    if (!s_serial_ok || s_tx_tail == s_tx_head) {
        return;
    }

    for (int b = 0; b < 16 && s_tx_tail != s_tx_head; b++) {
        if (!serial_fifo_burst()) {
            break;
        }
    }
}

void serial_putc(char c)
{
    if (!s_serial_ok) {
        return;
    }

    if (s_serial_panic || g_ticks == 0) {
        if (!serial_sync_drain(0)) {
            return;
        }

        for (int i = 0; !(__inbyte(COM1 + UART_LSR) & UART_LSR_THRE); i++) {
            if (i == 100000) {
                s_serial_ok = 0;
                return;
            }
        }
        __outbyte(COM1, (u8)c);
        return;
    }

    if (s_tx_head - s_tx_tail >= SER_TX_SZ) {
        if (!serial_sync_drain(1)) {
            return;
        }
    }

    s_tx_buf[s_tx_head++ & SER_TX_MASK] = c;
    serial_fifo_burst();
}

/* Non-blocking serial write for ring-3 debug output: drops bytes if TX ring is full
   rather than busy-waiting on the UART under the BKL. */
static void serial_putc_noblock(char c)
{
    if (!s_serial_ok) {
        return;
    }

    if (s_serial_panic || g_ticks == 0) {
        serial_putc(c);
        return;
    }

    if (s_tx_head - s_tx_tail >= SER_TX_SZ) {
        serial_fifo_burst();

        if (s_tx_head - s_tx_tail >= SER_TX_SZ) {
            return;
        }
    }

    s_tx_buf[s_tx_head++ & SER_TX_MASK] = c;
    serial_fifo_burst();
}

int serial_getc(void)
{
    if (!s_serial_ok || !(__inbyte(COM1 + UART_LSR) & UART_LSR_DR)) {
        return -1;
    }

    return __inbyte(COM1);
}

/* ----------------------------------------------------------- console */

#define MAX_COLS  256
#define MAX_ROWS  128
#define HIST_ROWS 512
#define FONT      (&font_mono)
#define LINE_H    (FONT->height + CON_LINE_PAD)

/* Indexed by Windows console attribute nibble (I R G B), 0xRRGGBB. Index 0
   is the terminal background, 7 the default text. */
static const u32 k_rgb[16] = {
    C_BASE,     0x4A78D0, 0x7FC96B, 0x56B6C2, 0xD2556B, 0xB57EDC, 0xD4A657, C_TEXT,
    C_OVERLAY0, C_BLUE,   C_GREEN,  C_TEAL,   C_RED,    C_PINK,   C_YELLOW, 0xFFFFFF,
};

/* Bounded ANSI/VT100 CSI parser state (ESC [ <params> <cmd>). */
#define VT_MAX_PARAMS 8
#define VT_MAX_LEN    32

/* One console: the cells, the cursor, the selection and the drawing target
   of one terminal window. Console 0 is the first terminal: it is static (it
   works before mm_init), mirrored to COM1, and the panic screen. */
typedef struct Console {
    u32 (*hist)[MAX_COLS]; /* HIST_ROWS rows: ring buffer of scrollback + live rows */
    u32 head;              /* ring index of oldest stored row */
    u32 count;             /* stored rows in [1, HIST_ROWS] */
    u32 cols, rows;        /* visible grid size */
    u32 cx, cy;            /* cursor cell within the live bottom screen */
    u32 view_off;          /* rows scrolled up from live bottom (0 = live) */
    u8 attr;
    int dirty, dirty_all;
    u32 dirty_r0, dirty_r1;
    u32 scrolled; /* lines scrolled up since last flush */
    u32 last_cy;
    u64 scroll_seq;
    u64 base_line;      /* monotonic line number of hist_row(0) */
    int sel_kind;       /* active selection kind */
    u64 sel_r0, sel_r1; /* normalized half-open [ (r0,c0), (r1,c1) ) */
    u32 sel_c0, sel_c1;
    u32 sel_bg;
    int focused;
    int cursor_visible;
    u32 cursor_size;
    char title[128];
    int vt_state; /* 0 = normal, 1 = ESC, 2 = CSI */
    u32 vt_params[VT_MAX_PARAMS];
    int vt_nparams, vt_has_digit, vt_priv;
    u32 vt_len;
    u8 vt_bold;
    u32 utf8_cp; /* in-progress UTF-8 codepoint */
    u8 utf8_rem; /* remaining continuation bytes (0..3) */
    u8 utf8_len; /* expected sequence length (2..4) */
    Surface tgt; /* px NULL = no display */
    int direct;  /* drawing to the framebuffer itself */
    u32 pal[16];
    void (*notify)(void);
    void (*sink)(void *ctx, const char *s, usize n);
    void *sink_ctx;
    int serial; /* 1: every byte also goes to COM1 */
} Console;

#define CON_HIST_OFF ((sizeof(Console) + 15) & ~(usize)15)
#define CON_PAGES    ((CON_HIST_OFF + sizeof(u32) * HIST_ROWS * MAX_COLS + PAGE_SIZE - 1) / PAGE_SIZE)

static __inline u32 cell_make(u32 cp, u8 attr)
{
    if (cp > 0xFFFFu) {
        cp = 0xFFFDu;
    }

    return ((u32)attr << 24) | cp;
}
static __inline u8 cell_attr(u32 cell) { return (u8)(cell >> 24); }
static __inline u32 cell_ch(u32 cell) { return cell & 0xFFFFu; }

static i32 con_utf8_encode(u32 cp, char out[4])
{
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    }

    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }

    if (cp > 0xFFFFu || (cp >= HIGH_SURROGATE_START && cp <= LOW_SURROGATE_END)) {
        cp = 0xFFFDu;
    }

    out[0] = (char)(0xE0u | (cp >> 12));
    out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[2] = (char)(0x80u | (cp & 0x3Fu));
    return 3;
}

static u32 s_hist0[HIST_ROWS][MAX_COLS];
static Console s_con0 = {
    .hist = s_hist0,
    .cols = 80,
    .rows = 25,
    .attr = 0x07,
    .dirty_all = 1,
    .dirty_r0 = MAX_ROWS,
    .sel_kind = CON_SEL_NONE,
    .sel_bg = 0x3E4A70,
    .focused = 1,
    .cursor_visible = 1,
    .cursor_size = 25,
    .title = "PetraOS Console",
    .serial = 1,
};
static Console *s_con[MAX_CONSOLES] = {&s_con0};
static int s_ncon = 1; /* consoles open; 1 = only console 0 */
static int s_sel = -1; /* con_select(): console the caller works on, -1 = none */
static int s_panic;    /* con_panic() ran: everything goes to console 0 */

/* Standard ANSI SGR color (0..7) -> Windows console IRGB low 3 bits. */
static const u8 k_ansi_to_win[8] = {0, 4, 2, 6, 1, 5, 3, 7};

static Surface s_shadow;    /* RAM shadow for pre-GUI direct mode (console 0) */
static Surface s_fb_direct; /* framebuffer target for pre-GUI blit (console 0) */
static u32 s_lut[256];      /* cached mix(fg, bg, a) table */
static u32 s_lut_fg = ~0u, s_lut_bg = ~0u;

int con_current_id(void)
{
    if (s_ncon == 1 || s_panic) {
        return 0; /* also before cpu_init: GS is not set up yet */
    }

    if (s_sel >= 0) {
        return s_sel;
    }

    struct Process *p = g_proc;
    u32 id = p ? p->con : (u32)g_thread->con;
    return id < MAX_CONSOLES && s_con[id] ? (int)id : 0;
}

static Console *cur(void) { return s_ncon == 1 ? &s_con0 : s_con[con_current_id()]; }

int con_select(int id)
{
    int prev = s_sel;
    s_sel = id >= 0 && id < MAX_CONSOLES && s_con[id] ? id : -1;
    return prev;
}

static u32 live_base(const Console *c) { return c->count > c->rows ? c->count - c->rows : 0; }

static u32 *hist_row(const Console *c, u32 logical_idx)
{
    return c->hist[(c->head + logical_idx) % HIST_ROWS];
}

static u32 *screen_row(const Console *c, u32 r) { return hist_row(c, live_base(c) + r); }

static void mark_dirty(Console *c)
{
    c->dirty_all = 1;
    c->scrolled = 0;

    if (!c->dirty) {
        c->dirty = 1;

        if (c->notify) {
            c->notify();
        }
    }
}

static void mark_dirty_row(Console *c, u32 r)
{
    if (c->view_off != 0 || r >= c->rows) {
        mark_dirty(c);
        return;
    }

    if (r < c->dirty_r0) {
        c->dirty_r0 = r;
    }

    if (r > c->dirty_r1) {
        c->dirty_r1 = r;
    }

    if (!c->dirty) {
        c->dirty = 1;

        if (c->notify) {
            c->notify();
        }
    }
}

static void clear_hist_row(const Console *c, u32 *row, u32 c0)
{
    u32 blank = cell_make(' ', c->attr);
    for (u32 col = c0; col < MAX_COLS; col++) {
        row[col] = blank;
    }
}

static void ensure_live_rows(Console *c, u32 need_row)
{
    while (live_base(c) + need_row >= c->count) {
        if (c->count < HIST_ROWS) {
            clear_hist_row(c, hist_row(c, c->count), 0);
            c->count++;
        } else {
            c->head = (c->head + 1) % HIST_ROWS;
            c->base_line++;
            clear_hist_row(c, hist_row(c, HIST_ROWS - 1), 0);
        }
    }
}

static void scroll_up(Console *c)
{
    u32 max_off_before = live_base(c);
    c->scroll_seq++;

    if (c->count < HIST_ROWS) {
        clear_hist_row(c, hist_row(c, c->count), 0);
        c->count++;
    } else {
        c->head = (c->head + 1) % HIST_ROWS;
        c->base_line++;
        clear_hist_row(c, hist_row(c, HIST_ROWS - 1), 0);
    }

    if (c->sel_kind != CON_SEL_NONE && c->sel_r1 < c->base_line) {
        c->sel_kind = CON_SEL_NONE;
    }

    if (c->view_off > 0) {
        /* Keep user's scrollback view anchored if possible. */
        u32 max_off = live_base(c);
        if (max_off > max_off_before && c->view_off < max_off) {
            c->view_off++;
        }

        if (c->view_off > max_off) {
            c->view_off = max_off;
        }

        mark_dirty(c);
        return;
    }

    if (!c->dirty_all && c->sel_kind == CON_SEL_NONE && c->tgt.px && !(c->direct && !s_shadow.px)) {
        if (++c->scrolled >= c->rows) {
            mark_dirty(c);
            return;
        }

        if (c->dirty_r0 < c->rows) {
            if (c->dirty_r0 > 0) {
                c->dirty_r0--;
            }

            if (c->dirty_r1 > 0) {
                c->dirty_r1--;
            } else {
                c->dirty_r0 = MAX_ROWS;
            }
        }

        if (c->last_cy > 0) {
            c->last_cy--;
        }

        /* Old cursor on the bottom row scrolled up one row; mark both bottom rows. */
        if (c->rows >= 2) {
            mark_dirty_row(c, c->rows - 2);
        }

        mark_dirty_row(c, c->rows - 1);
        return;
    }

    mark_dirty(c);
}

static void newline(Console *c)
{
    u32 old_cy = c->cy;
    c->cx = 0;

    if (c->cy + 1 < c->rows) {
        c->cy++;
        ensure_live_rows(c, c->cy);
        mark_dirty_row(c, old_cy);
        mark_dirty_row(c, c->cy);
    } else {
        scroll_up(c);
    }
}

static void put_cell(Console *c, u32 cp)
{
    ensure_live_rows(c, c->cy);
    screen_row(c, c->cy)[c->cx] = cell_make(cp, c->attr);
    mark_dirty_row(c, c->cy);

    if (++c->cx >= c->cols) {
        newline(c);
    }
}

static void vt_dispatch_csi(Console *c, char cmd, int np)
{
    if (c->vt_priv) {
        if (np >= 1 && c->vt_params[0] == 25) {
            if (cmd == 'h') {
                c->cursor_visible = 1;
            } else if (cmd == 'l') {
                c->cursor_visible = 0;
            }

            mark_dirty_row(c, c->cy);
        }

        return;
    }

    switch (cmd) {
    case 'm': { /* SGR attributes */
        if (np == 0) {
            c->attr = 0x07;
            c->vt_bold = 0;
            return;
        }

        for (int i = 0; i < np; i++) {
            u32 p = c->vt_params[i];
            if (p == 0) {
                c->attr = 0x07;
                c->vt_bold = 0;
            } else if (p == 1) {
                c->vt_bold = 1;
                c->attr |= FOREGROUND_INTENSITY;
            } else if (p == 22) {
                c->vt_bold = 0;
                c->attr &= (u8)~FOREGROUND_INTENSITY;
            } else if (p == 7) {
                c->attr = (u8)(((c->attr & 0x0F) << 4) | ((c->attr >> 4) & 0x0F));
            } else if (p >= 30 && p <= 37) {
                c->attr = (u8)((c->attr & 0xF0) | k_ansi_to_win[p - 30] |
                               (c->vt_bold ? FOREGROUND_INTENSITY : 0));
            } else if (p >= 90 && p <= 97) {
                c->attr = (u8)((c->attr & 0xF0) | k_ansi_to_win[p - 90] | FOREGROUND_INTENSITY);
            } else if (p >= 40 && p <= 47) {
                c->attr = (u8)((c->attr & 0x0F) | (k_ansi_to_win[p - 40] << 4));
            } else if (p >= 100 && p <= 107) {
                c->attr =
                    (u8)((c->attr & 0x0F) | ((k_ansi_to_win[p - 100] | FOREGROUND_INTENSITY) << 4));
            } else if (p == 39) {
                c->attr = (u8)((c->attr & 0xF0) | 0x07 | (c->vt_bold ? FOREGROUND_INTENSITY : 0));
            } else if (p == 49) {
                c->attr = (u8)(c->attr & 0x0F);
            } else if ((p == 38 || p == 48) && i + 1 < np) {
                /* Skip 256-color (38;5;N) or 24-bit (38;2;R;G;B) sub-parameters. */
                if (c->vt_params[i + 1] == 5) {
                    i += 2;
                } else if (c->vt_params[i + 1] == 2) {
                    i += 4;
                }
            }
        }
        break;
    }
    case 'J': { /* Erase in Display */
        u32 mode = np ? c->vt_params[0] : 0;
        u32 blank = cell_make(' ', c->attr);
        ensure_live_rows(c, c->rows > 0 ? c->rows - 1 : 0);

        if (mode == 2 || mode == 3) {
            for (u32 r = 0; r < c->rows; r++) {
                u32 *row = screen_row(c, r);
                for (u32 col = 0; col < c->cols; col++) {
                    row[col] = blank;
                }
            }
            mark_dirty(c);
        } else if (mode == 0) {
            u32 *row = screen_row(c, c->cy);
            for (u32 col = c->cx; col < c->cols; col++) {
                row[col] = blank;
            }
            for (u32 r = c->cy + 1; r < c->rows; r++) {
                row = screen_row(c, r);
                for (u32 col = 0; col < c->cols; col++) {
                    row[col] = blank;
                }
            }
            mark_dirty(c);
        } else if (mode == 1) {
            for (u32 r = 0; r < c->cy && r < c->rows; r++) {
                u32 *row = screen_row(c, r);
                for (u32 col = 0; col < c->cols; col++) {
                    row[col] = blank;
                }
            }
            u32 *row = screen_row(c, c->cy);
            for (u32 col = 0; col <= c->cx && col < c->cols; col++) {
                row[col] = blank;
            }
            mark_dirty(c);
        }

        break;
    }
    case 'K': { /* Erase in Line */
        u32 mode = np ? c->vt_params[0] : 0;
        u32 blank = cell_make(' ', c->attr);
        ensure_live_rows(c, c->cy);
        u32 *row = screen_row(c, c->cy);

        if (mode == 0) {
            for (u32 col = c->cx; col < c->cols; col++) {
                row[col] = blank;
            }
        } else if (mode == 1) {
            for (u32 col = 0; col <= c->cx && col < c->cols; col++) {
                row[col] = blank;
            }
        } else if (mode == 2) {
            for (u32 col = 0; col < c->cols; col++) {
                row[col] = blank;
            }
        }

        mark_dirty_row(c, c->cy);
        break;
    }
    case 'H':
    case 'f': { /* Cursor Position (1-based row;col) */
        u32 r = (np >= 1 && c->vt_params[0] > 0) ? c->vt_params[0] - 1 : 0;
        u32 col = (np >= 2 && c->vt_params[1] > 0) ? c->vt_params[1] - 1 : 0;
        u32 old_cy = c->cy;
        c->cy = r < c->rows ? r : c->rows - 1;
        c->cx = col < c->cols ? col : c->cols - 1;
        ensure_live_rows(c, c->cy);
        mark_dirty_row(c, old_cy);
        mark_dirty_row(c, c->cy);
        break;
    }
    case 'A': { /* Cursor Up */
        u32 n = (np >= 1 && c->vt_params[0] > 0) ? c->vt_params[0] : 1;
        u32 old_cy = c->cy;
        c->cy = n < c->cy ? c->cy - n : 0;
        mark_dirty_row(c, old_cy);
        mark_dirty_row(c, c->cy);
        break;
    }
    case 'B': { /* Cursor Down */
        u32 n = (np >= 1 && c->vt_params[0] > 0) ? c->vt_params[0] : 1;
        u32 old_cy = c->cy;
        c->cy = c->cy + n < c->rows ? c->cy + n : c->rows - 1;
        ensure_live_rows(c, c->cy);
        mark_dirty_row(c, old_cy);
        mark_dirty_row(c, c->cy);
        break;
    }
    case 'C': { /* Cursor Right */
        u32 n = (np >= 1 && c->vt_params[0] > 0) ? c->vt_params[0] : 1;
        c->cx = c->cx + n < c->cols ? c->cx + n : c->cols - 1;
        mark_dirty_row(c, c->cy);
        break;
    }
    case 'D': { /* Cursor Left */
        u32 n = (np >= 1 && c->vt_params[0] > 0) ? c->vt_params[0] : 1;
        c->cx = n < c->cx ? c->cx - n : 0;
        mark_dirty_row(c, c->cy);
        break;
    }
    case 'G': { /* Cursor Horizontal Absolute (1-based) */
        u32 col = (np >= 1 && c->vt_params[0] > 0) ? c->vt_params[0] - 1 : 0;
        c->cx = col < c->cols ? col : c->cols - 1;
        mark_dirty_row(c, c->cy);
        break;
    }
    }
}

static void put_raw(Console *c, char ch)
{
    if (c->serial) {
        if (ch == '\n') {
            serial_putc('\r');
        }

        serial_putc(ch);
    }

    if (c->vt_state != 0 || (u8)ch == 0x1B) {
        c->utf8_rem = 0;

        if (c->vt_state == 0) {
            c->vt_state = 1;
            return;
        }

        if (c->vt_state == 1) {
            if (ch == '[') {
                c->vt_state = 2;
                c->vt_nparams = 0;
                c->vt_has_digit = 0;
                c->vt_priv = 0;
                c->vt_len = 0;
                c->vt_params[0] = 0;
            } else if ((u8)ch != 0x1B) {
                c->vt_state = 0;
            }

            return;
        }

        /* vt_state == 2: inside CSI */
        if (++c->vt_len > VT_MAX_LEN) {
            c->vt_state = 0;
            return;
        }

        if (ch == '?' && c->vt_len == 1) {
            c->vt_priv = 1;
            return;
        }

        if (ch >= '0' && ch <= '9') {
            if (c->vt_nparams < VT_MAX_PARAMS && c->vt_params[c->vt_nparams] < 10000) {
                c->vt_params[c->vt_nparams] = c->vt_params[c->vt_nparams] * 10 + (u32)(ch - '0');
            }

            c->vt_has_digit = 1;
            return;
        }

        if (ch == ';') {
            if (c->vt_nparams + 1 < VT_MAX_PARAMS) {
                c->vt_nparams++;
                c->vt_params[c->vt_nparams] = 0;
            }

            c->vt_has_digit = 0;
            return;
        }

        if (ch >= 0x20 && ch <= 0x3F) {
            return;
        }

        if (ch >= 0x40 && ch <= 0x7E) {
            int np = (c->vt_nparams > 0 || c->vt_has_digit) ? c->vt_nparams + 1 : 0;
            c->vt_state = 0;
            vt_dispatch_csi(c, ch, np);
            return;
        }

        c->vt_state = 0;
        return;
    }

    u8 b = (u8)ch;

    if (c->utf8_rem > 0) {
        if ((b & 0xC0u) == 0x80u) {
            c->utf8_cp = (c->utf8_cp << 6) | (u32)(b & 0x3Fu);

            if (--c->utf8_rem == 0) {
                u32 cp = c->utf8_cp;
                int ok = 1;

                if (c->utf8_len == 2 && cp < 0x80u) {
                    ok = 0;
                } else if (c->utf8_len == 3 && (cp < 0x800u || (cp >= HIGH_SURROGATE_START &&
                                                                cp <= LOW_SURROGATE_END))) {
                    ok = 0;
                } else if (c->utf8_len == 4 && (cp < 0x10000u || cp > 0x10FFFFu)) {
                    ok = 0;
                }

                if (!ok || cp > 0xFFFFu) {
                    cp = 0xFFFDu;
                }

                put_cell(c, cp);
            }

            return;
        }

        c->utf8_rem = 0;
        put_cell(c, 0xFFFDu);
    }

    if (b >= 0x80u) {
        if (b >= 0xC2u && b <= 0xDFu) {
            c->utf8_cp = (u32)(b & 0x1Fu);
            c->utf8_rem = 1;
            c->utf8_len = 2;
            return;
        }

        if (b >= 0xE0u && b <= 0xEFu) {
            c->utf8_cp = (u32)(b & 0x0Fu);
            c->utf8_rem = 2;
            c->utf8_len = 3;
            return;
        }

        if (b >= 0xF0u && b <= 0xF4u) {
            c->utf8_cp = (u32)(b & 0x07u);
            c->utf8_rem = 3;
            c->utf8_len = 4;
            return;
        }

        put_cell(c, (b >= 0xA0u && b <= 0xBFu) ? (u32)b : 0xFFFDu);
        return;
    }

    switch (ch) {
    case '\n': newline(c); break;
    case '\r':
        c->cx = 0;
        mark_dirty_row(c, c->cy);
        break;
    case '\b': /* move left, back onto the previous line at column 0 */
        if (c->cx) {
            c->cx--;
            mark_dirty_row(c, c->cy);
        } else if (c->cy) {
            mark_dirty_row(c, c->cy);
            c->cy--;
            c->cx = c->cols - 1;
            mark_dirty_row(c, c->cy);
        }

        break;
    case '\t': /* blank up to the next multiple of 8 */ do { put_cell(c, ' ');
        } while (c->cx & 7);
        break;
    default: put_cell(c, (u32)b); break;
    }
}

void con_scroll_to(u32 off)
{
    Console *c = cur();

    u32 max_off = live_base(c);
    if (off > max_off) {
        off = max_off;
    }

    if (off != c->view_off) {
        c->view_off = off;
        mark_dirty(c);
    }
}

void con_scroll_by(i32 delta)
{
    i32 next = (i32)cur()->view_off + delta;
    if (next < 0) {
        next = 0;
    }

    con_scroll_to((u32)next);
}

void con_scroll_info(u32 *total, u32 *visible, u32 *off)
{
    const Console *c = cur();

    if (total) {
        *total = c->count < c->rows ? c->rows : c->count;
    }

    if (visible) {
        *visible = c->rows;
    }

    if (off) {
        *off = c->view_off;
    }
}

void con_set_focused(int focused)
{
    Console *c = cur();
    if (c->focused != focused) {
        c->focused = focused;
        mark_dirty(c);
    }
}

u64 con_live_abs_row(u32 screen_y)
{
    const Console *c = cur();
    return c->base_line + (u64)live_base(c) + (u64)screen_y;
}

void con_cell_from_xy(i32 x, i32 y, u64 *abs_row, u32 *col)
{
    Console *c = cur();
    i32 cw = FONT->advance, lh = LINE_H;

    u32 lb = live_base(c);
    if (c->view_off > lb) {
        c->view_off = lb;
    }

    u32 vbase = lb - c->view_off;
    i32 r = y < 0 ? 0 : y / lh;
    i32 cc = x < 0 ? 0 : x / cw;

    if (r >= (i32)c->rows) {
        r = (i32)c->rows - 1;
    }

    if (r < 0) {
        r = 0;
    }

    if (cc >= (i32)c->cols) {
        cc = (i32)c->cols - 1;
    }

    if (cc < 0) {
        cc = 0;
    }

    if (abs_row) {
        *abs_row = c->base_line + (u64)vbase + (u64)r;
    }

    if (col) {
        *col = (u32)cc;
    }
}

void con_set_sel(int kind, u64 r0, u32 c0, u64 r1, u32 c1)
{
    Console *c = cur();

    if (kind == CON_SEL_NONE || (r0 == r1 && c0 == c1)) {
        con_clear_sel();
        return;
    }

    if (r0 > r1 || (r0 == r1 && c0 > c1)) {
        u64 tr = r0;
        r0 = r1;
        r1 = tr;
        u32 tc = c0;
        c0 = c1;
        c1 = tc;
    }

    if (c->sel_kind == kind && c->sel_r0 == r0 && c->sel_c0 == c0 && c->sel_r1 == r1 &&
        c->sel_c1 == c1) {
        return;
    }

    c->sel_kind = kind;
    c->sel_r0 = r0;
    c->sel_c0 = c0;
    c->sel_r1 = r1;
    c->sel_c1 = c1;
    mark_dirty(c);
}

void con_clear_sel(void)
{
    Console *c = cur();
    if (c->sel_kind != CON_SEL_NONE) {
        c->sel_kind = CON_SEL_NONE;
        mark_dirty(c);
    }
}

int con_has_sel(void) { return cur()->sel_kind; }

static int con_cell_selected(const Console *c, u64 abs_r, u32 col)
{
    if (c->sel_kind == CON_SEL_NONE) {
        return 0;
    }

    if (abs_r < c->sel_r0 || abs_r > c->sel_r1) {
        return 0;
    }

    if (abs_r == c->sel_r0 && col < c->sel_c0) {
        return 0;
    }

    if (abs_r == c->sel_r1 && col >= c->sel_c1) {
        return 0;
    }

    return 1;
}

static char s_con_copy_buf[8192];

u32 con_copy_sel(void)
{
    const Console *c = cur();
    if (c->sel_kind == CON_SEL_NONE || !c->count) {
        return 0;
    }

    u64 min_r = c->base_line;
    u64 max_r = c->base_line + (u64)c->count - 1;
    u64 r0 = c->sel_r0 < min_r ? min_r : c->sel_r0;

    u64 r1 = c->sel_r1 > max_r ? max_r : c->sel_r1;
    if (r0 > r1) {
        return 0;
    }

    u32 out = 0;
    u32 cap = (u32)sizeof(s_con_copy_buf) - 1;
    for (u64 ar = r0; ar <= r1 && out < cap; ar++) {
        const u32 *row = hist_row(c, (u32)(ar - c->base_line));
        u32 sc = (ar == c->sel_r0) ? c->sel_c0 : 0;

        u32 ec = (ar == c->sel_r1) ? c->sel_c1 : c->cols;
        if (ec > c->cols) {
            ec = c->cols;
        }

        if (sc > ec) {
            sc = ec;
        }

        /* Trim trailing spaces on each line. */
        while (ec > sc && cell_ch(row[ec - 1]) == ' ') {
            ec--;
        }
        for (u32 col = sc; col < ec && out < cap; col++) {
            u32 cp = cell_ch(row[col]);
            if (cp < 0x20u || cp == 0x7Fu) {
                cp = ' ';
            }

            char enc[4];

            u32 elen = (u32)con_utf8_encode(cp, enc);
            if (out + elen > cap) {
                break;
            }

            for (u32 k = 0; k < elen; k++) {
                s_con_copy_buf[out++] = enc[k];
            }
        }

        if (ar < r1 && (ar + 1 < r1 || c->sel_c1 > 0) && out < cap) {
            s_con_copy_buf[out++] = '\n';
        }
    }

    if (out > 0) {
        clip_set_text(s_con_copy_buf, out);
    }

    return out;
}

static int con_is_word(u32 ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
           ch == '_' || ch == '-' || ch == '.' || ch == ':' || ch == '\\' || ch == '/';
}

void con_select_word_at(u64 abs_row, u32 col)
{
    const Console *c = cur();
    if (!c->count || abs_row < c->base_line || abs_row >= c->base_line + (u64)c->count) {
        return;
    }

    if (col >= c->cols) {
        return;
    }

    const u32 *row = hist_row(c, (u32)(abs_row - c->base_line));

    u32 ch = cell_ch(row[col]);
    if (ch == ' ' || ch == 0) {
        return;
    }

    int w = con_is_word(ch);
    u32 c0 = col, c1 = col + 1;
    while (c0 > 0) {
        u32 p = cell_ch(row[c0 - 1]);
        if (p == ' ' || con_is_word(p) != w) {
            break;
        }

        c0--;
    }
    while (c1 < c->cols) {
        u32 n = cell_ch(row[c1]);
        if (n == ' ' || con_is_word(n) != w) {
            break;
        }

        c1++;
    }
    con_set_sel(CON_SEL_MOUSE, abs_row, c0, abs_row, c1);
}

/* Write-only cell draw using a 256-entry mix(fg, bg, a) LUT. Never reads
   the destination surface, so it is fast on both RAM and WC framebuffers. */
static void draw_cell_lut(Surface *s, i32 x0, i32 y0, i32 cw, i32 lh, i32 ypad, u32 cp, u32 fg,
                          u32 bg)
{
    if (x0 < 0 || y0 < 0 || x0 + cw > s->w || y0 + lh > s->h) {
        gfx_fill(s, NULL, rect_wh(x0, y0, cw, lh), bg);

        if (cp != ' ') {
            char u8b[4];
            i32 ulen = con_utf8_encode(cp, u8b);
            gfx_text(s, NULL, x0, y0 + ypad, FONT, u8b, ulen, fg, -1);
        }

        return;
    }

    const Glyph *g = gfx_glyph_of(FONT, cp);
    if (cp == ' ' || g->w == 0 || g->h == 0) {
        for (i32 y = y0; y < y0 + lh; y++) {
            __stosd((unsigned long *)(s->px + (i64)y * s->pitch + x0), bg, (usize)cw);
        }
        return;
    }

    i32 gx0 = x0 + g->dx, gy0 = y0 + ypad + g->dy;

    i32 gx1 = gx0 + g->w, gy1 = gy0 + g->h;
    if (gx0 < x0 || gx1 > x0 + cw || gy0 < y0 || gy1 > y0 + lh) {
        gfx_fill(s, NULL, rect_wh(x0, y0, cw, lh), bg);
        char u8b[4];
        i32 ulen = con_utf8_encode(cp, u8b);
        gfx_text(s, NULL, x0, y0 + ypad, FONT, u8b, ulen, fg, -1);
        return;
    }

    if (fg != s_lut_fg || bg != s_lut_bg) {
        s_lut[0] = bg;
        s_lut[255] = fg;
        for (u32 a = 1; a < 255; a++) {
            s_lut[a] = gfx_mix_text(fg, bg, a);
        }
        s_lut_fg = fg;
        s_lut_bg = bg;
    }

    for (i32 y = y0; y < gy0; y++) {
        __stosd((unsigned long *)(s->px + (i64)y * s->pitch + x0), bg, (usize)cw);
    }
    const u8 *a = FONT->data + g->off;
    i32 lw = gx0 - x0, rw = (x0 + cw) - gx1;
    for (i32 y = gy0; y < gy1; y++) {
        u32 *p = s->px + (i64)y * s->pitch + x0;

        if (lw > 0) {
            __stosd((unsigned long *)p, bg, (usize)lw);
        }

        u32 *gp = p + lw;
        for (i32 k = 0; k < g->w; k++) {
            gp[k] = s_lut[a[k]];
        }
        a += g->w;

        if (rw > 0) {
            __stosd((unsigned long *)(gp + g->w), bg, (usize)rw);
        }
    }
    for (i32 y = gy1; y < y0 + lh; y++) {
        __stosd((unsigned long *)(s->px + (i64)y * s->pitch + x0), bg, (usize)cw);
    }
}

static int flush(Console *c, Rect *damage)
{
    i32 cw = FONT->advance, lh = LINE_H;
    i32 ypad = CON_LINE_PAD / 2;

    if (!c->tgt.px) {
        c->dirty = 0;
        return 0;
    }

    if (!c->dirty) {
        return 0;
    }

    u32 lb = live_base(c);
    if (c->view_off > lb) {
        c->view_off = lb;
    }

    u32 vbase = lb - c->view_off;

    u32 r0 = 0, r1 = c->rows - 1;
    u32 scrolled = c->scrolled;

    int full = c->dirty_all || (c->view_off != 0) || (scrolled >= c->rows) ||
               (scrolled == 0 && c->dirty_r0 >= c->rows);
    if (!full && scrolled > 0) {
        i32 shift_px = (i32)scrolled * lh;
        i32 copy_h = (i32)(c->rows - scrolled) * lh;
        i32 used_w = (i32)c->cols * cw;
        for (i32 y = 0; y < copy_h; y++) {
            memcpy(c->tgt.px + (i64)y * c->tgt.pitch,
                   c->tgt.px + (i64)(y + shift_px) * c->tgt.pitch, (usize)used_w * 4);
        }
    }

    if (!full) {
        r0 = c->dirty_r0 < c->rows ? c->dirty_r0 : (c->rows - 1);
        r1 = c->dirty_r1 < c->rows ? c->dirty_r1 : (c->rows - 1);

        if (scrolled > 0 && c->rows - scrolled < r0) {
            r0 = c->rows - scrolled;
        }

        if (scrolled > 0) {
            r1 = c->rows - 1;
        }

        if (c->last_cy < c->rows) {
            if (c->last_cy < r0) {
                r0 = c->last_cy;
            }

            if (c->last_cy > r1) {
                r1 = c->last_cy;
            }
        }

        if (c->cy < c->rows) {
            if (c->cy < r0) {
                r0 = c->cy;
            }

            if (c->cy > r1) {
                r1 = c->cy;
            }
        }
    }

    for (u32 r = r0; r <= r1; r++) {
        i32 y = (i32)r * lh;
        const u32 *row = (vbase + r < c->count) ? hist_row(c, vbase + r) : NULL;
        u64 abs_r = c->base_line + (u64)vbase + (u64)r;
        for (u32 col = 0; col < c->cols; col++) {
            u32 cell = row ? row[col] : cell_make(' ', 0x07);
            u32 cp = cell_ch(cell);
            u8 attr = cell_attr(cell);
            u32 fg = c->pal[attr & 15], bg = c->pal[attr >> 4];
            int is_sel = con_cell_selected(c, abs_r, col);
            int is_cur = (c->cursor_visible && c->view_off == 0 && r == c->cy && col == c->cx);

            if (is_sel) {
                bg = c->sel_bg;

                if (fg == c->pal[0] || fg == c->sel_bg) {
                    fg = c->pal[7];
                }
            }

            if (is_cur && c->focused) {
                bg = c->pal[9]; /* Catppuccin Blue cursor block */
                fg = c->pal[0];
            }

            draw_cell_lut(&c->tgt, (i32)col * cw, y, cw, lh, ypad, cp, fg, bg);

            if (is_cur && !c->focused) {
                gfx_frame(&c->tgt, NULL, rect_wh((i32)col * cw, y + 1, cw, lh - 2), c->pal[9]);
            }
        }
    }

    if (full) {
        /* Clear any leftover pixels below the last text row or right of the last column. */
        i32 used_w = (i32)c->cols * cw, used_h = (i32)c->rows * lh;

        if (used_h < c->tgt.h) {
            gfx_fill(&c->tgt, NULL, rect(0, used_h, c->tgt.w, c->tgt.h), c->pal[0]);
        }

        if (used_w < c->tgt.w) {
            gfx_fill(&c->tgt, NULL, rect(used_w, 0, c->tgt.w, used_h), c->pal[0]);
        }
    }

    Rect dmg = (full || scrolled > 0) ? rect(0, 0, c->tgt.w, full ? c->tgt.h : (i32)c->rows * lh)
                                      : rect(0, (i32)r0 * lh, c->tgt.w, (i32)(r1 + 1u) * lh);

    if (c->direct && s_shadow.px && s_fb_direct.px) {
        for (i32 y = dmg.y0; y < dmg.y1; y++) {
            __movsd((unsigned long *)(s_fb_direct.px + (i64)y * s_fb_direct.pitch + dmg.x0),
                    (const unsigned long *)(s_shadow.px + (i64)y * s_shadow.pitch + dmg.x0),
                    (usize)(dmg.x1 - dmg.x0));
        }
    }

    c->last_cy = c->cy;
    c->dirty = 0;
    c->dirty_all = 0;
    c->scrolled = 0;
    c->dirty_r0 = MAX_ROWS;
    c->dirty_r1 = 0;

    if (damage) {
        *damage = dmg;
    }

    return 1;
}

/* Bring the pixels up to date. Returns 1 and the changed pixel rectangle
   (relative to the attached area) if anything was drawn. */
int con_flush(Rect *damage) { return flush(cur(), damage); }

static void attach(Console *c, Surface tgt, int direct, void (*notify)(void))
{
    u32 cols = (u32)(tgt.w / FONT->advance), rows = (u32)(tgt.h / LINE_H);
    if (cols > MAX_COLS) {
        cols = MAX_COLS;
    }

    if (rows > MAX_ROWS) {
        rows = MAX_ROWS;
    }

    if (!cols || !rows) {
        return; /* absurdly small: keep what we have */
    }

    c->notify = NULL;

    /* Keep the cursor line inside the new visible row count. */
    if (c->cy >= rows) {
        u32 shift = c->cy - (rows - 1);
        /* Trim blank trailing rows if possible, otherwise shift cursor into bottom row. */
        c->cy = rows - 1;
        c->scroll_seq += shift;
    }

    c->cols = cols;
    c->rows = rows;

    if (c->cx >= cols) {
        c->cx = cols - 1;
    }

    if (c->view_off > live_base(c)) {
        c->view_off = live_base(c);
    }

    c->tgt = tgt;
    c->direct = direct;
    for (int i = 0; i < 16; i++) { /* a framebuffer may be RGBX instead of BGRX */
        u32 rgb = k_rgb[i];
        c->pal[i] =
            direct && !g_boot.fb_bgr ? ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | (rgb >> 16) : rgb;
    }
    c->sel_bg = direct && !g_boot.fb_bgr ? 0x704A3Eu : 0x3E4A70u;
    gfx_fill(&c->tgt, NULL, rect(0, 0, tgt.w, tgt.h), c->pal[0]);
    c->dirty = 1;
    c->dirty_all = 1;
    c->scrolled = 0;
    c->notify = notify;

    if (notify) {
        notify();
    }
}

static void attach_fb(int use_shadow)
{
    Surface fb = {g_fb, (i32)g_boot.fb_width, (i32)g_boot.fb_height, (i32)g_boot.fb_pitch};
    if (!g_fb || !fb.w || !fb.h || fb.pitch < fb.w) {
        return; /* stay serial-only */
    }

    s_con0.view_off = 0;
    s_fb_direct = fb;

    if (use_shadow && !s_shadow.px && gfx_alloc(&s_shadow, fb.w, fb.h)) {
        attach(&s_con0, s_shadow, 1, NULL);
    } else {
        s_shadow.px = NULL;
        attach(&s_con0, fb, 1, NULL);
    }

    flush(&s_con0, NULL);
}

/* Empty grid: one blank row, cursor at the top left, no selection. */
static void reset_grid(Console *c)
{
    c->head = 0;
    c->count = 1;
    c->base_line = 0;
    c->sel_kind = CON_SEL_NONE;
    c->cx = c->cy = 0;
    c->view_off = 0;
    c->utf8_cp = 0;
    c->utf8_rem = 0;
    c->utf8_len = 0;
    clear_hist_row(c, c->hist[0], 0);
}

void con_init(void)
{
    reset_grid(&s_con0);

    /* After the boot screen the wallpaper stays until the desktop draws. */
    if (!g_boot_screen) {
        attach_fb(1);
    }
}

int con_open(void)
{
    int id = 1;
    while (id < MAX_CONSOLES && s_con[id]) {
        id++;
    }

    if (id == MAX_CONSOLES) {
        kprintf("console: all %d consoles are in use\n", MAX_CONSOLES);
        return -1;
    }

    Console *c = pages_alloc(CON_PAGES, 1);
    if (!c) {
        kprintf("console: out of memory for a console\n");
        return -1;
    }

    c->hist = (u32(*)[MAX_COLS])((u8 *)c + CON_HIST_OFF);
    c->cols = 80;
    c->rows = 25;
    c->attr = 0x07;
    c->dirty_all = 1;
    c->dirty_r0 = MAX_ROWS;
    c->sel_bg = 0x3E4A70;
    c->focused = 1;
    c->cursor_visible = 1;
    c->cursor_size = 25;
    kstrlcpy(c->title, s_con0.title, sizeof c->title);
    reset_grid(c);

    if (!input_open(id)) {
        kprintf("console: out of memory for a console\n");
        pages_free(c, CON_PAGES);
        return -1;
    }

    s_con[id] = c;
    s_ncon++;
    return id;
}

void con_close(int id)
{
    if (id <= 0 || id >= MAX_CONSOLES || !s_con[id]) {
        return;
    }

    Console *c = s_con[id];
    s_con[id] = NULL;
    s_ncon--;

    if (s_sel == id) {
        s_sel = -1;
    }

    input_close(id);
    pages_free(c, CON_PAGES);
}

void con_attach(Surface tgt, void (*notify)(void))
{
    Console *c = cur();
    if (c == &s_con0) {
        if (s_shadow.px) {
            gfx_free(&s_shadow);
        }

        s_fb_direct.px = NULL;
    }

    attach(c, tgt, 0, notify);
}

void con_detach(void)
{
    Console *c = cur();
    c->notify = NULL;
    c->tgt.px = NULL;
    c->direct = 0;
}

void con_panic(void)
{
    s_serial_panic = 1;
    s_panic = 1;
    serial_sync_drain(0);
    s_shadow.px = NULL; /* panic path: direct to framebuffer, no allocation */
    attach_fb(0);
}

void con_set_sink(int id, void (*fn)(void *ctx, const char *s, usize n), void *ctx)
{
    if (id < 0 || id >= MAX_CONSOLES || !s_con[id]) {
        return;
    }

    s_con[id]->sink = fn;
    s_con[id]->sink_ctx = ctx;
}

void con_write(const char *s, usize n)
{
    Console *c = cur();
    if (c->sink && n) {
        c->sink(c->sink_ctx, s, n);
    }

    while (n--) {
        put_raw(c, *s++);
    }

    if (c->direct) {
        flush(c, NULL);
    }
}

void con_putc(char ch) { con_write(&ch, 1); }

void con_puts(const char *s) { con_write(s, kstrlen(s)); }

void con_clear(void)
{
    /* Push current screen into scrollback by advancing to a fresh clean page. */
    Console *c = cur();
    reset_grid(c);
    mark_dirty(c);

    if (c->direct) {
        flush(c, NULL);
    }
}

void con_set_attr(u8 attr) { cur()->attr = attr; }

u8 con_get_attr(void) { return cur()->attr; }

void con_get_size(u32 *cols, u32 *rows)
{
    const Console *c = cur();
    *cols = c->cols;
    *rows = c->rows;
}

void con_get_cursor(u32 *x, u32 *y)
{
    const Console *c = cur();
    *x = c->cx;
    *y = c->cy;
}

void con_set_cursor(u32 x, u32 y)
{
    Console *c = cur();
    u32 old_cy = c->cy;
    c->cx = x < c->cols ? x : c->cols - 1;
    c->cy = y < c->rows ? y : c->rows - 1;
    ensure_live_rows(c, c->cy);
    mark_dirty_row(c, old_cy);
    mark_dirty_row(c, c->cy);

    if (c->direct) {
        flush(c, NULL);
    }
}

u64 con_scroll_count(void) { return cur()->scroll_seq; }

u32 con_fill_char(char ch, u32 n, u32 x, u32 y)
{
    Console *c = cur();
    if (!n || x >= c->cols || y >= c->rows) {
        return 0;
    }

    u32 done = 0;
    u32 r = y, col = x;
    while (done < n && r < c->rows) {
        ensure_live_rows(c, r);
        u32 *row = screen_row(c, r);
        while (done < n && col < c->cols) {
            row[col] = cell_make((u8)ch, cell_attr(row[col]));
            col++;
            done++;
        }
        mark_dirty_row(c, r);
        r++;
        col = 0;
    }

    if (c->direct) {
        flush(c, NULL);
    }

    return done;
}

u32 con_fill_attr(u8 attr, u32 n, u32 x, u32 y)
{
    Console *c = cur();
    if (!n || x >= c->cols || y >= c->rows) {
        return 0;
    }

    u32 done = 0;
    u32 r = y, col = x;
    while (done < n && r < c->rows) {
        ensure_live_rows(c, r);
        u32 *row = screen_row(c, r);
        while (done < n && col < c->cols) {
            row[col] = cell_make(cell_ch(row[col]), attr);
            col++;
            done++;
        }
        mark_dirty_row(c, r);
        r++;
        col = 0;
    }

    if (c->direct) {
        flush(c, NULL);
    }

    return done;
}

void con_scroll_rect(i32 sr_l, i32 sr_t, i32 sr_r, i32 sr_b, int has_clip, i32 cl_l, i32 cl_t,
                     i32 cl_r, i32 cl_b, i32 dx, i32 dy, char fill_ch, u8 fill_attr)
{
    Console *c = cur();

    i32 max_c = (i32)c->cols - 1, max_r = (i32)c->rows - 1;
    if (max_c < 0 || max_r < 0 || sr_l > sr_r || sr_t > sr_b) {
        return;
    }

    if (!has_clip) {
        cl_l = 0;
        cl_t = 0;
        cl_r = max_c;
        cl_b = max_r;
    } else {
        if (cl_l < 0) {
            cl_l = 0;
        }

        if (cl_t < 0) {
            cl_t = 0;
        }

        if (cl_r > max_c) {
            cl_r = max_c;
        }

        if (cl_b > max_r) {
            cl_b = max_r;
        }

        if (cl_l > cl_r || cl_t > cl_b) {
            return;
        }
    }

    ensure_live_rows(c, c->rows - 1);
    i32 w = sr_r - sr_l + 1, h = sr_b - sr_t + 1;
    i32 y0 = (dy > sr_t) ? h - 1 : 0;
    i32 y1 = (dy > sr_t) ? -1 : h;
    i32 ystep = (dy > sr_t) ? -1 : 1;
    i32 x0 = (dx > sr_l) ? w - 1 : 0;
    i32 x1 = (dx > sr_l) ? -1 : w;
    i32 xstep = (dx > sr_l) ? -1 : 1;
    u32 blank = cell_make((u8)fill_ch, fill_attr);
    for (i32 iy = y0; iy != y1; iy += ystep) {
        i32 sy = sr_t + iy, ty = dy + iy;
        if (sy < 0 || sy > max_r) {
            continue;
        }

        for (i32 ix = x0; ix != x1; ix += xstep) {
            i32 sx = sr_l + ix, tx = dx + ix;
            if (sx < 0 || sx > max_c) {
                continue;
            }

            u32 cell = screen_row(c, (u32)sy)[sx];

            if (tx >= cl_l && tx <= cl_r && ty >= cl_t && ty <= cl_b) {
                screen_row(c, (u32)ty)[tx] = cell;
            }
        }
    }
    /* Clear source cells inside clip that were not overwritten by the moved rect. */
    i32 dst_r = dx + w - 1, dst_b = dy + h - 1;
    for (i32 sy = sr_t; sy <= sr_b; sy++) {
        if (sy < cl_t || sy > cl_b) {
            continue;
        }

        u32 *row = screen_row(c, (u32)sy);
        for (i32 sx = sr_l; sx <= sr_r; sx++) {
            if (sx < cl_l || sx > cl_r) {
                continue;
            }

            if (sx >= dx && sx <= dst_r && sy >= dy && sy <= dst_b) {
                continue;
            }

            row[sx] = blank;
        }
    }
    mark_dirty(c);

    if (c->direct) {
        flush(c, NULL);
    }
}

void con_get_cursor_info(u32 *size, int *visible)
{
    const Console *c = cur();

    if (size) {
        *size = c->cursor_size;
    }

    if (visible) {
        *visible = c->cursor_visible;
    }
}

void con_set_cursor_info(u32 size, int visible)
{
    Console *c = cur();

    if (size >= 1 && size <= 100) {
        c->cursor_size = size;
    }

    c->cursor_visible = visible ? 1 : 0;
    mark_dirty_row(c, c->cy);

    if (c->direct) {
        flush(c, NULL);
    }
}

void con_get_title(char *out, usize cap)
{
    if (out && cap) {
        kstrlcpy(out, cur()->title, cap);
    }
}

void con_set_title(const char *title)
{
    if (title) {
        kstrlcpy(cur()->title, title, sizeof cur()->title);
    }
}

void con_list(void)
{
    int me = con_current_id();
    for (int id = 0; id < MAX_CONSOLES; id++) {
        const Console *c = s_con[id];
        if (c) {
            kprintf("  terminal %d: %ux%u, title \"%s\"%s\n", id + 1, c->cols, c->rows, c->title,
                    id == me ? " (this one)" : "");
        }
    }
}

int con_dump(int id)
{
    char line[MAX_COLS * 3 + 2];

    if (id < 0 || id >= MAX_CONSOLES || !s_con[id]) {
        return 0;
    }

    const Console *c = s_con[id];
    u32 lb = live_base(c), n = c->count - lb;
    while (n > 0) { /* drop blank rows below the last text */
        const u32 *row = hist_row(c, lb + n - 1);
        u32 k = 0;
        while (k < c->cols && cell_ch(row[k]) == ' ') {
            k++;
        }

        if (k < c->cols) {
            break;
        }

        n--;
    }
    for (u32 r = 0; r < n; r++) {
        const u32 *row = hist_row(c, lb + r);
        u32 last = 0;
        for (u32 col = 0; col < c->cols; col++) {
            if (cell_ch(row[col]) != ' ') {
                last = col + 1;
            }
        }
        u32 len = 0;
        for (u32 col = 0; col < last; col++) {
            u32 cp = cell_ch(row[col]);
            if (cp < 0x20u || cp == 0x7Fu) {
                cp = ' ';
            }

            char enc[4];

            i32 elen = con_utf8_encode(cp, enc);
            if (len + (u32)elen >= sizeof line - 1) {
                break;
            }

            for (i32 k = 0; k < elen; k++) {
                line[len++] = enc[k];
            }
        }
        line[len] = '\n';
        con_write(line, len + 1);
    }
    return 1;
}

#define DMESG_CAP 32768u
static char s_dmesg[DMESG_CAP];
static usize s_dmesg_pos;
static int s_dmesg_wrap;

static void dmesg_append(const char *s, usize n)
{
    for (usize i = 0; i < n; i++) {
        s_dmesg[s_dmesg_pos++] = s[i];

        if (s_dmesg_pos == DMESG_CAP) {
            s_dmesg_pos = 0;
            s_dmesg_wrap = 1;
        }
    }
}

void dmesg_debug(const char *s, usize n)
{
    dmesg_append(s, n);
    for (usize i = 0; i < n; i++) {
        serial_putc_noblock(s[i]);
    }
}

void dmesg_log_line(const char *s, usize n)
{
    if (s_dmesg_pos > 0 || s_dmesg_wrap) {
        char prev = s_dmesg[(s_dmesg_pos + DMESG_CAP - 1u) % DMESG_CAP];
        if (prev != '\n') {
            dmesg_append("\n", 1);
        }
    }

    dmesg_append(s, n);
}

usize dmesg_copy(char *dst, usize cap)
{
    if (!dst || !cap) {
        return 0;
    }

    usize out = 0;

    if (s_dmesg_wrap) {
        usize tail = DMESG_CAP - s_dmesg_pos;
        usize n1 = tail < cap ? tail : cap;
        memcpy(dst, s_dmesg + s_dmesg_pos, n1);
        out += n1;

        usize n2 = s_dmesg_pos < cap - out ? s_dmesg_pos : cap - out;
        if (n2) {
            memcpy(dst + out, s_dmesg, n2);
            out += n2;
        }
    } else {
        usize n = s_dmesg_pos < cap ? s_dmesg_pos : cap;
        memcpy(dst, s_dmesg, n);
        out = n;
    }

    return out;
}

void dmesg_dump(void)
{
    if (s_dmesg_wrap) {
        con_write(s_dmesg + s_dmesg_pos, DMESG_CAP - s_dmesg_pos);

        if (s_dmesg_pos) {
            con_write(s_dmesg, s_dmesg_pos);
        }
    } else if (s_dmesg_pos) {
        con_write(s_dmesg, s_dmesg_pos);
    }
}

void kprintf(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    dmesg_append(buf, (usize)n);
    con_write(buf, (usize)n);
}

int con_is_open(int id) { return id >= 0 && id < MAX_CONSOLES && s_con[id] != NULL; }

void con_title_of(int id, char *out, usize cap)
{
    if (!out || !cap) {
        return;
    }

    if (id < 0 || id >= MAX_CONSOLES || !s_con[id]) {
        out[0] = 0;
        return;
    }

    kstrlcpy(out, s_con[id]->title, cap);
}

/* Read the last `max_lines` lines of console `id` scrollback as UTF-8 text. */
usize con_read_text(int id, char *out, usize cap, int max_lines)
{
    if (!out || cap < 2 || id < 0 || id >= MAX_CONSOLES || !s_con[id]) {
        if (out && cap) {
            out[0] = 0;
        }

        return 0;
    }

    const Console *c = s_con[id];

    if (max_lines <= 0) {
        max_lines = 40;
    }

    if (max_lines > (int)HIST_ROWS) {
        max_lines = (int)HIST_ROWS;
    }

    u32 total = c->count;
    u32 start = total > (u32)max_lines ? total - (u32)max_lines : 0;
    usize pos = 0;
    for (u32 r = start; r < total; r++) {
        const u32 *row = hist_row(c, r);

        u32 end_col = c->cols;
        if (end_col > MAX_COLS) {
            end_col = MAX_COLS;
        }

        while (end_col > 0) {
            u32 ch = cell_ch(row[end_col - 1]);
            if (ch != 0 && ch != ' ') {
                break;
            }

            end_col--;
        }

        if (r > start && pos + 1 < cap) {
            out[pos++] = '\n';
        }

        for (u32 col = 0; col < end_col; col++) {
            u32 ch = cell_ch(row[col]);
            if (!ch) {
                ch = ' ';
            }

            char enc[4];

            i32 elen = con_utf8_encode(ch, enc);
            if (pos + (usize)elen + 1 >= cap) {
                goto done;
            }

            memcpy(out + pos, enc, (usize)elen);
            pos += (usize)elen;
        }
    }
done:
    /* Trim trailing blank lines */
    while (pos > 0 && out[pos - 1] == '\n') {
        pos--;
    }
    out[pos] = 0;
    return pos;
}
