/*
 * PetraOS - a minimalist x86-64 OS that runs Windows PE32+ executables.
 *
 * kernel.h is the single shared contract between all kernel modules.
 * Every module includes this file; nothing else is shared.
 *
 * Toolchain: MSVC (cl.exe, ml64.exe, link.exe), C only, no CRT, no inline asm.
 *   - use <intrin.h> intrinsics: __inbyte/__outbyte, __readmsr/__writemsr,
 *     __readcr0/2/3/4, __writecr0/3/4, __invlpg, _disable/_enable, __halt,
 *     __lidt, __stosb/__movsb, __cpuid ...
 *   - no floating point, no stack frames > 4 KB, no CRT headers except <stdarg.h>.
 *   - calling convention everywhere is the Microsoft x64 ABI.
 *
 * Machine model
 *   - Booted by UEFI as \EFI\BOOT\BOOTX64.EFI; boot.c reads every file in the
 *     root directory of the boot volume into RAM (a read-only ramdisk), grabs
 *     the GOP framebuffer and memory map, calls ExitBootServices, then kmain().
 *   - Up to MAX_CPUS CPUs (those enabled in the ACPI MADT; smp.c starts them).
 *     Several processes, each with its own address space and one or more
 *     threads; kernel threads run the shell and the window manager.
 *   - One big kernel lock (BKL, cpu.c): AT MOST ONE CPU EXECUTES KERNEL CODE
 *     AT ANY TIME. A CPU takes it when it enters the kernel from ring 3
 *     (system call, interrupt, exception) or is woken from its idle halt,
 *     and drops it just before it returns to ring 3 or halts again. Kernel
 *     code runs in ring 0 with interrupts DISABLED and is NOT preemptible;
 *     interrupts are taken only in ring 3 and in the idle halt. A thread
 *     gives up its CPU only in sched_yield()/sched_block()/sched_sleep()/
 *     thread_exit(), so kernel data needs no lock unless the code blocks in
 *     the middle of an update (KMutex). User code runs in ring 3 with IF=1 on
 *     any CPU, in parallel, and is preempted by the timers.
 *   - Interrupts: the system tick (HZ per second, g_ticks), keyboard, mouse
 *     and device MSIs go to the boot CPU only; each other CPU has its local
 *     APIC timer for its time slices. IPIs: reschedule (wake an idle CPU, or
 *     make a CPU leave ring 3) and requests (TLB flush, leave an address
 *     space).
 *   - Per-CPU data (struct Cpu) is reached through GS: g_thread and g_proc
 *     are the running thread and process of the CPU executing the code.
 *   - The FPU/SSE/AVX(-512) state of a thread is saved and restored with
 *     XSAVE/XRSTOR (FXSAVE without XSAVE) on every thread switch.
 *   - Virtual memory (per process; the kernel part is shared by all):
 *       0 .. 4 GB                  identity map, supervisor only (kernel, RAM, MMIO)
 *       4 GB .. USER_MAX           user space (PE images, heap, stack, thunks)
 *       DMAP_BASE ..               all physical RAM (direct map), supervisor only
 *       MMIO_VIRT ..               device registers (mmio_map), supervisor only
 *       FB_VIRT ..                 framebuffer (write-combining), supervisor only
 *     All RAM is used. Kernel memory (page_alloc, pages_alloc) always comes
 *     from below 4 GB, so a kernel pointer is also a physical address; user
 *     pages come from above 4 GB first.
 *   - Win32 API calls: every import is bound to a 16-byte thunk in user memory
 *     (mov r10,rcx / mov eax,N / syscall / ret). The SYSCALL entry stub gathers
 *     up to 12 integer arguments into an array and calls syscall_dispatch().
 */
#pragma once
#include <intrin.h>
#include <stdarg.h>
#include "win_const.h"

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef signed char        i8;
typedef short              i16;
typedef int                i32;
typedef long long          i64;
typedef u64                usize;

#ifndef NULL
#define NULL ((void *)0)
#endif
#define NORETURN __declspec(noreturn)
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define PETRA_VERSION "0.6.1-dev"
/* Generated per kernel build into build/out/version.c by tools/ninja_gen.py. */
extern const char g_petra_build[];      /* monotonic build number, e.g. "78" or "78+" */
extern const char g_petra_build_hash[]; /* 8-hex SHA-256 fingerprint of kernel sources */
extern const char g_petra_build_date[]; /* UTC build timestamp, e.g. "2026-12-20 01:30 UTC" */

/* ------------------------------------------------------------------ */
/* Boot information (filled by boot.c before ExitBootServices)          */
/* ------------------------------------------------------------------ */
#define MAX_FILES 128           /* files in the root of the boot volume   */
#define MAX_NAME  64
#define MAX_DIRS  64            /* folders of the boot volume, all levels */
#define MAX_SUBFILES 448        /* files in those folders, all together   */

typedef struct BootFile {
    char name[MAX_NAME];   /* ASCII, NUL terminated, as stored on disk  */
    u8  *data;             /* file contents, below 4 GB                 */
    u64  size;
} BootFile;

/* A folder of the boot volume. parent: 0 = the root, else the index in
   g_boot.dirs[] of the folder that holds it, plus 1. */
typedef struct BootDir {
    char name[MAX_NAME];
    u32  parent;
} BootDir;

/* Layout of one UEFI memory descriptor. Step through the map using
   g_boot.mmap_desc_size, NOT sizeof(EfiMemDesc). */
typedef struct EfiMemDesc {
    u32 type;              /* 7 = EfiConventionalMemory (free RAM)      */
    u32 pad;
    u64 phys_start;
    u64 virt_start;
    u64 num_pages;         /* 4 KB pages                                */
    u64 attr;
} EfiMemDesc;

typedef struct BootGopMode {
    u16 w, h;
    u8  fmt, pad;
} BootGopMode;

typedef struct BootInfo {
    u64 fb_base;           /* physical address of the framebuffer       */
    u32 fb_width;          /* pixels                                    */
    u32 fb_height;
    u32 fb_pitch;          /* pixels per scan line (>= fb_width)        */
    u32 fb_bgr;            /* 1: bytes are B,G,R,x   0: R,G,B,x         */
    u32 ngop_modes;        /* total GOP modes reported by firmware      */
    BootGopMode gop_modes[16];
    u8 *mmap;              /* UEFI memory map (final, post-exit)        */
    u64 mmap_size;         /* bytes                                     */
    u64 mmap_desc_size;    /* bytes per descriptor                      */
    u64 kernel_base;       /* where BOOTX64.EFI runs (below 4 GB)       */
    u64 kernel_size;
    u64 acpi_rsdp;         /* ACPI root pointer (RSDP), 0 if none       */
    u32 nfiles;
    BootFile files[MAX_FILES];      /* the files of the root; name = file name      */
    u32 ndirs;
    BootDir  dirs[MAX_DIRS];
    u32 nsub;
    BootFile sub[MAX_SUBFILES];     /* the files in folders; name = file name only  */
    u16 sub_dir[MAX_SUBFILES];      /* folder of sub[i]: index in dirs[] plus 1     */
    /* Boot partition identity from li->DeviceHandle's Hard Drive device path
       (preserved across kexec). boot_part_type: 0 = unknown, 1 = MBR, 2 = GPT. */
    u64  boot_part_lba;
    u64  boot_part_len;
    u8   boot_part_type;
    u8   boot_part_sig[16];         /* GPT: 16-byte UniquePartitionGUID; MBR: 4-byte disk sig in [0..3] */
    u8   boot_from_kexec;           /* 1 if started by kexec hot-reload (reuses natural 1B padding) */
    /* Filled only by kexec (0 on cold UEFI boot) to resume Dev Mode after hot reload. */
    u16  kexec_dev_port;
    u8   kexec_dev_allow_hw;
    u8   kexec_dev_from_file;
    char kexec_dev_key[129];
} BootInfo;

