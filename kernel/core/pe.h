/* pe.h -- private header of the PE loader (pe.c), processes (proc.c) and
   the Win32 API surface (kernel/win32, user32_*.c, gdi32_*.c). */
#pragma once
#include "kernel.h"
#include "handles.h"

/* ------------------------------------------------------------------ */
/* User virtual address layout (x64 and 32-bit WoW64)                   */
/* ------------------------------------------------------------------ */
#undef MAX_UNIMPL
#define MAX_UNIMPL    2048

/* Compile-time x64 layout constants */
#define X64_THUNK_BASE    0x00007FFE00000000ull    /* page 0: copy of user_stub        */
#define X64_INFO_BASE     0x00007FFD00000000ull    /* RW+NX information pages          */
#define X64_SHARED_TIME   0x00007FFD00010000ull    /* RO+NX shared kernel time page    */
#define X64_SHARED_INPUT  0x00007FFD00011000ull    /* RO+NX shared keyboard/cursor page */
#define X64_MODH_BASE     0x00007FFC00000000ull    /* built-in DLL i: MODH_BASE + i*0x10000 */
#define X64_STACK_TOP     0x00007FF000000000ull    /* first thread's stack, below it   */
#define X64_THREAD_AREA   0x00007FF100000000ull
#define X64_THREAD_SLOT   0x1000000ull
#define X64_TLS_AREA      0x00007FF800000000ull    /* per-thread static PE TLS blocks  */
#define X64_TLS_STRIDE    0x100000ull              /* 1 MB per thread slot             */
#define X64_HEAP_BASE     0x0000001000000000ull    /* process heap, up to VALLOC_BASE  */
#define X64_VALLOC_BASE   0x0000002000000000ull    /* VirtualAlloc, up to VALLOC_END   */
#define X64_VALLOC_END    0x0000003000000000ull
#define X64_IMAGE_AREA    0x0000000200000000ull    /* relocated images, up to HEAP_BASE */

/* Compile-time 32-bit WoW64 layout constants (kernel view = WOW64_BASE + va32;
   ring-3 view in wow64_as = va32, strictly below 0x7FFF0000). */
#define WOW64_USER_MIN       (WOW64_BASE + 0x00010000ull)
#define WOW64_USER_MAX       (WOW64_BASE + 0x7FFF0000ull)
#define WOW64_IMAGE_AREA        (WOW64_BASE + 0x10000000ull)
#define WOW64_HEAP_BASE         (WOW64_BASE + 0x1C000000ull) /* 544 MB heap (0x1C..0x3E) */
#define WOW64_VALLOC_BASE       (WOW64_BASE + 0x3E000000ull) /* 587 MB VAlloc (0x3E..0x62B) */
#define WOW64_VALLOC_END        (WOW64_BASE + 0x62B00000ull)
#define WOW64_GPU_FENCE_AREA    (WOW64_BASE + 0x62B00000ull) /* 1 MB RO fence pages   */
#define WOW64_GPU_VRAM_MAP_AREA (WOW64_BASE + 0x62C00000ull) /* 256 MB WC BAR0 VRAM   */
#define WOW64_GPU_VRAM_MAP_SIZE 0x10000000ull
#define WOW64_TLS_AREA          (WOW64_BASE + 0x72C00000ull) /* 32 MB (128 * 256 KB)  */
#define WOW64_TLS_STRIDE        0x40000ull                   /* 256 KB per thread slot */
#define WOW64_THREAD_AREA       (WOW64_BASE + 0x74C00000ull) /* 132 MB (128 * 1056 KB) */
#define WOW64_THREAD_SLOT       0x108000ull                  /* 1 MB stack + 32 KB TEB/guard */
#define WOW64_MAX_THREADS       128
#define WOW64_STACK_MAX      0x100000ull
#define WOW64_MAIN_STACK_MAX 0x400000ull
#define WOW64_STACK_TOP      (WOW64_BASE + 0x7D400000ull)
#define WOW64_MODH_BASE      (WOW64_BASE + 0x7D800000ull)
#define WOW64_INFO_BASE      (WOW64_BASE + 0x7F000000ull)
#define WOW64_SHARED_TIME    (WOW64_BASE + 0x7F010000ull)
#define WOW64_SHARED_INPUT   (WOW64_BASE + 0x7F011000ull)
#define WOW64_THUNK_BASE     (WOW64_BASE + 0x7F800000ull)

