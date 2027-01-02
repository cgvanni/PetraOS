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

#define WIN_OFF(T, F)          ((usize) & ((const T *)0)->F)
#define WIN_CHECK_SIZE(T, N)   typedef char chk_win_sizeof_##T[(sizeof(T) == (N)) ? 1 : -1]
#define WIN_CHECK_OFF(T, F, O) typedef char chk_win_off_##T##_##F[(WIN_OFF(T, F) == (O)) ? 1 : -1]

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
    u32 file_attrs;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    u32 volume_serial;
    u32 file_size_high;
    u32 file_size_low;
    u32 num_links;
    u32 file_index_high;
    u32 file_index_low;
} WinByHandleFileInfo;
WIN_CHECK_SIZE(WinByHandleFileInfo, 52);

typedef struct WinFindDataA {
    u32 file_attrs;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    u32 file_size_high;
    u32 file_size_low;
    u32 reserved0;
    u32 reserved1;
    char file_name[260];
    char alt_file_name[14];
    u16 pad;
} WinFindDataA;
WIN_CHECK_SIZE(WinFindDataA, 320);
WIN_CHECK_OFF(WinFindDataA, file_name, 44);

typedef struct WinFindDataW {
    u32 file_attrs;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    u32 file_size_high;
    u32 file_size_low;
    u32 reserved0;
    u32 reserved1;
    u16 file_name[260];
    u16 alt_file_name[14];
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
    char exe_file[260];
} WinProcessEntry32A;
WIN_CHECK_SIZE(WinProcessEntry32A, 304);
WIN_CHECK_OFF(WinProcessEntry32A, threads, 28);
WIN_CHECK_OFF(WinProcessEntry32A, exe_file, 44);

typedef struct WinProcessEntry32A_x86 {
    u32 size;
    u32 usage;
    u32 pid;
    u32 default_heap_id;
    u32 module_id;
    u32 threads;
    u32 parent_pid;
    i32 pri_class_base;
    u32 flags;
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
    u32 size;
    u32 major;
    u32 minor;
    u32 build;
    u32 platform_id;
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
    u32 size;
    u32 major;
    u32 minor;
    u32 build;
    u32 platform_id;
    char csd_version[128];
    u16 sp_major;
    u16 sp_minor;
    u16 suite_mask;
    u8 product_type;
    u8 reserved;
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
    u8 product_type;
    u8 reserved;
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
    u64 hwnd;
    u32 message;
    u32 pad0;
    u64 wparam;
    u64 lparam;
    u32 time;
    WinPoint pt;
    u32 pad1;
} WinMsg;
WIN_CHECK_SIZE(WinMsg, 48);
WIN_CHECK_OFF(WinMsg, wparam, 16);
WIN_CHECK_OFF(WinMsg, pt, 36);

typedef struct WinMsg32 {
    u32 hwnd;
    u32 message;
    u32 wparam;
    u32 lparam;
    u32 time;
    WinPoint pt;
} WinMsg32;
WIN_CHECK_SIZE(WinMsg32, 28);

typedef struct WinPaintStruct {
    u64 hdc;
    i32 erase;
    WinRect paint;
    i32 restore;
    i32 inc_update;
    u8 reserved[32];
    u32 pad;
} WinPaintStruct;
WIN_CHECK_SIZE(WinPaintStruct, 72);
WIN_CHECK_OFF(WinPaintStruct, paint, 12);

typedef struct WinPaintStruct32 {
    u32 hdc;
    i32 erase;
    WinRect paint;
    i32 restore;
    i32 inc_update;
    u8 reserved[32];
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
    u32 cb_size;
    u32 flags;
    u64 cursor;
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
    u8 zero[8];
} WinSockAddrIn;
WIN_CHECK_SIZE(WinSockAddrIn, 16);

typedef struct WinWsaData {
    u16 version;
    u16 high_version;
    u16 max_sockets;
    u16 max_udp_dg;
    u64 vendor_info;
    char description[257];
    char system_status[129];
    u8 pad[6];
} WinWsaData;
WIN_CHECK_SIZE(WinWsaData, 408);
WIN_CHECK_OFF(WinWsaData, description, 16);

typedef struct WinWsaData32 {
    u16 version;
    u16 high_version;
    char description[257];
    char system_status[129];
    u16 max_sockets;
    u16 max_udp_dg;
    u32 vendor_info;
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
    u8 revision;
    u8 sub_auth_count;
    u8 authority[6];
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
    u32 attributes;
} WinLuidAndAttributes;
WIN_CHECK_SIZE(WinLuidAndAttributes, 12);
WIN_CHECK_OFF(WinLuidAndAttributes, attributes, 8);

typedef struct WinPrivilegeSet {
    u32 privilege_count;
    u32 control;
    WinLuidAndAttributes privilege[1];
} WinPrivilegeSet;
WIN_CHECK_SIZE(WinPrivilegeSet, 20);
WIN_CHECK_OFF(WinPrivilegeSet, control, 4);
WIN_CHECK_OFF(WinPrivilegeSet, privilege, 8);

typedef struct WinCertInfo {
    u8 head[64];
    WinFileTime not_before;
    WinFileTime not_after;
    u8 tail[128];
} WinCertInfo;
WIN_CHECK_SIZE(WinCertInfo, 208);
WIN_CHECK_OFF(WinCertInfo, not_before, 64);
WIN_CHECK_OFF(WinCertInfo, not_after, 72);

typedef struct WinCertInfo32 {
    u8 head[32];
    WinFileTime not_before;
    WinFileTime not_after;
    u8 tail[64];
} WinCertInfo32;
WIN_CHECK_SIZE(WinCertInfo32, 112);
WIN_CHECK_OFF(WinCertInfo32, not_before, 32);
WIN_CHECK_OFF(WinCertInfo32, not_after, 40);

/* ------------------------------------------------------------------ */
/* Additional Windows ABI structures (x64)                              */
/* ------------------------------------------------------------------ */
typedef struct WinOfStruct {
    u8 c_bytes;
    u8 fixed_disk;
    u16 err_code;
    u16 reserved1;
    u16 reserved2;
    char path_name[128];
} WinOfStruct;
WIN_CHECK_SIZE(WinOfStruct, 136);
WIN_CHECK_OFF(WinOfStruct, path_name, 8);

typedef struct WinOverlappedEntry {
    u64 completion_key;
    u64 overlapped;
    u64 internal;
    u32 bytes_transferred;
    u32 pad;
} WinOverlappedEntry;
WIN_CHECK_SIZE(WinOverlappedEntry, 32);

typedef struct WinModuleInfo {
    u64 base_of_dll;
    u32 size_of_image;
    u32 pad;
    u64 entry_point;
} WinModuleInfo;
WIN_CHECK_SIZE(WinModuleInfo, 24);

typedef struct WinWorkingSetExInfo {
    u64 virtual_address;
    u64 virtual_attributes;
} WinWorkingSetExInfo;
WIN_CHECK_SIZE(WinWorkingSetExInfo, 16);