#define KEXEC_MAGIC0 0x4B5F41525445505Full /* "_PETRA_K" */
#define KEXEC_MAGIC1 0x31565F434558454Bull /* "KEXEC_V1" */

typedef struct KexecHeader {
    u64 magic0;
    u64 magic1;
    u64 entry_va;                   /* relocated address of petra_kexec_entry       */
    u32 bootinfo_size;              /* sizeof(BootInfo)                             */
    u32 reserved;
} KexecHeader;

extern const KexecHeader g_kexec_hdr; /* defined in boot.c */

extern BootInfo g_boot;                 /* defined in boot.c            */
extern int      g_installer_mode;       /* 1 if PETRA_INSTALL marker was on the boot volume */
extern volatile u64 g_wm_heartbeat;     /* incremented each wm_main loop iteration (wm.c) */
void            boot_confirm_kick(void);/* start/wake boot-confirm thread if a trial slot needs confirming */

#define BOOTSTACK_SIZE 0x10000
extern u8 g_bootstack[BOOTSTACK_SIZE];  /* defined in kmain.c           */

/* kmain.c -- entered once from boot.c via stack_call(), IF=0, never returns */
void kmain(void);
const BootFile *ram_find(const char *name);  /* a file of the boot volume; case-insensitive; NULL if absent */
/* A program or DLL file by name or path (file32_volume.c: file32.h says where it looks). */
const BootFile *fs_find(const char *name);
NORETURN void panic(const char *fmt, ...);   /* print, then halt forever */
/* Start the shell of console id (> 0) in a new kernel thread. It ends, and
   closes the console with con_close, after input_hangup(id). 0 = no thread. */
int  shell_open(int id);
/* Run a script file (.cmd/.bat/.sh) in an isolated script context (does not
   mutate console 0's working directory or remote policy). remote_mode: 0 local,
   1 remote EXEC, 2 remote injected input. */
void shell_run_script_file(const char *path);
void shell_run_script_file_ex(const char *path, int remote_mode);

/* ------------------------------------------------------------------ */
/* lib.c                                                                */
/* ------------------------------------------------------------------ */
void *memcpy(void *dst, const void *src, usize n);
void *memmove(void *dst, const void *src, usize n);
void *memset(void *dst, int c, usize n);
int   memcmp(const void *a, const void *b, usize n);
usize kstrlen(const char *s);
int   kstrcmp(const char *a, const char *b);
int   kstricmp(const char *a, const char *b);             /* ASCII case-insensitive */
int   kstrnicmp(const char *a, const char *b, usize n);
/* Copies at most cap-1 chars and always NUL terminates. Returns chars copied. */
usize kstrlcpy(char *dst, const char *src, usize cap);
/* printf subset: %c %s %d %i %u %x %X %p %%, flags '-' '0', width,
   length modifiers l, ll, I64 (64-bit) -- default int is 32-bit.
   Each argument occupies one 8-byte va_list slot (MSVC x64), which lets
   wsprintf (win32_string.c) pass a raw u64 array as a va_list. Returns chars written
   (excluding NUL); output is truncated to cap-1 and always terminated. */
int   kvsnprintf(char *buf, usize cap, const char *fmt, va_list ap);
int   ksnprintf(char *buf, usize cap, const char *fmt, ...);

/* ------------------------------------------------------------------ */
/* csprng.c -- ChaCha20 CSPRNG (RDSEED/RDRAND + fast key erasure)       */
/* ------------------------------------------------------------------ */
void  csprng_init(void);
void  csprng_bytes(void *dst, usize len);
u32   csprng_u32(void);
u64   csprng_u64(void);
void  csprng_stir(const void *data, usize len);
int   csprng_selftest(void);
void  csprng_chacha20_xor(const u8 key[32], const u8 nonce[12], u32 ctr, const u8 *in, u8 *out, usize len);
void  csprng_sha256(const void *data, usize len, u8 out[32]);
void  csprng_hmac_sha256(const u8 *key, usize klen, const u8 *msg, usize mlen, u8 out[32]);
void  secure_zero(void *ptr, usize len);


/* ------------------------------------------------------------------ */
/* console.c -- serial port and the text console                        */
/* ------------------------------------------------------------------ */
void serial_init(void);             /* COM1 0x3F8, 115200 8N1, polled   */
void serial_putc(char c);
void serial_tx_drain(void);         /* flush pending TX bytes into FIFO */
int  serial_getc(void);             /* next received byte, or -1        */

/* The console is a grid of character cells mirrored to COM1. Until the
   desktop starts it is drawn straight to the framebuffer; then the terminal
   window attaches its surface with con_attach() and calls con_flush() once
   per frame (both declared in gui.h). */
void con_init(void);                /* needs mm_init() (uses g_fb). Before
                                       con_init, output goes to serial only. */
void con_panic(void);               /* draw straight to the framebuffer again */
/* Several consoles, one per terminal window. Console 0 is the first terminal:
   it always exists, is mirrored to COM1 and gets the text of kernel threads
   that have no terminal. Every function below and above works on the
   caller's console (con_current_id). */
#define MAX_CONSOLES 8
/* New console with its own input queue (input_open): id 1..MAX_CONSOLES-1, or
   -1 with a kernel log message (table full or out of memory). */
int  con_open(void);
void con_close(int id);             /* free console id (> 0) and its input queue */
/* The caller's console: the one con_select() set, else that of the running
   process (Process.con), else that of the running kernel thread (Thread.con);
   0 if that console is not open. */
int  con_current_id(void);
/* Work on console id until the next con_select (-1 = none, back to the rule
   above); returns the previous choice. Only between two points that do not
   block (the window manager acting for one terminal). */
int  con_select(int id);
void con_list(void);                /* shell command "term": print the open consoles */
int  con_dump(int id);              /* "term N": print the live screen of console id; 0 if not open */
void con_putc(char c);              /* handles \n \r \b \t, scrolls     */
void con_write(const char *s, usize n);
void con_puts(const char *s);
void con_set_sink(int id, void (*fn)(void *ctx, const char *s, usize n), void *ctx);
void con_clear(void);
/* Windows console attribute: low nibble = foreground, high nibble =
   background, bits are I R G B (0x07 = light grey on black). */
void con_set_attr(u8 attr);
u8   con_get_attr(void);
void con_get_size(u32 *cols, u32 *rows);
void con_get_cursor(u32 *x, u32 *y);
void con_set_cursor(u32 x, u32 y);
u64  con_scroll_count(void);
u32  con_fill_char(char ch, u32 n, u32 x, u32 y);
u32  con_fill_attr(u8 attr, u32 n, u32 x, u32 y);
void con_scroll_rect(i32 sr_l, i32 sr_t, i32 sr_r, i32 sr_b,
                     int has_clip, i32 cl_l, i32 cl_t, i32 cl_r, i32 cl_b,
                     i32 dx, i32 dy, char fill_ch, u8 fill_attr);