#define IS_WOW64      (g_proc != NULL && g_proc->is_wow64)
#define THUNK_BASE    (IS_WOW64 ? WOW64_THUNK_BASE : X64_THUNK_BASE)
#define CBRET_THUNK   (THUNK_BASE + 0x800)     /* where user callbacks return to   */
#define TATT_THUNK    (THUNK_BASE + 0xA00)     /* thread_stub -> SYS_THREAD_ATTACH */
#define THREAD_THUNK  (THUNK_BASE + 0xC00)     /* copy of thread_stub              */
#define SYS_THREAD_ATTACH 0x7FFEu              /* run PE TLS DLL_THREAD_ATTACH     */
#define SYS_CBRET     0x7FFFu                  /* its system call number           */
#define THUNK_SYS_OFF 0x1000ull
#define THUNK_SYS     (THUNK_BASE + THUNK_SYS_OFF) /* thunk n of g_syscalls[]      */
#define THUNK_UNIMPL  (THUNK_BASE + 0x10000)   /* MAX_UNIMPL "unimplemented" thunks */
#define THUNK_SPAN    (0x10000ull + MAX_UNIMPL * 16ull)
#define THUNK_END     (THUNK_BASE + THUNK_SPAN)
#define SYS_THUNK(n)  (THUNK_SYS + 16ull * (n))
#define UNIMPL_THUNK(k) (THUNK_UNIMPL + 16ull * (k))
typedef char thunk_end_aligned_assert[(THUNK_SPAN % PAGE_SIZE == 0 && X64_THUNK_BASE + THUNK_SPAN <= USER_MAX &&
                                       WOW64_THUNK_BASE + THUNK_SPAN <= WOW64_BASE + 0x7FFE0000ull) ? 1 : -1];

#define INFO_BASE        (IS_WOW64 ? WOW64_INFO_BASE : X64_INFO_BASE)
#define INFO_IMAGEPATHW  (INFO_BASE + 0x0000)  /* UTF-16 full EXE path              */
#define INFO_PEB         (INFO_BASE + 0x0800)
#define INFO_PEB_PP      (INFO_PEB  + 0x0200)  /* RTL_USER_PROCESS_PARAMETERS       */
#define INFO_TEB_OFF     0x1000ull
#define INFO_TEB         (INFO_BASE + INFO_TEB_OFF) /* TEB of the first thread (2 pages) */
#define INFO_MODNAME     (INFO_BASE + 0x3C00)  /* "C:\<exe name>"                   */
#define INFO_LOCALE_LCID (INFO_BASE + 0x3E00)  /* L"00000409"                       */
#define INFO_LOCALE_NAME (INFO_BASE + 0x3E20)  /* L"en-US"                          */
#define INFO_LCID_A      (INFO_BASE + 0x3E40)  /* "00000409", EnumSystemLocalesA    */
#define INFO_FLS_MASK    (INFO_BASE + 0x3F00)  /* u64 bitmask of allocated FLS slots */
#define INFO_K32_GTC64   (INFO_BASE + 0x3F08)  /* ring-3 target for GetTickCount64   */
#define INFO_MM_OBJS     (INFO_BASE + 0x3F10)  /* audio device enumerator: 2 objects, 2 vtables (0x78 B) */
#define INFO_K32_WOA     (INFO_BASE + 0x3FA0)  /* ring-3 target for WaitOnAddress        */
#define INFO_K32_WAKE1   (INFO_BASE + 0x3FA8)  /* ring-3 target for WakeByAddressSingle  */
#define INFO_K32_WAKEALL (INFO_BASE + 0x3FB0)  /* ring-3 target for WakeByAddressAll     */
#define INFO_STARTUP_OFF 0x4000ull
#define INFO_STARTUP     (INFO_BASE + INFO_STARTUP_OFF) /* UserStartup (2 pages, 0x1020 B) */
#define INFO_CMDA        (INFO_BASE + 0x6000)  /* ANSI command line (8 KB)          */
#define INFO_CMDW        (INFO_BASE + 0x8000)  /* UTF-16 command line (16 KB)       */
#define INFO_PAGES       12ull
#define INFO_END         (INFO_BASE + INFO_PAGES * PAGE_SIZE)
#define SHARED_TIME_VA   (IS_WOW64 ? WOW64_SHARED_TIME  : X64_SHARED_TIME)
#define SHARED_INPUT_VA  (IS_WOW64 ? WOW64_SHARED_INPUT : X64_SHARED_INPUT)
#define VFS_PATH      300                      /* chars of a full path incl. NUL   */
#define CMDLINE_MAX   8192                     /* chars incl. NUL, both encodings  */

