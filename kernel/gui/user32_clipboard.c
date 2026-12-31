/* user32_clipboard.c -- user32.dll: the clipboard, shared by all processes.
 */
#include "gui32_int.h"

u64 s_clip_open_pid;
u64 s_clip_owner_hwnd;

/* --- Global Clipboard --- */
#define CLIP_MAX_FMTS  8
#define CLIP_MAX_REG   64
#define CF_TEXT        1u
#define CF_OEMTEXT     7u
#define CF_UNICODETEXT 13u

typedef struct ClipRegFmt {
    char name[64];
    u32 id;
} ClipRegFmt;
typedef struct ClipCustom {
    int used;
    u32 fmt, off, size;
} ClipCustom;

static ClipRegFmt s_clip_reg[CLIP_MAX_REG];
static u32 s_clip_nreg;
int s_clip_has_text;
u8 s_clip_text[CLIP_MAX_SIZE];
u32 s_clip_text_len;
static u16 s_clip_wtext[CLIP_MAX_SIZE / 2];
static u32 s_clip_wtext_len;
static ClipCustom s_clip_custom[CLIP_MAX_FMTS];
static u8 s_clip_cbuf[CLIP_MAX_SIZE];
static u32 s_clip_cused;

static u32 clip_utf8_to_utf16(const u8 *src, u32 n, u16 *dst, u32 cap)
{
    u32 wn = 0;
    for (u32 i = 0; i < n && wn < cap;) {
        u8 c = src[i];
        u32 cp;

        if (c < 0x80u) {
            cp = c;
            i++;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < n && (src[i + 1] & 0xC0u) == 0x80u) {
            cp = ((u32)(c & 0x1Fu) << 6) | (u32)(src[i + 1] & 0x3Fu);
            if (cp < 0x80u) {
                cp = 0xFFFDu;
                i++;
            } else {
                i += 2;
            }
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < n && (src[i + 1] & 0xC0u) == 0x80u &&
                   (src[i + 2] & 0xC0u) == 0x80u) {
            cp = ((u32)(c & 0x0Fu) << 12) | ((u32)(src[i + 1] & 0x3Fu) << 6) |
                 (u32)(src[i + 2] & 0x3Fu);
            if (cp < 0x800u || (cp >= HIGH_SURROGATE_START && cp <= LOW_SURROGATE_END)) {
                cp = 0xFFFDu;
                i++;
            } else {
                i += 3;
            }
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < n && (src[i + 1] & 0xC0u) == 0x80u &&
                   (src[i + 2] & 0xC0u) == 0x80u && (src[i + 3] & 0xC0u) == 0x80u) {
            cp = ((u32)(c & 0x07u) << 18) | ((u32)(src[i + 1] & 0x3Fu) << 12) |
                 ((u32)(src[i + 2] & 0x3Fu) << 6) | (u32)(src[i + 3] & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) {
                cp = 0xFFFDu;
                i++;
            } else {
                i += 4;
            }
        } else {
            cp = c;
            i++;
        }

        if (cp <= 0xFFFFu) {
            dst[wn++] = (u16)cp;
        } else {
            if (wn + 2 > cap) {
                break;
            }

            cp -= 0x10000u;
            dst[wn++] = (u16)(HIGH_SURROGATE_START | (cp >> 10));
            dst[wn++] = (u16)(LOW_SURROGATE_START | (cp & 0x3FFu));
        }
    }
    dst[wn] = 0;
    return wn;
}

void clip_set_text(const char *s, u32 n)
{
    if (!s) {
        n = 0;
    }

    if (n >= CLIP_MAX_SIZE) {
        n = CLIP_MAX_SIZE - 1;
    }

    if (n) {
        memcpy(s_clip_text, s, n);
    }

    s_clip_text[n] = 0;
    s_clip_text_len = n;
    s_clip_wtext_len = clip_utf8_to_utf16(s_clip_text, n, s_clip_wtext, CLIP_MAX_SIZE / 2 - 1);
    s_clip_has_text = (n > 0) ? 1 : 0;
}