void con_get_cursor_info(u32 *size, int *visible);
void con_set_cursor_info(u32 size, int visible);
void con_get_title(char *out, usize cap);
void con_set_title(const char *title);
void kprintf(const char *fmt, ...); /* -> con_write + dmesg ring buffer */
void dmesg_dump(void);              /* print kernel boot/runtime log     */
usize dmesg_copy(char *dst, usize cap); /* copy dmesg into dst; returns bytes */
void dmesg_debug(const char *s, usize n); /* a program's debug text: serial port and dmesg, not the screen */
void dmesg_log_line(const char *s, usize n); /* dmesg ring buffer only (no serial/screen), starting a new line if needed */

/* ------------------------------------------------------------------ */
/* input.c -- PS/2 keyboard and mouse, serial input                     */
/* ------------------------------------------------------------------ */
#define KBD_DATA    0x60
#define KBD_STATUS  0x64            /* read: status, write: controller command */
#define ST_OUT_FULL 0x01            /* a byte is waiting at port 0x60 */
#define ST_IN_FULL  0x02            /* controller still busy with our last write */

#define EV_KEY   1
#define EV_MOUSE 2
#define MOD_SHIFT 1
#define MOD_CTRL  2
#define MOD_ALT   4
#define MOD_WIN   8
typedef struct InputEvent {
    u8  type;                       /* EV_KEY or EV_MOUSE                */
    u8  down;                       /* key: 1 = press, 0 = release       */
    u8  vk;                         /* key: Windows virtual-key code     */
    u8  ch;                         /* key: character, 0 if none         */
    u8  mods;                       /* key: MOD_* held                   */
    u8  buttons;                    /* mouse: bit0 left, 1 right, 2 middle */
    u8  injected;                   /* 1 if injected remotely via Dev Mode */
    i16 dx, dy, wheel;              /* mouse: relative motion, dy > 0 = down */
} InputEvent;

void input_init(void);              /* i8042: keyboard + mouse           */
void input_emit_event(const InputEvent *e); /* deliver key/mouse event (PS/2 or USB HID) */
void kbd_irq(void);                 /* IRQ1                              */
void mouse_irq(void);               /* IRQ12                             */
void input_poll_serial(void);       /* every timer tick                  */
void xhci_init(void);               /* USB xHCI + HID boot keyboard/mouse */
void xhci_poll(void);               /* periodic poll / key-repeat (timer tick) */
void xhci_list(void);               /* shell command "usb"               */
void xhci_enum_devices(void (*cb)(const char *name, const char *bus, const char *detail,
                                  const char *status, int active, void *ctx), void *ctx);
void xhci_kexec_quiesce(void);      /* halt/reset xHCI controllers before kexec */
/* Internal non-ASCII control codes pushed into the console input queue. */
#define KEY_UP          0x81
#define KEY_DOWN        0x82
#define KEY_LEFT        0x83
#define KEY_RIGHT       0x84
#define KEY_HOME        0x85
#define KEY_END         0x86
#define KEY_DEL         0x87
#define KEY_SLEFT       0x88        /* Shift+Left       */
#define KEY_SRIGHT      0x89        /* Shift+Right      */
#define KEY_SHOME       0x8A        /* Shift+Home       */
#define KEY_SEND        0x8B        /* Shift+End        */
#define KEY_CLEFT       0x8C        /* Ctrl+Left        */
#define KEY_CRIGHT      0x8D        /* Ctrl+Right       */
#define KEY_CSLEFT      0x8E        /* Ctrl+Shift+Left  */
#define KEY_CSRIGHT     0x8F        /* Ctrl+Shift+Right */
#define KEY_SEL_ALL     0x90        /* Ctrl+A           */
#define KEY_COPY        0x91        /* Ctrl+C (selection) / Ctrl+Shift+C */
#define KEY_CUT         0x92        /* Ctrl+X           */
#define KEY_PASTE       0x93        /* Ctrl+V / Ctrl+Shift+V */

/* Console input queues, one per console (id as in con_open): console 0's is
   fed by the serial port (and straight from the keyboard before the desktop
   runs), every console's by its terminal window. The functions with an id
   are for the producers; the others work on the caller's console. */
struct Process;
int  input_open(int id);           /* console.c only: 1 = ok, 0 = out of memory */
void input_close(int id);
void input_push(int id, char c);
void input_ctrl_c(int id);          /* kill the console's foreground process, or interrupt its shell */
int  input_in_readline(int id);     /* 1 while a thread is inside input_readline / input_readline_app */
/* The terminal of console id closes: reads on it return -1 from now on. */
void input_hangup(int id);
int  input_hung_up(int id);         /* 1 after input_hangup(id) */
int  input_interrupted(void);       /* Ctrl+C since input_clear_interrupt(), or the terminal closes */
void input_clear_interrupt(void);
/* The process the shell waits for (target of Ctrl+C), NULL = none. */
void input_set_fg(struct Process *p);
void input_proc_exit(struct Process *p);    /* p ends: no console has it as foreground process */
int  input_trygetc(void);           /* -1 if nothing queued              */
int  input_peek(u32 i);             /* i-th queued char without taking it, -1 if fewer */
u32  input_count(void);             /* queued chars                      */
void input_flush(void);             /* drop the queued chars             */
/* Blocks the calling thread. Returns the char ('\n' Enter, '\b' Backspace)
   or -1 as soon as input_interrupted() (the flag is left set). */
int  input_getc(void);
/* Line editor with echo. Returns the length (buf is NUL terminated), or -1
   if interrupted by Ctrl+C. */
typedef int (*InputTabCb)(char *buf, usize cap, usize *len, usize *cur, int *listed);
void input_set_tab_cb(InputTabCb cb);
i64  input_readline(char *buf, usize cap);
i64  input_readline_app(char *buf, usize cap, u32 owner_id);

/* ------------------------------------------------------------------ */
/* mm.c -- physical pages and address spaces                            */
/* ------------------------------------------------------------------ */
#define PAGE_SIZE 4096ull
#define PAGE_2M   0x200000ull
#define LOW_END   0x100000000ull    /* end of the identity map: kernel memory is below */
#define EFER_NXE  (1ull << 11)
#define CR4_PGE   (1ull << 7)
#define PTE_P   0x001ull
#define PTE_W   0x002ull
#define PTE_U   0x004ull
#define PTE_PWT 0x008ull            /* with our PAT: write-combining    */
#define PTE_PCD 0x010ull            /* with PWT: uncacheable (PAT 3)    */
#define PTE_D   0x040ull            /* hardware dirty bit               */
#define PTE_PS  0x080ull
#define PTE_G   0x100ull            /* global page (survives CR3 reload when CR4.PGE is set) */
#define PTE_DEV 0x200ull            /* sw bit 9: device phys mapping (not freed on unmap) */
#define PTE_NX  0x8000000000000000ull

#define VM_CACHE_WB 0ull
#define VM_CACHE_WC PTE_PWT
#define VM_CACHE_UC (PTE_PCD | PTE_PWT)

#define DMA_LOW4G   0x01u           /* physical address < 4 GB (identity mapped) */
#define DMA_HIGH    0x02u           /* prefer physical >= 4 GB via direct map    */
#define DMA_ZERO    0x04u           /* zero-fill allocated DMA pages             */

#define USER_MIN   0x0000000100000000ull    /* 4 GB                     */
#define USER_MAX   0x00007FFFFFFF0000ull
#define WOW64_BASE 0x0000000400000000ull    /* 16 GB: kernel view of WoW64 0..4 GB */
#define DMAP_BASE  0xFFFF800000000000ull    /* PML4[256..]: direct map of RAM */
#define FB_VIRT    0xFFFFFF0000000000ull

