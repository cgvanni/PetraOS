/* win_struct.h -- shared definition of Windows ABI structures for the kernel.
 *
 * Freestanding kernel C code does not include <windows.h>. Windows structures
 * read from or written to ring-3 memory are declared here with compile-time
 * size assertions matching the Microsoft x64 and x86 (WoW64) ABIs (RULES.md 4.2).
 *
 * Structs use the Win* prefix so they never collide with internal kernel types
 * (such as Rect in gfx.h or Win/Msg in gui32_int.h). Where x86 WoW64 differs
 * from x64, the x86 layout uses the _x86 or 32 suffix.
 *
 * Known gaps:
 *   - PE header structs already declared in kernel/core/pe.h (FileHdr, DataDir,
 *     SecHdr) remain there until pe.c is converted.
 *   - sock32.c still holds a local WsaOverlapped layout matching WinOverlapped.
 *   - x86 WoW64 variants for WinCursorInfo, WinIconInfo, and WinPerformanceInfo
 *     will be added when their callers are converted.
 */
#pragma once
#include "kernel.h"

#define WIN_OFF(T, F)           ((usize)&((const T *)0)->F)
#define WIN_CHECK_SIZE(T, N)    typedef char chk_win_sizeof_##T[(sizeof(T) == (N)) ? 1 : -1]
#define WIN_CHECK_OFF(T, F, O)  typedef char chk_win_off_##T##_##F[(WIN_OFF(T, F) == (O)) ? 1 : -1]

/* ------------------------------------------------------------------ */
/* Geometry and time                                                    */
/* ------------------------------------------------------------------ */
typedef struct WinPoint {
    i32 x, y;
} WinPoint;
WIN_CHECK_SIZE(WinPoint, 8);

typedef struct WinRect {
    i32 left, top, right, bottom;
} WinRect;
WIN_CHECK_SIZE(WinRect, 16);

typedef struct WinSize {
    i32 cx, cy;
} WinSize;
WIN_CHECK_SIZE(WinSize, 8);

typedef struct WinFileTime {
    u32 low, high;
} WinFileTime;
WIN_CHECK_SIZE(WinFileTime, 8);

typedef struct WinSystemTime {
    u16 year, month, day_of_week, day;
    u16 hour, minute, second, millisecond;
} WinSystemTime;
WIN_CHECK_SIZE(WinSystemTime, 16);

/* ------------------------------------------------------------------ */
/* Overlapped I/O, virtual memory, and system information               */
/* ------------------------------------------------------------------ */
typedef struct WinOverlapped {
    u64 internal;
    u64 internal_high;
    u32 offset;
    u32 offset_high;
    u64 event;
} WinOverlapped;
WIN_CHECK_SIZE(WinOverlapped, 32);
WIN_CHECK_OFF(WinOverlapped, event, 24);

typedef struct WinOverlapped32 {
    u32 internal;
    u32 internal_high;
    u32 offset;
    u32 offset_high;
    u32 event;
} WinOverlapped32;
WIN_CHECK_SIZE(WinOverlapped32, 20);
WIN_CHECK_OFF(WinOverlapped32, event, 16);

typedef struct WinMemoryBasicInfo {
    u64 base_addr;
    u64 alloc_base;
    u32 alloc_protect;
    u16 partition_id;
    u16 pad0;
    u64 region_size;
    u32 state;
    u32 protect;
    u32 type;
    u32 pad1;
} WinMemoryBasicInfo;
WIN_CHECK_SIZE(WinMemoryBasicInfo, 48);
WIN_CHECK_OFF(WinMemoryBasicInfo, region_size, 24);
WIN_CHECK_OFF(WinMemoryBasicInfo, type, 40);

typedef struct WinMemoryBasicInfo32 {
    u32 base_addr;
    u32 alloc_base;
    u32 alloc_protect;
    u32 region_size;
    u32 state;
    u32 protect;
    u32 type;
} WinMemoryBasicInfo32;
WIN_CHECK_SIZE(WinMemoryBasicInfo32, 28);