u32 clip_get_text(char *dst, u32 cap)
{
    if (!dst || !cap) {
        return 0;
    }

    if (!s_clip_has_text || !s_clip_text_len) {
        dst[0] = 0;
        return 0;
    }

    u32 n = s_clip_text_len;
    if (n >= cap) {
        n = cap - 1;
    }

    memcpy(dst, s_clip_text, n);
    dst[n] = 0;
    return n;
}

u64 OpenClipboard(u64 *a)
{
    if (s_clip_open_pid && s_clip_open_pid != g_proc->pid) {
        return 0;
    }

    s_clip_open_pid = g_proc->pid;

    if (a[0]) {
        s_clip_owner_hwnd = a[0];
    }

    return 1;
}

u64 CloseClipboard(u64 *a)
{
    (void)a;

    if (s_clip_open_pid == g_proc->pid) {
        s_clip_open_pid = 0;
    }

    return 1;
}

u64 EmptyClipboard(u64 *a)
{
    (void)a;
    s_clip_has_text = 0;
    s_clip_text_len = 0;
    s_clip_wtext_len = 0;
    s_clip_cused = 0;
    for (int i = 0; i < CLIP_MAX_FMTS; i++) {
        s_clip_custom[i].used = 0;
    }
    return 1;
}

u64 GetClipboardOwner(u64 *a)
{
    (void)a;
    return s_clip_owner_hwnd;
}

u64 IsClipboardFormatAvailable(u64 *a)
{
    u32 fmt = (u32)a[0];
    if (fmt == CF_TEXT || fmt == CF_OEMTEXT || fmt == CF_UNICODETEXT) {
        return s_clip_has_text ? 1 : 0;
    }

    for (int i = 0; i < CLIP_MAX_FMTS; i++) {
        if (s_clip_custom[i].used && s_clip_custom[i].fmt == fmt) {
            return 1;
        }
    }
    return 0;
}

u64 CountClipboardFormats(u64 *a)
{
    (void)a;
    u32 n = s_clip_has_text ? 2u : 0u;
    for (int i = 0; i < CLIP_MAX_FMTS; i++) {
        if (s_clip_custom[i].used) {
            n++;
        }
    }
    return n;
}

u64 EnumClipboardFormats(u64 *a)
{
    u32 prev = (u32)a[0];

    if (s_clip_has_text) {
        if (prev == 0) {
            return CF_TEXT;
        }

        if (prev == CF_TEXT) {
            return CF_UNICODETEXT;
        }
    }

    int found = (prev == 0) || (s_clip_has_text && prev == CF_UNICODETEXT);
    for (int i = 0; i < CLIP_MAX_FMTS; i++) {
        if (!s_clip_custom[i].used) {
            continue;
        }

        if (found) {
            return s_clip_custom[i].fmt;
        }

        if (s_clip_custom[i].fmt == prev) {
            found = 1;
        }
    }
    return 0;
}