extern u32 *g_fb;                   /* virtual address of pixel (0,0); valid after mm_init */

/* Page bitmap from g_boot.mmap (type 7 only, from 1 MB up, all of RAM);
   kernel page tables (identity 0..4 GB supervisor RW, 2 MB pages; RAM above
   4 GB in a direct map private to mm.c; framebuffer at FB_VIRT,
   write-combining); EFER.NXE when supported; CR4.SMAP off (the kernel
   touches validated user memory directly); CR0.WP on.
   Kernel memory (page_alloc, pages_alloc) is always below 4 GB, where
   virtual address == physical address. User pages (vm_map) come from above
   4 GB while there is any, and are reachable only through their mapping. */
void  mm_init(void);
void  mm_init_cpu(void);            /* the per-CPU part: paging features, kernel address space */
void  mm_set_kernel_exec(u64 phys, int exec); /* toggle RX vs RW+NX on one 4 KB low-4G page */
int   mm_smep_enabled(void);        /* 1 if CR4.SMEP is enabled on this CPU */
u64   mm_kernel_pte(u64 va);        /* leaf PTE bits for a kernel identity VA, or 0 */
void *page_alloc(void);             /* one zeroed 4 KB page (identity address) or NULL */
void  page_free(void *p);
/* n physically contiguous pages (so also virtually contiguous in the
   identity map) for kernel buffers; NULL if no run is free. */
void *pages_alloc(u64 n, int zero);
void  pages_free(void *p, u64 n);
/* Aligned physically contiguous DMA pages. align_pages must be power of 2 (>= 1).
   Returns kernel VA (identity < 4 GB or direct-mapped >= 4 GB) and writes PA to *phys_out. */
void *dma_alloc(u64 npages, u64 align_pages, u32 flags, u64 *phys_out);
void  dma_free(void *va, u64 npages);
void *mm_phys_to_va(u64 phys);      /* RAM physical -> kernel VA (identity or direct map) */
u8   *mm_kuser_shared(void);        /* kernel VA of KUSER_SHARED_DATA (mapped RO at 0x7FFE0000) */
u64   mm_free_pages(void);
u64   mm_total_pages(void);
u64   mm_charged_pages(void);           /* committed user pages that have no memory yet (vm_commit) */

/* Address spaces. Every one shares the kernel mappings; as_kernel() has
   no user mappings and is what kernel threads run on. */
u64  *as_kernel(void);
u64  *as_create(void);              /* NULL if out of memory             */
u64  *as_create_wow64(u64 *as);     /* 32-bit shadow PML4 sharing WOW64_BASE PDs */
void  as_switch(u64 *as);
void  as_destroy(u64 *as);          /* frees all its user pages; must not be current */
void  as_destroy_wow64(u64 *wow64_as); /* frees shadow PML4 + PDPT only  */
u64   as_resident_bytes(u64 *as);   /* bytes of resident non-DEV user RAM in as */

/* User mappings in the CURRENT address space. va must be page aligned and
   the range inside [USER_MIN, USER_MAX). flags is any of PTE_W | PTE_NX;
   PTE_P|PTE_U are implied (PTE_NX is dropped if NX is unsupported).
   vm_map allocates fresh zeroed pages; it fails (returns 0) without side
   effects if any page in the range is already mapped or memory runs out.
   Each whole 2 MB-aligned 2 MB block of the range is mapped as one 2 MB page
   when a free 2 MB block of RAM exists; vm_protect and vm_unmap split such a
   page into 4 KB pages when they cover only a part of it. */
int   vm_map(u64 va, u64 npages, u64 flags);       /* 1 = ok, 0 = fail  */
/* Commit a user range (VirtualAlloc MEM_COMMIT), which may mix committed and
   free pages, in one call: committed pages get the new protection (at most
   one TLB shootdown); free pages are charged against the free memory (0 if
   the charge does not fit) and get zeroed memory on first use: a fault from
   ring 3 (vm_fault), or vm_user_ok / vm_user_fill / vm_pin. */
int   vm_commit(u64 va, u64 npages, u64 flags);
/* Map a file view of `bytes` bytes at va: each page is read with
   fill(ctx, off + offset in the view, kernel buffer, length) on first use,
   with read-ahead; fill blocks and returns the bytes read or < 0. Bytes past
   the view read as zero. Not charged. 0 if a page is in use or the table of
   views is full. vm_unmap of the whole view forgets it. */
typedef i64 (*VmFill)(void *ctx, u64 off, void *dst, u64 len);
int   vm_map_lazy(u64 va, u64 bytes, u64 flags, VmFill fill, void *ctx, u64 off);
/* #PF from ring 3 (trap_dispatch): if the page at va is committed but has no
   memory yet, give it (zeroed, or read from its file; may block) and return
   1 so that the instruction runs again. 0: deliver the fault as before. */
int   vm_fault(u64 va, u64 err);
/* Map physical device/VRAM/doorbell pages into user space tagged with PTE_DEV
   (not freed by vm_unmap or as_destroy). flags: PTE_W | PTE_NX | VM_CACHE_*. */
int   vm_map_phys(u64 va, u64 phys, u64 npages, u64 flags);
int   vm_protect(u64 va, u64 npages, u64 flags);   /* change W/NX; 1 = ok, 0 = not all mapped or out of memory */
void  vm_clear_dirty(u64 va, u64 npages);          /* split 2 MB pages and clear PTE_D on [va, va+npages*4K) */
void  vm_mark_dirty(u64 va, u64 npages);           /* set PTE_D on present leaf PTEs in [va, va+npages*4K) */
int   vm_page_dirty(u64 va);                       /* 1 if present leaf PTE at va has PTE_D set */
int   vm_range_free(u64 va, u64 npages);           /* 1 if no page is mapped */
/* 1 if [va, va+len) is entirely committed user memory (and writable if
   write) and every page of it has its memory, which committed pages get
   here (zeroed, with the BKL held; never blocks). A file-view page not read
   yet makes it return 0 and is noted for vm_fill_pending. len 0 -> 1. */
int   vm_user_ok(u64 va, u64 len, int write);
/* vm_user_ok that also reads file-view pages and may release the BKL: only
   where the caller holds no state another thread could change meanwhile. */
int   vm_user_fill(u64 va, u64 len, int write);
/* After a system call returned: if it met a file-view page not read yet,
   read the noted range (blocks) and return 1, so that the call runs again. */
int   vm_fill_pending(void);
/* PTE_P | PTE_W | PTE_NX bits of a committed user page, or 0 if va is not committed user memory. */
u64   vm_query(u64 va);
/* Number of pages from va (at most npages) whose vm_query() value, masked with
   mask, equals that of va; 0 if the range is not inside user space. */
u64   vm_query_run(u64 va, u64 npages, u64 mask);
/* Translate virtual address in address space `as` (NULL = current) to physical, or 0 if unmapped. */
u64   vm_virt_to_phys(u64 *as, u64 va);
/* DMA-pin a committed user range so VirtualFree/vm_unmap cannot free it while hardware
   accesses those frames (they get their memory as in vm_user_ok). Returns pin handle (> 0) or 0 on failure. Pins are
   kept as ranges: vm_unpin is O(1), vm_range_pinned O(MAX_DMA_PINS). */
