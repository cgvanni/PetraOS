/* handles.h -- authoritative Win32 kernel handle range map.
 *
 * Every handle space in PetraOS is listed here so ranges cannot silently
 * collide when table limits grow. All user-visible handles are non-zero.
 */
#ifndef PETRA_HANDLES_H
#define PETRA_HANDLES_H

/* Pseudo / standard handles */
#define H_STDIN            0x03ull
#define H_STDOUT           0x07ull
#define H_STDERR           0x0Bull
#define H_NUL              0x0Full
#define H_PROCESS          (~0ull) /* GetCurrentProcess() pseudo handle */
#define H_THREAD_SELF      (~1ull) /* GetCurrentThread() pseudo handle  */
#define INVALID_HANDLE_VAL (~0ull)

/* file32*.c: directory searches (open files, file mappings, and pipes: below).
 * MAX_FIND=64       -> H_FIND0 + 4*i covers 0x500..0x5FC (< 0x600).
 * Gap 0x900..0xFFF is used by win32_int.h (H_REG0, H_PCON0). */
#define H_FIND0 0x500ull

/* sync32.c: threads, events, semaphores, mutexes, waitable timers */
#define SYNC_HANDLE0    0x1000ull
#define SYNC_HANDLE_END 0x10000ull

/* user32_*.c, gdi32_*.c: windows, device contexts, GDI objects, stock objects, cursors/icons */
#define HWND_BASE        0x10000ull
#define HWND_DESKTOP_WIN 0x1FFFCull /* GetDesktopWindow() / WindowFromDC(GetDC(NULL)) */
#define HDC_BASE         0x20000ull
#define HOBJ_BASE        0x30000ull
#define STOCK_BASE       0x40000ull
#define H_CURSOR         0x50001ull
#define H_ICON           0x50002ull
#define H_MONITOR        0x50003ull

/* sock32.c: SOCKETs, SOCK_HANDLE0 + 4*i for i < MAX_PROC_SOCKETS (net.h): 0x80000..0x80FFC */
#define SOCK_HANDLE0    0x80000ull
#define SOCK_HANDLE_END 0x90000ull

/* sync32.c: waitable process handles (H_PROC0 + 4*i, i < H_PROC_MAX: 0x60000..0x603FC);
 * win32_process.c: Toolhelp snapshots (H_SNAP0 + 4*i) */
#define H_PROC0    0x60000ull
#define H_PROC_MAX 256u
#define H_PROC_END (H_PROC0 + 4ull * H_PROC_MAX)
#define H_SNAP0    0x70000ull

/* file32*.c: open files (H_FILE0 + 4*i, room for 16384) and file mappings (H_MAP0 + 4*i,
 * room for 16384). file32_int.h checks that MAX_OPEN and MAX_MAP fit. */
#define H_FILE0   0xA0000ull
#define H_MAP0    0xB0000ull
#define H_MAP_END 0xC0000ull

/* win32_iocp.c: I/O completion ports (H_IOCP0 + 4*i, i < MAX_IOCP: 0xC0000..0xC01FC) */
#define H_IOCP0    0xC0000ull
#define H_IOCP_END 0xC1000ull

/* file32*.c: per-process pipe ends (H_PIPE0 + 4*i, i < MAX_PIPE_ENDS: 0xD0000..0xD07FC) */
#define H_PIPE0    0xD0000ull
#define H_PIPE_END 0xD1000ull

/* user32_misc.c / user32_icon.c / user32_menu.c: PackDDElParam / UnpackDDElParam slots
 * (H_DDE0 + i: 0xE0000..0xE001F), accelerator tables (H_ACCEL0 + 4*i: 0xE1000..0xE107C),
 * DeferWindowPos batches (H_DWP0 + 4*i: 0xE2000..0xE203C), icons/cursors (H_ICON0 + 4*i:
 * 0xE3000..0xE33FC), menus (H_MENU0 + 4*i: 0xE4000..0xE47FC). */
#define GUI_HANDLE_STEP 4ull
#define H_DDE0          0xE0000ull
#define H_DDE_END       0xE1000ull
#define H_ACCEL0        0xE1000ull
#define H_ACCEL_END     0xE2000ull
#define H_DWP0          0xE2000ull
#define H_DWP_END       0xE3000ull
#define H_ICON0         0xE3000ull
#define H_ICON_END      0xE4000ull
#define H_MENU0         0xE4000ull
#define H_MENU_END      0xE5000ull

/* 16-bit window class atom space (ATOM, not a kernel HANDLE) */
#define ATOM_BASE 0xC000ull

#endif /* PETRA_HANDLES_H */