typedef struct WinMemoryStatusEx {
    u32 length;
    u32 memory_load;
    u64 total_phys;
    u64 avail_phys;
    u64 total_page_file;
    u64 avail_page_file;
    u64 total_virtual;
    u64 avail_virtual;
    u64 avail_extended_virtual;
} WinMemoryStatusEx;
WIN_CHECK_SIZE(WinMemoryStatusEx, 64);

typedef struct WinSystemInfo {
    u16 processor_arch;
    u16 reserved;
    u32 page_size;
    u64 min_app_addr;
    u64 max_app_addr;
    u64 active_proc_mask;
    u32 num_processors;
    u32 processor_type;
    u32 alloc_granularity;
    u16 processor_level;
    u16 processor_revision;
} WinSystemInfo;
WIN_CHECK_SIZE(WinSystemInfo, 48);
WIN_CHECK_OFF(WinSystemInfo, num_processors, 32);

typedef struct WinSystemInfo32 {
    u16 processor_arch;
    u16 reserved;
    u32 page_size;
    u32 min_app_addr;
    u32 max_app_addr;
    u32 active_proc_mask;
    u32 num_processors;
    u32 processor_type;
    u32 alloc_granularity;
    u16 processor_level;
    u16 processor_revision;
} WinSystemInfo32;
WIN_CHECK_SIZE(WinSystemInfo32, 36);
WIN_CHECK_OFF(WinSystemInfo32, num_processors, 20);

/* ------------------------------------------------------------------ */
/* Files and directory enumeration                                      */
/* ------------------------------------------------------------------ */
typedef struct WinByHandleFileInfo {
    u32         file_attrs;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    u32         volume_serial;
    u32         file_size_high;
    u32         file_size_low;
    u32         num_links;
    u32         file_index_high;
    u32         file_index_low;
} WinByHandleFileInfo;
WIN_CHECK_SIZE(WinByHandleFileInfo, 52);

typedef struct WinFindDataA {
    u32         file_attrs;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    u32         file_size_high;
    u32         file_size_low;
    u32         reserved0;
    u32         reserved1;
    char        file_name[260];
    char        alt_file_name[14];
    u16         pad;
} WinFindDataA;
WIN_CHECK_SIZE(WinFindDataA, 320);
WIN_CHECK_OFF(WinFindDataA, file_name, 44);

typedef struct WinFindDataW {
    u32         file_attrs;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    u32         file_size_high;
    u32         file_size_low;
    u32         reserved0;
    u32         reserved1;
    u16         file_name[260];
    u16         alt_file_name[14];
} WinFindDataW;
WIN_CHECK_SIZE(WinFindDataW, 592);
WIN_CHECK_OFF(WinFindDataW, file_name, 44);

typedef struct WinFileNotifyInfo {
    u32 next_entry_offset;
    u32 action;
    u32 file_name_length;
    u16 file_name[1];
    u16 pad;
} WinFileNotifyInfo;
WIN_CHECK_SIZE(WinFileNotifyInfo, 16);
WIN_CHECK_OFF(WinFileNotifyInfo, file_name, 12);

/* ------------------------------------------------------------------ */
/* Processes, version, and performance information                      */
/* ------------------------------------------------------------------ */
typedef struct WinStartupInfo {
    u32 cb;
    u32 pad0;
    u64 reserved;
    u64 desktop;
    u64 title;
    u32 x, y, x_size, y_size;
    u32 x_count_chars, y_count_chars, fill_attribute, flags;
    u16 show_window;
    u16 cb_reserved2;
    u32 pad1;
    u64 lp_reserved2;
    u64 std_input;
    u64 std_output;
    u64 std_error;
} WinStartupInfo;
WIN_CHECK_SIZE(WinStartupInfo, 104);
WIN_CHECK_OFF(WinStartupInfo, flags, 60);
WIN_CHECK_OFF(WinStartupInfo, std_input, 80);

typedef struct WinStartupInfo32 {
    u32 cb;
    u32 reserved;
    u32 desktop;
    u32 title;
    u32 x, y, x_size, y_size;
    u32 x_count_chars, y_count_chars, fill_attribute, flags;
    u16 show_window;
    u16 cb_reserved2;
    u32 lp_reserved2;
    u32 std_input;
    u32 std_output;
    u32 std_error;
} WinStartupInfo32;
WIN_CHECK_SIZE(WinStartupInfo32, 68);
WIN_CHECK_OFF(WinStartupInfo32, flags, 44);
WIN_CHECK_OFF(WinStartupInfo32, std_input, 56);