typedef struct WinSecurityDescriptor {
    u8 revision;
    u8 sbz1;
    u16 control;
    u32 pad;
    u64 owner;
    u64 group;
    u64 sacl;
    u64 dacl;
} WinSecurityDescriptor;
WIN_CHECK_SIZE(WinSecurityDescriptor, 40);
WIN_CHECK_OFF(WinSecurityDescriptor, owner, 8);
WIN_CHECK_OFF(WinSecurityDescriptor, dacl, 32);

typedef struct WinSecurityAttributes {
    u32 length;
    u32 pad0;
    u64 security_descriptor;
    i32 inherit_handle;
    u32 pad1;
} WinSecurityAttributes;
WIN_CHECK_SIZE(WinSecurityAttributes, 24);

typedef struct WinVariant {
    u16 vt;
    u16 reserved[3];
    u64 data[2];
} WinVariant;
WIN_CHECK_SIZE(WinVariant, 24);

typedef struct WinTimeCaps {
    u32 period_min;
    u32 period_max;
} WinTimeCaps;
WIN_CHECK_SIZE(WinTimeCaps, 8);

typedef struct WinGroupAffinity {
    u64 mask;
    u16 group;
    u16 reserved[3];
} WinGroupAffinity;
WIN_CHECK_SIZE(WinGroupAffinity, 16);
WIN_CHECK_OFF(WinGroupAffinity, group, 8);

typedef struct WinGroupAffinity32 {
    u32 mask;
    u16 group;
    u16 reserved[3];
} WinGroupAffinity32;
WIN_CHECK_SIZE(WinGroupAffinity32, 12);
WIN_CHECK_OFF(WinGroupAffinity32, group, 4);

typedef struct WinExplicitAccessW {
    u32 access_permissions;
    u32 access_mode;
    u32 inheritance;
    u32 pad;
    u8 trustee[32];
} WinExplicitAccessW;
WIN_CHECK_SIZE(WinExplicitAccessW, 48);

typedef struct WinPropertyKey {
    u8 fmtid[16];
    u32 pid;
} WinPropertyKey;
WIN_CHECK_SIZE(WinPropertyKey, 20);
WIN_CHECK_OFF(WinPropertyKey, pid, 16);

typedef struct WinPropVariant {
    u16 vt;
    u16 reserved[3];
    u64 data[2];
} WinPropVariant;
WIN_CHECK_SIZE(WinPropVariant, 24);

typedef struct WinWaveOutCapsA {
    u16 mid;
    u16 pid;
    u32 driver_version;
    char pname[32];
    u32 formats;
    u16 channels;
    u16 reserved1;
    u32 support;
} WinWaveOutCapsA;
WIN_CHECK_SIZE(WinWaveOutCapsA, 52);
WIN_CHECK_OFF(WinWaveOutCapsA, pname, 8);
WIN_CHECK_OFF(WinWaveOutCapsA, support, 48);

typedef struct WinWaveOutCapsW {
    u16 mid;
    u16 pid;
    u32 driver_version;
    u16 pname[32];
    u32 formats;
    u16 channels;
    u16 reserved1;
    u32 support;
} WinWaveOutCapsW;
WIN_CHECK_SIZE(WinWaveOutCapsW, 84);
WIN_CHECK_OFF(WinWaveOutCapsW, pname, 8);
WIN_CHECK_OFF(WinWaveOutCapsW, support, 80);

typedef struct WinMmTime {
    u32 type;
    u32 u[2];
} WinMmTime;
WIN_CHECK_SIZE(WinMmTime, 12);

#pragma pack(push, 1)
typedef struct WinXAudio2DeviceDetails {
    u16 device_id[256];
    u16 display_name[256];
    u32 role;
    u8 output_format[40];
} WinXAudio2DeviceDetails;
WIN_CHECK_SIZE(WinXAudio2DeviceDetails, 1068);
WIN_CHECK_OFF(WinXAudio2DeviceDetails, role, 1024);
WIN_CHECK_OFF(WinXAudio2DeviceDetails, output_format, 1028);

typedef struct WinXAudio2PerformanceData {
    u64 audio_cycles_since_last_query;
    u64 total_cycles_since_last_query;
    u32 minimum_cycles_per_quantum;
    u32 maximum_cycles_per_quantum;
    u32 memory_usage_in_bytes;
    u32 current_latency_in_samples;
    u32 glitches_since_engine_started;
    u32 active_source_voice_count;
    u32 total_source_voice_count;
    u32 active_submix_voice_count;
    u32 active_resampler_count;
    u32 active_matrix_mix_count;
    u32 active_xma_source_voices;
    u32 active_xma_streams;
} WinXAudio2PerformanceData;
WIN_CHECK_SIZE(WinXAudio2PerformanceData, 64);

typedef struct WinXAudio2Buffer {
    u32 flags;
    u32 audio_bytes;
    u64 audio_data;
    u32 play_begin;
    u32 play_length;
    u32 loop_begin;
    u32 loop_length;
    u32 loop_count;
    u64 context;
} WinXAudio2Buffer;
WIN_CHECK_SIZE(WinXAudio2Buffer, 44);
WIN_CHECK_OFF(WinXAudio2Buffer, context, 36);

typedef struct WinXAudio2VoiceState {
    u64 current_buffer_context;
    u32 buffers_queued;
    u64 samples_played;
} WinXAudio2VoiceState;
WIN_CHECK_SIZE(WinXAudio2VoiceState, 20);
WIN_CHECK_OFF(WinXAudio2VoiceState, samples_played, 12);
#pragma pack(pop)

typedef struct WinProcessMemoryCounters {
    u32 cb;
    u32 page_fault_count;
    u64 peak_working_set_size;
    u64 working_set_size;
    u64 quota_peak_paged_pool_usage;
    u64 quota_paged_pool_usage;
    u64 quota_peak_non_paged_pool_usage;
    u64 quota_non_paged_pool_usage;
    u64 pagefile_usage;
    u64 peak_pagefile_usage;
} WinProcessMemoryCounters;
WIN_CHECK_SIZE(WinProcessMemoryCounters, 72);

typedef struct WinProcessMemoryCountersEx {
    WinProcessMemoryCounters base;
    u64 private_usage;
} WinProcessMemoryCountersEx;
WIN_CHECK_SIZE(WinProcessMemoryCountersEx, 80);
WIN_CHECK_OFF(WinProcessMemoryCountersEx, private_usage, 72);

typedef struct WinBrowseInfoW {
    u64 hwnd_owner;
    u64 pidl_root;
    u64 display_name;
    u64 title;
    u32 flags;
    u32 pad0;
    u64 callback;
    u64 lparam;
    i32 image;
    u32 pad1;
} WinBrowseInfoW;
WIN_CHECK_SIZE(WinBrowseInfoW, 64);

typedef struct WinBrowseInfo32 {
    u32 hwnd_owner;
    u32 pidl_root;
    u32 display_name;
    u32 title;
    u32 flags;
    u32 callback;
    u32 lparam;
    i32 image;
} WinBrowseInfo32;
WIN_CHECK_SIZE(WinBrowseInfo32, 32);