int   vm_pin(u64 va, u64 npages, int write);
int   vm_unpin(int pin_id);
int   vm_range_pinned(u64 va, u64 npages);
void  vm_unpin_as(u64 *as);
/* Unmap and free the mapped pages in a user range (holes are skipped).
   Refuses (returns 0) if any page in the range is DMA-pinned, the range is
   bad, or a 2 MB page that it covers in part cannot be split (out of memory). */
int   vm_unmap(u64 va, u64 npages);

/* ------------------------------------------------------------------ */
/* cpu.c + arch.asm -- descriptor tables, traps, IRQs, syscall entry    */
/* ------------------------------------------------------------------ */
#define SEL_KCODE   0x08
#define SEL_KDATA   0x10
#define SEL_UCODE32 0x1B            /* GDT index 3, RPL 3 (32-bit compat) */
#define SEL_UDATA   0x23            /* GDT index 4, RPL 3               */
#define SEL_UCODE   0x2B            /* GDT index 5, RPL 3               */
#define SEL_UFS32   0x43            /* GDT index 8, RPL 3 (32-bit TEB)  */
#define HZ 1000                     /* system ticks per second: one tick = 1 ms */

/* Pushed by the arch.asm trap/IRQ stubs; field order is the contract. */
typedef struct TrapFrame {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rbp, rdi, rsi, rdx, rcx, rbx, rax;
    u64 vector, error;
    u64 rip, cs, rflags, rsp, ss;
} TrapFrame;

/* ---- CPUs. Each CPU has a Cpu, reached through GS: in the kernel the GS
   base is the Cpu (its first field points to itself), in ring 3 it is the
   running thread's TEB. Every entry from ring 3 (trap stubs, syscall_entry)
   and every exit to it (trap stubs, SYSRET, user_enter, user_callback)
   executes SWAPGS exactly once; MSR KERNEL_GS_BASE holds the inactive base,
   i.e. in the kernel the TEB of the running thread (set on every switch).
   The fields up to `as` are at fixed offsets used by arch.asm. A Cpu is
   64-byte aligned and the fields other CPUs write start a new 64-byte cache
   line, so writes to them do not take away the line that this CPU's system
   call path uses (user_rsp, kstack_top), nor the neighbouring CPU's. */
#define MAX_CPUS 64
struct Process;
typedef struct Thread Thread;
typedef struct __declspec(align(64)) Cpu {
    struct Cpu *self;               /* +0x00 */
    u64      kstack_top;            /* +0x08 kernel stack for entries from ring 3 (= TSS.RSP0) */
    u64      user_rsp;              /* +0x10 syscall_entry: user RSP while it switches stacks */
    Thread  *thread;                /* +0x18 running thread  (g_thread) */
    struct Process *proc;           /* +0x20 its process     (g_proc)   */
    u64     *as;                    /* +0x28 address space in CR3 (mm.c); kernel threads keep the last one */
    Thread  *idle;                  /* this CPU's idle thread */
    u32      index, apic_id;        /* index 0 = boot CPU */
    /* Written by other CPUs: */
    __declspec(align(64)) volatile int need_resched;   /* call schedule() at the next chance; set under the BKL or by own timer */
    volatile long req;              /* REQ_* bits posted by the BKL holder, handled without the BKL */
    Thread  *want;                  /* the thread kick_cpu() set need_resched for (a hint, sched.c) */
    u64      slice_end;             /* g_ticks at which the running thread is preempted (end of slice, or earlier for a woken thread) */
    /* Written by this CPU, read by others: */
    __declspec(align(64)) u64 slice_full;  /* g_ticks at which the running thread's whole time slice ends */
    u64      run_start_us;          /* time_us() when the running thread got this CPU */
    int      sibling;               /* index + 1 of another logical CPU of the same core (SMT), 0 = none */
    volatile int  online;
    u64      idle_ticks;            /* ticks this CPU spent idle */
    u64      last_tick;             /* AP: g_ticks at last idle/timer accounting */
    u64      stat_ticks, stat_idle; /* "cpus" command: values at its previous run */
    i64      tsc_off;               /* AP TSC delta relative to BSP TSC     */
    u64      wow64_cr3;             /* +0xC0 WoW64 ring-3 CR3, 0 for 64-bit/kernel */
    u64      kcr3;                  /* +0xC8 WoW64 kernel CR3 (Process.as), 0 for 64-bit/kernel */
    u64      dmap_base;             /* +0xD0 DMAP_BASE once mm_init() is active, else 0 */
    u64      scratch;               /* +0xD8 arch.asm save slot across CR3 switch */
    u64      gdt[10];               /* its own GDT (TSS + per-CPU 32-bit FS differ) */
    u32      tss[26];               /* its 64-bit TSS (104 bytes, cpu.c) */
} Cpu;
typedef char cpu_layout_check[(sizeof(Cpu) % 64 == 0 && (usize)&((Cpu *)0)->need_resched == 64 &&
                               (usize)&((Cpu *)0)->slice_full == 128 &&
                               (usize)&((Cpu *)0)->wow64_cr3 == 0xC0 &&
                               (usize)&((Cpu *)0)->kcr3 == 0xC8 &&
                               (usize)&((Cpu *)0)->dmap_base == 0xD0 &&
                               (usize)&((Cpu *)0)->scratch == 0xD8) ? 1 : -1];
extern Cpu g_cpus[MAX_CPUS];
#define this_cpu() ((Cpu *)__readgsqword(0))

/* GDT/TSS/IDT, SYSCALL MSRs, PIC remap (IRQ0..15 -> vectors 0x20..0x2F;
   timer, keyboard and mouse unmasked), PIT at HZ, FPU (cpu_fpu_init); GS
   base = the boot CPU's Cpu. Loads DS=ES=FS=GS=SEL_UDATA and SS=SEL_KDATA.
   Leaves IF=0 and the boot CPU holding the big kernel lock. Must work
   before mm_init (uses only static storage). */
void cpu_init(void);
/* Local APIC of the boot CPU (xAPIC or x2APIC), for irq_alloc() and IPIs;
   NMI/#DF stacks. After mm_init. */
void irq_init(void);
/* Start the other CPUs listed in the ACPI MADT (after sched_init and
   irq_init); each becomes idle and waits for work. Prints "smp: N CPUs". */
void smp_init(void);
/* Find an ACPI system description table by its 4-byte signature (e.g.
   "APIC", "FACP", "MCFG"). Maps tables above 4 GB via mmio_map. After mm_init. */
const u8 *acpi_find(const char *sig);
/* Power off the machine via ACPI S5 (FADT + DSDT _S5_) with QEMU fallback. */
NORETURN void acpi_shutdown(void);
/* Reboot the machine via 8042 keyboard controller / PCI 0xCF9 reset. */
NORETURN void acpi_reboot(void);
extern volatile u64 g_ticks;        /* incremented HZ times per second (boot CPU timer) */
/* The idle thread's wait: drop the BKL, halt until this CPU is asked to
   reschedule (interrupts are taken meanwhile), take the BKL again. */
void cpu_idle(void);
/* Kernel stack used when this CPU enters the kernel from ring 3 (interrupt
   or SYSCALL): set to the running thread's stack on every switch. */