u64 SetClipboardData(u64 *a)
{
    u32 fmt = (u32)a[0];

    u64 hmem = a[1];
    if (!hmem) {
        return 0;
    }

    if (fmt == CF_TEXT || fmt == CF_OEMTEXT) {
        u32 n = 0;
        for (; n < CLIP_MAX_SIZE - 1; n++) {
            if (!uok(hmem + n, 1, 0)) {
                return fail(ERROR_NOACCESS);
            }

            u8 c = *(const u8 *)(hmem + n);
            s_clip_text[n] = c;

            if (!c) {
                break;
            }
        }
        s_clip_text[n] = 0;
        s_clip_text_len = n;
        /* Convert UTF-8 / ASCII to UTF-16LE (including 4-byte surrogate pairs). */
        s_clip_wtext_len = clip_utf8_to_utf16(s_clip_text, n, s_clip_wtext, CLIP_MAX_SIZE / 2 - 1);
        s_clip_has_text = 1;
        return hmem;
    }

    if (fmt == CF_UNICODETEXT) {
        u32 wn = 0;
        for (; wn < CLIP_MAX_SIZE / 2 - 1; wn++) {
            if (!uok(hmem + (u64)wn * 2, 2, 0)) {
                return fail(ERROR_NOACCESS);
            }

            u16 c = *(const u16 *)(hmem + (u64)wn * 2);
            s_clip_wtext[wn] = c;

            if (!c) {
                break;
            }
        }
        s_clip_wtext[wn] = 0;
        s_clip_wtext_len = wn;
        u32 n = 0;
        for (u32 i = 0; i < wn && n < CLIP_MAX_SIZE - 4; i++) {
            u32 cp = s_clip_wtext[i];
            if (cp >= HIGH_SURROGATE_START && cp <= HIGH_SURROGATE_END && i + 1 < wn &&
                s_clip_wtext[i + 1] >= LOW_SURROGATE_START &&
                s_clip_wtext[i + 1] <= LOW_SURROGATE_END) {
                cp = 0x10000u + (((cp - HIGH_SURROGATE_START) << 10) |
                                 (u32)(s_clip_wtext[++i] - LOW_SURROGATE_START));
            }

            if (cp < 0x80u) {
                s_clip_text[n++] = (u8)cp;
            } else if (cp < 0x800u) {
                s_clip_text[n++] = (u8)(0xC0u | (cp >> 6));
                s_clip_text[n++] = (u8)(0x80u | (cp & 0x3Fu));
            } else if (cp < 0x10000u) {
                s_clip_text[n++] = (u8)(0xE0u | (cp >> 12));
                s_clip_text[n++] = (u8)(0x80u | ((cp >> 6) & 0x3Fu));
                s_clip_text[n++] = (u8)(0x80u | (cp & 0x3Fu));
            } else {
                s_clip_text[n++] = (u8)(0xF0u | (cp >> 18));
                s_clip_text[n++] = (u8)(0x80u | ((cp >> 12) & 0x3Fu));
                s_clip_text[n++] = (u8)(0x80u | ((cp >> 6) & 0x3Fu));
                s_clip_text[n++] = (u8)(0x80u | (cp & 0x3Fu));
            }
        }
        s_clip_text[n] = 0;
        s_clip_text_len = n;
        s_clip_has_text = 1;
        return hmem;
    }

    /* Custom binary format. */
    u64 sz = 0;

    if (hmem >= HEAP_BASE + 16 && hmem < VALLOC_BASE && uok(hmem - 16, 16, 0)) {
        sz = ((const u64 *)(hmem - 16))[1];
    }

    if (!sz) {
        for (; sz < 4096; sz++) {
            if (!uok(hmem + sz, 1, 0)) {
                break;
            }

            if (*(const u8 *)(hmem + sz) == 0) {
                sz++;
                break;
            }
        }
    }

    if (!sz || sz > CLIP_MAX_SIZE - s_clip_cused || !uok(hmem, sz, 0)) {
        return 0;
    }

    int slot = -1;
    for (int i = 0; i < CLIP_MAX_FMTS; i++) {
        if (s_clip_custom[i].used && s_clip_custom[i].fmt == fmt) {
            slot = i;
            break;
        }

        if (!s_clip_custom[i].used && slot < 0) {
            slot = i;
        }
    }

    if (slot < 0) {
        return 0;
    }

    u32 off = s_clip_cused;
    memcpy(s_clip_cbuf + off, (const void *)hmem, (usize)sz);
    s_clip_cused += (u32)sz;
    s_clip_custom[slot].used = 1;
    s_clip_custom[slot].fmt = fmt;
    s_clip_custom[slot].off = off;
    s_clip_custom[slot].size = (u32)sz;
    return hmem;
}

static u64 clip_deliver(GuiProc *gp, const void *src, u32 bytes)
{
    if (!bytes || bytes > CLIP_MAX_SIZE) {
        return 0;
    }

    if (!gp->clip_uva || !w32_hset_size(gp->clip_uva, bytes)) {
        gp->clip_uva = w32_halloc(CLIP_MAX_SIZE);
        if (!gp->clip_uva) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        if (!w32_hset_size(gp->clip_uva, bytes)) {
            return 0;
        }
    }

    if (!uok(gp->clip_uva, bytes, 1)) {
        return 0;
    }

    memcpy((void *)gp->clip_uva, src, bytes);
    return gp->clip_uva;
}