typedef struct WinHttpIeProxyConfig {
    i32 auto_detect;
    u32 pad;
    u64 auto_config_url;
    u64 proxy;
    u64 proxy_bypass;
} WinHttpIeProxyConfig;
WIN_CHECK_SIZE(WinHttpIeProxyConfig, 32);

typedef struct WinHttpProxyInfo {
    u32 access_type;
    u32 pad;
    u64 proxy;
    u64 proxy_bypass;
} WinHttpProxyInfo;
WIN_CHECK_SIZE(WinHttpProxyInfo, 24);

typedef struct WinIpAdapterAddresses {
    u32 length;
    u32 if_index;
    u64 next;
    u64 adapter_name;
    u64 first_unicast_address;
    u64 first_anycast_address;
    u64 first_multicast_address;
    u64 first_dns_server_address;
    u64 dns_suffix;
    u64 description;
    u64 friendly_name;
    u8 physical_address[8];
    u32 physical_address_length;
    u32 flags;
    u32 mtu;
    u32 if_type;
    u32 oper_status;
    u32 ipv6_if_index;
    u32 zone_indices[16];
    u64 first_prefix;
    u64 transmit_link_speed;
    u64 receive_link_speed;
    u64 first_wins_server_address;
    u64 first_gateway_address;
    u8 tail[232];
} WinIpAdapterAddresses;
WIN_CHECK_SIZE(WinIpAdapterAddresses, 448);
WIN_CHECK_OFF(WinIpAdapterAddresses, first_unicast_address, 24);
WIN_CHECK_OFF(WinIpAdapterAddresses, first_dns_server_address, 48);
WIN_CHECK_OFF(WinIpAdapterAddresses, first_gateway_address, 208);

typedef struct WinIpAdapterUnicastAddress {
    u32 length;
    u32 flags;
    u64 next;
    u64 sockaddr;
    i32 sockaddr_len;
    u32 pad0;
    u32 prefix_origin;
    u32 suffix_origin;
    u32 dad_state;
    u32 valid_lifetime;
    u32 preferred_lifetime;
    u32 lease_lifetime;
    u8 on_link_prefix_length;
    u8 pad1[7];
} WinIpAdapterUnicastAddress;
WIN_CHECK_SIZE(WinIpAdapterUnicastAddress, 64);
WIN_CHECK_OFF(WinIpAdapterUnicastAddress, on_link_prefix_length, 56);

typedef struct WinIpAdapterDnsServerAddress {
    u32 length;
    u32 reserved;
    u64 next;
    u64 sockaddr;
    i32 sockaddr_len;
    u32 pad;
} WinIpAdapterDnsServerAddress;
WIN_CHECK_SIZE(WinIpAdapterDnsServerAddress, 32);

typedef struct WinIpAdapterGatewayAddress {
    u32 length;
    u32 reserved;
    u64 next;
    u64 sockaddr;
    i32 sockaddr_len;
    u32 pad;
} WinIpAdapterGatewayAddress;
WIN_CHECK_SIZE(WinIpAdapterGatewayAddress, 32);

#pragma pack(push, 1)
typedef struct WinTaskDialogConfig {
    u32 cb_size;
    u64 hwnd_parent;
    u64 hinstance;
    u32 flags;
    u32 common_buttons;
    u64 window_title;
    u64 main_icon;
    u64 main_instruction;
    u64 content;
    u32 num_buttons;
    u64 buttons;
    i32 default_button;
    u32 num_radio_buttons;
    u64 radio_buttons;
    i32 default_radio_button;
    u64 verification_text;
    u64 expanded_info;
    u64 expanded_control_text;
    u64 collapsed_control_text;
    u64 footer_icon;
    u64 footer;
    u64 callback;
    u64 callback_data;
    u32 width;
} WinTaskDialogConfig;
WIN_CHECK_SIZE(WinTaskDialogConfig, 160);
WIN_CHECK_OFF(WinTaskDialogConfig, num_radio_buttons, 76);
WIN_CHECK_OFF(WinTaskDialogConfig, default_radio_button, 88);
WIN_CHECK_OFF(WinTaskDialogConfig, verification_text, 92);
WIN_CHECK_OFF(WinTaskDialogConfig, callback, 140);

typedef struct WinTaskDialogButton {
    i32 button_id;
    u64 button_text;
} WinTaskDialogButton;
WIN_CHECK_SIZE(WinTaskDialogButton, 12);
#pragma pack(pop)

typedef struct WinFileBasicInfo {
    i64 creation_time;
    i64 last_access_time;
    i64 last_write_time;
    i64 change_time;
    u32 file_attributes;
    u32 pad;
} WinFileBasicInfo;
WIN_CHECK_SIZE(WinFileBasicInfo, 40);

typedef struct WinFileStandardInfo {
    i64 allocation_size;
    i64 end_of_file;
    u32 number_of_links;
    u8 delete_pending;
    u8 directory;
    u16 pad;
} WinFileStandardInfo;
WIN_CHECK_SIZE(WinFileStandardInfo, 24);

typedef struct WinCopyFile2ExtParams {
    u32 size;
    u32 copy_flags;
    u64 cancel;
    u64 progress_routine;
    u64 callback_context;
} WinCopyFile2ExtParams;
WIN_CHECK_SIZE(WinCopyFile2ExtParams, 32);

typedef struct WinCreateFile2ExtParams {
    u32 size;
    u32 file_attributes;
    u32 file_flags;
    u32 security_qos_flags;
    u64 security_attributes;
    u64 template_file;
} WinCreateFile2ExtParams;
WIN_CHECK_SIZE(WinCreateFile2ExtParams, 32);

typedef struct WinInputRecord {
    u16 event_type;
    u16 pad;
    u8 event[16];
} WinInputRecord;
WIN_CHECK_SIZE(WinInputRecord, 20);

typedef struct WinConsoleScreenBufferInfo {
    i16 size[2];
    i16 cursor_pos[2];
    u16 attributes;
    i16 window[4];
    i16 max_window_size[2];
} WinConsoleScreenBufferInfo;
WIN_CHECK_SIZE(WinConsoleScreenBufferInfo, 22);

typedef struct WinTimeZoneInfo {
    i32 bias;
    u16 standard_name[32];
    WinSystemTime standard_date;
    i32 standard_bias;
    u16 daylight_name[32];
    WinSystemTime daylight_date;
    i32 daylight_bias;
} WinTimeZoneInfo;
WIN_CHECK_SIZE(WinTimeZoneInfo, 172);

typedef struct WinDynamicTimeZoneInfo {
    WinTimeZoneInfo base;
    u16 time_zone_key_name[128];
    u8 dynamic_dst_disabled;
    u8 pad[3];
} WinDynamicTimeZoneInfo;
WIN_CHECK_SIZE(WinDynamicTimeZoneInfo, 432);
WIN_CHECK_OFF(WinDynamicTimeZoneInfo, time_zone_key_name, 172);

