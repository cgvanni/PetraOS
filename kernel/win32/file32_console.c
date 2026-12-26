/* file32_console.c -- kernel32.dll: console input and console screen functions.
 */
#include "file32_int.h"

/* Console helpers implemented in console.c */
u32  con_fill_char(char ch, u32 n, u32 x, u32 y);
u32  con_fill_attr(u8 attr, u32 n, u32 x, u32 y);
void con_scroll_rect(i32 sr_l, i32 sr_t, i32 sr_r, i32 sr_b,
                     int has_clip, i32 cl_l, i32 cl_t, i32 cl_r, i32 cl_b,
                     i32 dx, i32 dy, char fill_ch, u8 fill_attr);
void con_get_cursor_info(u32 *size, int *visible);
void con_set_cursor_info(u32 size, int visible);
void con_get_title(char *out, usize cap);

/* ------------------------------------------- console input & screen APIs */
#define ENABLE_LINE_INPUT 0x0002u
#define ENABLE_ECHO_INPUT 0x0004u

static void write_chars_user(u64 dst, const char *src, u32 n, int wide)
{
    if (wide) {
        for (u32 i = 0; i < n; i++) ((u16 *)dst)[i] = (u8)src[i];
    } else {
        memcpy((void *)dst, src, n);
    }
}

/* Console stdin read honoring ENABLE_LINE_INPUT (0x02) and ENABLE_ECHO_INPUT (0x04). */
u32 file32_read_stdin(u64 buf, u32 n, int wide)
{
    char tmp[512];
    if (!n) return 0;
    u32 mode = g_proc ? g_proc->w.mode_in : 7u;
    int line_mode = (mode & ENABLE_LINE_INPUT) != 0;
    int echo_mode = (mode & ENABLE_ECHO_INPUT) != 0;
    u32 want = n < sizeof tmp ? n : (u32)sizeof tmp;
    u32 got = 0;

    if (line_mode && echo_mode) {
        i64 len = input_readline_app(tmp, sizeof tmp - 2, g_proc ? g_proc->pid : 0);
        if (len < 0) return 0;
        tmp[len++] = '\r';
        tmp[len++] = '\n';
        got = (u32)len < want ? (u32)len : want;
    } else if (line_mode) {
        usize len = 0;
        for (;;) {
            int c = input_getc();
            if (c < 0) return 0;
            if (c == '\n') {
                if (echo_mode) con_putc('\n');
                break;
            }
            if (c == '\b') {
                if (len > 0) {
                    len--;
                    if (echo_mode) con_write("\b \b", 3);
                }
            } else if (c >= 32 && c < 127 && len + 2 < sizeof tmp) {
                tmp[len++] = (char)c;
                if (echo_mode) con_putc((char)c);
            }
        }
        tmp[len++] = '\r';
        tmp[len++] = '\n';
        got = (u32)len < want ? (u32)len : want;
    } else {
        /* Raw character-at-a-time mode (ENABLE_LINE_INPUT is OFF). */
        int c = input_getc();
        if (c < 0) return 0;
        if (echo_mode && c < 0x80) con_putc((char)c);
        tmp[got++] = (c == '\n') ? '\r' : (char)c;
        while (got < want) {
            c = input_trygetc();
            if (c < 0) break;
            if (echo_mode && c < 0x80) con_putc((char)c);
            tmp[got++] = (c == '\n') ? '\r' : (char)c;
        }
    }
    if (!got || !w32_uok(buf, (u64)got << wide, 1)) return 0;
    write_chars_user(buf, tmp, got, wide);
    return got;
}