/* TEB (2 pages, x64 and x86/WoW64). */
#define TEB_PAGES        2ull
#define TEB32_LAST_ERROR 0x34ull
#define TEB32_TLS        0xE10ull
#define TEB32_TLS_EXP    0xF94ull
#define TEB32_FLS_DATA   0xFB4ull
#define TEB32_FLS_SLOTS  0x1000ull
#define TEB_LAST_ERROR   (IS_WOW64 ? TEB32_LAST_ERROR : 0x68ull)
#define TEB_TLS          0x1480
#define TEB_TLS_EXP      0x1780
#define TEB_FLS_DATA     0x17C8
#define TEB_FLS_SLOTS    0x1800
#define TEB_SCRATCH_MSG  0x1F80 /* run_modal_dialog: MSG handed to the dialog (48 B) */
#define TEB_SCRATCH_RECT 0x1FB0 /* EnumDisplayMonitors: RECT handed to the callback */
#define TEB_KEY_STATE    0x800  /* Win32ClientInfo: GetKeyboardState() bytes of the thread, written by user32_message.c */

#define MODH_BASE     (IS_WOW64 ? WOW64_MODH_BASE   : X64_MODH_BASE)
#define STACK_TOP     (IS_WOW64 ? WOW64_STACK_TOP   : X64_STACK_TOP)
#define STACK_MIN     0x10000ull
#define STACK_MAX     0x800000ull
#define THREAD_AREA   (IS_WOW64 ? WOW64_THREAD_AREA : X64_THREAD_AREA)
#define THREAD_SLOT   (IS_WOW64 ? WOW64_THREAD_SLOT : X64_THREAD_SLOT)
#define THREAD_TEB(s) (THREAD_AREA + (u64)(s) * THREAD_SLOT)
#define THREAD_STACK_TOP(s) (THREAD_TEB(s) + THREAD_SLOT)
#define TLS_AREA      (IS_WOW64 ? WOW64_TLS_AREA    : X64_TLS_AREA)
#define TLS_STRIDE    (IS_WOW64 ? WOW64_TLS_STRIDE  : X64_TLS_STRIDE)
#define THREAD_TLS(s) (TLS_AREA + (u64)(s) * TLS_STRIDE)

#define HEAP_BASE         (IS_WOW64 ? WOW64_HEAP_BASE         : X64_HEAP_BASE)
#define VALLOC_BASE       (IS_WOW64 ? WOW64_VALLOC_BASE       : X64_VALLOC_BASE)
#define VALLOC_END        (IS_WOW64 ? WOW64_VALLOC_END        : X64_VALLOC_END)
#define X64_GPU_FENCE_AREA    0x0000003100000000ull /* RO petragpu.dll host-RAM fence   */
#define X64_GPU_VRAM_MAP_AREA 0x0000003200000000ull /* WC BAR0 CPU-visible VRAM window  */
#define GPU_FENCE_AREA    (IS_WOW64 ? WOW64_GPU_FENCE_AREA    : X64_GPU_FENCE_AREA)
#define GPU_VRAM_MAP_AREA (IS_WOW64 ? WOW64_GPU_VRAM_MAP_AREA : X64_GPU_VRAM_MAP_AREA)
#define IMAGE_AREA        (IS_WOW64 ? WOW64_IMAGE_AREA        : X64_IMAGE_AREA)

/* ------------------------------------------------------------------ */
/* PE structures (only what the loader needs)                           */
/* ------------------------------------------------------------------ */
#define IMAGE_FILE_RELOCS_STRIPPED   0x0001
#define IMAGE_FILE_EXECUTABLE_IMAGE  0x0002
#define IMAGE_FILE_DLL               0x2000
#define IMAGE_SCN_CNT_CODE           0x00000020
#define IMAGE_SCN_MEM_EXECUTE        0x20000000
#define IMAGE_SCN_MEM_READ           0x40000000
#define IMAGE_SCN_MEM_WRITE          0x80000000
#define DIR_EXPORT    0
#define DIR_IMPORT    1
#define DIR_RESOURCE  2
#define DIR_EXCEPTION 3
#define DIR_BASERELOC 5
#define DIR_TLS       9

typedef struct FileHdr {                       /* IMAGE_FILE_HEADER, 20 bytes      */
    u16 Machine, NumberOfSections;
    u32 TimeDateStamp, PointerToSymbolTable, NumberOfSymbols;
    u16 SizeOfOptionalHeader, Characteristics;
} FileHdr;

typedef struct DataDir { u32 rva, size; } DataDir;