typedef struct WinWsaProtocolInfoW {
    u8 head[76];
    i32 address_family;
    i32 max_sock_addr;
    i32 min_sock_addr;
    i32 socket_type;
    i32 protocol;
    u8 mid[20];
    u16 protocol_name[256];
} WinWsaProtocolInfoW;
WIN_CHECK_SIZE(WinWsaProtocolInfoW, 628);
WIN_CHECK_OFF(WinWsaProtocolInfoW, address_family, 76);
WIN_CHECK_OFF(WinWsaProtocolInfoW, socket_type, 88);
WIN_CHECK_OFF(WinWsaProtocolInfoW, protocol_name, 116);

typedef struct WinWsaPollFd {
    u64 fd;
    i16 events;
    i16 revents;
    u32 pad;
} WinWsaPollFd;
WIN_CHECK_SIZE(WinWsaPollFd, 16);

typedef struct WinTcpKeepalive {
    u32 onoff;
    u32 keepalive_time;
    u32 keepalive_interval;
} WinTcpKeepalive;
WIN_CHECK_SIZE(WinTcpKeepalive, 12);

typedef struct WinAddrInfoW {
    i32 flags;
    i32 family;
    i32 socktype;
    i32 protocol;
    u64 addrlen;
    u64 canonname;
    u64 addr;
    u64 next;
} WinAddrInfoW;
WIN_CHECK_SIZE(WinAddrInfoW, 48);

typedef struct WinAddrInfoExW {
    i32 flags;
    i32 family;
    i32 socktype;
    i32 protocol;
    u64 addrlen;
    u64 canonname;
    u64 addr;
    u64 blob;
    u64 bloblen;
    u64 provider;
    u64 next;
} WinAddrInfoExW;
WIN_CHECK_SIZE(WinAddrInfoExW, 72);

typedef struct WinContext {
    u64 p_home[6];
    u32 context_flags;
    u32 mxcsr;
    u16 seg_cs, seg_ds, seg_es, seg_fs, seg_gs, seg_ss;
    u32 eflags;
    u64 dr[6];
    u64 rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi;
    u64 r8, r9, r10, r11, r12, r13, r14, r15;
    u64 rip;
    u8 flt_save[512];
    u8 vector_reg[416];
    u64 vector_control;
    u64 debug_control;
    u64 last_branch_to_rip;
    u64 last_branch_from_rip;
    u64 last_exception_to_rip;
    u64 last_exception_from_rip;
} WinContext;
WIN_CHECK_SIZE(WinContext, 1232);
WIN_CHECK_OFF(WinContext, context_flags, 48);
WIN_CHECK_OFF(WinContext, rsp, 152);
WIN_CHECK_OFF(WinContext, rip, 248);

typedef struct WinMemoryStatus {
    u32 length;
    u32 memory_load;
    u64 total_phys;
    u64 avail_phys;
    u64 total_page_file;
    u64 avail_page_file;
    u64 total_virtual;
    u64 avail_virtual;
} WinMemoryStatus;
WIN_CHECK_SIZE(WinMemoryStatus, 56);

typedef struct WinImageNtHeaders64 {
    u32 signature;
    u8 file_header[20];
    u8 optional_header[240];
} WinImageNtHeaders64;
WIN_CHECK_SIZE(WinImageNtHeaders64, 264);
WIN_CHECK_OFF(WinImageNtHeaders64, file_header, 4);
WIN_CHECK_OFF(WinImageNtHeaders64, optional_header, 24);

typedef struct WinImageDelayloadDesc {
    u32 attributes;
    u32 dll_name_rva;
    u32 module_handle_rva;
    u32 iat_rva;
    u32 int_rva;
    u32 bound_iat_rva;
    u32 unload_iat_rva;
    u32 time_date_stamp;
} WinImageDelayloadDesc;
WIN_CHECK_SIZE(WinImageDelayloadDesc, 32);

typedef struct WinImageImportByName {
    u16 hint;
    char name[2];
} WinImageImportByName;
WIN_CHECK_SIZE(WinImageImportByName, 4);
WIN_CHECK_OFF(WinImageImportByName, name, 2);

typedef struct WinImageResourceDir {
    u32 characteristics;
    u32 time_date_stamp;
    u16 major_version;
    u16 minor_version;
    u16 num_named_entries;
    u16 num_id_entries;
} WinImageResourceDir;
WIN_CHECK_SIZE(WinImageResourceDir, 16);
WIN_CHECK_OFF(WinImageResourceDir, num_named_entries, 12);

typedef struct WinImageResourceDirEntry {
    u32 name;
    u32 offset_to_data;
} WinImageResourceDirEntry;
WIN_CHECK_SIZE(WinImageResourceDirEntry, 8);

typedef struct WinImageResourceDataEntry {
    u32 offset_to_data;
    u32 size;
    u32 code_page;
    u32 reserved;
} WinImageResourceDataEntry;
WIN_CHECK_SIZE(WinImageResourceDataEntry, 16);

typedef struct WinVsFixedFileInfo {
    u32 signature;
    u32 struc_version;
    u32 file_version_ms;
    u32 file_version_ls;
    u32 product_version_ms;
    u32 product_version_ls;
    u32 file_flags_mask;
    u32 file_flags;
    u32 file_os;
    u32 file_type;
    u32 file_subtype;
    u32 file_date_ms;
    u32 file_date_ls;
} WinVsFixedFileInfo;
WIN_CHECK_SIZE(WinVsFixedFileInfo, 52);

typedef struct WinModuleEntry32 {
    u32 size;
    u32 module_id;
    u32 process_id;
    u32 glbl_cnt_usage;
    u32 proc_cnt_usage;
    u32 pad0;
    u64 base_addr;
    u32 base_size;
    u32 pad1;
    u64 hmodule;
    char module[256];
    char exe_path[260];
    u32 pad2;
} WinModuleEntry32;
WIN_CHECK_SIZE(WinModuleEntry32, 568);
WIN_CHECK_OFF(WinModuleEntry32, module, 48);
WIN_CHECK_OFF(WinModuleEntry32, exe_path, 304);

typedef struct WinModuleEntry32W {
    u32 size;
    u32 module_id;
    u32 process_id;
    u32 glbl_cnt_usage;
    u32 proc_cnt_usage;
    u32 pad0;
    u64 base_addr;
    u32 base_size;
    u32 pad1;
    u64 hmodule;
    u16 module[256];
    u16 exe_path[260];
} WinModuleEntry32W;
WIN_CHECK_SIZE(WinModuleEntry32W, 1080);
WIN_CHECK_OFF(WinModuleEntry32W, module, 48);
WIN_CHECK_OFF(WinModuleEntry32W, exe_path, 560);

typedef struct WinStartupInfoExW {
    WinStartupInfo startup_info;
    u64 attribute_list;
} WinStartupInfoExW;
WIN_CHECK_SIZE(WinStartupInfoExW, 112);
WIN_CHECK_OFF(WinStartupInfoExW, attribute_list, 104);