static void encode_key_record(u8 rec[20], u8 ch, int wide)
{
    u16 vk = 0, uch = 0;
    u32 ctrl = 0;
    memset(rec, 0, 20);
    switch (ch) {
    case '\n':
    case '\r': vk = 0x0D; uch = '\r'; break;    /* VK_RETURN */
    case '\b': vk = 0x08; uch = '\b'; break;    /* VK_BACK   */
    case '\t': vk = 0x09; uch = '\t'; break;    /* VK_TAB    */
    case 0x1B: vk = 0x1B; uch = 0x1B; break;    /* VK_ESCAPE */
    case 0x81: vk = 0x26; uch = 0;    break;    /* VK_UP     */
    case 0x82: vk = 0x28; uch = 0;    break;    /* VK_DOWN   */
    case 0x83: vk = 0x25; uch = 0;    break;    /* VK_LEFT   */
    case 0x84: vk = 0x27; uch = 0;    break;    /* VK_RIGHT  */
    case 0x85: vk = 0x24; uch = 0;    break;    /* VK_HOME   */
    case 0x86: vk = 0x23; uch = 0;    break;    /* VK_END    */
    case 0x87: vk = 0x2E; uch = 0;    break;    /* VK_DELETE */
    default:
        uch = ch;
        if (ch >= 'a' && ch <= 'z') {
            vk = (u16)(ch - 32);
        } else if (ch >= 'A' && ch <= 'Z') {
            vk = ch;
            ctrl = 0x10u;                       /* SHIFT_PRESSED */
        } else if ((ch >= '0' && ch <= '9') || ch == ' ') {
            vk = ch;
        } else if (ch >= 1 && ch <= 26) {
            vk = (u16)('A' + ch - 1);
            ctrl = 0x08u;                       /* LEFT_CTRL_PRESSED */
        }
        break;
    }
    *(u16 *)(rec + 0)  = 1;                     /* KEY_EVENT */
    *(u32 *)(rec + 4)  = 1;                     /* bKeyDown = TRUE */
    *(u16 *)(rec + 8)  = 1;                     /* wRepeatCount */
    *(u16 *)(rec + 10) = vk;                    /* wVirtualKeyCode */
    *(u16 *)(rec + 12) = 0;                     /* wVirtualScanCode */
    if (wide) *(u16 *)(rec + 14) = uch;
    else      rec[14] = (u8)uch;
    *(u32 *)(rec + 16) = ctrl;                  /* dwControlKeyState */
}

static u64 con_read_input(u64 *a, int wide, int peek)
{
    u64 h = a[0], dst = a[1], pn = a[3];
    u32 len = (u32)a[2];
    if (h != H_STDIN) return fail(ERROR_INVALID_HANDLE);
    if ((len && !w32_uok(dst, (u64)len * 20ull, 1)) || !w32_uok(pn, 4, 1))
        return fail(ERROR_NOACCESS);
    if (!len) {
        *(u32 *)pn = 0;
        return 1;
    }
    if (peek) {
        u32 avail = input_count();
        u32 n = len < avail ? len : avail;
        for (u32 i = 0; i < n; i++) {
            u8 rec[20];
            encode_key_record(rec, (u8)input_peek(i), wide);
            memcpy((u8 *)dst + (usize)i * 20, rec, 20);
        }
        *(u32 *)pn = n;
        return 1;
    }
    u8 chs[64];
    u32 cap = len < sizeof chs ? len : (u32)sizeof chs;
    u32 got = 0;
    int first = input_getc();
    if (first >= 0) {
        chs[got++] = (u8)first;
        while (got < cap) {
            int c = input_trygetc();
            if (c < 0) break;
            chs[got++] = (u8)c;
        }
    }
    if ((got && !w32_uok(dst, (u64)got * 20ull, 1)) || !w32_uok(pn, 4, 1))
        return fail(ERROR_NOACCESS);
    for (u32 i = 0; i < got; i++) {
        u8 rec[20];
        encode_key_record(rec, chs[i], wide);
        memcpy((u8 *)dst + (usize)i * 20, rec, 20);
    }
    *(u32 *)pn = got;
    return 1;
}

u64 ReadConsoleInputA(u64 *a) { return con_read_input(a, 0, 0); }

u64 ReadConsoleInputW(u64 *a) { return con_read_input(a, 1, 0); }

u64 PeekConsoleInputA(u64 *a) { return con_read_input(a, 0, 1); }

u64 PeekConsoleInputW(u64 *a) { return con_read_input(a, 1, 1); }

#ifndef ERROR_CALL_NOT_IMPLEMENTED
#define ERROR_CALL_NOT_IMPLEMENTED 120
#endif

static u64 write_con_input(u64 *a)
{
    if (a[3] && w32_uok(a[3], 4, 1)) *(u32 *)a[3] = 0;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 WriteConsoleInputA(u64 *a) { return write_con_input(a); }
u64 WriteConsoleInputW(u64 *a) { return write_con_input(a); }

u64 GetConsoleProcessList(u64 *a)
{
    u32 cap = (u32)a[1];
    if (!a[0] || !cap) return fail(ERROR_INVALID_PARAMETER);
    if (!w32_uok(a[0], (u64)cap * 4ull, 1)) return fail(ERROR_NOACCESS);
    u32 *out = (u32 *)a[0];
    if (g_proc && g_proc->w.pcon_id) {
        u64 pid_tag = g_proc->w.pcon_id;
        u32 total = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            Process *p = g_procs[i];
            if (p && p->state == P_RUNNING && !p->exiting && p->w.pcon_id == pid_tag) {
                if (total < cap) out[total] = p->pid;
                total++;
            }
        }
        if (total > 0) return total;
    }
    out[0] = g_proc ? g_proc->pid : 1u;
    return 1;
}