typedef struct OptHdr64 {                      /* IMAGE_OPTIONAL_HEADER64          */
    u16 Magic;
    u8  MajorLinkerVersion, MinorLinkerVersion;
    u32 SizeOfCode, SizeOfInitializedData, SizeOfUninitializedData;
    u32 AddressOfEntryPoint, BaseOfCode;
    u64 ImageBase;
    u32 SectionAlignment, FileAlignment;
    u16 MajorOSVersion, MinorOSVersion, MajorImageVersion, MinorImageVersion;
    u16 MajorSubsystemVersion, MinorSubsystemVersion;
    u32 Win32VersionValue, SizeOfImage, SizeOfHeaders, CheckSum;
    u16 Subsystem, DllCharacteristics;
    u64 SizeOfStackReserve, SizeOfStackCommit, SizeOfHeapReserve, SizeOfHeapCommit;
    u32 LoaderFlags, NumberOfRvaAndSizes;
    DataDir Dir[16];                           /* only NumberOfRvaAndSizes valid   */
} OptHdr64;
#define OPT64_FIXED 112                        /* offset of Dir[0]                 */

typedef struct OptHdr32 {                      /* IMAGE_OPTIONAL_HEADER32          */
    u16 Magic;
    u8  MajorLinkerVersion, MinorLinkerVersion;
    u32 SizeOfCode, SizeOfInitializedData, SizeOfUninitializedData;
    u32 AddressOfEntryPoint, BaseOfCode, BaseOfData;
    u32 ImageBase;
    u32 SectionAlignment, FileAlignment;
    u16 MajorOSVersion, MinorOSVersion, MajorImageVersion, MinorImageVersion;
    u16 MajorSubsystemVersion, MinorSubsystemVersion;
    u32 Win32VersionValue, SizeOfImage, SizeOfHeaders, CheckSum;
    u16 Subsystem, DllCharacteristics;
    u32 SizeOfStackReserve, SizeOfStackCommit, SizeOfHeapReserve, SizeOfHeapCommit;
    u32 LoaderFlags, NumberOfRvaAndSizes;
    DataDir Dir[16];                           /* only NumberOfRvaAndSizes valid   */
} OptHdr32;
#define OPT32_FIXED 96                         /* offset of Dir[0]                 */

typedef struct UserStartup32 {
    u32 exe_entry;                             /* +0x00 */
    u32 exit_thunk;                            /* +0x04 ExitProcess32 thunk        */
    u32 image_base;                            /* +0x08 */
    u32 ndlls;                                 /* +0x0C */
    struct { u32 entry, base; } dll[MAX_STARTUP_DLLS]; /* +0x10, 8 bytes each */
} UserStartup32;

typedef struct SecHdr {                        /* IMAGE_SECTION_HEADER, 40 bytes   */
    char Name[8];
    u32  VirtualSize, VirtualAddress, SizeOfRawData, PointerToRawData;
    u32  PointerToRelocations, PointerToLinenumbers;
    u16  NumberOfRelocations, NumberOfLinenumbers;
    u32  Characteristics;
} SecHdr;

/* ------------------------------------------------------------------ */
/* Per-process state                                                    */
/* ------------------------------------------------------------------ */
#define MAX_MODULES 128

typedef struct Module {
    char name[MAX_NAME];                       /* file name as on the ramdisk/disk */
    char path[VFS_PATH];                       /* resolved VFS full path           */
    u64  base, size;                           /* size = SizeOfImage               */
    u64  entry;                                /* absolute, 0 = none               */
    u64  stack_reserve;
    u32  exp_rva, exp_size;                    /* validated export directory or 0  */
    u32  exc_rva, exc_size;                    /* .pdata exception directory or 0  */
    u64  tls_start, tls_end, tls_index_va, tls_cb_va;
    u32  tls_zero, tls_slot;                   /* tls_slot = ~0u if no PE TLS      */
    int  is_dll;
    u8   loading;                              /* 1 while pe_load() is mapping/binding it */
    u8   ready;                                /* 1 after relocate/bind_imports/protect succeed */
    u8   inited;                               /* 1 once TLS + DllMain have been run/queued */
} Module;

/* Unresolved import k is bound to UNIMPL_THUNK(k) (syscall SYS_UNIMPL_BASE+k). */
typedef struct Unimpl {
    char dll[MAX_NAME];
    char fn[96];
} Unimpl;

#define HEAP_CLASSES 24