typedef struct WinIoCounters {
    u64 read_op_count;
    u64 write_op_count;
    u64 other_op_count;
    u64 read_transfer_count;
    u64 write_transfer_count;
    u64 other_transfer_count;
} WinIoCounters;
WIN_CHECK_SIZE(WinIoCounters, 48);

typedef struct WinSysLogicalProcInfo {
    u64 processor_mask;
    u32 relationship;
    u32 pad;
    u64 data[2];
} WinSysLogicalProcInfo;
WIN_CHECK_SIZE(WinSysLogicalProcInfo, 32);

typedef struct WinSysLogicalProcInfoEx {
    u32 relationship;
    u32 size;
    u8 data[72];
} WinSysLogicalProcInfoEx;
WIN_CHECK_SIZE(WinSysLogicalProcInfoEx, 80);

/* ------------------------------------------------------------------ */
/* Additional User32 and GDI32 structures (x64)                         */
/* ------------------------------------------------------------------ */
typedef struct WinBitmap {
    i32 type;
    i32 width;
    i32 height;
    i32 width_bytes;
    u16 planes;
    u16 bits_pixel;
    u32 pad;
    u64 bits;
} WinBitmap;
WIN_CHECK_SIZE(WinBitmap, 32);
WIN_CHECK_OFF(WinBitmap, bits, 24);

typedef struct WinDibSection {
    WinBitmap bm;
    WinBitmapInfoHeader bmih;
    u32 bitfields[3];
    u32 pad0;
    u64 section;
    u32 offset;
    u32 pad1;
} WinDibSection;
WIN_CHECK_SIZE(WinDibSection, 104);
WIN_CHECK_OFF(WinDibSection, bmih, 32);
WIN_CHECK_OFF(WinDibSection, offset, 96);

typedef struct WinTriVertex {
    i32 x, y;
    u16 red, green, blue, alpha;
} WinTriVertex;
WIN_CHECK_SIZE(WinTriVertex, 16);

typedef struct WinGradientRect {
    u32 upper_left;
    u32 lower_right;
} WinGradientRect;
WIN_CHECK_SIZE(WinGradientRect, 8);

typedef struct WinLogBrush {
    u32 style;
    u32 color;
    u64 hatch;
} WinLogBrush;
WIN_CHECK_SIZE(WinLogBrush, 16);
WIN_CHECK_OFF(WinLogBrush, hatch, 8);

typedef struct WinLogFontA {
    i32 height;
    i32 width;
    i32 escapement;
    i32 orientation;
    i32 weight;
    u8 italic;
    u8 underline;
    u8 strike_out;
    u8 char_set;
    u8 out_precision;
    u8 clip_precision;
    u8 quality;
    u8 pitch_and_family;
    char face_name[32];
} WinLogFontA;
WIN_CHECK_SIZE(WinLogFontA, 60);
WIN_CHECK_OFF(WinLogFontA, face_name, 28);

typedef struct WinLogFontW {
    i32 height;
    i32 width;
    i32 escapement;
    i32 orientation;
    i32 weight;
    u8 italic;
    u8 underline;
    u8 strike_out;
    u8 char_set;
    u8 out_precision;
    u8 clip_precision;
    u8 quality;
    u8 pitch_and_family;
    u16 face_name[32];
} WinLogFontW;
WIN_CHECK_SIZE(WinLogFontW, 92);
WIN_CHECK_OFF(WinLogFontW, face_name, 28);

typedef struct WinTextMetricA {
    i32 height;
    i32 ascent;
    i32 descent;
    i32 internal_leading;
    i32 external_leading;
    i32 ave_char_width;
    i32 max_char_width;
    i32 weight;
    i32 overhang;
    i32 digitized_aspect_x;
    i32 digitized_aspect_y;
    u8 first_char;
    u8 last_char;
    u8 default_char;
    u8 break_char;
    u8 italic;
    u8 underlined;
    u8 struck_out;
    u8 pitch_and_family;
    u8 char_set;
    u8 pad[3];
} WinTextMetricA;
WIN_CHECK_SIZE(WinTextMetricA, 56);
WIN_CHECK_OFF(WinTextMetricA, pitch_and_family, 51);
WIN_CHECK_OFF(WinTextMetricA, char_set, 52);

typedef struct WinTextMetricW {
    i32 height;
    i32 ascent;
    i32 descent;
    i32 internal_leading;
    i32 external_leading;
    i32 ave_char_width;
    i32 max_char_width;
    i32 weight;
    i32 overhang;
    i32 digitized_aspect_x;
    i32 digitized_aspect_y;
    u16 first_char;
    u16 last_char;
    u16 default_char;
    u16 break_char;
    u8 italic;
    u8 underlined;
    u8 struck_out;
    u8 pitch_and_family;
    u8 char_set;
    u8 pad[3];
} WinTextMetricW;
WIN_CHECK_SIZE(WinTextMetricW, 60);
WIN_CHECK_OFF(WinTextMetricW, pitch_and_family, 55);
WIN_CHECK_OFF(WinTextMetricW, char_set, 56);

typedef struct WinGlyphMetrics {
    u32 black_box_x;
    u32 black_box_y;
    WinPoint glyph_origin;
    i16 cell_inc_x;
    i16 cell_inc_y;
} WinGlyphMetrics;
WIN_CHECK_SIZE(WinGlyphMetrics, 20);

typedef struct WinCharsetInfo {
    u32 charset;
    u32 acp;
    u32 fs[6];
} WinCharsetInfo;
WIN_CHECK_SIZE(WinCharsetInfo, 32);

typedef struct WinXform {
    u32 em11, em12, em21, em22, edx, edy;
} WinXform;
WIN_CHECK_SIZE(WinXform, 24);

typedef struct WinRgnDataHeader {
    u32 size;
    u32 type;
    u32 count;
    u32 rgn_size;
    WinRect bound;
} WinRgnDataHeader;
WIN_CHECK_SIZE(WinRgnDataHeader, 32);

typedef struct WinWcRange {
    u16 low;
    u16 glyphs;
} WinWcRange;
WIN_CHECK_SIZE(WinWcRange, 4);

typedef struct WinGlyphSet {
    u32 cb_this;
    u32 accel;
    u32 glyphs_supported;
    u32 ranges_count;
    WinWcRange ranges[1];
} WinGlyphSet;
WIN_CHECK_SIZE(WinGlyphSet, 20);
WIN_CHECK_OFF(WinGlyphSet, ranges, 16);

typedef struct WinDisplayDeviceA {
    u32 cb;
    char device_name[32];
    char device_string[128];
    u32 state_flags;
    char device_id[128];
    char device_key[128];
} WinDisplayDeviceA;
WIN_CHECK_SIZE(WinDisplayDeviceA, 424);
WIN_CHECK_OFF(WinDisplayDeviceA, state_flags, 164);

typedef struct WinDisplayDeviceW {
    u32 cb;
    u16 device_name[32];
    u16 device_string[128];
    u32 state_flags;
    u16 device_id[128];
    u16 device_key[128];
} WinDisplayDeviceW;
WIN_CHECK_SIZE(WinDisplayDeviceW, 840);
WIN_CHECK_OFF(WinDisplayDeviceW, state_flags, 324);