u64 GetClipboardData(u64 *a)
{
    GuiProc *gp = gp_get();
    u32 fmt = (u32)a[0];

    if (!gp) {
        return 0;
    }

    if (fmt == CF_TEXT || fmt == CF_OEMTEXT) {
        if (!s_clip_has_text) {
            return 0;
        }

        return clip_deliver(gp, s_clip_text, s_clip_text_len + 1u);
    }

    if (fmt == CF_UNICODETEXT) {
        if (!s_clip_has_text) {
            return 0;
        }

        return clip_deliver(gp, s_clip_wtext, (s_clip_wtext_len + 1u) * 2u);
    }

    for (int i = 0; i < CLIP_MAX_FMTS; i++) {
        if (s_clip_custom[i].used && s_clip_custom[i].fmt == fmt) {
            return clip_deliver(gp, s_clip_cbuf + s_clip_custom[i].off, s_clip_custom[i].size);
        }
    }
    return 0;
}

static u64 reg_clip_fmt(u64 p, int wide)
{
    char name[64];

    if (!p) {
        return 0;
    }

    i64 n = w32_ucopy(p, wide, name, sizeof name);
    if (n <= 0) {
        return 0;
    }

    for (u32 i = 0; i < s_clip_nreg; i++) {
        if (!kstricmp(s_clip_reg[i].name, name)) {
            return s_clip_reg[i].id;
        }
    }

    if (s_clip_nreg >= CLIP_MAX_REG) {
        return 0;
    }

    u32 id = 0xC200u + s_clip_nreg;
    kstrlcpy(s_clip_reg[s_clip_nreg].name, name, sizeof s_clip_reg[s_clip_nreg].name);
    s_clip_reg[s_clip_nreg].id = id;
    s_clip_nreg++;
    return id;
}

static u64 get_clip_fmt_name(u64 *a, int wide)
{
    u32 fmt = (u32)a[0];

    i32 cap = (i32)a[2];
    if (cap <= 0 || !uok(a[1], (u64)cap << wide, 1)) {
        return 0;
    }

    for (u32 i = 0; i < s_clip_nreg; i++) {
        if (s_clip_reg[i].id != fmt) {
            continue;
        }

        u32 n = (u32)kstrlen(s_clip_reg[i].name);
        if (n >= (u32)cap) {
            n = (u32)cap - 1;
        }

        if (wide) {
            for (u32 k = 0; k < n; k++) {
                ((u16 *)a[1])[k] = (u8)s_clip_reg[i].name[k];
            }
            ((u16 *)a[1])[n] = 0;
        } else {
            memcpy((void *)a[1], s_clip_reg[i].name, n);
            ((char *)a[1])[n] = 0;
        }

        return n;
    }
    return 0;
}

u64 RegisterClipboardFormatA(u64 *a) { return reg_clip_fmt(a[0], 0); }

u64 RegisterClipboardFormatW(u64 *a) { return reg_clip_fmt(a[0], 1); }

u64 GetClipboardFormatNameA(u64 *a) { return get_clip_fmt_name(a, 0); }

u64 GetClipboardFormatNameW(u64 *a) { return get_clip_fmt_name(a, 1); }

u64 SetClipboardViewer(u64 *a)
{
    (void)a;
    return 0;
}

/* Viewers are not told about changes. Imported by DB Browser for SQLite. */
u64 ChangeClipboardChain(u64 *a)
{
    (void)a;
    return 1;
}

/* Menus are not implemented: the functions accept them and nothing is shown. Needed by
   WinRAR and wish86.exe, which build their menu at the start. */
u64 SetMenu(u64 *a)
{
    (void)a;
    return 1;
}

u64 CreateMenu(u64 *a)
{
    (void)a;
    return 0x60001ull;
}

u64 CreatePopupMenu(u64 *a)
{
    (void)a;
    return 0x60002ull;
}

u64 DestroyMenu(u64 *a)
{
    (void)a;
    return 1;
}

u64 DrawMenuBar(u64 *a)
{
    (void)a;
    return 1;
}

u64 AppendMenuW(u64 *a)
{
    (void)a;
    return 1;
}

u64 InsertMenuW(u64 *a)
{
    (void)a;
    return 1;
}

u64 ModifyMenuW(u64 *a)
{
    (void)a;
    return 1;
}