void cpu_set_kstack(u64 top);
void cpu_set_user_gs(u64 base);     /* GS base for ring 3 on this CPU (MSR KERNEL_GS_BASE) */
void cpu_set_wow64(u64 wow64_cr3, u64 kcr3, u32 teb32); /* configure 32-bit compat CR3 + FS */
void wow64_syscall(TrapFrame *tf);  /* INT 0x80 handler for 32-bit WoW64 threads (wow64.c) */
u64  time_us(void);                 /* microseconds since boot (TSC)    */
u64  win32_qpc_now(void);           /* current user-space QPC value (1 MHz, matches s_time_page) */
u64  cpu_tsc_hz(void);              /* calibrated TSC frequency in Hz   */
int  cpu_tsc_synced(void);          /* 1: RDTSC gives the same time on every CPU */
void udelay(u64 us);                /* busy-wait microseconds           */
/* Ticks spent idle, averaged over the CPUs (the panel's CPU meter). */
#define g_idle_ticks cpu_idle_ticks()
u64  cpu_idle_ticks(void);

/* The big kernel lock (BKL). At most one CPU executes kernel code at any
   time: a CPU holds the lock from its entry into the kernel (system call,
   interrupt or exception from ring 3, or an interrupt that woke it from the
   idle halt) until just before it returns to ring 3 or halts again. The lock
   belongs to the CPU, not to a thread: it stays held across ctx_switch, so
   a thread is always switched in with the lock held. While a CPU spins for
   it (interrupts off) it handles the requests other CPUs post to it. */
void bkl_lock(void);
void bkl_unlock(void);
int  bkl_held(void);                /* by this CPU */

/* Requests to other CPUs (by the BKL holder). Single-threaded processes
   never cause an IPI: only CPUs running another thread of the current
   process are interrupted and waited for; CPUs that merely still have the
   address space loaded (idle, kernel thread) handle it at their next switch. */
void cpu_tlb_shootdown(u64 *as);    /* after PTEs of `as` were changed or removed */
/* Make every other CPU that has `as` loaded switch to the kernel address
   space, and wait for it (before as_destroy). */
void cpu_leave_as(u64 *as);
void cpu_resched(int cpu);          /* reschedule IPI: wake it from the idle halt, or make it leave ring 3 */
void cpu_poll_requests(void);       /* handle this CPU's pending requests */
void cpu_stop_others(void);         /* panic: NMI to every other CPU, which halts for good */
void cpu_kexec_quiesce(void);       /* kexec: park APs via NMI+INIT, mask LAPIC timer & PIC */
void cpu_list(void);                /* shell command "cpus" */

/* x87/SSE/AVX register state of a thread, saved and restored only when the
   thread is switched (sched.c). The kernel is compiled without AVX and
   uses only xmm0-xmm5 as scratch (saved by the trap stubs; volatile across
   a system call anyway), so it never disturbs a thread's YMM/ZMM upper
   halves, mask registers or xmm6-xmm15 between two switches. */
#define XCR0_X87    1ull
#define XCR0_SSE    2ull
#define XCR0_AVX    4ull
#define XCR0_AVX512 0xE0ull         /* opmask | ZMM_Hi256 | Hi16_ZMM */

void  cpu_fpu_init(void);           /* every CPU: CR0/CR4, XCR0 (x87|SSE|AVX|AVX-512 as present) */
u64   cpu_xcr0(void);               /* the XCR0 in use, 0 if there is no XSAVE */
void *fpu_alloc(void);              /* save area in the initial state (MXCSR 1F80, FCW 37F); NULL if no memory */
void  fpu_reset(void *area);        /* reset an existing save area to the initial state */
void  fpu_free(void *area);
void  fpu_save(void *area);         /* XSAVE(OPT) of every XCR0 component, or FXSAVE */
void  fpu_restore(const void *area);

/* arch.asm */
void stack_call(void *stack_top, void (*fn)(void));   /* switch stack, call fn, never returns */
/* Save the callee-saved registers and stack pointer in *save_rsp, load
   new_rsp and return on that stack (into whoever saved it). */
void ctx_switch(u64 *save_rsp, u64 new_rsp);
/* Enter ring 3 at rip with the given stack. The user code receives rcx_arg
   in RCX, every other general register zero, RFLAGS = 0x202, a fresh FPU. */
NORETURN void user_enter(u64 rip, u64 rsp, u64 rcx_arg);
NORETURN void user_enter32(u32 eip, u32 esp, u32 ecx_arg);
/* Run fn(args[0..3]) in ring 3 on the user stack at user_rsp (which must
   hold the return address of the callback-return thunk) from inside a
   system call; returns what cb_resume(*ctx_slot, value) is given. */
u64  user_callback(u64 fn, u64 user_rsp, const u64 *args, u64 *ctx_slot);
u64  user_callback32(u32 fn, u32 user_esp, u64 *ctx_slot);
NORETURN void cb_resume(u64 ctx, u64 value);
void save_nv_xmm(void *xmm6_dst, u32 *mxcsr_dst);
void cpu_load_fs(u16 sel);

/* Position-independent ring-3 startup code, copied into user memory by
   proc.c. Entered with RCX = UserStartup*, RSP % 16 == 8. It calls every
   DLL entry point as entry(base, 1 = DLL_PROCESS_ATTACH, 0), then
   exe_entry(), then exit_thunk(eax) which never returns. */
extern const u8 user_stub_start[], user_stub_end[];
/* The same for every further thread of a process: entered with RCX = arg,
   RSP % 16 == 8, [RSP+8] = entry, [RSP+16] = address of the ExitThread
   thunk; it calls entry(arg), then ExitThread(eax). */
extern const u8 thread_stub_start[], thread_stub_end[];

#define MAX_STARTUP_DLLS 256
typedef struct UserStartup {
    u64 exe_entry;                  /* +0x00 */
    u64 exit_thunk;                 /* +0x08 address of the ExitProcess thunk */
    u64 image_base;                 /* +0x10 */
    u64 ndlls;                      /* +0x18 */
    struct { u64 entry, base; } dll[MAX_STARTUP_DLLS];   /* +0x20, 16 bytes each */
} UserStartup;

/* ------------------------------------------------------------------ */
/* sched.c -- threads                                                   */
/* ------------------------------------------------------------------ */
/* A thread. The first group of fields is the scheduler's (sched.c only);
   the second is the state of a user thread, used by proc.c and the system
   call layer (kernel/win32, user32_*.c, gdi32_*.c). */
struct Thread {
    u64   rsp;                      /* saved by ctx_switch while not running */
    u8   *kstack;
    u64   ktop;                     /* stack top for entries from ring 3 */
    int   state;
    int   prio, base;               /* level now (base, or PRIO_BOOST for one turn), level set (PRIO_*) */
    int   cpu, last_cpu;            /* CPU running it now (-1: none), CPU it ran on last */
    u64   affinity;                 /* bit i: may run on CPU i */
    Thread *qnext, *qprev;          /* in a ready list, a wait list, or the dead or free list */
    Thread *tnext, *tprev;          /* in the timeout list (blocked with a timeout) */
    u64   ready_since;              /* g_ticks when it was put on its ready list */
    void *chan;                     /* what a blocked thread waits for (never dereferenced) */
    u64   wake_tick;                /* timeout, 0 = none */
    int   woken;                    /* 1 = sched_wake, 0 = timeout or kick */
    struct Process *proc;
    u64  *as;
    u64  *wow64_as;                 /* non-NULL for 32-bit WoW64 user threads */
    void (*fn)(void *);
    void *arg;
    void *fpu;                      /* x87/SSE/AVX save area (fpu_*) */
    int   nlocks;                   /* KMutexes it holds */
    char  name[16];
    int   con;                      /* console of a kernel thread (console.c): a terminal's shell; 0 = the first */