typedef struct WinProcessInfo {
    u64 process;
    u64 thread;
    u32 pid;
    u32 tid;
} WinProcessInfo;
WIN_CHECK_SIZE(WinProcessInfo, 24);

typedef struct WinProcessInfo32 {
    u32 process;
    u32 thread;
    u32 pid;
    u32 tid;
} WinProcessInfo32;
WIN_CHECK_SIZE(WinProcessInfo32, 16);

/* PROCESSENTRY32 / PROCESSENTRY32W: the "32" is part of Microsoft's Toolhelp32
   API name. WinProcessEntry32A/W are x64 layouts (304/568 B); *_x86 are x86 (296/556 B). */
typedef struct WinProcessEntry32A {
    u32  size;
    u32  usage;
    u32  pid;
    u32  pad0;
    u64  default_heap_id;
    u32  module_id;
    u32  threads;
    u32  parent_pid;
    i32  pri_class_base;
    u32  flags;
    char exe_file[260];
} WinProcessEntry32A;
WIN_CHECK_SIZE(WinProcessEntry32A, 304);
WIN_CHECK_OFF(WinProcessEntry32A, threads, 28);
WIN_CHECK_OFF(WinProcessEntry32A, exe_file, 44);

typedef struct WinProcessEntry32A_x86 {
    u32  size;
    u32  usage;
    u32  pid;
    u32  default_heap_id;
    u32  module_id;
    u32  threads;
    u32  parent_pid;
    i32  pri_class_base;
    u32  flags;
    char exe_file[260];
} WinProcessEntry32A_x86;
WIN_CHECK_SIZE(WinProcessEntry32A_x86, 296);
WIN_CHECK_OFF(WinProcessEntry32A_x86, threads, 20);
WIN_CHECK_OFF(WinProcessEntry32A_x86, exe_file, 36);

typedef struct WinProcessEntry32W {
    u32 size;
    u32 usage;
    u32 pid;
    u32 pad0;
    u64 default_heap_id;
    u32 module_id;
    u32 threads;
    u32 parent_pid;
    i32 pri_class_base;
    u32 flags;
    u16 exe_file[260];
    u32 pad1;
} WinProcessEntry32W;
WIN_CHECK_SIZE(WinProcessEntry32W, 568);
WIN_CHECK_OFF(WinProcessEntry32W, threads, 28);
WIN_CHECK_OFF(WinProcessEntry32W, exe_file, 44);

typedef struct WinProcessEntry32W_x86 {
    u32 size;
    u32 usage;
    u32 pid;
    u32 default_heap_id;
    u32 module_id;
    u32 threads;
    u32 parent_pid;
    i32 pri_class_base;
    u32 flags;
    u16 exe_file[260];
} WinProcessEntry32W_x86;
WIN_CHECK_SIZE(WinProcessEntry32W_x86, 556);
WIN_CHECK_OFF(WinProcessEntry32W_x86, threads, 20);
WIN_CHECK_OFF(WinProcessEntry32W_x86, exe_file, 36);

typedef struct WinOsVersionInfoA {
    u32  size;
    u32  major;
    u32  minor;
    u32  build;
    u32  platform_id;
    char csd_version[128];
} WinOsVersionInfoA;
WIN_CHECK_SIZE(WinOsVersionInfoA, 148);

typedef struct WinOsVersionInfoW {
    u32 size;
    u32 major;
    u32 minor;
    u32 build;
    u32 platform_id;
    u16 csd_version[128];
} WinOsVersionInfoW;
WIN_CHECK_SIZE(WinOsVersionInfoW, 276);

typedef struct WinOsVersionInfoExA {
    u32  size;
    u32  major;
    u32  minor;
    u32  build;
    u32  platform_id;
    char csd_version[128];
    u16  sp_major;
    u16  sp_minor;
    u16  suite_mask;
    u8   product_type;
    u8   reserved;
} WinOsVersionInfoExA;
WIN_CHECK_SIZE(WinOsVersionInfoExA, 156);