typedef struct WinDevModeA {
    char device_name[32];
    u16 spec_version;
    u16 driver_version;
    u16 size;
    u16 driver_extra;
    u32 fields;
    u8 mid[60];
    u32 bits_per_pel;
    u32 pels_width;
    u32 pels_height;
    u32 display_flags;
    u32 display_frequency;
    u8 tail[32];
} WinDevModeA;
WIN_CHECK_SIZE(WinDevModeA, 156);
WIN_CHECK_OFF(WinDevModeA, size, 36);
WIN_CHECK_OFF(WinDevModeA, fields, 40);
WIN_CHECK_OFF(WinDevModeA, bits_per_pel, 104);
WIN_CHECK_OFF(WinDevModeA, display_frequency, 120);

typedef struct WinDevModeW {
    u16 device_name[32];
    u16 spec_version;
    u16 driver_version;
    u16 size;
    u16 driver_extra;
    u32 fields;
    u8 mid[92];
    u32 bits_per_pel;
    u32 pels_width;
    u32 pels_height;
    u32 display_flags;
    u32 display_frequency;
    u8 tail[32];
} WinDevModeW;
WIN_CHECK_SIZE(WinDevModeW, 220);
WIN_CHECK_OFF(WinDevModeW, size, 68);
WIN_CHECK_OFF(WinDevModeW, fields, 72);
WIN_CHECK_OFF(WinDevModeW, bits_per_pel, 168);
WIN_CHECK_OFF(WinDevModeW, display_frequency, 184);

typedef struct WinUserObjectFlags {
    i32 inherit;
    i32 reserved;
    u32 flags;
} WinUserObjectFlags;
WIN_CHECK_SIZE(WinUserObjectFlags, 12);

#pragma pack(push, 2)
typedef struct WinDlgTemplate {
    u32 style;
    u32 ex_style;
    u16 cdit;
    i16 x, y, cx, cy;
} WinDlgTemplate;
WIN_CHECK_SIZE(WinDlgTemplate, 18);

typedef struct WinDlgItemTemplate {
    u32 style;
    u32 ex_style;
    i16 x, y, cx, cy;
    u16 id;
} WinDlgItemTemplate;
WIN_CHECK_SIZE(WinDlgItemTemplate, 18);
#pragma pack(pop)

typedef struct WinMsgBoxParams {
    u32 cb_size;
    u32 pad0;
    u64 hwnd_owner;
    u64 hinstance;
    u64 text;
    u64 caption;
    u32 style;
    u32 pad1;
    u64 icon;
    u64 context_help_id;
    u64 msg_box_callback;
    u32 language_id;
    u32 pad2;
} WinMsgBoxParams;
WIN_CHECK_SIZE(WinMsgBoxParams, 80);

typedef struct WinMsgBoxParams32 {
    u32 cb_size;
    u32 hwnd_owner;
    u32 hinstance;
    u32 text;
    u32 caption;
    u32 style;
    u32 icon;
    u32 context_help_id;
    u32 msg_box_callback;
    u32 language_id;
} WinMsgBoxParams32;
WIN_CHECK_SIZE(WinMsgBoxParams32, 40);
WIN_CHECK_OFF(WinMsgBoxParams, text, 24);
WIN_CHECK_OFF(WinMsgBoxParams, style, 40);

typedef struct WinIconInfoExA {
    u32 cb_size;
    i32 is_icon;
    u32 x_hotspot;
    u32 y_hotspot;
    u64 mask_bmp;
    u64 color_bmp;
    u16 res_id;
    char mod_name[260];
    char res_name[260];
    u8 pad[6];
} WinIconInfoExA;
WIN_CHECK_SIZE(WinIconInfoExA, 560);

typedef struct WinIconInfoExW {
    u32 cb_size;
    i32 is_icon;
    u32 x_hotspot;
    u32 y_hotspot;
    u64 mask_bmp;
    u64 color_bmp;
    u16 res_id;
    u16 mod_name[260];
    u16 res_name[260];
    u8 pad[6];
} WinIconInfoExW;
WIN_CHECK_SIZE(WinIconInfoExW, 1080);

typedef struct WinWndClass {
    u32 style;
    u32 pad0;
    u64 wnd_proc;
    i32 cls_extra;
    i32 wnd_extra;
    u64 instance;
    u64 icon;
    u64 cursor;
    u64 background;
    u64 menu_name;
    u64 class_name;
} WinWndClass;
WIN_CHECK_SIZE(WinWndClass, 72);
WIN_CHECK_OFF(WinWndClass, class_name, 64);

typedef struct WinWndClass32 {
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
} WinWndClass32;
WIN_CHECK_SIZE(WinWndClass32, 40);

typedef struct WinOpenFileName {
    u32 struct_size;
    u32 pad0;
    u64 hwnd_owner;
    u64 instance;
    u64 filter;
    u64 custom_filter;
    u32 max_cust_filter;
    u32 filter_index;
    u64 file;
    u32 max_file;
    u32 pad1;
    u64 file_title;
    u32 max_file_title;
    u32 pad2;
    u64 initial_dir;
    u64 title;
    u32 flags;
    u16 file_offset;
    u16 file_extension;
    u64 def_ext;
    u64 cust_data;
    u64 hook;
    u64 template_name;
    u64 pv_reserved;
    u32 dw_reserved;
    u32 flags_ex;
} WinOpenFileName;
WIN_CHECK_SIZE(WinOpenFileName, 152);
WIN_CHECK_OFF(WinOpenFileName, file, 0x30);
WIN_CHECK_OFF(WinOpenFileName, initial_dir, 0x50);
WIN_CHECK_OFF(WinOpenFileName, file_offset, 0x64);
WIN_CHECK_OFF(WinOpenFileName, def_ext, 0x68);

typedef struct WinOpenFileName32 {
    u32 struct_size;
    u32 hwnd_owner;
    u32 instance;
    u32 filter;
    u32 custom_filter;
    u32 max_cust_filter;
    u32 filter_index;
    u32 file;
    u32 max_file;
    u32 file_title;
    u32 max_file_title;
    u32 initial_dir;
    u32 title;
    u32 flags;
    u16 file_offset;
    u16 file_extension;
    u32 def_ext;
    u32 cust_data;
    u32 hook;
    u32 template_name;
    u32 pv_reserved;
    u32 dw_reserved;
    u32 flags_ex;
} WinOpenFileName32;
WIN_CHECK_SIZE(WinOpenFileName32, 88);
WIN_CHECK_OFF(WinOpenFileName32, file, 0x1C);
WIN_CHECK_OFF(WinOpenFileName32, file_offset, 0x38);

typedef struct WinScrollInfo {
    u32 cb_size;
    u32 mask;
    i32 min_pos;
    i32 max_pos;
    u32 page;
    i32 pos;
    i32 track_pos;
} WinScrollInfo;
WIN_CHECK_SIZE(WinScrollInfo, 28);