u64 GetNumberOfConsoleInputEvents(u64 *a)
{
    if (a[0] != H_STDIN) return fail(ERROR_INVALID_HANDLE);
    if (!w32_uok(a[1], 4, 1)) return fail(ERROR_NOACCESS);
    *(u32 *)a[1] = input_count();
    return 1;
}

u64 FlushConsoleInputBuffer(u64 *a)
{
    if (a[0] != H_STDIN) return fail(ERROR_INVALID_HANDLE);
    input_flush();
    return 1;
}

static int is_con_out_h(u64 h) { return h == H_STDOUT || h == H_STDERR; }

static u64 fill_con_char(u64 *a, int wide)
{
    if (!is_con_out_h(a[0])) return fail(ERROR_INVALID_HANDLE);
    if (!w32_uok(a[4], 4, 1)) return fail(ERROR_NOACCESS);
    char ch = wide ? ((u16)a[1] < 0x100 ? (char)a[1] : '?') : (char)a[1];
    u32 n = (u32)a[2];
    i16 x = (i16)(a[3] & 0xFFFF), y = (i16)((a[3] >> 16) & 0xFFFF);
    *(u32 *)a[4] = (x >= 0 && y >= 0) ? con_fill_char(ch, n, (u32)x, (u32)y) : 0;
    return 1;
}

u64 FillConsoleOutputCharacterA(u64 *a) { return fill_con_char(a, 0); }

u64 FillConsoleOutputCharacterW(u64 *a) { return fill_con_char(a, 1); }

u64 FillConsoleOutputAttribute(u64 *a)
{
    if (!is_con_out_h(a[0])) return fail(ERROR_INVALID_HANDLE);
    if (!w32_uok(a[4], 4, 1)) return fail(ERROR_NOACCESS);
    u8 attr = (u8)a[1];
    u32 n = (u32)a[2];
    i16 x = (i16)(a[3] & 0xFFFF), y = (i16)((a[3] >> 16) & 0xFFFF);
    *(u32 *)a[4] = (x >= 0 && y >= 0) ? con_fill_attr(attr, n, (u32)x, (u32)y) : 0;
    return 1;
}

u64 GetConsoleCursorInfo(u64 *a)
{
    if (!is_con_out_h(a[0])) return fail(ERROR_INVALID_HANDLE);
    if (!w32_uok(a[1], 8, 1)) return fail(ERROR_NOACCESS);
    u32 sz = 25;
    int vis = 1;
    con_get_cursor_info(&sz, &vis);
    ((u32 *)a[1])[0] = sz;
    ((u32 *)a[1])[1] = vis ? 1u : 0u;
    return 1;
}

u64 SetConsoleCursorInfo(u64 *a)
{
    if (!is_con_out_h(a[0])) return fail(ERROR_INVALID_HANDLE);
    if (!w32_uok(a[1], 8, 0)) return fail(ERROR_NOACCESS);
    u32 sz = ((const u32 *)a[1])[0];
    u32 vis = ((const u32 *)a[1])[1];
    if (sz < 1 || sz > 100) return fail(ERROR_INVALID_PARAMETER);
    con_set_cursor_info(sz, vis != 0);
    return 1;
}

static u64 get_con_title(u64 *a, int wide)
{
    char title[128];
    u32 cap = (u32)a[1];
    if (!cap) return 0;
    con_get_title(title, sizeof title);
    u64 len = kstrlen(title);
    u64 c = len < cap ? len : (u64)cap - 1;
    if (!w32_uok(a[0], (c + 1) << wide, 1)) return fail(ERROR_NOACCESS);
    write_chars_user(a[0], title, (u32)c, wide);
    if (wide) ((u16 *)a[0])[c] = 0;
    else      ((char *)a[0])[c] = 0;
    return c;
}

u64 GetConsoleTitleA(u64 *a) { return get_con_title(a, 0); }

u64 GetConsoleTitleW(u64 *a) { return get_con_title(a, 1); }

u64 SetConsoleScreenBufferSize(u64 *a)
{
    if (!is_con_out_h(a[0])) return fail(ERROR_INVALID_HANDLE);
    i16 cols = (i16)(a[1] & 0xFFFF), rows = (i16)((a[1] >> 16) & 0xFFFF);
    if (cols <= 0 || rows <= 0) return fail(ERROR_INVALID_PARAMETER);
    return 1;
}