typedef struct WinOsVersionInfoExW {
    u32 size;
    u32 major;
    u32 minor;
    u32 build;
    u32 platform_id;
    u16 csd_version[128];
    u16 sp_major;
    u16 sp_minor;
    u16 suite_mask;
    u8  product_type;
    u8  reserved;
} WinOsVersionInfoExW;
WIN_CHECK_SIZE(WinOsVersionInfoExW, 284);

typedef struct WinPerformanceInfo {
    u32 cb;
    u32 pad0;
    u64 commit_total;
    u64 commit_limit;
    u64 commit_peak;
    u64 physical_total;
    u64 physical_available;
    u64 system_cache;
    u64 kernel_total;
    u64 kernel_paged;
    u64 kernel_nonpaged;
    u64 page_size;
    u32 handle_count;
    u32 process_count;
    u32 thread_count;
    u32 pad1;
} WinPerformanceInfo;
WIN_CHECK_SIZE(WinPerformanceInfo, 104);
WIN_CHECK_OFF(WinPerformanceInfo, commit_total, 8);
WIN_CHECK_OFF(WinPerformanceInfo, handle_count, 88);

/* ------------------------------------------------------------------ */
/* User32 and GDI32 structures                                          */
/* ------------------------------------------------------------------ */
typedef struct WinMsg {
    u64      hwnd;
    u32      message;
    u32      pad0;
    u64      wparam;
    u64      lparam;
    u32      time;
    WinPoint pt;
    u32      pad1;
} WinMsg;
WIN_CHECK_SIZE(WinMsg, 48);
WIN_CHECK_OFF(WinMsg, wparam, 16);
WIN_CHECK_OFF(WinMsg, pt, 36);

typedef struct WinMsg32 {
    u32      hwnd;
    u32      message;
    u32      wparam;
    u32      lparam;
    u32      time;
    WinPoint pt;
} WinMsg32;
WIN_CHECK_SIZE(WinMsg32, 28);

typedef struct WinPaintStruct {
    u64     hdc;
    i32     erase;
    WinRect paint;
    i32     restore;
    i32     inc_update;
    u8      reserved[32];
    u32     pad;
} WinPaintStruct;
WIN_CHECK_SIZE(WinPaintStruct, 72);
WIN_CHECK_OFF(WinPaintStruct, paint, 12);

typedef struct WinPaintStruct32 {
    u32     hdc;
    i32     erase;
    WinRect paint;
    i32     restore;
    i32     inc_update;
    u8      reserved[32];
} WinPaintStruct32;
WIN_CHECK_SIZE(WinPaintStruct32, 64);

typedef struct WinWindowPos {
    u64 hwnd;
    u64 hwnd_insert_after;
    i32 x, y, cx, cy;
    u32 flags;
    u32 pad;
} WinWindowPos;
WIN_CHECK_SIZE(WinWindowPos, 40);
WIN_CHECK_OFF(WinWindowPos, flags, 32);

typedef struct WinWindowPos32 {
    u32 hwnd;
    u32 hwnd_insert_after;
    i32 x, y, cx, cy;
    u32 flags;
} WinWindowPos32;
WIN_CHECK_SIZE(WinWindowPos32, 28);

typedef struct WinMinMaxInfo {
    WinPoint reserved;
    WinPoint max_size;
    WinPoint max_position;
    WinPoint min_track_size;
    WinPoint max_track_size;
} WinMinMaxInfo;
WIN_CHECK_SIZE(WinMinMaxInfo, 40);

typedef struct WinCursorInfo {
    u32      cb_size;
    u32      flags;
    u64      cursor;
    WinPoint screen_pos;
} WinCursorInfo;
WIN_CHECK_SIZE(WinCursorInfo, 24);
WIN_CHECK_OFF(WinCursorInfo, screen_pos, 16);