typedef struct WinScrollBarInfo {
    u32 cb_size;
    WinRect rc_scroll_bar;
    i32 dxy_line_button;
    i32 xy_thumb_top;
    i32 xy_thumb_bottom;
    i32 reserved;
    u32 rgstate[CCHILDREN_SCROLLBAR + 1];
} WinScrollBarInfo;
WIN_CHECK_SIZE(WinScrollBarInfo, 60);

#pragma pack(push, 2)
typedef struct WinAccel {
    u8 fvirt;
    u8 pad;
    u16 key;
    u16 cmd;
} WinAccel;
#pragma pack(pop)
WIN_CHECK_SIZE(WinAccel, 6);

typedef struct WinLastInputInfo {
    u32 cb_size;
    u32 time;
} WinLastInputInfo;
WIN_CHECK_SIZE(WinLastInputInfo, 8);

#pragma pack(push, 1)
typedef struct WinDwmTimingInfo {
    u32 cb_size;
    u32 rate_refresh_num;
    u32 rate_refresh_den;
    u64 qpc_refresh_period;
    u32 rate_compose_num;
    u32 rate_compose_den;
    u64 qpc_vblank;
    u64 c_refresh;
    u32 c_dx_refresh;
    u64 qpc_compose;
    u8 tail[236];
} WinDwmTimingInfo;
WIN_CHECK_SIZE(WinDwmTimingInfo, 292);
WIN_CHECK_OFF(WinDwmTimingInfo, qpc_refresh_period, 12);
WIN_CHECK_OFF(WinDwmTimingInfo, qpc_compose, 48);
#pragma pack(pop)

typedef struct WinGuiThreadInfo {
    u32 cb_size;
    u32 flags;
    u64 hwnd_active;
    u64 hwnd_focus;
    u64 hwnd_capture;
    u64 hwnd_menu_owner;
    u64 hwnd_move_size;
    u64 hwnd_caret;
    WinRect rc_caret;
} WinGuiThreadInfo;
WIN_CHECK_SIZE(WinGuiThreadInfo, 72);

typedef struct WinWindowInfo {
    u32 cb_size;
    WinRect rc_window;
    WinRect rc_client;
    u32 style;
    u32 ex_style;
    u32 window_status;
    u32 cx_window_borders;
    u32 cy_window_borders;
    u16 atom_window_type;
    u16 creator_version;
} WinWindowInfo;
WIN_CHECK_SIZE(WinWindowInfo, 60);

typedef struct WinRawInputDevice {
    u16 usage_page;
    u16 usage;
    u32 flags;
    u64 hwnd_target;
} WinRawInputDevice;
WIN_CHECK_SIZE(WinRawInputDevice, 16);

typedef struct WinRawInputHeader {
    u32 type;
    u32 size;
    u64 device;
    u64 wparam;
} WinRawInputHeader;
WIN_CHECK_SIZE(WinRawInputHeader, 24);

typedef struct WinRawInput {
    WinRawInputHeader header;
    u8 data[24];
} WinRawInput;
WIN_CHECK_SIZE(WinRawInput, 48);

typedef struct WinRawInputDeviceList {
    u64 device;
    u32 type;
    u32 pad;
} WinRawInputDeviceList;
WIN_CHECK_SIZE(WinRawInputDeviceList, 16);

typedef struct WinRidDeviceInfo {
    u32 cb_size;
    u32 type;
    u8 data[24];
} WinRidDeviceInfo;
WIN_CHECK_SIZE(WinRidDeviceInfo, 32);

typedef struct WinBlendFunction {
    u8 blend_op;
    u8 blend_flags;
    u8 source_constant_alpha;
    u8 alpha_format;
} WinBlendFunction;
WIN_CHECK_SIZE(WinBlendFunction, 4);

typedef struct WinUpdateLayeredWindowInfo {
    u32 cb_size;
    u32 pad0;
    u64 hdc_dst;
    u64 ppt_dst;
    u64 psize;
    u64 hdc_src;
    u64 ppt_src;
    u32 cr_key;
    u32 pad1;
    u64 pblend;
    u32 flags;
    u32 pad2;
    u64 prc_dirty;
} WinUpdateLayeredWindowInfo;
WIN_CHECK_SIZE(WinUpdateLayeredWindowInfo, 80);

typedef struct WinNcCalcSizeParams {
    WinRect rgrc[3];
    u64 lppos;
} WinNcCalcSizeParams;
WIN_CHECK_SIZE(WinNcCalcSizeParams, 56);
WIN_CHECK_OFF(WinNcCalcSizeParams, lppos, 48);

typedef struct WinWindowPlacement {
    u32 length;
    u32 flags;
    u32 show_cmd;
    WinPoint min_pos;
    WinPoint max_pos;
    WinRect normal_pos;
} WinWindowPlacement;
WIN_CHECK_SIZE(WinWindowPlacement, 44);

typedef struct WinMonitorInfo {
    u32 cb_size;
    WinRect rc_monitor;
    WinRect rc_work;
    u32 flags;
} WinMonitorInfo;
WIN_CHECK_SIZE(WinMonitorInfo, 40);

typedef struct WinMonitorInfoExA {
    WinMonitorInfo base;
    char device[32];
} WinMonitorInfoExA;
WIN_CHECK_SIZE(WinMonitorInfoExA, 72);

typedef struct WinMonitorInfoExW {
    WinMonitorInfo base;
    u16 device[32];
} WinMonitorInfoExW;
WIN_CHECK_SIZE(WinMonitorInfoExW, 104);

typedef struct WinNonClientMetricsW {
    u32 cb_size;
    i32 border_width;
    i32 scroll_width;
    i32 scroll_height;
    i32 caption_width;
    i32 caption_height;
    WinLogFontW caption_font;
    i32 sm_caption_width;
    i32 sm_caption_height;
    WinLogFontW sm_caption_font;
    i32 menu_width;
    i32 menu_height;
    WinLogFontW menu_font;
    WinLogFontW status_font;
    WinLogFontW message_font;
    i32 padded_border_width;
} WinNonClientMetricsW;
WIN_CHECK_SIZE(WinNonClientMetricsW, 504);
WIN_CHECK_OFF(WinNonClientMetricsW, padded_border_width, 500);

typedef struct WinInput {
    u32 type;
    u32 pad;
    u8 data[32];
} WinInput;
WIN_CHECK_SIZE(WinInput, 40);

typedef struct WinIconInfo32 {
    i32 is_icon;
    u32 x_hotspot;
    u32 y_hotspot;
    u32 mask_bmp;
    u32 color_bmp;
} WinIconInfo32;
WIN_CHECK_SIZE(WinIconInfo32, 20);

#pragma pack(push, 2)
typedef struct WinIconInfoExHeader32 {
    u32 cb_size;
    i32 is_icon;
    u32 x_hotspot;
    u32 y_hotspot;
    u32 mask_bitmap;
    u32 color_bitmap;
    u16 resource_id;
} WinIconInfoExHeader32;
#pragma pack(pop)
WIN_CHECK_SIZE(WinIconInfoExHeader32, 26);
WIN_CHECK_OFF(WinIconInfoExHeader32, mask_bitmap, 16);
WIN_CHECK_OFF(WinIconInfoExHeader32, resource_id, 24);