/* Needed by python314.dll and ssh: console window viewport size is fixed. */
u64 SetConsoleWindowInfo(u64 *a)
{
    if (!is_con_out_h(a[0])) return fail(ERROR_INVALID_HANDLE);
    if (!w32_uok(a[2], 8, 0)) return fail(ERROR_NOACCESS);
    return 1;
}

static u64 scroll_con_buf(u64 *a, int wide)
{
    if (!is_con_out_h(a[0])) return fail(ERROR_INVALID_HANDLE);
    if (!w32_uok(a[1], 8, 0) || (a[2] && !w32_uok(a[2], 8, 0)) || !w32_uok(a[4], 4, 0))
        return fail(ERROR_NOACCESS);
    i16 sr[4], cl[4] = { 0, 0, 0, 0 };
    memcpy(sr, (const void *)a[1], 8);
    if (a[2]) memcpy(cl, (const void *)a[2], 8);
    u32 ci = *(const u32 *)a[4];
    u16 fch = (u16)(ci & 0xFFFFu);
    u8 fattr = (u8)((ci >> 16) & 0xFFu);
    char ch = wide ? (fch < 0x100 ? (char)fch : ' ') : (char)(fch & 0xFFu);
    i16 dx = (i16)(a[3] & 0xFFFF), dy = (i16)((a[3] >> 16) & 0xFFFF);
    con_scroll_rect(sr[0], sr[1], sr[2], sr[3], a[2] != 0, cl[0], cl[1], cl[2], cl[3],
                    dx, dy, ch, fattr);
    return 1;
}

u64 ScrollConsoleScreenBufferA(u64 *a) { return scroll_con_buf(a, 0); }

u64 ScrollConsoleScreenBufferW(u64 *a) { return scroll_con_buf(a, 1); }

u64 GetLargestConsoleWindowSize(u64 *a)
{
    if (!is_con_out_h(a[0])) return fail(ERROR_INVALID_HANDLE);
    u32 cols = 80, rows = 25;
    con_get_size(&cols, &rows);
    return ((u64)(u16)rows << 16) | (u64)(u16)cols;
}

static int proc_is_ancestor_of(const Process *anc, const Process *desc)
{
    if (!anc || !desc) return 0;
    u32 cur = desc->parent_pid;
    for (int depth = 0; depth < MAX_PROCS && cur != 0u; depth++) {
        if (cur == anc->pid) return 1;
        Process *p = proc_by_pid(cur);
        if (!p) break;
        cur = p->parent_pid;
    }
    return 0;
}

/* Deliver CTRL_C_EVENT / CTRL_BREAK_EVENT to attached ConPTY processes (CON-4 / CON-8). */
u64 GenerateConsoleCtrlEvent(u64 *a)
{
    u32 ev = (u32)a[0];
    u32 pgid = (u32)a[1];
    if (ev != 0 && ev != 1) return fail(ERROR_INVALID_PARAMETER);
    if (g_proc && g_proc->w.pcon_id) {
        u64 pid_tag = g_proc->w.pcon_id;
        u32 pgen    = g_proc->w.pcon_gen;
        for (int i = 0; i < MAX_PROCS; i++) {
            Process *p = g_procs[i];
            if (!p || p == g_proc || (p->state != P_RUNNING && p->state != P_LOADING) || p->exiting) continue;
            if (p->w.pcon_id != pid_tag || p->w.pcon_gen != pgen) continue;
            if (kstricmp(p->name, "cmd.exe") == 0) continue;
            if (proc_is_ancestor_of(p, g_proc)) continue;
            if (pgid && p->pid != pgid && p->pgroup_id != pgid) {
                Process *leader = proc_by_pid(pgid);
                if (!leader || !proc_is_ancestor_of(leader, p)) continue;
            }
            proc_kill(p, 0xC000013Au /* STATUS_CONTROL_C_EXIT */);
        }
    }
    return 1;
}

/* CreateFile2(lpFileName, dwDesiredAccess, dwShareMode, dwCreationDisposition, pCreateExParams) */
u64 CreateFile2(u64 *a)
{
    u32 flags_attr = 0x80u; /* FILE_ATTRIBUTE_NORMAL */
    if (a[4]) {
        if (!w32_uok(a[4], 12, 0)) return fail_h(ERROR_NOACCESS);
        u32 attr = *(const u32 *)(a[4] + 4);
        u32 fl   = *(const u32 *)(a[4] + 8);
        if (attr || fl) flags_attr = attr | fl;
    }
    u64 cf[7] = { a[0], a[1], a[2], 0, a[3], flags_attr, 0 };
    return CreateFileW(cf);
}