/* Win32 state of a process (used by win32_*.c). */
typedef struct W32State {
    u64 heap_top, heap_end, valloc_next, uef, ptr_cookie;
    u64 heap_free[HEAP_CLASSES];               /* segregated free-list heads       */
    u64 std_in, std_out, std_err;
    u64 pcon_id;                               /* attached ConPTY slot+1, 0 = none */
    u32 pcon_gen;                              /* ConPTY generation matching pcon_id */
    u32 mode_in, mode_out, cp_in, cp_out;
    char *env;                                 /* 4 KB kernel page: K=V\0...\0\0   */
    struct { u64 lo, hi; } *regions;           /* VirtualAlloc regions, sorted by lo: a block of kernel
                                                  pages that grows (win32_memory.c), NULL before the first */
    u16 *region_prot;                          /* the protection each was reserved with; same block */
    u32 nregions, region_cap;                  /* entries in use; entries the block has room for */
    u64 ctrl_handlers[16];                     /* SetConsoleCtrlHandler stack (LIFO) */
    u32 n_ctrl_handlers;
    u8  ctrl_c_ignored;                        /* SetConsoleCtrlHandler(NULL, TRUE) */
    u8  mem_crypt_key_init;                    /* per-process CryptProtectMemory key ready */
    u8  mem_crypt_key[32];
} W32State;

enum { P_LOADING, P_RUNNING, P_EXITED, P_FAILED };

#define MAX_PROC_THREADS 512
typedef char thread_areas_fit[(X64_THREAD_AREA + (u64)MAX_PROC_THREADS * X64_THREAD_SLOT <= X64_TLS_AREA &&
                               X64_TLS_AREA + (u64)MAX_PROC_THREADS * X64_TLS_STRIDE <= X64_MODH_BASE &&
                               WOW64_VALLOC_END <= WOW64_GPU_FENCE_AREA &&
                               WOW64_GPU_FENCE_AREA + 0x100000ull <= WOW64_GPU_VRAM_MAP_AREA &&
                               WOW64_GPU_VRAM_MAP_AREA + WOW64_GPU_VRAM_MAP_SIZE <= WOW64_TLS_AREA &&
                               WOW64_TLS_AREA + (u64)WOW64_MAX_THREADS * WOW64_TLS_STRIDE <= WOW64_THREAD_AREA &&
                               WOW64_THREAD_AREA + (u64)WOW64_MAX_THREADS * WOW64_THREAD_SLOT <= WOW64_STACK_TOP - WOW64_MAIN_STACK_MAX &&
                               WOW64_STACK_TOP <= WOW64_MODH_BASE &&
                               WOW64_MODH_BASE + 256ull * 0x10000ull <= WOW64_INFO_BASE &&
                               WOW64_INFO_BASE + INFO_PAGES * PAGE_SIZE <= WOW64_SHARED_TIME &&
                               WOW64_SHARED_INPUT + PAGE_SIZE <= WOW64_THUNK_BASE) ? 1 : -1];

/* Per-thread state (user RSP, callback context, TEB, thread id) is in the
   Thread (kernel.h). */
/* Fixed tables that a program can fill (limits.c). */
enum { LIM_FILES, LIM_FINDS, LIM_MAPS, LIM_VIEWS, LIM_PIPES, LIM_SYNC, LIM_THREADS, LIM_SOCKETS, LIM_REGIONS,
       LIM_GDI, LIM_DCS, LIM_TIMERS, LIM_MSGS, LIM_CLASSES, LIM_WINDOWS, LIM_TOPWIN, LIM_COUNT };

/* Explicit per-capability trust bits granted ONLY to allow-listed built-in
   ramdisk executables that cannot load foreign code. Cleared permanently if
   the process loads a non-ramdisk DLL or creates/protects executable memory. */
#define TRUST_CAP_VMID0    (1u << 0)           /* test builds only: gpu3dprobe, ggufbench (petrallm uses isolated VMID 1..7) */
#define TRUST_CAP_DISPLAY  (1u << 1)           /* settings.exe */
#define TRUST_CAP_RECORDER (1u << 2)           /* recorder.exe (still requires desktop_is_rec_pid) */
#define TRUST_CAP_AGENT    (1u << 3)           /* chat.exe: reads and drives the windows of other programs */
#define TRUST_CAP_AICFG    (1u << 4)           /* ai.exe: reads ai.cfg, which holds the API key */
#define TRUST_CAP_INSTALLER (1u << 5)          /* installer.exe (only when g_installer_mode != 0) */
#define TRUST_CAP_UPDATER   (1u << 6)          /* updater.exe (only when installed A/B drive, !g_installer_mode) */

typedef struct SysTraceEnt {
    u16 id;
    u16 pad;
    u32 err;
    u64 a0;
    u64 a1;
    u64 ret;
} SysTraceEnt;
#define SYS_TRACE_CAP 32