u64 RemoveMenu(u64 *a)
{
    (void)a;
    return 1;
}

u64 GetMenuItemInfoW(u64 *a)
{
    (void)a;
    return 0;
}

u64 SetMenuItemInfoW(u64 *a)
{
    (void)a;
    return 1;
}

u64 CheckMenuRadioItem(u64 *a)
{
    (void)a;
    return fail(ERROR_CALL_NOT_IMPLEMENTED);
}

u64 TrackPopupMenu(u64 *a)
{
    (void)a;
    return 0;
}

u64 TrackPopupMenuEx(u64 *a)
{
    (void)a;
    return 0;
}

u64 EnumDisplayDevicesW(u64 *a)
{
    u32 idx = (u32)a[1];
    if (idx != 0 || !uok(a[2], sizeof(WinDisplayDeviceW), 1)) {
        return 0;
    }

    u8 *d = (u8 *)a[2];

    u32 cb = *(const u32 *)d;
    if (cb < (u32)sizeof(WinDisplayDeviceW)) {
        return 0;
    }

    memset(d + WIN_OFF(WinDisplayDeviceW, device_name), 0,
           sizeof(WinDisplayDeviceW) - WIN_OFF(WinDisplayDeviceW, device_name));
    static const char nm[] = "\\\\.\\DISPLAY1";
    static const char ds[] = "PetraOS GOP Display";
    for (int i = 0; nm[i]; i++) {
        *(u16 *)(d + WIN_OFF(WinDisplayDeviceW, device_name) + 2 * i) = (u8)nm[i];
    }
    for (int i = 0; ds[i]; i++) {
        *(u16 *)(d + WIN_OFF(WinDisplayDeviceW, device_string) + 2 * i) = (u8)ds[i];
    }
    *(u32 *)(d + WIN_OFF(WinDisplayDeviceW, state_flags)) =
        DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_PRIMARY_DEVICE;
    return 1;
}

u64 UnregisterTouchWindow(u64 *a)
{
    (void)a;
    return 1;
}

u64 IsTouchWindow(u64 *a)
{
    (void)a;
    return 0;
}

u64 GetProcessWindowStation(u64 *a)
{
    (void)a;
    return 0x70001ull;
}

u64 GetUserObjectInformationW(u64 *a)
{
    if ((u32)a[1] == UOI_FLAGS && a[2] && (u32)a[3] >= (u32)sizeof(WinUserObjectFlags) &&
        uok(a[2], sizeof(WinUserObjectFlags), 1)) {
        memset((void *)a[2], 0, sizeof(WinUserObjectFlags));
        *(u32 *)(a[2] + WIN_OFF(WinUserObjectFlags, flags)) = WSF_VISIBLE;

        if (a[4] && uok(a[4], 4, 1)) {
            *(u32 *)a[4] = (u32)sizeof(WinUserObjectFlags);
        }

        return 1;
    }

    return 0;
}

u64 SetWindowsHookExW(u64 *a)
{
    GuiProc *gp = gp_cur();
    if (gp && (i32)a[0] == 5 && a[1]) { /* WH_CBT */
        gp->cbt_hook_fn = a[1];
        gp->cbt_hook_tid = (u32)a[3];
        return 0x70005ull;
    }

    return 0x70002ull;
}

u64 UnhookWindowsHookEx(u64 *a)
{
    GuiProc *gp = gp_cur();
    if (gp && a[0] == 0x70005ull) {
        gp->cbt_hook_fn = 0;
        gp->cbt_hook_tid = 0;
    }

    return 1;
}

u64 CallNextHookEx(u64 *a)
{
    (void)a;
    return 0;
}

u64 RegisterDeviceNotificationW(u64 *a)
{
    (void)a;
    return 0x70003ull;
}

/* No such notification is sent. DB Browser for SQLite registers for drives. */
u64 UnregisterDeviceNotification(u64 *a)
{
    (void)a;
    return 1;
}

u64 RegisterPowerSettingNotification(u64 *a)
{
    (void)a;
    return 0x70004ull;
}

u64 UnregisterPowerSettingNotification(u64 *a)
{
    (void)a;
    return 1;
}
