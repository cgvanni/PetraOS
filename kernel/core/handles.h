/* handles.h -- authoritative Win32 kernel handle range map.
 *
 * Every handle space in PetraOS is listed here so ranges cannot silently
 * collide when table limits grow. All user-visible handles are non-zero.
 */
#ifndef PETRA_HANDLES_H
#define PETRA_HANDLES_H

/* Pseudo / standard handles */
#define H_STDIN             0x03ull
#define H_STDOUT            0x07ull
#define H_STDERR            0x0Bull
#define H_NUL               0x0Full
#define H_PROCESS           (~0ull)         /* GetCurrentProcess() pseudo handle */
#define H_THREAD_SELF       (~1ull)         /* GetCurrentThread() pseudo handle  */
#define INVALID_HANDLE_VAL  (~0ull)

/* file32*.c: directory searches and anonymous pipes (open files and file mappings: below).
 * MAX_FIND=64       -> H_FIND0 + 4*i covers 0x500..0x5FC (< 0x600).
 * MAX_PIPE_ENDS=128 -> H_PIPE0 + 4*i covers 0x700..0x8FC (< 0x900; win32_int.h uses 0x900..0xFFF). */
#define H_FIND0             0x500ull
#define H_PIPE0             0x700ull        /* per-process pipe-end handle i: +4*i */

/* sync32.c: threads, events, semaphores, mutexes, waitable timers */
#define SYNC_HANDLE0        0x1000ull
#define SYNC_HANDLE_END     0x10000ull

/* user32_*.c, gdi32_*.c: windows, device contexts, GDI objects, stock objects, cursors/icons */
#define HWND_BASE           0x10000ull
#define HWND_DESKTOP_WIN    0x1FFFCull      /* GetDesktopWindow() / WindowFromDC(GetDC(NULL)) */
#define HDC_BASE            0x20000ull
#define HOBJ_BASE           0x30000ull
#define STOCK_BASE          0x40000ull
#define H_CURSOR            0x50001ull
#define H_ICON              0x50002ull
#define H_MONITOR           0x50003ull

/* sock32.c: SOCKETs, SOCK_HANDLE0 + 4*i for i < MAX_PROC_SOCKETS (net.h): 0x80000..0x80FFC */
#define SOCK_HANDLE0        0x80000ull
#define SOCK_HANDLE_END     0x90000ull

/* sync32.c: waitable process handles (H_PROC0 + 4*i, i < H_PROC_MAX: 0x60000..0x600FC);
 * win32_process.c: Toolhelp snapshots (H_SNAP0 + 4*i) */
#define H_PROC0             0x60000ull
#define H_PROC_MAX          64u
#define H_PROC_END          (H_PROC0 + 4ull * H_PROC_MAX)
#define H_SNAP0             0x70000ull

/* file32*.c: open files (H_FILE0 + 4*i, room for 16384) and file mappings (H_MAP0 + 4*i,
 * room for 16384). file32_int.h checks that MAX_OPEN and MAX_MAP fit. */
#define H_FILE0             0xA0000ull
#define H_MAP0              0xB0000ull
#define H_MAP_END           0xC0000ull

/* win32_iocp.c: I/O completion ports (H_IOCP0 + 4*i, i < MAX_IOCP: 0xC0000..0xC01FC) */
#define H_IOCP0             0xC0000ull
#define H_IOCP_END          0xC1000ull

/* 16-bit window class atom space (ATOM, not a kernel HANDLE) */
#define ATOM_BASE           0xC000ull

#endif /* PETRA_HANDLES_H */