typedef struct Process {
    u32     pid;
    u32     parent_pid;                        /* spawning process pid (0 = kernel) */
    u32     pgroup_id;                         /* console process group leader pid (CON-4) */
    char    name[MAX_NAME];                    /* EXE file name, for messages      */
    char    path[VFS_PATH];                    /* its full path, "X:\\hello.exe"   */
    char    cmdline[CMDLINE_MAX];
    u64    *as;
    u64    *wow64_as;                          /* shadow 32-bit PML4 when is_wow64 != 0 */
    u8      is_wow64;                          /* 1 if 32-bit PE32 (x86 compat) process */
    Thread *threads[MAX_PROC_THREADS];         /* living threads by slot (Thread.slot) */
    int     nthreads;
    Thread *exiter;                            /* the thread tearing the process down */
    int     state;                             /* P_*                              */
    int     detached;                          /* nobody waits: free it at exit    */
    int     killed, exiting, gui;
    u32     ext_pins;                          /* foreign-process pins held across blocking syscalls */
    u8      trusted_ramdisk;                   /* 1 iff main EXE + all DLLs from g_boot & no JIT/RWX */
    u8      trust_caps;                        /* TRUST_CAP_* allow-list mask */
    u8      tainted_code;                      /* 1 once any non-ramdisk DLL or executable VA is created */
    u8      gpu_quarantined;                   /* 1 if GPU teardown/unmap drain timed out (never free AS) */
    u32     gpu_quar_pins;                     /* quarantined/unreleased DMA pins still held by this process */
    u32     con;                               /* console (console.c): the spawner's; 0 for a GUI program */
    u32     kill_code, exit_code;
    Module  mods[MAX_MODULES];                 /* mods[0] is the EXE               */
    u32     nmods;
    u8      init_order[MAX_MODULES];           /* DLLs, dependencies first         */
    u32     ninit;
    Unimpl  unimpl[MAX_UNIMPL];
    u32     nunimpl;
    u64     img_next;                          /* bump pointer in IMAGE_AREA       */
    KMutex  loader_mtx;                        /* serialises concurrent LoadLibrary in this process */
    u32     load_depth;                        /* current pe_load() recursion depth */
    u32     ntls;                              /* number of modules with PE TLS    */
    u64     tls_next[MAX_PROC_THREADS];        /* bump offset inside THREAD_TLS(s) */
    u64     exc_dispatcher;                    /* ntdll!KiUserExceptionDispatcher  */
    W32State w;
    void   *gui_state;                         /* message queue etc. (gui32_int.h) */
    void   *file_state;                        /* open files, current directory (file32_int.h) */
    void   *sync_state;                        /* threads' handles, events, ... (sync32.c) */
    void   *sock_state;                        /* sockets (sock32.c) */
    u32     lim_peak[LIM_COUNT];               /* highest use of each fixed table (limits.c) */
    u32     perf_gen, perf_calls;              /* perf.c: its system calls in the measurement perf_gen */
    u64     perf_own, perf_blocked, perf_cpu;  /* ... their time in the kernel and blocked; CPU time of its threads; TSC ticks */
    u32     lim_full[LIM_COUNT];               /* times an entry was needed and none was free */
    u64     cpu_ticks_exited;                  /* accumulated cpu_ticks of threads that already exited */
    u8      net_blocked;                       /* 1 once process accessed a privacy-tagged path (monotonic) */
    u8      ui_agent_ok;                       /* 1 if allowed cross-process UI automation */
    u8      pipe_private;                      /* 1 once it read from a pipe what a net_blocked process had written */
    u8      ai_pad;
    u32     tx_id;                             /* >0: active transactional sandbox ID */
    char    privacy_reason[64];                /* path/prefix that triggered net_blocked */
#define STUB_SLOT_NONE 0u
#define STUB_SLOT_FULL 0xFFFFu

    SysTraceEnt sys_trace[SYS_TRACE_CAP];      /* ring buffer of recent Win32 syscalls */
    u32     sys_trace_pos;                     /* monotonic write index into sys_trace */
    u16     stub_prog_slot;                    /* STUB_SLOT_NONE, 1..N (slot+1), or STUB_SLOT_FULL */
} Process;

/* limits.c. p may be NULL (kernel threads). */
void limit_peak(Process *p, int table, u32 used, u32 size);
void limit_full(Process *p, int table, u32 size);              /* p needed an entry, none was free */
/* p took the entry number `used`, counted from 1. The usual case is one comparison. */
static __inline void limit_used(Process *p, int table, u32 used, u32 size)
{
    if (p && used > p->lim_peak[table]) limit_peak(p, table, used, size);
}
void limits_ended(const Process *p);
void perf_ended(const Process *p);              /* perf.c: counts the samples of a program that ends */                           /* p ends: keep its numbers */
void limits_print(void);                                       /* shell command "limits" */