typedef struct WinIconInfoExA32 {
    WinIconInfoExHeader32 header;
    char module_name[MAX_PATH];
    char resource_name[MAX_PATH];
    u8 pad[2];
} WinIconInfoExA32;
WIN_CHECK_SIZE(WinIconInfoExA32, 548);
WIN_CHECK_OFF(WinIconInfoExA32, module_name, 26);

typedef struct WinIconInfoExW32 {
    WinIconInfoExHeader32 header;
    u16 module_name[MAX_PATH];
    u16 resource_name[MAX_PATH];
    u8 pad[2];
} WinIconInfoExW32;
WIN_CHECK_SIZE(WinIconInfoExW32, 1068);
WIN_CHECK_OFF(WinIconInfoExW32, module_name, 26);

typedef struct WinCursorHotspot {
    u16 hotspot_x;
    u16 hotspot_y;
} WinCursorHotspot;
WIN_CHECK_SIZE(WinCursorHotspot, 4);

typedef struct WinTrackMouseEvent {
    u32 cb_size;
    u32 flags;
    u64 hwnd_track;
    u32 hover_time;
    u32 pad;
} WinTrackMouseEvent;
WIN_CHECK_SIZE(WinTrackMouseEvent, 24);
WIN_CHECK_OFF(WinTrackMouseEvent, hwnd_track, 8);
WIN_CHECK_OFF(WinTrackMouseEvent, hover_time, 16);

typedef struct WinTrackMouseEvent32 {
    u32 cb_size;
    u32 flags;
    u32 hwnd_track;
    u32 hover_time;
} WinTrackMouseEvent32;
WIN_CHECK_SIZE(WinTrackMouseEvent32, 16);

typedef struct WinBitmapCoreHeader {
    u32 size;
    u16 width;
    u16 height;
    u16 planes;
    u16 bit_count;
} WinBitmapCoreHeader;
WIN_CHECK_SIZE(WinBitmapCoreHeader, 12);

#pragma pack(push, 1)
typedef struct WinGrpIconDir {
    u16 reserved;
    u16 type;
    u16 count;
} WinGrpIconDir;

typedef struct WinGrpIconDirEntry {
    u8 width;
    u8 height;
    u8 color_count;
    u8 reserved;
    u16 planes;
    u16 bit_count;
    u32 bytes_in_res;
    u16 id;
} WinGrpIconDirEntry;
#pragma pack(pop)
WIN_CHECK_SIZE(WinGrpIconDir, 6);
WIN_CHECK_SIZE(WinGrpIconDirEntry, 14);

typedef struct WinMenuItemInfo {
    u32 cb_size;
    u32 mask;
    u32 type;
    u32 state;
    u32 id;
    u32 pad0;
    u64 submenu;
    u64 hbmp_checked;
    u64 hbmp_unchecked;
    u64 item_data;
    u64 type_data;
    u32 cch;
    u32 pad1;
    u64 hbmp_item;
} WinMenuItemInfo;
WIN_CHECK_SIZE(WinMenuItemInfo, 80);
WIN_CHECK_OFF(WinMenuItemInfo, submenu, 24);
WIN_CHECK_OFF(WinMenuItemInfo, type_data, 56);
WIN_CHECK_OFF(WinMenuItemInfo, hbmp_item, 72);

enum {
    WIN_MENU_ITEM_INFO_V4_SIZE = WIN_OFF(WinMenuItemInfo, hbmp_item),
};

typedef struct WinMenuItemInfo32 {
    u32 cb_size;
    u32 mask;
    u32 type;
    u32 state;
    u32 id;
    u32 submenu;
    u32 hbmp_checked;
    u32 hbmp_unchecked;
    u32 item_data;
    u32 type_data;
    u32 cch;
    u32 hbmp_item;
} WinMenuItemInfo32;
WIN_CHECK_SIZE(WinMenuItemInfo32, 48);
WIN_CHECK_OFF(WinMenuItemInfo32, submenu, 20);
WIN_CHECK_OFF(WinMenuItemInfo32, type_data, 36);
WIN_CHECK_OFF(WinMenuItemInfo32, hbmp_item, 44);

enum {
    WIN_MENU_ITEM_INFO32_V4_SIZE = WIN_OFF(WinMenuItemInfo32, hbmp_item),
};

typedef struct WinMenuInfo {
    u32 cb_size;
    u32 mask;
    u32 style;
    u32 cy_max;
    u64 hbr_back;
    u32 context_help_id;
    u32 pad;
    u64 menu_data;
} WinMenuInfo;
WIN_CHECK_SIZE(WinMenuInfo, 40);
WIN_CHECK_OFF(WinMenuInfo, hbr_back, 16);
WIN_CHECK_OFF(WinMenuInfo, menu_data, 32);

typedef struct WinMenuInfo32 {
    u32 cb_size;
    u32 mask;
    u32 style;
    u32 cy_max;
    u32 hbr_back;
    u32 context_help_id;
    u32 menu_data;
} WinMenuInfo32;
WIN_CHECK_SIZE(WinMenuInfo32, 28);

typedef struct WinMenuBarInfo {
    u32 cb_size;
    i32 left;
    i32 top;
    i32 right;
    i32 bottom;
    u32 pad0;
    u64 hmenu;
    u64 hwnd_menu;
    u32 flags;
    u32 pad1;
} WinMenuBarInfo;
WIN_CHECK_SIZE(WinMenuBarInfo, 48);
WIN_CHECK_OFF(WinMenuBarInfo, hmenu, 24);
WIN_CHECK_OFF(WinMenuBarInfo, flags, 40);

typedef struct WinMenuBarInfo32 {
    u32 cb_size;
    i32 left;
    i32 top;
    i32 right;
    i32 bottom;
    u32 hmenu;
    u32 hwnd_menu;
    u32 flags;
} WinMenuBarInfo32;
WIN_CHECK_SIZE(WinMenuBarInfo32, 32);

typedef struct WinTpmParams {
    u32 cb_size;
    i32 exclude_left;
    i32 exclude_top;
    i32 exclude_right;
    i32 exclude_bottom;
} WinTpmParams;
WIN_CHECK_SIZE(WinTpmParams, 20);

#pragma pack(push, 2)
typedef struct WinMenuTemplateHeader {
    u16 version;
    u16 offset;
} WinMenuTemplateHeader;

typedef struct WinMenuExTemplateHeader {
    u16 version;
    u16 offset;
    u32 help_id;
} WinMenuExTemplateHeader;

typedef struct WinMenuExTemplateItem {
    u32 type;
    u32 state;
    u32 menu_id;
    u16 res_info;
} WinMenuExTemplateItem;
#pragma pack(pop)
WIN_CHECK_SIZE(WinMenuTemplateHeader, 4);
WIN_CHECK_SIZE(WinMenuExTemplateHeader, 8);
WIN_CHECK_SIZE(WinMenuExTemplateItem, 14);