    u32   tid;                      /* thread id, unique system-wide, never 0 (0: kernel thread) */
    int   slot;                     /* index in its process's thread table */
    u64   teb;                      /* user GS base (its TEB), 0 for kernel threads */
    u64   user_rsp;                 /* user RSP of the innermost system call */
    u64   user_rip;                 /* user RIP of the innermost system call */
    u64   fill_va, fill_len;        /* file-view range the system call needs read (mm.c: vm_fill_pending) */
    u8    sync_io_cancel;           /* CancelSynchronousIo requested on this thread */
    void *sync_io_chan;             /* wait channel while blocked in synchronous pipe I/O */
    u64   cb_ctx;                   /* innermost user_callback context */
    u32   cb_depth;
    u64   start_rip, start_rsp, start_arg;   /* where a new user thread enters ring 3 */
    u64   stack_size;               /* mapped user stack size in bytes (proc.c) */
    u64   cpu_ticks;                /* scheduler ticks this thread spent running on a CPU */

    u64   perf_blocked;             /* perf.c: TSC ticks it was blocked, counted while a measurement runs */
    u64   perf_out;                 /* ... and spent in callbacks to ring 3 */
    u64   perf_ready;               /* perf_now() when it was made runnable, 0 = it ran since */
    u32   perf_nr;                  /* innermost system call number + 1, 0 = none */

    u64   msg_gen;                  /* CAPGPU-7: per-thread WaitMessage queue generation */
    u64   msg_seen_gen;             /* last generation seen by GetMessage/PeekMessage */
    u64   last_hw_hwnd;             /* DISP-2/CAPGPU-4: last non-injected local hw input msg */
    u64   last_hw_wp;
    u64   last_hw_lp;
    u64   last_hw_us;
    u32   last_hw_msg;
    u32   in_hw_input;              /* >0 while DispatchMessage is inside a local hw input handler */

    u32   suspend_count;            /* SuspendThread/ResumeThread nesting count */
    u8    suspend_pending;          /* cross-CPU suspend requested */
    u8    alertable_wait;           /* 1 while blocked in an alertable Win32 wait */
    u8    apc_head;
    u8    apc_tail;
    u8    apc_count;
    struct { u64 fn; u64 arg; } apc_q[32];
};

/* perf.c -- the shell command "perf". The hooks are called only while g_perf_on is set. */
extern volatile int g_perf_on;
typedef struct PerfCall { u64 t0, blocked, out; u32 gen, prev; } PerfCall;
u64  perf_now(void);                            /* TSC as the boot CPU counts it */
void perf_lock_waited(u64 tsc);
void perf_locked(void);
void perf_unlock(void);
void perf_idle_enter(void);
void perf_idle_leave(void);
void perf_sys_enter(PerfCall *c, Thread *t, u64 nr);
void perf_sys_leave(PerfCall *c, Thread *t, u64 nr);
void perf_resumed(Thread *t, int switched);
void perf_switch(Thread *o);                    /* o gives up its CPU */
void perf_ran(Thread *t);
void perf_timer(u64 late);
void perf_tick_gap(u64 ticks);
void perf_kmutex(u64 tsc);
void perf_fault(u64 tsc);
void perf_irq(u32 vector);
void perf_flush(int whole);                     /* mm.c: mappings changed; whole = this CPU reloaded CR3 */
void perf_flush_ipi(u32 cpus);                  /* cpu.c: that many other CPUs were interrupted for it */
void perf_sample(u64 rip);                      /* a timer tick interrupted ring 3 at rip; called without the kernel lock */
void perf_disk(int what, u64 bytes, u64 tsc);   /* what: 0 read, 1 write, 2 flush */
void perf_cmd(const char *args);

#define g_thread (this_cpu()->thread)       /* running thread                    */
#define g_proc   (this_cpu()->proc)         /* its process, NULL for kernel threads */
#define g_proc_active (g_proc != NULL)

/* Priority levels: a runnable thread at a higher level always runs before
   one at a lower level. Win32 thread priorities of a normal-class process
   map to 1..15 (THREAD_PRIORITY_NORMAL = PRIO_NORMAL; sync32.c). */
#define PRIO_LEVELS 32
#define PRIO_NORMAL 8
#define PRIO_HIGH   16              /* the window manager: above every program thread */
#define PRIO_BOOST  15              /* one turn for a thread left runnable without a CPU for 1 s */

void    sched_init(void);           /* the caller becomes the boot CPU's idle thread */
Thread *sched_new_idle(int cpu);    /* idle thread of another CPU (smp.c), NULL if no memory */
/* New runnable thread. prio 0 runs at PRIO_NORMAL, prio 1 at PRIO_HIGH (the
   window manager, so input never waits for a busy program). */
Thread *thread_create(const char *name, void (*fn)(void *), void *arg,
                      struct Process *p, u64 *as, int prio);
/* The same; if suspended, it does not run until sched_resume(). */
Thread *thread_create_ex(const char *name, void (*fn)(void *), void *arg,
                         struct Process *p, u64 *as, int prio, int suspended);
int     sched_resume(Thread *t);    /* 1 if t was suspended (it is runnable now) */
int     sched_thread_suspend(Thread *t); /* increment suspend_count, park thread; returns previous count or -1 */
int     sched_thread_resume(Thread *t);  /* decrement suspend_count, wake at 0; returns previous count or -1 */
void    sched_check_suspend(void);  /* park g_thread if suspend_count > 0 (call before returning to ring 3) */
void    sched_wake_alertable(Thread *t); /* wake t if currently blocked in an alertable wait */
int     sched_count(struct Process *p);     /* living threads of p (all if NULL) */
/* Set t's priority level (PRIO_*); its CPU reschedules if it was lowered. */
void    sched_set_prio(Thread *t, int level);
int     sched_get_prio(Thread *t);  /* the level last set */
/* Let t run only on the CPUs whose bit is set in mask (bit i = CPU index i,
   at least one CPU that is online). It leaves a CPU outside the mask at
   once. sched_get_affinity: the mask last set (all bits after creation). */
void    sched_set_affinity(Thread *t, u64 mask);
u64     sched_get_affinity(Thread *t);
Thread *proc_thread_by_tid(u32 tid); /* living thread of current process with tid, or NULL (proc.c) */
NORETURN void thread_exit(void);
void    sched_yield(void);          /* let others run, stay runnable     */
int     sched_yield_other(void);    /* yield; returns 1 if another thread ran */
/* Sleep until sched_wake(chan) or until g_ticks has advanced by timeout
   (0 = no timeout); a tick is 1 ms (HZ), so the timeout ends between
   timeout - 1 and timeout ms after the call, at a timer tick: timeout 1 =
   until the next tick. Returns 1 if woken, 0 on timeout. If the thread's
   process has been killed meanwhile, this does not return: the process exits. */
int     sched_block(void *chan, u64 timeout);
void    sched_wake(void *chan);     /* wake every thread blocked on chan; IRQ-safe */
int     sched_wake_one(void *chan); /* wake the thread that has waited longest on chan; 1 if there was one */
/* Make t runnable if it is blocked or suspended; if it is running in ring 3
   on another CPU, interrupt it there (so a killed process dies promptly). */