typedef struct WinIconInfo {
    i32 is_icon;
    u32 x_hotspot;
    u32 y_hotspot;
    u32 pad;
    u64 mask_bmp;
    u64 color_bmp;
} WinIconInfo;
WIN_CHECK_SIZE(WinIconInfo, 32);

typedef struct WinBitmapInfoHeader {
    u32 size;
    i32 width;
    i32 height;
    u16 planes;
    u16 bit_count;
    u32 compression;
    u32 size_image;
    i32 x_pels_per_meter;
    i32 y_pels_per_meter;
    u32 clr_used;
    u32 clr_important;
} WinBitmapInfoHeader;
WIN_CHECK_SIZE(WinBitmapInfoHeader, 40);

typedef struct WinWndClassEx {
    u32 cb_size;
    u32 style;
    u64 wnd_proc;
    i32 cls_extra;
    i32 wnd_extra;
    u64 instance;
    u64 icon;
    u64 cursor;
    u64 background;
    u64 menu_name;
    u64 class_name;
    u64 icon_sm;
} WinWndClassEx;
WIN_CHECK_SIZE(WinWndClassEx, 80);
WIN_CHECK_OFF(WinWndClassEx, class_name, 64);

typedef struct WinWndClassEx32 {
    u32 cb_size;
    u32 style;
    u32 wnd_proc;
    i32 cls_extra;
    i32 wnd_extra;
    u32 instance;
    u32 icon;
    u32 cursor;
    u32 background;
    u32 menu_name;
    u32 class_name;
    u32 icon_sm;
} WinWndClassEx32;
WIN_CHECK_SIZE(WinWndClassEx32, 48);

typedef struct WinCreateStruct {
    u64 create_params;
    u64 instance;
    u64 menu;
    u64 parent;
    i32 cy, cx, y, x;
    i32 style;
    u32 pad0;
    u64 name;
    u64 class_name;
    u32 ex_style;
    u32 pad1;
} WinCreateStruct;
WIN_CHECK_SIZE(WinCreateStruct, 80);
WIN_CHECK_OFF(WinCreateStruct, ex_style, 72);

typedef struct WinCreateStruct32 {
    u32 create_params;
    u32 instance;
    u32 menu;
    u32 parent;
    i32 cy, cx, y, x;
    i32 style;
    u32 name;
    u32 class_name;
    u32 ex_style;
} WinCreateStruct32;
WIN_CHECK_SIZE(WinCreateStruct32, 48);

/* ------------------------------------------------------------------ */
/* Winsock structures                                                   */
/* ------------------------------------------------------------------ */
typedef struct WinSockAddrIn {
    u16 family;
    u16 port;
    u32 addr;
    u8  zero[8];
} WinSockAddrIn;
WIN_CHECK_SIZE(WinSockAddrIn, 16);

typedef struct WinWsaData {
    u16  version;
    u16  high_version;
    u16  max_sockets;
    u16  max_udp_dg;
    u64  vendor_info;
    char description[257];
    char system_status[129];
    u8   pad[6];
} WinWsaData;
WIN_CHECK_SIZE(WinWsaData, 408);
WIN_CHECK_OFF(WinWsaData, description, 16);

typedef struct WinWsaData32 {
    u16  version;
    u16  high_version;
    char description[257];
    char system_status[129];
    u16  max_sockets;
    u16  max_udp_dg;
    u32  vendor_info;
} WinWsaData32;
WIN_CHECK_SIZE(WinWsaData32, 400);
WIN_CHECK_OFF(WinWsaData32, max_sockets, 390);

/* ------------------------------------------------------------------ */
/* PE-COFF and exception structures                                     */
/* ------------------------------------------------------------------ */
typedef struct WinImageDosHeader {
    u16 magic;
    u16 cblp, cp, crlc, cparhdr, minalloc, maxalloc;
    u16 ss, sp, csum, ip, cs, lfarlc, ovno;
    u16 res[4];
    u16 oemid, oeminfo;
    u16 res2[10];
    i32 lfanew;
} WinImageDosHeader;
WIN_CHECK_SIZE(WinImageDosHeader, 64);
WIN_CHECK_OFF(WinImageDosHeader, lfanew, 0x3C);