/* The loader and the API layer always work on the current process. */
#define g_mods       (g_proc->mods)
#define g_nmods      (g_proc->nmods)
#define g_init_order (g_proc->init_order)
#define g_ninit      (g_proc->ninit)
#define g_unimpl     (g_proc->unimpl)
#define g_nunimpl    (g_proc->nunimpl)
#define g_img_next   (g_proc->img_next)
#define g_proc_name  (g_proc->name)

#define MAX_PROCS 32
extern Process *g_procs[MAX_PROCS];            /* NULL = free slot                 */

/* pe.c */
void    pe_reset(void);
int     pe_is_pe32(const char *filename);      /* 1 if valid i386 PE32 executable  */
/* wow64.c */
u16     wow64_thunk_stack_bytes(u32 nr);       /* stdcall arg bytes for syscall nr */
/* Load a PE file from the ramdisk with all its imports. as_exe selects EXE vs
   DLL. Prints a one-line reason and returns NULL on failure. */
Module *pe_load(const char *name, int as_exe);
/* LoadLibrary path: like pe_load(name, 0) but unmaps and forgets modules
   registered by a failed attempt. */
Module *pe_load_runtime(const char *name);
Module *pe_find_mod(const char *name);         /* by file name, case-insensitive   */
Module *pe_mod_by_base(u64 base);
Module *pe_mod_at(u64 addr);                   /* module containing addr           */
/* Export lookup by name, or by ordinal when name is NULL. Follows PE export
   forwarders recursively (up to depth 8). 0 if absent. Every read is
   bounds-checked against the image. */
u64     pe_export(const Module *m, const char *name, u32 ordinal);
/* Resolve a kernel32-forwarded export from ntdll.dll (loads ntdll.dll on demand). */
u64     pe_ntdll_export(const char *name);
int     pe_ntdll_fallback(const char *dll);   /* 1: unimplemented exports of this built-in DLL are ntdll's */
int     pe_dll_disk_override(const char *dll);/* 1: real on-disk/ramdisk DLL overrides stub-only built-in  */
int     pe_override_allowed(const char *norm);/* 1: an allowed real PE DLL file exists for this override   */
/* Map API-set and compatibility DLL names to their canonical target DLL, or return name. */
const char *pe_dll_alias(const char *name);
/* Drop any path, append ".dll" when there is no extension, and apply DLL aliases. 0 if empty/too long. */
int     pe_norm_dll(const char *in, char *out, usize cap);
/* 1 if [va, va+len) is user space outside the regions managed by the process
   layout (image area/heap, plus VirtualAlloc area if image, stack and above). */
int     pe_va_ok(u64 va, u64 len, int image);

/* file32_volume.c: 1 iff f points into the immutable UEFI boot ramdisk (g_boot). */
int     vfs_is_ramdisk_img(const BootFile *f);

/* Privacy path tags (file32_volume.c / file32.c) */
int     privacy_is_path(const char *full);
void    privacy_mark_proc(Process *p, const char *full);
int     privacy_add_prefix(const char *prefix);
int     privacy_remove_prefix(const char *prefix);
void    privacy_reload_cfg(void);
int     privacy_tx_enabled(void);
int     privacy_mount_windows(void);
void    privacy_cmd(const char *arg);
void    file32_pipe_mark_client_privacy(u32 pid, const char *reason);

/* Transactional sandbox hooks (file32_tx.c) */
int     tx_check_net(u32 tx_id, u32 ip, u16 port);
void    tx_proc_attach(Process *p);
void    tx_proc_exit(Process *p);

/* Live compatibility diagnostics (proc.c) */
int     proc_is_privileged_exe(const char *name);
void    proc_diag_record_unimpl(const char *dll, const char *fn, const u64 *args);
void    proc_diag_cmd(const char *arg);
u64     PetraDiagQuery(u64 *a);

static __inline void proc_taint_code(Process *p)
{
    if (!p) return;
    p->tainted_code = 1;
    p->trusted_ramdisk = 0;
    p->trust_caps = 0;
}

static __inline int proc_has_trust_cap(const Process *p, u8 cap)
{
    return p && p->trusted_ramdisk && !p->tainted_code && ((p->trust_caps & cap) == cap);
}

/* proc.c (static PE TLS callbacks) */
void    proc_tls_attach(void);
void    proc_tls_detach(void);
void    proc_tls_add_module(const Module *m);
int     proc_try_deliver_fault(TrapFrame *tf, u64 cr2);
Process *proc_by_pid(u32 pid);
u64     proc_cpu_ticks(const Process *p);
int     proc_pin(Process *p);
void    proc_unpin(Process *p);