void    sched_kick(Thread *t);
void    sched_tick(void);           /* timer IRQ: timeouts and time slices */
/* On the way back to ring 3 from an IRQ: switch threads if one is due. */
void    sched_preempt(void);
int     sched_is_idle(void);        /* the idle thread is running        */
u64     sched_next_timer(void);     /* earliest pending wake_tick, or 0  */
u64     sched_ktop(void);           /* kernel stack top for ring-3 entries of this thread */
void    sched_set_ktop(u64 top);
void    sched_orphan(void);         /* current thread leaves its process and address space */

/* Like sched_block, but returns even if the thread's process has been
   killed (the process then exits when the system call is over). For waits
   inside kernel code that must finish what it started: disk I/O, KMutex. */
int     sched_sleep(void *chan, u64 timeout);

/* A lock that may be held across sched_sleep()/sched_block(). Kernel code
   needs no lock for anything it does without blocking (see the machine
   model above); it needs one of these when a multi-step update of shared
   state blocks in the middle (the file system, a device's command queue).
   Zero-initialised = unlocked. Not recursive. Never take one in IRQ context.
   A CPU exception in kernel code that holds one is a kernel bug and panics
   (without one it only ends the process the kernel was working for). */
typedef struct KMutex {
    Thread *owner;
    u32     waiters;
} KMutex;
void    kmutex_lock(KMutex *m);
int     kmutex_lock_timeout(KMutex *m, u32 timeout_ms);
void    kmutex_unlock(KMutex *m);

/* ------------------------------------------------------------------ */
/* Devices: memory-mapped registers and interrupts (mm.c, cpu.c)        */
/* ------------------------------------------------------------------ */
/* Map size bytes of device memory at physical address phys (anywhere in
   the physical address space, e.g. a 64-bit PCI BAR) into the kernel,
   read/write: mmio_map() is uncacheable (UC), mmio_map_wc() is
   write-combining (PAT slot 1, falls back to UC if PAT is absent). Uses
   2 MB pages for aligned >= 2 MB runs. Returns the virtual address of phys
   (not page aligned if phys is not). NULL if out of memory. */
void   *mmio_map(u64 phys, u64 size);
void   *mmio_map_wc(u64 phys, u64 size);
void    mmio_unmap(void *va, u64 size);
int     mm_has_1g_pages(void);
int     mm_selftest(void);          /* shell command "mmtest": verify GPU MM primitives */
/* Reserve an interrupt vector and attach a handler to it. Returns the
   vector, or -1 if none is left. The handler runs in interrupt context:
   interrupts off, on the stack of whatever thread was running, with the
   kernel lock held. It must be short and must not block; it may call
   sched_wake(). The end-of-interrupt is sent by the caller of the handler. */
int     irq_alloc(void (*handler)(void *arg), void *arg);
/* For message-signalled interrupts (MSI / MSI-X) from a PCI device: the
   Message Address to program (delivers to the boot CPU). The Message Data
   is the vector returned by irq_alloc (edge triggered, fixed delivery). */
u32     irq_msi_addr(void);
void    irq_diag(void);
/* A PCI device without MSI: its INTx line, routed by the firmware to input
   irq of the 8259 PICs (PCI config register 0x3C), calls handler on the boot
   CPU, level-triggered. One handler per input; inputs 0-2, 8 and 12 (timer,
   keyboard, cascade, RTC, mouse) are refused. 1 = done, 0 = refused.
   irq_legacy_mask(irq) masks the input again and drops the handler. */
int     irq_legacy(u32 irq, void (*handler)(void *arg), void *arg);
void    irq_legacy_mask(u32 irq);
int     cpu_count(void);            /* CPUs running                      */
int     cpu_index(void);            /* the one executing this, 0 = boot CPU */

/* ------------------------------------------------------------------ */
/* win32_*.c -- the Win32 API surface                                   */
/* ------------------------------------------------------------------ */
/* Every API is implemented as u64 fn(u64 *a) where a[0..11] are the
   caller's first 12 integer/pointer arguments. */
typedef u64 (*SysFn)(u64 *a);
typedef struct SysEntry {
    const char *dll;                /* e.g. "kernel32.dll" (lower case) */
    const char *name;               /* exported name, case sensitive    */
    SysFn       fn;
    u8          is_stub;            /* 1: stub or placeholder logged by win32_log_stub() */
} SysEntry;
extern const SysEntry g_syscalls[];
extern const u32      g_nsyscalls;
void win32_dump_stubs(void);        /* shell command "stubs": print recorded stub calls */

/* Syscall numbers >= SYS_UNIMPL_BASE identify an unresolved import
   (index into the current process's unresolved-import table). */
#define SYS_UNIMPL_BASE 0x8000u
#define MAX_UNIMPL      1024

/* Called by the arch.asm SYSCALL stub on the thread's kernel stack with
   IF=0. The return value goes back to the caller in RAX. */
u64 syscall_dispatch(u64 nr, u64 *args);

/* ------------------------------------------------------------------ */
/* pe.c / proc.c -- PE loader and processes                             */
/* ------------------------------------------------------------------ */
/* Start a PE32+ program from the ramdisk; cmdline is the full command
   line. Returns once it is loaded (running) or NULL if it could not be
   loaded (a message has been printed). The caller owns the process: it
   must proc_wait() it or proc_detach() it. */
struct Process *proc_spawn(const char *filename, const char *cmdline);
u32  proc_wait(struct Process *p);                  /* block until it exits; returns the exit code */
void proc_detach(struct Process *p);                /* nobody will wait for it */
void proc_kill(struct Process *p, u32 code);        /* it exits at its next kernel entry */
NORETURN void proc_exit(u32 code);                  /* current process, from syscall/trap context */
void proc_check_kill(void);         /* exit now if the current process has been killed */
int  proc_is_loading(void);         /* 1 while g_proc is still in P_LOADING (single-threaded) */
/* Call fn(a0..a3) in ring 3 from inside a system call of the current
   process (window procedures, timer callbacks) and return its result. */
u64  user_call(u64 fn, u64 a0, u64 a1, u64 a2, u64 a3);
/* The terminal of console id closes: every process attached to the console
   is killed as by Ctrl+C (exit code 0xC000013A); with move != 0 they are
   attached to console 0 as well, before console id is freed. */
void proc_console_close(int id, int move);
/* Called by cpu.c for a CPU exception while g_proc_active (whether it hit
   in ring 3 or inside a syscall). Prints a diagnostic, kills the process. */
int  proc_try_deliver_fault(TrapFrame *tf, u64 cr2);
NORETURN void proc_on_fault(const TrapFrame *tf, u64 cr2);
/* Shell command "peinfo": print headers, sections, imports and exports. */
void pe_dump(const char *filename);
/* Subsystem field of a PE32+ file on the ramdisk (2 GUI, 3 console), 0 if
   it is not a loadable x64 EXE. */
int  pe_subsystem(const char *filename);

/* ------------------------------------------------------------------ */
/* wm.c / desktop.c / user32_*.c -- the desktop (details in gui.h)      */
/* ------------------------------------------------------------------ */
extern int g_gui;                   /* 1 once the desktop is running     */
void gui_init(void);                /* start the desktop if there is a framebuffer */
void wm_post_input(const InputEvent *e);    /* from the keyboard/mouse IRQs */
void gui_proc_exit(struct Process *p);      /* destroy its windows and GDI objects */
u64  wall_unix_us(void);            /* unified wall clock: microseconds since 1970-01-01 */
u32  rtc_seconds_today(void);       /* wall clock: seconds since local midnight */
void rtc_date(u32 *year, u32 *month, u32 *day, u32 *weekday);   /* weekday 0 = Sunday */

#include "win_struct.h"