typedef struct WinImageExportDir {
    u32 characteristics;
    u32 time_date_stamp;
    u16 major_version;
    u16 minor_version;
    u32 name;
    u32 base;
    u32 num_functions;
    u32 num_names;
    u32 addr_of_functions;
    u32 addr_of_names;
    u32 addr_of_name_ordinals;
} WinImageExportDir;
WIN_CHECK_SIZE(WinImageExportDir, 40);

typedef struct WinImageImportDesc {
    u32 orig_first_thunk;
    u32 time_date_stamp;
    u32 forwarder_chain;
    u32 name;
    u32 first_thunk;
} WinImageImportDesc;
WIN_CHECK_SIZE(WinImageImportDesc, 20);

typedef struct WinImageTlsDir32 {
    u32 start_addr_of_raw_data;
    u32 end_addr_of_raw_data;
    u32 addr_of_index;
    u32 addr_of_callbacks;
    u32 size_of_zero_fill;
    u32 characteristics;
} WinImageTlsDir32;
WIN_CHECK_SIZE(WinImageTlsDir32, 24);

typedef struct WinImageTlsDir64 {
    u64 start_addr_of_raw_data;
    u64 end_addr_of_raw_data;
    u64 addr_of_index;
    u64 addr_of_callbacks;
    u32 size_of_zero_fill;
    u32 characteristics;
} WinImageTlsDir64;
WIN_CHECK_SIZE(WinImageTlsDir64, 40);

typedef struct WinExceptionRecord64 {
    u32 code;
    u32 flags;
    u64 record;
    u64 address;
    u32 num_params;
    u32 unused_align;
    u64 params[15];
} WinExceptionRecord64;
WIN_CHECK_SIZE(WinExceptionRecord64, 152);

typedef struct WinExceptionRecord32 {
    u32 code;
    u32 flags;
    u32 record;
    u32 address;
    u32 num_params;
    u32 params[15];
} WinExceptionRecord32;
WIN_CHECK_SIZE(WinExceptionRecord32, 80);

/* ------------------------------------------------------------------ */
/* Security and certificates                                            */
/* ------------------------------------------------------------------ */
typedef struct WinSid {
    u8  revision;
    u8  sub_auth_count;
    u8  authority[6];
    u32 sub_auth[1];
} WinSid;
WIN_CHECK_SIZE(WinSid, 12);
WIN_CHECK_OFF(WinSid, sub_auth_count, 1);
WIN_CHECK_OFF(WinSid, authority, 2);
WIN_CHECK_OFF(WinSid, sub_auth, 8);

typedef struct WinLuid {
    u32 low;
    i32 high;
} WinLuid;
WIN_CHECK_SIZE(WinLuid, 8);

typedef struct WinLuidAndAttributes {
    WinLuid luid;
    u32     attributes;
} WinLuidAndAttributes;
WIN_CHECK_SIZE(WinLuidAndAttributes, 12);
WIN_CHECK_OFF(WinLuidAndAttributes, attributes, 8);

typedef struct WinPrivilegeSet {
    u32                  privilege_count;
    u32                  control;
    WinLuidAndAttributes privilege[1];
} WinPrivilegeSet;
WIN_CHECK_SIZE(WinPrivilegeSet, 20);
WIN_CHECK_OFF(WinPrivilegeSet, control, 4);
WIN_CHECK_OFF(WinPrivilegeSet, privilege, 8);

typedef struct WinCertInfo {
    u8          head[64];
    WinFileTime not_before;
    WinFileTime not_after;
    u8          tail[128];
} WinCertInfo;
WIN_CHECK_SIZE(WinCertInfo, 208);
WIN_CHECK_OFF(WinCertInfo, not_before, 64);
WIN_CHECK_OFF(WinCertInfo, not_after, 72);

typedef struct WinCertInfo32 {
    u8          head[32];
    WinFileTime not_before;
    WinFileTime not_after;
    u8          tail[64];
} WinCertInfo32;
WIN_CHECK_SIZE(WinCertInfo32, 112);
WIN_CHECK_OFF(WinCertInfo32, not_before, 32);
WIN_CHECK_OFF(WinCertInfo32, not_after, 40);