/* sync32.c helpers */
u64     sync_open_proc_handle_ex(u32 pid, u32 access);
u32     sync_proc_handle_access(u64 h);
Thread *sync_thread_of(u64 h);

/* Read-only time page mapped at SHARED_TIME_VA in every process. */
typedef struct UserTimePage {
    volatile u32 seq;          /* even when consistent, odd during update   */
    u32          flags;        /* bit 0: invariant TSC usable via rdtsc     */
    u64          tsc0;         /* reference __rdtsc()                       */
    u64          qpc0;         /* QPC microseconds at tsc0                  */
    u64          qpc_freq;     /* QPC frequency (1,000,000 Hz)              */
    u64          tsc_mult;     /* (1000000 << 40) / tsc_hz                  */
    u64          wall_base_ft; /* FILETIME (100ns since 1601) at qpc == 0   */
} UserTimePage;
typedef char user_time_page_size_assert[sizeof(UserTimePage) == 48 ? 1 : -1];

/* Read-only input page mapped at SHARED_INPUT_VA in every process. wm.c writes
   it under the BKL; ntdll.dll reads it for GetAsyncKeyState and GetCursorPos.
   Each field is one aligned word written with one store, so a reader needs no
   sequence counter. */
#define UKEY_DOWN    0x80000000u       /* key[vk]: held now                        */
#define UKEY_TOGGLED 0x40000000u       /* flips on each press that finds it up     */
#define UKEY_PRESSES 0x3FFFFFFFu       /* key-down events so far, wraps to 0       */
typedef struct UserInputPage {
    volatile u64 cursor;               /* screen x in bits 0-31, y in bits 32-63   */
    volatile u32 key[256];             /* by virtual-key code                      */
} UserInputPage;
typedef char user_input_page_size_assert[sizeof(UserInputPage) == 1032 ? 1 : -1];
int     wm_map_input_page(void);       /* wm.c */

/* win32_*.c */
void    win32_reset(void);
void    win32_env_reload_cfg(void);
void    win32_proc_exit(struct Process *p);
void    win32_audio_proc_exit(struct Process *p);
int     win32_map_time_page(void);
int     w32_uok(u64 p, u64 n, int write);      /* user range is mapped (and writable) */
/* Copy a user string (UTF-16 if wide, folded to Latin-1) into buf[cap].
   Returns the length, -2 if truncated, -1 if unreadable. */
i64     w32_ucopy(u64 p, int wide, char *buf, u64 cap);
void    w32_set_err(u32 e);
u64     w32_valloc(u64 size);                  /* VirtualAlloc(NULL, size, commit, read/write); 0 = failed */
u64     w32_vreserve(u64 size, u32 prot);      /* VirtualAlloc(NULL, size, MEM_RESERVE, prot); 0 = failed */
int     w32_vfree(u64 base);                   /* VirtualFree(base, 0, MEM_RELEASE) */
u64     w32_halloc(u64 size);                  /* kernel process-heap block (GlobalSize/LocalSize-compatible) */
int     w32_hset_size(u64 p, u64 size);        /* update requested size of a kernel heap block within capacity */
int     w32_region_overlaps(u64 base, u64 size); /* 1 if [base, base+size) overlaps any VirtualAlloc region */
int     builtin_dll(const char *name);         /* built-in DLL index or -1         */
u64     builtin_fn(int dll, const char *fn);   /* thunk address or 0; dll -1 = any */

/* nls32.c */
#define NLS32_LIST(X) \
    X(GetACP) X(GetOEMCP) X(IsValidCodePage) X(GetCPInfo) X(AreFileApisANSI) \
    X(GetStringTypeW) X(GetStringTypeExW) X(GetStringTypeA) \
    X(CompareStringW) X(CompareStringEx) X(CompareStringA) \
    X(LCMapStringW) X(LCMapStringEx) X(LCMapStringA) \
    X(GetLocaleInfoW) X(GetLocaleInfoEx) X(GetLocaleInfoA) \
    X(GetUserDefaultLCID) X(GetSystemDefaultLCID) X(GetUserDefaultLocaleName) X(LocaleNameToLCID) X(LCIDToLocaleName) \
    X(IsValidLocale) X(IsValidLocaleName) X(EnumSystemLocalesW) X(EnumSystemLocalesEx) \
    X(FileTimeToSystemTime) X(SystemTimeToFileTime) X(SystemTimeToTzSpecificLocalTime) \
    X(GetDateFormatA) X(GetDateFormatW) X(GetTimeFormatA) X(GetTimeFormatW) \
    X(FileTimeToLocalFileTime) X(LocalFileTimeToFileTime) X(GetTimeZoneInformation)
