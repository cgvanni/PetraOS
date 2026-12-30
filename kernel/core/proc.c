/* proc.c -- processes and their threads: creation, ring-3 entry, callbacks
   into user code, exit, kill and faults. A process has its own address
   space and one or more threads; it is set up by its first thread itself
   (proc_main), so the loader and the API layer only ever work on the
   current process.

   Ending a process (ExitProcess, a fatal fault in any thread, proc_kill, or
   ExitThread of its last thread): the thread that gets there first marks it
   exiting, kicks every other thread (an IPI if one is in ring 3 on another
   CPU) and waits until they are gone; they die at their next kernel boundary
   (proc_check_kill: on the way back to ring 3, before and after sched_block,
   before a new thread first enters ring 3). A thread inside sched_sleep
   (disk I/O, KMutex) first finishes that kernel work. Then the last thread
   tears the process down and ends itself. */
#include "sync.h"
#include "file32.h"
#include "gpudev.h"
#include "net.h"
#include "gui.h"
#include "win_struct.h"

Process *g_procs[MAX_PROCS];
static u32 s_next_pid = 0x100; /* process and thread ids: one counter, never reused */
/* Per-process cached user stack size (bytes, 0 = unmapped) for thread slots
   1..MAX_PROC_THREADS-1. Slots 1..SLOT_CACHE_MAX keep their TEB and stack
   mapped across thread exit/recreate; higher slots unmap only what was mapped. */
#define SLOT_CACHE_MAX 16
static u64 s_slot_stack[MAX_PROCS][MAX_PROC_THREADS];

static int proc_index(const Process *p)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i] == p) {
            return i;
        }
    }
    return -1;
}

#define PROC_PAGES ((sizeof(Process) + PAGE_SIZE - 1) / PAGE_SIZE)

typedef char
    user_startup_fits_assert[(INFO_STARTUP_OFF + sizeof(UserStartup) <= INFO_PAGES * PAGE_SIZE &&
                              INFO_STARTUP_OFF + sizeof(UserStartup32) <= INFO_PAGES * PAGE_SIZE)
                                 ? 1
                                 : -1];

static void proc_free(Process *p)
{
    u32 pid = p->pid;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i] == p) {
            g_procs[i] = NULL;
            memset(s_slot_stack[i], 0, sizeof s_slot_stack[i]);
        }
    }
    sync_proc_detach(pid);
    install_on_proc_exit(pid);
    update_on_proc_exit(pid);
    limits_ended(p);
    perf_ended(p);
    pages_free(p, PROC_PAGES);
}

/* mov r10,rcx / mov eax,nr / syscall / ret, padded with int3. */
static void put_thunk(u64 va, u32 nr)
{
    static const u8 t[16] = {0x4C, 0x8B, 0xD1, 0xB8, 0,    0,    0,    0,
                             0x0F, 0x05, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
    u8 *p = (u8 *)va;
    memcpy(p, t, 16);
    memcpy(p + 4, &nr, 4);
}

/* mov eax,nr / int 80h / ret [stack_bytes], padded with int3 (32-bit compat thunk). */
static void put_thunk32(u64 va, u32 nr, u16 stack_bytes)
{
    u8 *p = (u8 *)va;
    memset(p, 0xCC, 16);
    p[0] = 0xB8;
    memcpy(p + 1, &nr, 4);
    p[5] = 0xCD;
    p[6] = 0x80;

    if (stack_bytes) {
        p[7] = 0xC2;
        memcpy(p + 8, &stack_bytes, 2);
    } else {
        p[7] = 0xC3;
    }
}

/* Hand-assembled 32-bit compatibility mode ring-3 startup code (see arch.asm for x64).
   Entered with ECX = UserStartup32*, ESP 16-aligned. Calls each DLL/TLS entry as
   __stdcall (base, 1, 0), then exe_entry(), then ExitProcess(eax). */
static const u8 k_user_stub32[] = {
    0x89, 0xCB,       /* mov ebx, ecx             */
    0x8D, 0x73, 0x10, /* lea esi, [ebx+10h]       */
    0x8B, 0x7B, 0x0C, /* mov edi, [ebx+0Ch]       */
    0xEB, 0x14,       /* jmp short us32_test      */
    /* us32_next: */
    0x8B, 0x06,       /* mov eax, [esi]           */
    0x85, 0xC0,       /* test eax, eax            */
    0x74, 0x0A,       /* jz short us32_skip       */
    0x6A, 0x00,       /* push 0                   */
    0x6A, 0x01,       /* push 1                   */
    0xFF, 0x76, 0x04, /* push dword ptr [esi+4]   */
    0xFF, 0xD0,       /* call eax                 */
    0x90,             /* nop                      */
    /* us32_skip: */
    0x83, 0xC6, 0x08, /* add esi, 8               */
    0x4F,             /* dec edi                  */
    /* us32_test: */
    0x85, 0xFF,       /* test edi, edi            */
    0x75, 0xE8,       /* jnz short us32_next      */
    0xFF, 0x13,       /* call dword ptr [ebx]     */
    0x50,             /* push eax                 */
    0xFF, 0x53, 0x04, /* call dword ptr [ebx+4]   */
    0x0F, 0x0B        /* ud2                      */
};

/* Hand-assembled 32-bit worker thread startup stub.
   Entered with ECX = lpParameter, [ESP+0] = entry, [ESP+4] = ExitThread, [ESP+8] = TATT_THUNK32.
   Saves ESP in callee-saved ESI so both __stdcall and __cdecl thread routines exit cleanly. */
static const u8 k_thread_stub32[] = {
    0x89, 0xE6,       /* mov esi, esp             */
    0x89, 0xCB,       /* mov ebx, ecx             */
    0x8B, 0x46, 0x08, /* mov eax, [esi+8]         */
    0x85, 0xC0,       /* test eax, eax            */
    0x74, 0x02,       /* jz short +2              */
    0xFF, 0xD0,       /* call eax                 */
    0x53,             /* push ebx                 */
    0xFF, 0x16,       /* call dword ptr [esi]     */
    0x89, 0xF4,       /* mov esp, esi             */
    0x50,             /* push eax                 */
    0xFF, 0x56, 0x04, /* call dword ptr [esi+4]   */
    0x0F, 0x0B        /* ud2                      */
};

static int map_thunks32(void)
{
    /* mov edx, eax / mov eax, SYS_CBRET / int 80h / ud2 */
    u8 cbret32[11] = {0x89, 0xC2, 0xB8, 0, 0, 0, 0, 0xCD, 0x80, 0x0F, 0x0B};
    u32 cbret_nr = SYS_CBRET;
    memcpy(cbret32 + 3, &cbret_nr, 4);
    u64 npages = THUNK_SPAN / PAGE_SIZE;

    if (SYS_THUNK(g_nsyscalls) > THUNK_UNIMPL) {
        return 0;
    }

    if (!vm_map(THUNK_BASE, npages, PTE_W | PTE_NX)) {
        return 0;
    }

    memcpy((void *)THUNK_BASE, k_user_stub32, sizeof k_user_stub32);
    memcpy((void *)CBRET_THUNK, cbret32, sizeof cbret32);
    put_thunk32(TATT_THUNK, SYS_THREAD_ATTACH, 0);
    memcpy((void *)THREAD_THUNK, k_thread_stub32, sizeof k_thread_stub32);
    for (u32 n = 0; n < g_nsyscalls; n++) {
        put_thunk32(SYS_THUNK(n), n, wow64_thunk_stack_bytes(n));
    }
    for (u32 k = 0; k < MAX_UNIMPL; k++) {
        put_thunk32(UNIMPL_THUNK(k), SYS_UNIMPL_BASE + k, 0);
    }
    return vm_protect(THUNK_BASE, npages, 0);
}

static int map_thunks(void)
{
    if (IS_WOW64) {
        return map_thunks32();
    }

    /* mov r10,rax / mov eax,SYS_CBRET / syscall / ud2: a window procedure
       "returns" here and its result becomes the system call's argument. */
    static const u8 cbret[12] = {0x49, 0x89, 0xC2, 0xB8, SYS_CBRET & 0xFF, SYS_CBRET >> 8, 0, 0,
                                 0x0F, 0x05, 0x0F, 0x0B};
    u64 stub = (u64)(user_stub_end - user_stub_start),
        tstub = (u64)(thread_stub_end - thread_stub_start);
    u64 npages = THUNK_SPAN / PAGE_SIZE;

    if (stub > CBRET_THUNK - THUNK_BASE || tstub > THUNK_SYS - THREAD_THUNK ||
        SYS_THUNK(g_nsyscalls) > THUNK_UNIMPL) {
        return 0;
    }

    if (!vm_map(THUNK_BASE, npages, PTE_W | PTE_NX)) {
        return 0;
    }

    memcpy((void *)THUNK_BASE, user_stub_start, stub);
    memcpy((void *)CBRET_THUNK, cbret, sizeof cbret);
    put_thunk(TATT_THUNK, SYS_THREAD_ATTACH);
    memcpy((void *)THREAD_THUNK, thread_stub_start, tstub);
    for (u32 n = 0; n < g_nsyscalls; n++) {
        u64 target_ptr = 0;

        if (!kstrcmp(g_syscalls[n].name, "GetTickCount64")) {
            target_ptr = INFO_K32_GTC64;
        } else if (!kstrcmp(g_syscalls[n].name, "WaitOnAddress")) {
            target_ptr = INFO_K32_WOA;
        } else if (!kstrcmp(g_syscalls[n].name, "WakeByAddressSingle")) {
            target_ptr = INFO_K32_WAKE1;
        } else if (!kstrcmp(g_syscalls[n].name, "WakeByAddressAll")) {
            target_ptr = INFO_K32_WAKEALL;
        }

        if (target_ptr) {
            /* mov rax, target_ptr / jmp qword ptr [rax], padded with int3 */
            u8 *p = (u8 *)SYS_THUNK(n);
            p[0] = 0x48;
            p[1] = 0xB8;
            memcpy(p + 2, &target_ptr, 8);
            p[10] = 0xFF;
            p[11] = 0x20;
            p[12] = p[13] = p[14] = p[15] = 0xCC;
        } else {
            put_thunk(SYS_THUNK(n), n);
        }
    }
    for (u32 k = 0; k < MAX_UNIMPL; k++) {
        put_thunk(UNIMPL_THUNK(k), SYS_UNIMPL_BASE + k);
    }
    return vm_protect(THUNK_BASE, npages, 0);
}

/* Build a sorted PE32 IMAGE_EXPORT_DIRECTORY at RVA 0x1000 inside a built-in
   WoW64 DLL slot [va, va + 0x10000) so manual PE export walkers (such as
   unicows.lib) resolve built-in *W/*A APIs directly to SYS_THUNK(n). */
static int map_builtin_header_wow64(u64 va, const char *dll, u32 *scratch, u32 max_idx)
{
    u32 cnt = 0;
    for (u32 n = 0; n < g_nsyscalls && cnt < max_idx; n++) {
        if (!kstricmp(g_syscalls[n].dll, dll) && g_syscalls[n].name[0] != '#') {
            scratch[cnt++] = n;
        }
    }
    /* Shell sort by unsigned ASCII name order (required for binary search). */
    for (u32 gap = cnt / 2; gap > 0; gap /= 2) {
        for (u32 i = gap; i < cnt; i++) {
            u32 tmp = scratch[i], j = i;
            while (j >= gap &&
                   kstrcmp(g_syscalls[scratch[j - gap]].name, g_syscalls[tmp].name) > 0) {
                scratch[j] = scratch[j - gap];
                j -= gap;
            }
            scratch[j] = tmp;
        }
    }
    /* Deduplicate identical export names if any exist in g_syscalls[]. */
    u32 uniq = 0;
    for (u32 i = 0; i < cnt; i++) {
        if (uniq > 0 && !kstrcmp(g_syscalls[scratch[i]].name, g_syscalls[scratch[uniq - 1]].name)) {
            continue;
        }

        scratch[uniq++] = scratch[i];
    }
    cnt = uniq;

    u32 fn_off = (u32)sizeof(WinImageExportDir);
    u32 nm_off = fn_off + 4u * cnt;
    u32 ord_off = nm_off + 4u * cnt;
    u32 str_off = (ord_off + 2u * cnt + 3u) & ~3u;
    u32 exp_sz = str_off + (u32)kstrlen(dll) + 1u;
    for (u32 i = 0; i < cnt; i++) {
        exp_sz += (u32)kstrlen(g_syscalls[scratch[i]].name) + 1u;
    }

    int has_exp = (cnt > 0 && PAGE_SIZE + (u64)exp_sz <= 0x10000ull);

    u64 npages = has_exp ? ((PAGE_SIZE + (u64)exp_sz + PAGE_SIZE - 1) / PAGE_SIZE) : 1ull;
    if (!vm_map(va, npages, PTE_W | PTE_NX)) {
        return 0;
    }

    u8 *h = (u8 *)va;
    h[0] = 'M';
    h[1] = 'Z';
    *(u32 *)(h + 0x3C) = 0x40;
    memcpy(h + 0x40, "PE\0\0", 4);
    FileHdr *fh = (FileHdr *)(h + 0x44);
    fh->Machine = IMAGE_FILE_MACHINE_I386;
    fh->NumberOfSections = 0;
    fh->SizeOfOptionalHeader = (u16)sizeof(OptHdr32);
    fh->Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_DLL | 0x0100;
    OptHdr32 *oh = (OptHdr32 *)(h + 0x58);
    oh->Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    oh->ImageBase = (u32)va;
    oh->SectionAlignment = (u32)PAGE_SIZE;
    oh->FileAlignment = 0x0200;
    oh->MajorOSVersion = 10;
    oh->MajorSubsystemVersion = 6;
    oh->SizeOfImage = (u32)(npages * PAGE_SIZE);
    oh->SizeOfHeaders = (u32)PAGE_SIZE;
    oh->Subsystem = IMAGE_SUBSYSTEM_WINDOWS_CUI;
    oh->NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;

    if (has_exp) {
        u32 base_rva = (u32)PAGE_SIZE;
        oh->Dir[DIR_EXPORT].rva = base_rva;
        oh->Dir[DIR_EXPORT].size = exp_sz;

        u8 *ed = h + base_rva;
        u32 *fns = (u32 *)(ed + fn_off);
        u32 *nms = (u32 *)(ed + nm_off);
        u16 *ord = (u16 *)(ed + ord_off);
        u32 cur = str_off;

        usize dlen = kstrlen(dll) + 1;
        memcpy(ed + cur, dll, dlen);
        *(u32 *)(ed + 0x0C) = base_rva + cur; /* Name */
        cur += (u32)dlen;

        *(u32 *)(ed + 0x10) = 1u;  /* Base */
        *(u32 *)(ed + 0x14) = cnt; /* NumberOfFunctions */
        *(u32 *)(ed + 0x18) = cnt; /* NumberOfNames */
        *(u32 *)(ed + 0x1C) = base_rva + fn_off;
        *(u32 *)(ed + 0x20) = base_rva + nm_off;
        *(u32 *)(ed + 0x24) = base_rva + ord_off;

        for (u32 i = 0; i < cnt; i++) {
            u32 sn = scratch[i];
            const char *nm = g_syscalls[sn].name;
            usize nlen = kstrlen(nm) + 1;
            fns[i] = (u32)(SYS_THUNK(sn) - va);
            nms[i] = base_rva + cur;
            ord[i] = (u16)i;
            memcpy(ed + cur, nm, nlen);
            cur += (u32)nlen;
        }
    }

    return vm_protect(va, npages, PTE_NX);
}

/* Map read-only PE32/PE32+ headers at MODH_BASE + i*0x10000 for each built-in
   DLL group so PE header and export directory walkers (RtlImageNtHeader,
   unicows.lib, etc.) on built-in HMODULEs succeed without faulting. */
static int map_builtin_headers(void)
{
    if (!g_nsyscalls) {
        return 1;
    }

    if (IS_WOW64) {
        u32 *scratch = (u32 *)page_alloc();
        if (!scratch) {
            return 0;
        }

        u32 max_idx = (u32)(PAGE_SIZE / sizeof(u32));
        u32 g = 0;
        int ok = 1;
        for (u32 n = 0; n < g_nsyscalls; n++) {
            if (n == 0 || kstrcmp(g_syscalls[n].dll, g_syscalls[n - 1].dll)) {
                u64 va = MODH_BASE + (u64)g * 0x10000ull;
                if (!map_builtin_header_wow64(va, g_syscalls[n].dll, scratch, max_idx)) {
                    ok = 0;
                    break;
                }

                g++;
            }
        }
        page_free(scratch);
        return ok;
    }

    u32 ng = 1;
    for (u32 n = 1; n < g_nsyscalls; n++) {
        if (kstrcmp(g_syscalls[n].dll, g_syscalls[n - 1].dll)) {
            ng++;
        }
    }
    for (u32 i = 0; i < ng; i++) {
        u64 va = MODH_BASE + (u64)i * 0x10000ull;
        if (!vm_map(va, 1, PTE_W | PTE_NX)) {
            return 0;
        }

        u8 *h = (u8 *)va;
        h[0] = 'M';
        h[1] = 'Z';
        *(u32 *)(h + 0x3C) = 0x40;
        memcpy(h + 0x40, "PE\0\0", 4);
        FileHdr *fh = (FileHdr *)(h + 0x44);
        fh->Machine = IMAGE_FILE_MACHINE_AMD64;
        fh->NumberOfSections = 0;
        fh->SizeOfOptionalHeader = (u16)sizeof(OptHdr64);
        fh->Characteristics =
            IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_DLL | IMAGE_FILE_LARGE_ADDRESS_AWARE;
        OptHdr64 *oh = (OptHdr64 *)(h + 0x58);
        oh->Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        oh->ImageBase = va;
        oh->SectionAlignment = (u32)PAGE_SIZE;
        oh->FileAlignment = 0x0200;
        oh->MajorOSVersion = 10;
        oh->MajorSubsystemVersion = 6;
        oh->SizeOfImage = 0x10000;
        oh->SizeOfHeaders = (u32)PAGE_SIZE;
        oh->Subsystem = IMAGE_SUBSYSTEM_WINDOWS_CUI;
        oh->NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;

        if (!vm_protect(va, 1, PTE_NX)) {
            return 0;
        }
    }
    return 1;
}

static void push_tls_cbs(UserStartup *us, const Module *m)
{
    if (!m || !m->tls_cb_va) {
        return;
    }

    for (u32 k = 0; k < 64 && us->ndlls < MAX_STARTUP_DLLS; k++) {
        u64 slot_va = m->tls_cb_va + 8ull * k;
        if (!vm_user_ok(slot_va, 8, 0)) {
            break;
        }

        u64 cb = *(const u64 *)slot_va;
        if (!cb) {
            break;
        }

        us->dll[us->ndlls].entry = cb;
        us->dll[us->ndlls].base = m->base;
        us->ndlls++;
    }
}

static void push_tls_cbs32(UserStartup32 *us, const Module *m)
{
    if (!m || !m->tls_cb_va) {
        return;
    }

    for (u32 k = 0; k < 64 && us->ndlls < MAX_STARTUP_DLLS; k++) {
        u64 slot_va = m->tls_cb_va + 4ull * k;
        if (!vm_user_ok(slot_va, 4, 0)) {
            break;
        }

        u32 cb = *(const u32 *)slot_va;
        if (!cb) {
            break;
        }

        us->dll[us->ndlls].entry = cb;
        us->dll[us->ndlls].base = (u32)m->base;
        us->ndlls++;
    }
}

/* Allocate and populate per-thread static PE TLS data (DIR_TLS) in THREAD_TLS(slot)
   and set TEB ThreadLocalStoragePointer (0x58 on x64, 0x2C on WoW64). 1 = ok, 0 = OOM. */
static int tls_init_thread(u64 teb, int slot)
{
    if (!g_proc->ntls) {
        return 1;
    }

    int w32 = IS_WOW64;
    u64 hdr_sz = (MAX_MODULES * (w32 ? 4ull : 8ull) + 15ull) & ~15ull;
    u64 off = hdr_sz;
    for (u32 i = 0; i < g_nmods; i++) {
        const Module *m = &g_mods[i];
        if (m->tls_slot == ~0u) {
            continue;
        }

        u64 sz = (m->tls_end - m->tls_start) + m->tls_zero;
        off += (sz + 15ull) & ~15ull;
    }

    if (off > TLS_STRIDE) {
        return 0;
    }

    u64 npages = (off + PAGE_SIZE - 1) / PAGE_SIZE;

    u64 base = THREAD_TLS(slot);
    if (!vm_map(base, npages, PTE_W | PTE_NX)) {
        return 0;
    }

    u64 cur = hdr_sz;
    for (u32 i = 0; i < g_nmods; i++) {
        const Module *m = &g_mods[i];
        if (m->tls_slot == ~0u || m->tls_slot >= MAX_MODULES) {
            continue;
        }

        u64 raw = m->tls_end - m->tls_start, sz = raw + m->tls_zero;

        if (w32) {
            ((u32 *)base)[m->tls_slot] = (u32)(base + cur);
        } else {
            ((u64 *)base)[m->tls_slot] = base + cur;
        }

        if (raw && vm_user_ok(m->tls_start, raw, 0)) {
            memcpy((void *)(base + cur), (const void *)m->tls_start, raw);
        }

        cur += (sz + 15ull) & ~15ull;
    }

    if (w32) {
        *(u32 *)(teb + 0x2C) = (u32)base;
    } else {
        *(u64 *)(teb + 0x58) = base;
    }

    g_proc->tls_next[slot] = cur;
    return 1;
}

/* Populate static PE TLS (DIR_TLS) for a DLL loaded at runtime via LoadLibrary
   across every living thread of g_proc. */
void proc_tls_add_module(const Module *m)
{
    if (!m || m->tls_slot == ~0u || m->tls_slot >= MAX_MODULES) {
        return;
    }

    int w32 = IS_WOW64;
    u64 hdr_sz = (MAX_MODULES * (w32 ? 4ull : 8ull) + 15ull) & ~15ull;
    u64 raw = m->tls_end - m->tls_start;

    u64 sz = (raw + m->tls_zero + 15ull) & ~15ull;
    if (!sz) {
        sz = 16ull;
    }

    int max_thr = w32 ? WOW64_MAX_THREADS : MAX_PROC_THREADS;
    for (int s = 0; s < max_thr; s++) {
        Thread *th = g_proc->threads[s];
        if (!th || !th->teb) {
            continue;
        }

        u64 base = THREAD_TLS(s);
        u64 cur = g_proc->tls_next[s];
        int new_blk = 0;

        if (!cur) {
            if (!vm_map(base, 1, PTE_W | PTE_NX)) {
                continue;
            }

            cur = hdr_sz;
            new_blk = 1;
        }

        u64 old_end_pg = (cur + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

        u64 new_cur = cur + sz;
        if (new_cur > TLS_STRIDE) {
            continue;
        }

        u64 new_end_pg = (new_cur + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        if (new_end_pg > old_end_pg) {
            if (!vm_map(base + old_end_pg, (new_end_pg - old_end_pg) / PAGE_SIZE, PTE_W | PTE_NX)) {
                continue;
            }
        }

        if (raw && vm_user_ok(m->tls_start, raw, 0)) {
            memcpy((void *)(base + cur), (const void *)m->tls_start, raw);
        }

        if (w32) {
            ((u32 *)base)[m->tls_slot] = (u32)(base + cur);
        } else {
            ((u64 *)base)[m->tls_slot] = base + cur;
        }

        g_proc->tls_next[s] = new_cur;

        if (new_blk) {
            _ReadWriteBarrier();

            if (w32) {
                *(u32 *)(th->teb + 0x2C) = (u32)base;
            } else {
                *(u64 *)(th->teb + 0x58) = base;
            }
        }
    }

    if (m->tls_cb_va) {
        for (u32 k = 0; k < 64; k++) {
            u64 p = m->tls_cb_va + (w32 ? 4ull : 8ull) * k;
            if (!vm_user_ok(p, w32 ? 4 : 8, 0)) {
                break;
            }

            u64 cb = w32 ? (u64) * (const u32 *)p : *(const u64 *)p;
            if (!cb) {
                break;
            }

            if (w32) {
                cb += WOW64_BASE;
            }

            user_call(cb, w32 ? (u32)m->base : m->base, DLL_PROCESS_ATTACH, 0, 0);
        }
    }
}

static void run_tls_callbacks(u32 reason)
{
    int w32 = IS_WOW64;
    for (u32 i = 0; i < g_nmods; i++) {
        const Module *m = &g_mods[i];
        if (!m->tls_cb_va) {
            continue;
        }

        for (u32 k = 0; k < 64; k++) {
            u64 p = m->tls_cb_va + (w32 ? 4ull : 8ull) * k;
            if (!vm_user_ok(p, w32 ? 4 : 8, 0)) {
                break;
            }

            u64 cb = w32 ? (u64) * (const u32 *)p : *(const u64 *)p;
            if (!cb) {
                break;
            }

            if (w32) {
                cb += WOW64_BASE;
            }

            user_call(cb, w32 ? (u32)m->base : m->base, reason, 0, 0);
        }
    }
}

void proc_tls_attach(void) { run_tls_callbacks(DLL_THREAD_ATTACH); }
void proc_tls_detach(void) { run_tls_callbacks(DLL_THREAD_DETACH); }

/* The fields of a TEB that the kernel fills in. */
static void teb_init(u64 teb, u64 stack_top, u64 stack_size, u32 pid, u32 tid)
{
    u8 *t = (u8 *)teb;

    if (IS_WOW64) {
        *(u32 *)(t + 0x00) = 0xFFFFFFFFu;                   /* ExceptionList (SEH end) */
        *(u32 *)(t + 0x04) = (u32)stack_top;                /* StackBase               */
        *(u32 *)(t + 0x08) = (u32)(stack_top - stack_size); /* StackLimit              */
        *(u32 *)(t + 0x18) = (u32)teb;                      /* Self                    */
        *(u32 *)(t + 0x20) = pid;                           /* ClientId.UniqueProcess  */
        *(u32 *)(t + 0x24) = tid;                           /* ClientId.UniqueThread   */
        *(u32 *)(t + 0x30) = (u32)INFO_PEB;                 /* PEB32                   */
        *(u32 *)(t + TEB32_FLS_DATA) = (u32)(teb + TEB32_FLS_SLOTS);
        return;
    }

    *(u64 *)(t + 0x08) = stack_top;              /* StackBase              */
    *(u64 *)(t + 0x10) = stack_top - stack_size; /* StackLimit             */
    *(u64 *)(t + 0x30) = teb;                    /* Self                   */
    *(u64 *)(t + 0x40) = pid;                    /* ClientId.UniqueProcess */
    *(u64 *)(t + 0x48) = tid;                    /* ClientId.UniqueThread  */
    *(u64 *)(t + 0x60) = INFO_PEB;
    *(u64 *)(t + TEB_FLS_DATA) = teb + TEB_FLS_SLOTS; /* FlsData                */
}

void proc_set_env_cwd(Process *p, const char *cwd, const char *env_block, usize env_len)
{
    if (!p) {
        return;
    }

    if (cwd && cwd[0]) {
        file32_copy_cwd(g_proc, p, cwd);
    }

    if (env_block && env_len && p->w.env) {
        usize n = env_len;
        if (n > PAGE_SIZE - 2) {
            n = PAGE_SIZE - 2;
        }

        memset(p->w.env, 0, PAGE_SIZE);
        memcpy(p->w.env, env_block, n);
        p->w.env[n] = 0;
        p->w.env[n + 1] = 0;
    }
}

typedef struct ProcLaunch {
    Process *p;
    const ProcSpawnOpts *opts;
} ProcLaunch;

int proc_is_privileged_exe(const char *name)
{
    if (!name || !*name) {
        return 0;
    }

    return
#ifdef PETRA_TEST_BUILD
        !kstricmp(name, "gpu3dprobe.exe") || !kstricmp(name, "ggufbench.exe") ||
#endif
        !kstricmp(name, "settings.exe") || !kstricmp(name, "recorder.exe") ||
        !kstricmp(name, "chat.exe") || !kstricmp(name, "ai.exe") ||
        !kstricmp(name, "installer.exe");
}

/* Build the process image in the current (new, empty) address space.
   Returns NULL, or a reason ("" if one has already been printed). */
static const char *proc_setup(Process *p, const ProcSpawnOpts *opts)
{
    const char *exe_path = p->path[0] ? p->path : p->name;
    /* Peek the main EXE header first so 32-bit PE32 images set up WoW64 layout
       and shadow PML4 before mapping thunks/info pages or loading DLLs. */
    img_begin();
    int is32 = pe_is_pe32(exe_path);
    img_end();

    if (is32) {
        p->is_wow64 = 1;

        p->wow64_as = as_create_wow64(p->as);
        if (!p->wow64_as) {
            return "out of memory for WoW64 address space";
        }

        g_thread->wow64_as = p->wow64_as;
        g_thread->teb = INFO_TEB;
        cpu_set_user_gs(g_thread->teb);
        cpu_set_wow64((u64)p->wow64_as, (u64)p->as, (u32)g_thread->teb);
    }

    pe_reset();
    win32_reset();

    if (opts && opts->parent) {
        file32_copy_cwd(opts->parent, p, opts->cwd);

        if (opts->env && opts->env_len) {
            proc_set_env_cwd(p, NULL, opts->env, opts->env_len);
        } else if (opts->parent->w.env && p->w.env) {
            memcpy(p->w.env, opts->parent->w.env, PAGE_SIZE);
        }
    } else if (opts && opts->cwd && opts->cwd[0]) {
        proc_set_env_cwd(p, opts->cwd, NULL, 0);
    }

    if (!map_thunks() || !map_builtin_headers() || !vm_map(INFO_BASE, INFO_PAGES, PTE_W | PTE_NX) ||
        !win32_map_time_page() || !wm_map_input_page()) {
        return "out of memory";
    }

    if (!p->is_wow64) {
        *(u64 *)INFO_K32_GTC64 = builtin_fn(-1, "_PetraTick64");
        *(u64 *)INFO_K32_WOA = builtin_fn(-1, "_PetraKernelWaitOnAddress");
        *(u64 *)INFO_K32_WAKE1 = builtin_fn(-1, "_PetraKernelWakeByAddressSingle");
        *(u64 *)INFO_K32_WAKEALL = builtin_fn(-1, "_PetraKernelWakeByAddressAll");
    }

    img_begin(); /* one loader at a time; lets fs_find read the disk */
    const BootFile *exe_bf = fs_find(exe_path);
    int from_ramdisk = vfs_is_ramdisk_img(exe_bf);

    Module *exe = pe_load(exe_path, 1);
    if (exe && from_ramdisk) {
        from_ramdisk = vfs_is_ramdisk_img(fs_find(exe_path));
    }

    p->gui = exe && pe_subsystem(exe_path) == IMAGE_SUBSYSTEM_WINDOWS_GUI;
    if (p->gui) {
        p->con = 0; /* Windows gives a GUI program no console */
    }

    img_end();

    if (!exe) {
        return "";
    }

    if (!p->is_wow64 && from_ramdisk && !p->tainted_code) {
        p->trusted_ramdisk = 1;
        u8 caps = 0;
#ifdef PETRA_TEST_BUILD
        if (!kstricmp(exe->name, "gpu3dprobe.exe") || !kstricmp(exe->name, "ggufbench.exe")) {
            caps |= TRUST_CAP_VMID0;
        }
#endif
        if (!kstricmp(exe->name, "settings.exe")) {
            caps |= TRUST_CAP_DISPLAY;
        }

        if (!kstricmp(exe->name, "recorder.exe")) {
            caps |= TRUST_CAP_RECORDER;
        }

        if (!kstricmp(exe->name, "chat.exe")) {
            caps |= TRUST_CAP_AGENT;
        }

        if (!kstricmp(exe->name, "ai.exe")) {
            caps |= TRUST_CAP_AICFG;
        }

        if (g_installer_mode && !kstricmp(exe->name, "installer.exe")) {
            caps |= TRUST_CAP_INSTALLER;
        }

        if (!g_installer_mode && !kstricmp(exe->name, "updater.exe")) {
            caps |= TRUST_CAP_UPDATER;
        }

        p->trust_caps = caps;
    } else {
        p->trusted_ramdisk = 0;
        p->trust_caps = 0;
    }

    u64 ssz = exe->stack_reserve;
    u64 smax = p->is_wow64 ? WOW64_MAIN_STACK_MAX : STACK_MAX;

    if (ssz < STACK_MIN) {
        ssz = STACK_MIN;
    }

    if (ssz > smax) {
        ssz = smax;
    }

    ssz = (ssz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (!vm_map(STACK_TOP - ssz, ssz / PAGE_SIZE, PTE_W | PTE_NX)) {
        return "out of memory for the stack";
    }

    /* Startup block: static PE TLS callbacks first (DLLs in dependency order,
       then the EXE), then DLL entry points in dependency order, then the EXE. */
    if (p->is_wow64) {
        UserStartup32 *us = (UserStartup32 *)INFO_STARTUP;
        us->exe_entry = (u32)exe->entry;
        us->exit_thunk = (u32)builtin_fn(-1, "ExitProcess");
        us->image_base = (u32)exe->base;
        us->ndlls = 0;
        for (u32 i = 0; i < g_ninit; i++) {
            g_mods[g_init_order[i]].inited = 1;
            push_tls_cbs32(us, &g_mods[g_init_order[i]]);
        }
        push_tls_cbs32(us, exe);
        for (u32 i = 0; i < g_ninit && us->ndlls < MAX_STARTUP_DLLS; i++) {
            const Module *m = &g_mods[g_init_order[i]];
            if (!m->entry) {
                continue;
            }

            us->dll[us->ndlls].entry = (u32)m->entry;
            us->dll[us->ndlls].base = (u32)m->base;
            us->ndlls++;
        }
    } else {
        UserStartup *us = (UserStartup *)INFO_STARTUP;
        us->exe_entry = exe->entry;
        us->exit_thunk = builtin_fn(-1, "ExitProcess");
        us->image_base = exe->base;
        us->ndlls = 0;
        for (u32 i = 0; i < g_ninit; i++) {
            g_mods[g_init_order[i]].inited = 1;
            push_tls_cbs(us, &g_mods[g_init_order[i]]);
        }
        push_tls_cbs(us, exe);
        for (u32 i = 0; i < g_ninit && us->ndlls < MAX_STARTUP_DLLS; i++) {
            const Module *m = &g_mods[g_init_order[i]];
            if (!m->entry) {
                continue;
            }

            us->dll[us->ndlls].entry = m->entry;
            us->dll[us->ndlls].base = m->base;
            us->ndlls++;
        }
    }

    char *cmda = (char *)INFO_CMDA;
    u16 *cmdw = (u16 *)INFO_CMDW;
    usize n = kstrlcpy(cmda, p->cmdline, CMDLINE_MAX);
    for (usize i = 0; i <= n; i++) {
        cmdw[i] = (u8)cmda[i]; /* Latin-1, incl. NUL */
    }
    ksnprintf((char *)INFO_MODNAME, 256, "C:\\%s", exe->name);

    u16 *imgw = (u16 *)INFO_IMAGEPATHW;
    const char *imgsrc = exe->path[0] ? exe->path : (const char *)INFO_MODNAME;

    usize imgn = kstrlen(imgsrc);
    if (imgn >= VFS_PATH) {
        imgn = VFS_PATH - 1;
    }

    for (usize i = 0; i < imgn; i++) {
        imgw[i] = (u8)imgsrc[i];
    }
    imgw[imgn] = 0;

    u8 *peb = (u8 *)INFO_PEB;
    u8 *pp = (u8 *)INFO_PEB_PP;
    teb_init(INFO_TEB, STACK_TOP, ssz, p->pid, g_thread->tid);

    if (!tls_init_thread(INFO_TEB, 0)) {
        return "out of memory for TLS";
    }

    if (p->is_wow64) {
        *(u32 *)(peb + 0x08) = (u32)exe->base;          /* ImageBaseAddress       */
        *(u32 *)(peb + 0x10) = (u32)INFO_PEB_PP;        /* ProcessParameters      */
        *(u32 *)(peb + 0x18) = (u32)HEAP_BASE;          /* ProcessHeap            */
        *(u32 *)(peb + 0x64) = (u32)cpu_count();        /* NumberOfProcessors     */
        *(u32 *)(peb + 0xA0) = (u32)(INFO_PEB + 0x180); /* LoaderLock             */
        *(i32 *)(peb + 0x184) = -1;                     /* LoaderLock.LockCount   */
        *(u32 *)(peb + 0xA4) = 10;                      /* OSMajorVersion         */
        *(u32 *)(peb + 0xA8) = 0;                       /* OSMinorVersion         */
        *(u16 *)(peb + 0xAC) = 19045;                   /* OSBuildNumber          */
        *(u32 *)(peb + 0xB0) = VER_PLATFORM_WIN32_NT;   /* OSPlatformId           */

        *(u32 *)(pp + 0x00) = 0x400;                 /* MaximumLength          */
        *(u32 *)(pp + 0x04) = 0x400;                 /* Length                 */
        *(u32 *)(pp + 0x08) = 1;                     /* Flags (NORMALIZED)     */
        *(u16 *)(pp + 0x38) = (u16)(imgn * 2);       /* ImagePathName.Length   */
        *(u16 *)(pp + 0x3A) = (u16)((imgn + 1) * 2); /* ImagePathName.MaxLen   */
        *(u32 *)(pp + 0x3C) = (u32)INFO_IMAGEPATHW;  /* ImagePathName.Buffer   */
        *(u16 *)(pp + 0x40) = (u16)(n * 2);          /* CommandLine.Length     */
        *(u16 *)(pp + 0x42) = (u16)((n + 1) * 2);    /* CommandLine.MaxLen     */
        *(u32 *)(pp + 0x44) = (u32)INFO_CMDW;        /* CommandLine.Buffer     */
    } else {
        *(u64 *)(peb + 0x10) = exe->base;              /* ImageBaseAddress       */
        *(u64 *)(peb + 0x20) = INFO_PEB_PP;            /* ProcessParameters      */
        *(u64 *)(peb + 0x30) = HEAP_BASE;              /* ProcessHeap            */
        *(u32 *)(peb + 0xB8) = (u32)cpu_count();       /* NumberOfProcessors     */
        *(i32 *)(peb + 0x188) = -1;                    /* LoaderLock.LockCount   */
        *(u64 *)(peb + 0x110) = INFO_PEB + 0x180;      /* LoaderLock             */
        *(u32 *)(peb + 0x118) = 10;                    /* OSMajorVersion         */
        *(u32 *)(peb + 0x11C) = 0;                     /* OSMinorVersion         */
        *(u16 *)(peb + 0x120) = 19045;                 /* OSBuildNumber          */
        *(u32 *)(peb + 0x124) = VER_PLATFORM_WIN32_NT; /* OSPlatformId           */

        *(u32 *)(pp + 0x00) = 0x400;                 /* MaximumLength          */
        *(u32 *)(pp + 0x04) = 0x400;                 /* Length                 */
        *(u32 *)(pp + 0x08) = 1;                     /* Flags (NORMALIZED)     */
        *(u16 *)(pp + 0x60) = (u16)(imgn * 2);       /* ImagePathName.Length   */
        *(u16 *)(pp + 0x62) = (u16)((imgn + 1) * 2); /* ImagePathName.MaxLen   */
        *(u64 *)(pp + 0x68) = INFO_IMAGEPATHW;       /* ImagePathName.Buffer   */
        *(u16 *)(pp + 0x70) = (u16)(n * 2);          /* CommandLine.Length     */
        *(u16 *)(pp + 0x72) = (u16)((n + 1) * 2);    /* CommandLine.MaxLen     */
        *(u64 *)(pp + 0x78) = INFO_CMDW;             /* CommandLine.Buffer     */
    }

    {
        static const char lcid[] = "00000409", lname[] = "en-US";
        for (usize i = 0; i < sizeof lcid; i++) {
            ((u16 *)INFO_LOCALE_LCID)[i] = (u8)lcid[i];
        }
        for (usize i = 0; i < sizeof lname; i++) {
            ((u16 *)INFO_LOCALE_NAME)[i] = (u8)lname[i];
        }
    }
    return NULL;
}

/* Body of a process's first thread: load, report to the spawner, enter ring 3. */
static void proc_main(void *arg)
{
    ProcLaunch *l = arg;
    Process *p = l->p;
    const ProcSpawnOpts *opts = l->opts;

    const char *err = proc_setup(p, opts);
    if (err) {
        if (*err) {
            kprintf("*** cannot run %s: %s\n", p->name, err);
        }

        file32_proc_exit(p);
        win32_proc_exit(p);
        sync_proc_exit(p);
        tx_proc_exit(p);
        u64 *as = p->as, *was = p->wow64_as;
        p->as = NULL;
        p->wow64_as = NULL;
        p->threads[0] = NULL;
        p->nthreads = 0;
        sched_orphan();
        as_destroy_wow64(was);
        as_destroy(as);
        p->state = P_FAILED;
        sched_wake(p);
        thread_exit();
    }

    if (opts && opts->parent && (opts->n_inherit || opts->inherit_all)) {
        file32_inherit_handles(opts->parent, p, opts->inherit_all, opts->inherit_handles,
                               opts->n_inherit);
    }

    if (opts && opts->parent && opts->use_std) {
        file32_inherit_std(opts->parent, p, opts->h_in, opts->h_out, opts->h_err);
    }

    /* CON-1: GUI subsystem children are not attached to a parent's ConPTY unless
       explicitly attached via PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE. */
    if (p->gui && !(opts && opts->pcon_id)) {
        p->w.pcon_id = 0;
        p->w.pcon_gen = 0;
    }

    p->state = P_RUNNING;
    sched_wake(p);
    proc_check_kill(); /* killed while loading */
    sched_check_suspend();
    proc_check_kill();

    if (p->is_wow64) {
        user_enter32((u32)THUNK_BASE, (u32)(STACK_TOP - 0x40), (u32)INFO_STARTUP);
    }

    /* RSP % 16 == 8 as after a call, with headroom for the stub's [rsp+68h]. */
    user_enter(THUNK_BASE, STACK_TOP - 0xF8, INFO_STARTUP);
}

int proc_is_loading(void) { return g_proc && g_proc->state == P_LOADING; }

Process *proc_spawn_ex(const char *filename, const char *cmdline, const ProcSpawnOpts *opts)
{
    char path[VFS_PATH];
    int slot = -1;

    if (!vfs_find_program(filename, path)) {
        kprintf("*** cannot run %s: file not found\n", filename);
        return NULL;
    }

    filename = path;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (!g_procs[i]) {
            slot = i;
            break;
        }
    }

    Process *p = slot < 0 ? NULL : pages_alloc(PROC_PAGES, 1);
    if (!p || (p->as = as_create()) == NULL) {
        kprintf("*** cannot run %s: %s\n", filename,
                slot < 0 ? "too many processes" : "out of memory");

        if (p) {
            pages_free(p, PROC_PAGES);
        }

        return NULL;
    }

    /* filename is a full path (vfs_find_program); messages use the bare name. */
    const char *base = filename;
    for (const char *c = filename; *c; c++) {
        if (*c == '\\') {
            base = c + 1;
        }
    }
    kstrlcpy(p->path, filename, sizeof p->path);
    kstrlcpy(p->name, base, sizeof p->name);
    kstrlcpy(p->cmdline, cmdline, sizeof p->cmdline);
    p->pid = s_next_pid += 4;
    p->parent_pid = (opts && opts->parent) ? opts->parent->pid : 0u;

    if (opts && (opts->create_flags & CREATE_NEW_PROCESS_GROUP)) {
        p->pgroup_id = p->pid;
    } else if (opts && opts->parent && opts->parent->pgroup_id) {
        p->pgroup_id = opts->parent->pgroup_id;
    } else {
        p->pgroup_id = p->pid;
    }

    /* CON-1 & CON-8: assign pcon_id/pcon_gen BEFORE entering P_LOADING so
       ClosePseudoConsole cannot miss loading children; skip inheritance for
       DETACHED_PROCESS (0x8) / CREATE_NEW_CONSOLE (0x10) / CREATE_NO_WINDOW (0x08000000). */
    if (opts && opts->pcon_id) {
        p->w.pcon_id = opts->pcon_id;
        p->w.pcon_gen = opts->pcon_gen;
    } else if (opts && opts->parent && opts->parent->w.pcon_id &&
               !(opts->create_flags & (DETACHED_PROCESS | CREATE_NEW_CONSOLE | 0x08000000u))) {
        p->w.pcon_id = opts->parent->w.pcon_id;
        p->w.pcon_gen = opts->parent->w.pcon_gen;
    }

    p->con = (u32)con_current_id();

    if (opts && opts->parent && opts->parent->net_blocked) {
        p->net_blocked = 1;
        kstrlcpy(p->privacy_reason, opts->parent->privacy_reason, sizeof p->privacy_reason);
    }

    if (opts && opts->tx_id) {
        p->tx_id = opts->tx_id;
    } else if (opts && opts->parent && opts->parent->tx_id) {
        p->tx_id = opts->parent->tx_id;
    }

    if (p->tx_id) {
        tx_proc_attach(p);
    }

    p->state = P_LOADING;
    g_procs[slot] = p;
    sync_proc_attach(p);
    /* The new thread cannot run before this one blocks (BKL): the fields
       below and stack-local launch struct stay valid until p leaves P_LOADING. */
    ProcLaunch launch = {p, opts};

    Thread *t = thread_create(p->name, proc_main, &launch, p, p->as, 0);
    if (!t) {
        kprintf("*** cannot run %s: too many threads\n", p->name);
        tx_proc_exit(p);
        u64 *as = p->as;
        p->as = NULL;
        as_destroy(as);
        proc_free(p);
        return NULL;
    }

    t->tid = s_next_pid += 4;
    t->slot = 0;
    t->teb = X64_INFO_BASE + INFO_TEB_OFF; /* updated in proc_setup if WoW64 */
    p->threads[0] = t;
    p->nthreads = 1;
    while (p->state == P_LOADING) {
        sched_sleep(p, 0);
    }

    if (p->state == P_FAILED) {
        proc_free(p);
        proc_check_kill();
        return NULL;
    }

    if (input_hung_up((int)p->con)) {
        proc_kill(p, STATUS_CONTROL_C_EXIT); /* its terminal closed meanwhile */
    }

    if (g_proc && (g_proc->killed || g_proc->exiting)) {
        proc_detach(p);
        proc_check_kill();
    }

    return p;
}

Process *proc_spawn(const char *filename, const char *cmdline)
{
    return proc_spawn_ex(filename, cmdline, NULL);
}

u32 proc_wait(Process *p)
{
    while (p->state != P_EXITED) {
        sched_block(p, 0);
    }
    u32 code = p->exit_code;
    proc_free(p);
    return code;
}

void proc_detach(Process *p)
{
    if (p->state == P_EXITED) {
        proc_free(p);
    } else {
        p->detached = 1;
    }
}

void proc_console_close(int id, int move)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        Process *p = g_procs[i];
        if (!p || p->con != (u32)id) {
            continue;
        }

        proc_kill(p, STATUS_CONTROL_C_EXIT);

        if (move) {
            p->con = 0;
        }
    }
}

static void kick_all(Process *p)
{
    for (int i = 0; i < MAX_PROC_THREADS; i++) {
        if (p->threads[i] && p->threads[i] != g_thread) {
            sched_kick(p->threads[i]);
        }
    }
}

void proc_kill(Process *p, u32 code)
{
    if (p->killed || p->exiting || p->state == P_EXITED) {
        return;
    }

    p->killed = 1;
    p->kill_code = code;
    kick_all(p);
}

/* The calling thread leaves its process for good (the process lives on, or
   is being torn down by another of its threads). */
static NORETURN void thread_leave(Process *p)
{
    Thread *t = g_thread;
    p->cpu_ticks_exited += t->cpu_ticks;
    p->threads[t->slot] = NULL;
    p->nthreads--;
    sched_wake(&p->nthreads); /* the exiter waits for this */
    sched_orphan();
    thread_exit();
}

Process *proc_by_pid(u32 pid)
{
    if (!pid) {
        return NULL;
    }

    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i] && g_procs[i]->pid == pid) {
            return g_procs[i];
        }
    }
    return NULL;
}

int proc_pin(Process *p)
{
    if (!p || p->exiting || p->state != P_RUNNING) {
        return 0;
    }

    p->ext_pins++;
    return 1;
}

void proc_unpin(Process *p)
{
    if (!p || !p->ext_pins) {
        return;
    }

    p->ext_pins--;

    if (!p->ext_pins) {
        sched_wake(&p->ext_pins);
    }
}

u64 proc_cpu_ticks(const Process *p)
{
    if (!p) {
        return 0;
    }

    u64 sum = p->cpu_ticks_exited;
    for (int i = 0; i < MAX_PROC_THREADS; i++) {
        if (p->threads[i]) {
            sum += p->threads[i]->cpu_ticks;
        }
    }
    return sum;
}

void proc_check_kill(void)
{
    Process *p = g_proc;
    if (!p) {
        return;
    }

    if (p->exiting) {
        if (p->exiter != g_thread) {
            thread_leave(p);
        }
    } else if (p->killed) {
        proc_exit(p->kill_code);
    }
}

NORETURN void proc_exit(u32 code)
{
    Process *p = g_proc;
    Thread *me = g_thread;
    u64 *as = p->as, *was = p->wow64_as;

    if (p->exiting && p->exiter != me) {
        thread_leave(p);
    }

    p->exiting = 1;
    p->exiter = me;
    p->exit_code = code;
    kick_all(p);
    while (p->nthreads > 1) {
        sched_sleep(&p->nthreads, 0);
    }
    while (p->ext_pins) {
        sched_sleep(&p->ext_pins, 0);
    }
    /* The only thread left. From here on teardown may block (sched_sleep):
       no other thread refers to p any more, and p->exiting keeps new ones out. */
    gui_proc_exit(p);
    file32_proc_exit(p);
    win32_proc_exit(p);
    sock_proc_exit(p); /* before sync_proc_exit: its events */
    gpudev_proc_exit(p);
    win32_audio_proc_exit(p);
    extern void win32_dinput_proc_exit(Process * p);
    win32_dinput_proc_exit(p);
    extern void win32_atoms_proc_exit(Process * p);
    win32_atoms_proc_exit(p);
    extern void win32_capture_proc_exit(Process * p);
    win32_capture_proc_exit(p);

    int gpu_quarantined = gpudev_proc_is_quarantined(p);
    if (!gpu_quarantined) {
        vm_unpin_as(as);
    }

    input_proc_exit(p);
    sync_proc_exit(p);
    tx_proc_exit(p);
    p->threads[me->slot] = NULL;
    p->nthreads = 0;
    p->as = NULL;
    p->wow64_as = NULL;
    sched_orphan(); /* off the address space before it is freed */

    if (!gpu_quarantined) {
        as_destroy_wow64(was);
        as_destroy(as);
    } else {
        kprintf("proc: %s (pid %u) quarantined by GPU; keeping user pages pinned\n", p->name,
                p->pid);
    }

    sync_proc_signal(p, code);
    p->state = P_EXITED;

    if (p->detached) {
        proc_free(p);
    } else {
        sched_wake(p);
    }

    thread_exit();
}

static void proc_die_msg(const char *why)
{
    u32 x, y;
    con_set_attr(0x0C);
    con_get_cursor(&x, &y);

    if (x) {
        kprintf("\n");
    }

    kprintf("*** %s: %s\n", g_proc_name, why);
    con_set_attr(0x07);
}

static NORETURN void proc_die(const char *why, u32 status)
{
    proc_die_msg(why);
    proc_exit(status);
}

/* ------------------------------------------------------------ threads */

/* Body of every further thread: enter ring 3 at the thread stub. */
static void uthread_main(void *arg)
{
    Thread *t = g_thread;
    proc_check_kill(); /* its process ended before it ever ran */
    sched_check_suspend();
    proc_check_kill();

    if (t->wow64_as) {
        user_enter32((u32)t->start_rip, (u32)t->start_rsp, (u32)t->start_arg);
    }

    user_enter(t->start_rip, t->start_rsp, t->start_arg);
}

/* Does not block, and the new thread cannot run before the caller next
   blocks or returns to ring 3 (BKL). */
u32 proc_thread_create(u64 entry, u64 arg, u64 stack_size, int suspended)
{
    Process *p = g_proc;
    int pi = proc_index(p);
    int max_thr = p->is_wow64 ? WOW64_MAX_THREADS : MAX_PROC_THREADS;
    int s = 1;
    while (s < max_thr && p->threads[s]) {
        s++;
    }

    if (s == max_thr) {
        limit_full(p, LIM_THREADS, (u32)max_thr);
    }

    if (s == max_thr || p->exiting) {
        return 0;
    }

    limit_used(p, LIM_THREADS, (u32)s + 1, (u32)max_thr);
    u64 smax = p->is_wow64 ? WOW64_STACK_MAX : STACK_MAX;

    u64 ssz = stack_size ? stack_size : 0x100000;
    if (ssz < STACK_MIN) {
        ssz = STACK_MIN;
    }

    if (ssz > smax) {
        ssz = smax;
    }

    ssz = (ssz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    u64 teb = THREAD_TEB(s), top = THREAD_STACK_TOP(s);

    u64 cached = pi >= 0 ? s_slot_stack[pi][s] : 0;
    if (cached) {
        memset((void *)teb, 0, TEB_PAGES * PAGE_SIZE);

        if (ssz > cached) {
            if (!vm_map(top - ssz, (ssz - cached) / PAGE_SIZE, PTE_W | PTE_NX)) {
                return 0;
            }

            if (pi >= 0) {
                s_slot_stack[pi][s] = ssz;
            }
        } else {
            ssz = cached;
        }

        memset((void *)(top - PAGE_SIZE), 0, PAGE_SIZE);
    } else {
        if (!vm_map(teb, TEB_PAGES, PTE_W | PTE_NX)) {
            return 0;
        }

        if (!vm_map(top - ssz, ssz / PAGE_SIZE, PTE_W | PTE_NX)) {
            vm_unmap(teb, TEB_PAGES);
            return 0;
        }

        if (pi >= 0) {
            s_slot_stack[pi][s] = ssz;
        }
    }

    if (!tls_init_thread(teb, s)) {
        if (!cached) {
            vm_unmap(teb, TEB_PAGES);
            vm_unmap(top - ssz, ssz / PAGE_SIZE);

            if (pi >= 0) {
                s_slot_stack[pi][s] = 0;
            }
        }

        return 0;
    }

    Thread *t = thread_create_ex(p->name, uthread_main, NULL, p, p->as, 0, 1);
    if (!t) {
        if (p->ntls && p->tls_next[s]) {
            vm_unmap(THREAD_TLS(s), (p->tls_next[s] + PAGE_SIZE - 1) / PAGE_SIZE);
            p->tls_next[s] = 0;
        }

        if (!cached) {
            vm_unmap(teb, TEB_PAGES);
            vm_unmap(top - ssz, ssz / PAGE_SIZE);

            if (pi >= 0) {
                s_slot_stack[pi][s] = 0;
            }
        }

        return 0;
    }

    t->tid = s_next_pid += 4;
    t->slot = s;
    t->teb = teb;
    t->wow64_as = p->wow64_as;
    t->stack_size = ssz;
    teb_init(teb, top, ssz, p->pid, t->tid);
    u64 exit_thunk = builtin_fn(-1, "ExitThread");

    if (p->is_wow64) {
        u32 *sp32 = (u32 *)(top - 0x40);
        sp32[0] = (u32)entry;
        sp32[1] = (u32)exit_thunk;
        sp32[2] = p->ntls ? (u32)TATT_THUNK : 0;
        t->start_rip = (u32)THREAD_THUNK;
        t->start_rsp = (u32)(u64)sp32;
        t->start_arg = (u32)arg;
    } else {
        /* thread_stub's frame: RSP % 16 == 8, entry at [rsp+8], ExitThread at [rsp+16],
           TATT_THUNK at [rsp+24] (when static PE TLS is present). */
        u64 *sp = (u64 *)(top - 0x48);
        sp[1] = entry;
        sp[2] = exit_thunk;
        sp[3] = p->ntls ? TATT_THUNK : 0;
        t->start_rip = THREAD_THUNK;
        t->start_rsp = (u64)sp;
        t->start_arg = arg;
    }

    p->threads[s] = t;
    p->nthreads++;

    if (!suspended) {
        sched_resume(t);
    }

    return t->tid;
}

Thread *proc_thread_by_tid(u32 tid)
{
    Process *p = g_proc;
    for (int i = 0; p && i < MAX_PROC_THREADS; i++) {
        if (p->threads[i] && p->threads[i]->tid == tid) {
            return p->threads[i];
        }
    }
    return NULL;
}

int proc_thread_resume(u32 tid)
{
    Thread *t = proc_thread_by_tid(tid);
    if (!t) {
        return 0;
    }

    int prev = sched_thread_resume(t);
    return prev > 0 ? prev : 0;
}

NORETURN void proc_thread_exit(u32 code)
{
    Process *p = g_proc;
    Thread *t = g_thread;
    proc_check_kill(); /* the process is ending anyway */

    if (p->nthreads == 1) {
        proc_exit(code);
    }

    /* Run PE TLS DLL_THREAD_DETACH and FLS destructors while user stack is live. */
    proc_tls_detach();
    sync_thread_fls_exit();
    proc_check_kill();

    if (p->nthreads == 1) {
        proc_exit(code);
    }

    sync_thread_exit(p, t->tid, code);

    if (t->slot) { /* the first thread's TEB and stack stay */
        int pi = proc_index(p);

        if (p->ntls && p->tls_next[t->slot]) {
            vm_unmap(THREAD_TLS(t->slot), (p->tls_next[t->slot] + PAGE_SIZE - 1) / PAGE_SIZE);
        }

        p->tls_next[t->slot] = 0;

        if (t->slot > SLOT_CACHE_MAX || pi < 0) {
            u64 ssz =
                (pi >= 0 && s_slot_stack[pi][t->slot]) ? s_slot_stack[pi][t->slot] : t->stack_size;
            if (!ssz) {
                ssz = STACK_MAX;
            }

            vm_unmap(THREAD_TEB(t->slot), TEB_PAGES);
            vm_unmap(THREAD_STACK_TOP(t->slot) - ssz, ssz / PAGE_SIZE);

            if (pi >= 0) {
                s_slot_stack[pi][t->slot] = 0;
            }
        }
    }

    thread_leave(p);
}

u32 proc_thread_id(void) { return g_thread->tid; }
u64 proc_teb(void) { return g_thread->teb; }

int proc_thread_tebs(u64 *tebs, int max)
{
    Process *p = g_proc;
    int n = 0;
    for (int i = 0; i < MAX_PROC_THREADS && n < max; i++) {
        if (p->threads[i]) {
            tebs[n++] = p->threads[i]->teb;
        }
    }
    return n;
}

/* ---------------------------------------------------------- callbacks */

u64 user_call(u64 fn, u64 a0, u64 a1, u64 a2, u64 a3)
{
    Thread *t = g_thread;
    sched_check_suspend();
    proc_check_kill();

    if (IS_WOW64) {
        u64 fn64 = fn < LOW_END ? (WOW64_BASE + fn) : fn;
        if (fn64 < WOW64_USER_MIN || fn64 >= WOW64_USER_MAX || !vm_user_ok(fn64, 1, 0)) {
            kprintf("*** %s: invalid 32-bit user callback address 0x%llX\n", g_proc_name, fn);
            return 0;
        }

        u64 ursp = t->user_rsp < LOW_END ? (WOW64_BASE + t->user_rsp) : t->user_rsp;

        u64 sp = ((ursp - 64) & ~15ull) - 20;
        if (ursp < WOW64_USER_MIN + 4096 || !vm_user_ok(sp - 256, 256 + 32, 1) ||
            t->cb_depth >= 24) {
            proc_die("stack overflow in a 32-bit callback", STATUS_STACK_OVERFLOW);
        }

        /* Push 32-bit __stdcall frame: [sp+0]=CBRET_THUNK32, [sp+4..16]=a0..a3, [sp+20]=0 (5th arg)
         */
        u32 *f32 = (u32 *)sp;
        f32[0] = (u32)CBRET_THUNK;
        f32[1] = (u32)a0;
        f32[2] = (u32)a1;
        f32[3] = (u32)a2;
        f32[4] = (u32)a3;
        f32[5] = 0;

        u64 old_rsp = t->user_rsp, old_ctx = t->cb_ctx, old_top = sched_ktop();
        t->cb_depth++;
        u64 c0 = g_perf_on ? perf_now() : 0, cb = t->perf_blocked;
        u64 r = user_callback32((u32)fn64, (u32)sp, &t->cb_ctx);

        if (c0) {
            u64 all = perf_now() - c0, blocked = t->perf_blocked - cb;
            t->perf_out += all > blocked ? all - blocked : 0;
            perf_resumed(t, 0);
        }

        t->cb_depth--;
        t->cb_ctx = old_ctx;
        t->user_rsp = old_rsp;
        sched_set_ktop(old_top);
        return r;
    }

    u64 args[4] = {a0, a1, a2, a3};

    if (fn < USER_MIN || fn >= USER_MAX || !vm_user_ok(fn, 1, 0)) {
        kprintf("*** %s: invalid user callback address 0x%llX\n", g_proc_name, fn);
        return 0;
    }

    /* Below the caller's frame: return address at sp, then the callee's
       32-byte home area; RSP % 16 == 8 as after a call. */
    u64 sp = ((t->user_rsp - 128) & ~15ull) - 8;
    if (t->user_rsp < USER_MIN + 4096 || !vm_user_ok(sp - 256, 256 + 40, 1) || t->cb_depth >= 24) {
        proc_die("stack overflow in a window procedure", STATUS_STACK_OVERFLOW);
    }

    *(u64 *)sp = CBRET_THUNK;

    u64 old_rsp = t->user_rsp, old_ctx = t->cb_ctx, old_top = sched_ktop();
    t->cb_depth++;
    u64 c0 = g_perf_on ? perf_now() : 0, cb = t->perf_blocked;

    u64 r = user_callback(fn, sp, args, &t->cb_ctx);
    if (c0) { /* the time in ring 3 and in the system calls made there is not this call's */
        u64 all = perf_now() - c0, blocked = t->perf_blocked - cb;
        t->perf_out += all > blocked ? all - blocked : 0;
        perf_resumed(t, 0);
    }

    t->cb_depth--;
    t->cb_ctx = old_ctx;
    t->user_rsp = old_rsp;
    sched_set_ktop(old_top);
    return r;
}

/* Deliver a ring-3 CPU exception to ntdll!KiUserExceptionDispatcher(exrec, ctx).
   Returns 1 if tf was redirected to ring 3, 0 to fall back to proc_on_fault(). */
int proc_try_deliver_fault(TrapFrame *tf, u64 cr2)
{
    Process *p = g_proc;
    if (!p || !p->exc_dispatcher || p->is_wow64) {
        return 0;
    }

    /* __fastfail (int 29h) is non-catchable by definition. */
    if ((tf->vector == 13 || tf->vector == 11) && tf->error == ((0x29 << 3) | 2)) {
        return 0;
    }

    u32 code;
    u32 nparams = 0;
    u64 info[2] = {0, 0};
    u64 exc_rip = tf->rip;
    switch (tf->vector) {
    case 0: code = STATUS_INTEGER_DIVIDE_BY_ZERO; break;
    case 1: code = STATUS_SINGLE_STEP; break;
    case 3:
        code = STATUS_BREAKPOINT;

        if (exc_rip) {
            exc_rip--;
        }

        break; /* INT 3 trap */
    case 4: code = STATUS_INTEGER_OVERFLOW; break;
    case 6: code = STATUS_ILLEGAL_INSTRUCTION; break;
    case 13: code = STATUS_ACCESS_VIOLATION; break;
    case 14:
        code = STATUS_ACCESS_VIOLATION;
        nparams = 2;
        info[0] = (tf->error & 0x10) ? EXCEPTION_EXECUTE_FAULT : (tf->error & 2) ? 1 : 0;
        info[1] = cr2;
        break;
    case 16:
    case 19: code = 0xC000008Eu; break; /* STATUS_FLOAT_INVALID_OPERATION */
    case 17: code = 0xC0000002u; break; /* STATUS_DATATYPE_MISALIGNMENT  */
    default: return 0;
    }

    /* Lay out CONTEXT (0x4D0 bytes, 16-aligned) + EXCEPTION_RECORD (0x98 bytes)
       + 5-qword MACHINE_FRAME below the faulting user RSP.
       KiUserExceptionDispatcher (.PUSHFRAME) expects the MACHINE_FRAME right
       at [tf->rsp]: { FaultRip, CS, RFlags, FaultRsp, SS }, with RSP%16 == 8. */
    u64 base = ((tf->rsp - 128) & ~15ull) - 0x5E0ull;
    if (tf->rsp < USER_MIN + 0x1000 || !vm_user_ok(base - 0x100, 0x6E0, 1)) {
        return 0;
    }

    u8 *ctx = (u8 *)(base + 0x30);  /* 16-byte aligned CONTEXT       */
    u8 *rec = (u8 *)(base + 0x510); /* EXCEPTION_RECORD              */
    memset(ctx, 0, 0x4D0);
    memset(rec, 0, sizeof(WinExceptionRecord64));

    /* EXCEPTION_RECORD */
    *(u32 *)(rec + 0x00) = code;
    *(u32 *)(rec + 0x04) = 0;       /* ExceptionFlags                */
    *(u64 *)(rec + 0x10) = exc_rip; /* ExceptionAddress              */
    *(u32 *)(rec + 0x18) = nparams;
    *(u64 *)(rec + 0x20) = info[0];
    *(u64 *)(rec + 0x28) = info[1];

    /* CONTEXT (Windows x64 layout) */
    *(u32 *)(ctx + 0x30) = CONTEXT_FULL | CONTEXT_SEGMENTS; /* CONTEXT_AMD64 | FULL | SEG */
    *(u16 *)(ctx + 0x38) = (u16)tf->cs;
    *(u16 *)(ctx + 0x42) = (u16)tf->ss;
    *(u32 *)(ctx + 0x44) = (u32)tf->rflags;
    *(u64 *)(ctx + 0x78) = tf->rax;
    *(u64 *)(ctx + 0x80) = tf->rcx;
    *(u64 *)(ctx + 0x88) = tf->rdx;
    *(u64 *)(ctx + 0x90) = tf->rbx;
    *(u64 *)(ctx + 0x98) = tf->rsp;
    *(u64 *)(ctx + 0xA0) = tf->rbp;
    *(u64 *)(ctx + 0xA8) = tf->rsi;
    *(u64 *)(ctx + 0xB0) = tf->rdi;
    *(u64 *)(ctx + 0xB8) = tf->r8;
    *(u64 *)(ctx + 0xC0) = tf->r9;
    *(u64 *)(ctx + 0xC8) = tf->r10;
    *(u64 *)(ctx + 0xD0) = tf->r11;
    *(u64 *)(ctx + 0xD8) = tf->r12;
    *(u64 *)(ctx + 0xE0) = tf->r13;
    *(u64 *)(ctx + 0xE8) = tf->r14;
    *(u64 *)(ctx + 0xF0) = tf->r15;
    *(u64 *)(ctx + 0xF8) = exc_rip;
    /* Xmm0..Xmm5 saved right below TrapFrame by arch.asm trap_common
       ([rsp+32..127] after `and rsp, -16; sub rsp, 128`). */
    memcpy(ctx + 0x1A0, (const u8 *)(((u64)tf & ~15ull) - 96), 96);
    save_nv_xmm(ctx + 0x200, (u32 *)(ctx + 0x34)); /* Xmm6..Xmm15 + MxCsr       */
    *(u32 *)(ctx + 0x118) = *(u32 *)(ctx + 0x34);  /* FltSave.MxCsr             */

    /* 5-qword MACHINE_FRAME at sp = base + 8 (RSP%16 == 8 before sub rsp, 40). */
    u64 *mf = (u64 *)(base + 8);
    mf[0] = exc_rip;
    mf[1] = tf->cs;
    mf[2] = tf->rflags;
    mf[3] = tf->rsp;
    mf[4] = tf->ss;

    tf->rsp = (u64)mf;
    tf->rcx = (u64)rec;
    tf->rdx = (u64)ctx;
    tf->rip = p->exc_dispatcher;
    tf->rflags &= ~(1ull << 10); /* clear DF                      */
    return 1;
}

/* Ring-3 qword at va, checked with vm_user_ok() and read once (RULES 3.3). */
static int uread64(u64 va, u64 *out)
{
    if (!vm_user_ok(va, 8, 0)) {
        return 0;
    }

    *out = *(volatile const u64 *)va;
    return 1;
}

/* RUNTIME_FUNCTION {begin, end, unwind info} of module m containing rva, copied to rf. */
static int find_runtime_function(const Module *m, u32 rva, u32 rf[3])
{
    u64 tbl = m->base + m->exc_rva;
    u32 lo = 0, hi = m->exc_size / 12;

    if (!hi || !vm_user_ok(tbl, (u64)hi * 12, 0)) {
        return 0;
    }

    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        memcpy(rf, (const void *)(tbl + 12ull * mid), 12);

        if (rva < rf[0]) {
            hi = mid;
        } else if (rva >= rf[1]) {
            lo = mid + 1;
        } else {
            return 1;
        }
    }
    return 0;
}

/* One step of the x64 unwind (the rules of RtlVirtualUnwind) from the frame
   whose code address is *rip, with r[] = RAX..R15 (r[4] = RSP). On return
   *rip is the return address and r[] holds the caller's RSP and nonvolatile
   registers. In the first frame, prologue codes not yet executed are skipped;
   in later frames *rip - 1 selects the function (the call may be its last
   instruction). Returns 0 when *rip is in no module or the data is bad. */
static int unwind_step(u64 r[16], u64 *rip, int first)
{
    const Module *m = pe_mod_at(first ? *rip : *rip - 1);
    u32 rf[3];

    if (!m) {
        return 0;
    }

    u32 rva = (u32)(*rip - m->base) - (first ? 0 : 1);
    if (m->exc_size && find_runtime_function(m, rva, rf)) {
        u32 off = rva - rf[0];
        for (int chained = 0; chained < 8; chained++) {
            u64 ui = m->base + rf[2];
            u8 hdr[4];
            u16 codes[256];

            if (rf[2] >= m->size || !vm_user_ok(ui, 4, 0)) {
                return 0;
            }

            memcpy(hdr, (const void *)ui, 4);

            u32 n = hdr[2], freg = hdr[3] & 15, foff = hdr[3] >> 4;
            if (!vm_user_ok(ui + 4, 2ull * n, 0)) {
                return 0;
            }

            memcpy(codes, (const void *)(ui + 4), 2ull * n);
            for (u32 i = 0; i < n;) {
                u32 at = codes[i] & 0xFF, op = (codes[i] >> 8) & 15, info = codes[i] >> 12;

                u32 len = op == UWOP_ALLOC_LARGE ? 2 + (info != 0)
                          : (op == UWOP_SAVE_NONVOL || op == UWOP_EPILOG || op == UWOP_SAVE_XMM128)
                              ? 2
                          : (op == UWOP_SAVE_NONVOL_FAR || op == UWOP_SAVE_XMM128_FAR) ? 3
                                                                                       : 1;
                if (i + len > n) {
                    return 0;
                }

                if (!(first && !chained && at > off)) {
                    switch (op) {
                    case UWOP_PUSH_NONVOL:
                        if (!uread64(r[4], &r[info])) {
                            return 0;
                        }

                        r[4] += 8;
                        break;
                    case UWOP_ALLOC_LARGE:
                        r[4] +=
                            info ? (codes[i + 1] | (u64)codes[i + 2] << 16) : codes[i + 1] * 8ull;
                        break;
                    case UWOP_ALLOC_SMALL: r[4] += info * 8ull + 8; break;
                    case UWOP_SET_FPREG: r[4] = r[freg] - foff * 16ull; break;
                    case UWOP_SAVE_NONVOL:
                        if (!uread64(r[4] + codes[i + 1] * 8ull, &r[info])) {
                            return 0;
                        }

                        break;
                    case UWOP_SAVE_NONVOL_FAR:
                        if (!uread64(r[4] + (codes[i + 1] | (u64)codes[i + 2] << 16), &r[info])) {
                            return 0;
                        }

                        break;
                    case UWOP_PUSH_MACHFRAME: {
                        u64 f = r[4] + (info ? 8 : 0);
                        return uread64(f, rip) && uread64(f + 24, &r[4]);
                    }
                    }
                }

                i += len;
            }

            if (!(hdr[0] >> 3 & UNW_FLAG_CHAININFO)) {
                break;
            }

            u64 next = ui + 4 + 2ull * ((n + 1) & ~1u);
            if (!vm_user_ok(next, 12, 0)) {
                return 0;
            }

            memcpy(rf, (const void *)next, 12);
        }
    }

    if (!uread64(r[4], rip)) {
        return 0;
    }

    r[4] += 8;
    return 1;
}

/* Print the ring-3 call stack of a thread that faulted in ring 3: up to 24
   return addresses as module+offset, found by unwinding with the modules'
   .pdata. The walk stops at code outside every module (generated code). */
static void proc_print_stack(const TrapFrame *tf)
{
    u64 r[16] = {tf->rax, tf->rcx, tf->rdx, tf->rbx, tf->rsp, tf->rbp, tf->rsi, tf->rdi,
                 tf->r8,  tf->r9,  tf->r10, tf->r11, tf->r12, tf->r13, tf->r14, tf->r15};
    u64 rip = tf->rip;
    kprintf("    call stack:\n");
    for (int i = 0; i < 24; i++) {
        u64 sp = r[4];
        if (!unwind_step(r, &rip, i == 0) || r[4] <= sp || !rip) {
            break;
        }

        const Module *m = pe_mod_at(rip);
        if (!m) {
            kprintf("      0x%016llX\n", rip);
            break;
        }

        kprintf("      %s+0x%llX\n", m->name, rip - m->base);
    }
}

/* ------------------------------------------ live compatibility diagnostics */
#define MAX_DIAG_REPORTS 8
#define DIAG_MAX_FRAMES  12
#define DIAG_MAX_TRACE   16

typedef struct DiagFrame {
    char mod[48];
    u64 off;
    u64 addr;
} DiagFrame;

typedef struct DiagTrace {
    char name[48];
    u64 a0, a1, ret;
    u32 err;
} DiagTrace;

typedef struct DiagReport {
    u8 used;
    u8 kind;       /* 1 = unimpl_api, 2 = fault */
    u8 privileged; /* 1 if process had trust_caps != 0 (redacted from untrusted readers) */
    u32 seq;
    u32 pid;
    u32 fault_code;
    u64 tick;
    u64 fault_addr;
    u64 rip;
    u64 regs[4]; /* rcx, rdx, r8, r9 */
    char exe_name[MAX_NAME];
    char exe_path[VFS_PATH];
    char dll[MAX_NAME];
    char fn[96];
    char what[96];
    u32 nframes;
    DiagFrame frames[DIAG_MAX_FRAMES];
    u32 ntrace;
    DiagTrace trace[DIAG_MAX_TRACE];
} DiagReport;

static DiagReport s_diag[MAX_DIAG_REPORTS];
static u32 s_diag_seq;
static u32 s_diag_head;

static void diag_capture_trace(DiagReport *dr, const Process *p)
{
    if (!p) {
        return;
    }

    u32 total = p->sys_trace_pos;
    u32 take = total < DIAG_MAX_TRACE ? total : DIAG_MAX_TRACE;
    u32 start = total - take;
    dr->ntrace = 0;
    for (u32 i = 0; i < take; i++) {
        const SysTraceEnt *se = &p->sys_trace[(start + i) & (SYS_TRACE_CAP - 1)];
        DiagTrace *dt = &dr->trace[dr->ntrace++];

        if (se->id < g_nsyscalls) {
            kstrlcpy(dt->name, g_syscalls[se->id].name, sizeof dt->name);
        } else {
            ksnprintf(dt->name, sizeof dt->name, "sys_%u", (u32)se->id);
        }

        dt->a0 = se->a0;
        dt->a1 = se->a1;
        dt->ret = se->ret;
        dt->err = se->err;
    }
}

static void diag_capture_stack_from(DiagReport *dr, u64 r[16], u64 rip)
{
    dr->nframes = 0;
    for (int i = 0; i < DIAG_MAX_FRAMES; i++) {
        const Module *m = pe_mod_at(rip);
        DiagFrame *df = &dr->frames[dr->nframes++];
        df->addr = rip;

        if (m) {
            kstrlcpy(df->mod, m->name, sizeof df->mod);
            df->off = rip - m->base;
        } else {
            df->mod[0] = 0;
            df->off = 0;
        }

        u64 sp = r[4];
        if (!unwind_step(r, &rip, i == 0) || r[4] <= sp || !rip) {
            break;
        }
    }
}

static DiagReport *diag_alloc_slot(const Process *p, u8 kind)
{
    DiagReport *dr = &s_diag[s_diag_head++ & (MAX_DIAG_REPORTS - 1)];
    memset(dr, 0, sizeof *dr);
    dr->used = 1;
    dr->kind = kind;
    dr->seq = ++s_diag_seq;
    dr->tick = g_ticks;

    if (p) {
        dr->pid = p->pid;
        dr->privileged = p->trust_caps ? 1 : 0;
        kstrlcpy(dr->exe_name, p->name, sizeof dr->exe_name);
        kstrlcpy(dr->exe_path, p->path, sizeof dr->exe_path);
        diag_capture_trace(dr, p);
    }

    return dr;
}

void proc_diag_record_unimpl(const char *dll, const char *fn, const u64 *args)
{
    Process *p = g_proc;
    DiagReport *dr = diag_alloc_slot(p, 1);
    dr->fault_code = STATUS_ENTRYPOINT_NOT_FOUND;

    if (dll) {
        kstrlcpy(dr->dll, dll, sizeof dr->dll);
    }

    if (fn) {
        kstrlcpy(dr->fn, fn, sizeof dr->fn);
    }

    ksnprintf(dr->what, sizeof dr->what, "unimplemented API %s!%s", dr->dll, dr->fn);

    if (args) {
        dr->regs[0] = args[0];
        dr->regs[1] = args[1];
        dr->regs[2] = args[2];
        dr->regs[3] = args[3];
        u64 usp = args[15];

        u64 caller_rip = 0;
        if (uread64(usp, &caller_rip) && caller_rip) {
            dr->rip = caller_rip;
            u64 r[16];
            memset(r, 0, sizeof r);
            r[4] = usp + 8;
            diag_capture_stack_from(dr, r, caller_rip);
        } else {
            dr->rip = args[14];
        }
    }

    if (p && p->gui && g_gui) {
        char toast[160];
        ksnprintf(toast, sizeof toast, "%s needs %s, which is missing. Click to fix.", dr->exe_name,
                  dr->fn);
        desktop_toast_problem(toast);
    }
}

static void proc_diag_record_fault(const TrapFrame *tf, u64 cr2, u32 status, const char *what)
{
    Process *p = g_proc;
    DiagReport *dr = diag_alloc_slot(p, 2);
    dr->fault_code = status;
    dr->fault_addr = cr2;
    dr->rip = tf->rip;
    dr->regs[0] = tf->rcx;
    dr->regs[1] = tf->rdx;
    dr->regs[2] = tf->r8;
    dr->regs[3] = tf->r9;

    if (what) {
        kstrlcpy(dr->what, what, sizeof dr->what);
    }

    if ((tf->cs & 3) == 3) {
        u64 r[16] = {tf->rax, tf->rcx, tf->rdx, tf->rbx, tf->rsp, tf->rbp, tf->rsi, tf->rdi,
                     tf->r8,  tf->r9,  tf->r10, tf->r11, tf->r12, tf->r13, tf->r14, tf->r15};
        diag_capture_stack_from(dr, r, tf->rip);
    }

    if (p && g_gui) {
        int is_sys_path =
            (kstrnicmp(p->path, "C:\\PetraOS\\", 11) == 0 || kstrnicmp(p->path, "X:\\", 3) == 0);
        if (p->gui || p->gui_state != NULL || (!p->trusted_ramdisk && !is_sys_path)) {
            const char *reason = what ? what : "fault";
            if (kstrnicmp(reason, "access violation", 16) == 0) {
                reason = "access violation";
            } else if (kstrnicmp(reason, "privileged instruction", 22) == 0) {
                reason = "general protection fault";
            }

            char toast[160];
            ksnprintf(toast, sizeof toast, "%s crashed (%s). Click for Compatibility.",
                      dr->exe_name[0] ? dr->exe_name : "Process", reason);
            desktop_toast_problem(toast);
        }
    }
}

static const DiagReport *diag_get_recent(u32 idx)
{
    if (idx >= MAX_DIAG_REPORTS || s_diag_head == 0) {
        return NULL;
    }

    if (idx >= s_diag_head) {
        return NULL;
    }

    u32 slot = (s_diag_head - 1u - idx) & (MAX_DIAG_REPORTS - 1u);
    return s_diag[slot].used ? &s_diag[slot] : NULL;
}

typedef struct DiagJson {
    char *buf;
    usize len, cap;
} DiagJson;
static void dj_ch(DiagJson *j, char c)
{
    if (j->buf && j->len + 1 < j->cap) {
        j->buf[j->len] = c;
    }

    j->len++;
}
static void dj_raw(DiagJson *j, const char *s)
{
    while (*s) {
        dj_ch(j, *s++);
    }
}
static void dj_str(DiagJson *j, const char *s)
{
    dj_ch(j, '"');

    if (s) {
        for (; *s; s++) {
            unsigned char c = (unsigned char)*s;
            if (c == '"') {
                dj_ch(j, '\\');
                dj_ch(j, '"');
            } else if (c == '\\') {
                dj_ch(j, '\\');
                dj_ch(j, '\\');
            } else if (c == '\n') {
                dj_ch(j, '\\');
                dj_ch(j, 'n');
            } else if (c == '\r') {
                dj_ch(j, '\\');
                dj_ch(j, 'r');
            } else if (c >= 0x20) {
                dj_ch(j, (char)c);
            }
        }
    }

    dj_ch(j, '"');
}

u64 PetraDiagQuery(u64 *a)
{
    u32 idx = (u32)a[0];
    u64 ubuf = a[1];
    u32 cap = (u32)a[2];

    const DiagReport *dr = diag_get_recent(idx);
    if (!dr) {
        w32_set_err(ERROR_FILE_NOT_FOUND);
        return 0;
    }

    if (dr->privileged && g_proc && g_proc->trust_caps == 0) {
        w32_set_err(ERROR_ACCESS_DENIED);
        return 0;
    }

    char *kbuf = NULL;
    usize pages = 0;

    if (ubuf && cap) {
        if (cap > 16384u) {
            cap = 16384u;
        }

        if (!w32_uok(ubuf, cap, 1)) {
            w32_set_err(ERROR_NOACCESS);
            return 0;
        }

        pages = ((usize)cap + PAGE_SIZE - 1) / PAGE_SIZE;

        kbuf = pages_alloc(pages, 0);
        if (!kbuf) {
            w32_set_err(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
    }

    DiagJson dj = {kbuf, 0, kbuf ? cap : 0};
    char nb[160];
    dj_raw(&dj, "{\"seq\":");
    ksnprintf(nb, sizeof nb, "%u", dr->seq);
    dj_raw(&dj, nb);
    dj_raw(&dj, ",\"kind\":");
    dj_str(&dj, dr->kind == 1 ? "unimpl_api" : "fault");
    dj_raw(&dj, ",\"pid\":");
    ksnprintf(nb, sizeof nb, "%u", dr->pid);
    dj_raw(&dj, nb);
    dj_raw(&dj, ",\"exe\":");
    dj_str(&dj, dr->exe_name);
    dj_raw(&dj, ",\"path\":");
    dj_str(&dj, dr->exe_path);
    dj_raw(&dj, ",\"dll\":");
    dj_str(&dj, dr->dll);
    dj_raw(&dj, ",\"fn\":");
    dj_str(&dj, dr->fn);
    dj_raw(&dj, ",\"what\":");
    dj_str(&dj, dr->what);
    ksnprintf(nb, sizeof nb, ",\"fault_code\":\"0x%08X\",\"rip\":\"0x%llX\"", dr->fault_code,
              dr->rip);
    dj_raw(&dj, nb);
    ksnprintf(nb, sizeof nb, ",\"regs\":[\"0x%llX\",\"0x%llX\",\"0x%llX\",\"0x%llX\"]", dr->regs[0],
              dr->regs[1], dr->regs[2], dr->regs[3]);
    dj_raw(&dj, nb);
    dj_raw(&dj, ",\"stack\":[");
    for (u32 i = 0; i < dr->nframes; i++) {
        if (i) {
            dj_ch(&dj, ',');
        }

        if (dr->frames[i].mod[0]) {
            ksnprintf(nb, sizeof nb, "%s+0x%llX", dr->frames[i].mod, dr->frames[i].off);
        } else {
            ksnprintf(nb, sizeof nb, "0x%llX", dr->frames[i].addr);
        }

        dj_str(&dj, nb);
    }
    dj_raw(&dj, "],\"syscalls\":[");
    for (u32 i = 0; i < dr->ntrace; i++) {
        if (i) {
            dj_ch(&dj, ',');
        }

        dj_raw(&dj, "{\"name\":");
        dj_str(&dj, dr->trace[i].name);
        ksnprintf(nb, sizeof nb,
                  ",\"a0\":\"0x%llX\",\"a1\":\"0x%llX\",\"ret\":\"0x%llX\",\"err\":%u}",
                  dr->trace[i].a0, dr->trace[i].a1, dr->trace[i].ret, dr->trace[i].err);
        dj_raw(&dj, nb);
    }
    dj_raw(&dj, "]}");

    if (kbuf) {
        usize copy = dj.len < (usize)cap - 1 ? dj.len : (usize)cap - 1;
        memcpy((void *)ubuf, kbuf, copy);
        ((char *)ubuf)[copy] = 0;
        pages_free(kbuf, pages);
        w32_set_err(0);
        return copy;
    }

    w32_set_err(0);
    return dj.len;
}

void proc_diag_cmd(const char *arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) {
        arg++;
    }

    if (!s_diag_head) {
        kprintf("diagapp: no compatibility diagnostics recorded yet\n");
        return;
    }

    if (arg && kstricmp(arg, "list") == 0) {
        for (u32 i = 0; i < MAX_DIAG_REPORTS; i++) {
            const DiagReport *dr = diag_get_recent(i);
            if (!dr) {
                break;
            }

            kprintf("  [%u] seq=%u pid=%u %s: %s\n", i, dr->seq, dr->pid, dr->exe_name, dr->what);
        }
        return;
    }

    u32 idx = 0;

    if (arg && *arg >= '0' && *arg <= '9') {
        idx = (u32)(*arg - '0');
    }

    const DiagReport *dr = diag_get_recent(idx);
    if (!dr) {
        kprintf("diagapp: no entry at index %u\n", idx);
        return;
    }

    kprintf("=== Compatibility Diagnostic #%u (seq %u) ===\n", idx, dr->seq);
    kprintf("  Program : %s (%s, pid %u)\n", dr->exe_name, dr->exe_path, dr->pid);
    kprintf("  Kind    : %s\n",
            dr->kind == 1 ? "unimplemented Win32 API" : "CPU exception / fault");
    kprintf("  Detail  : %s\n", dr->what);

    if (dr->dll[0]) {
        kprintf("  Symbol  : %s!%s\n", dr->dll, dr->fn);
    }

    kprintf("  RIP     : 0x%016llX  Code: 0x%08X\n", dr->rip, dr->fault_code);
    kprintf("  Args    : RCX=0x%llX RDX=0x%llX R8=0x%llX R9=0x%llX\n", dr->regs[0], dr->regs[1],
            dr->regs[2], dr->regs[3]);

    if (dr->nframes) {
        kprintf("  Call stack (.pdata):\n");
        for (u32 i = 0; i < dr->nframes; i++) {
            if (dr->frames[i].mod[0]) {
                kprintf("    #%u %s+0x%llX\n", i, dr->frames[i].mod, dr->frames[i].off);
            } else {
                kprintf("    #%u 0x%016llX\n", i, dr->frames[i].addr);
            }
        }
    }

    if (dr->ntrace) {
        kprintf("  Recent Win32 syscalls (%u):\n", dr->ntrace);
        for (u32 i = 0; i < dr->ntrace; i++) {
            kprintf("    %s(0x%llX, 0x%llX) -> 0x%llX (err=%u)\n", dr->trace[i].name,
                    dr->trace[i].a0, dr->trace[i].a1, dr->trace[i].ret, dr->trace[i].err);
        }
    }
}

NORETURN void proc_on_fault(const TrapFrame *tf, u64 cr2)
{
    static const char *const names[22] = {"divide error",
                                          "debug exception",
                                          "NMI",
                                          "breakpoint",
                                          "overflow",
                                          "bound range exceeded",
                                          "illegal instruction",
                                          "device not available",
                                          "double fault",
                                          "coprocessor segment overrun",
                                          "invalid TSS",
                                          "segment not present",
                                          "stack-segment fault",
                                          "general protection fault",
                                          "page fault",
                                          "exception 15",
                                          "x87 floating-point error",
                                          "alignment check",
                                          "machine check",
                                          "SIMD floating-point exception",
                                          "virtualization exception",
                                          "control protection exception"};
    char what[96], msg[256];
    u32 status = STATUS_ACCESS_VIOLATION;

    /* __fastfail is "int 29h": no ring-3 gate, so it arrives as #GP or #NP
       with error code = IDT selector 0x29*8 | IDT bit. */
    if ((tf->vector == 13 || tf->vector == 11) && tf->error == ((0x29 << 3) | 2)) {
        ksnprintf(what, sizeof what, "fast fail (code %llu)", tf->rcx);
        status = STATUS_STACK_BUFFER_OVERRUN;
    } else {
        switch (tf->vector) {
        case 0:
            status = STATUS_INTEGER_DIVIDE_BY_ZERO;
            kstrlcpy(what, "integer divide error", sizeof what);
            break;
        case 6:
            status = STATUS_ILLEGAL_INSTRUCTION;
            kstrlcpy(what, "illegal instruction", sizeof what);
            break;
        case 13:
            status = STATUS_PRIVILEGED_INSTRUCTION;
            kstrlcpy(what, "privileged instruction or general protection fault", sizeof what);
            break;
        case 14:
            ksnprintf(what, sizeof what, "access violation %s 0x%016llX",
                      (tf->error & 0x10) ? "executing"
                      : (tf->error & 2)  ? "writing"
                                         : "reading",
                      cr2);
            break;
        default:
            if (tf->vector < ARRAY_LEN(names)) {
                kstrlcpy(what, names[tf->vector], sizeof what);
            } else {
                ksnprintf(what, sizeof what, "exception %llu", tf->vector);
            }
        }
    }

    int n =
        ksnprintf(msg, sizeof msg, "%s at %s 0x%016llX", what, IS_WOW64 ? "EIP" : "RIP", tf->rip);
    u64 fault_pc = (IS_WOW64 && tf->rip < LOW_END) ? (WOW64_BASE + tf->rip) : tf->rip;

    const Module *m = pe_mod_at(fault_pc);
    if (m) {
        n += ksnprintf(msg + n, sizeof msg - n, " (%s+0x%llX)", m->name, fault_pc - m->base);
    }

    if ((tf->cs & 3) == 0) {
        n += ksnprintf(msg + n, sizeof msg - n, " inside a system call");
    }

    if (g_proc->nthreads > 1) {
        ksnprintf(msg + n, sizeof msg - n, " in thread %u", g_thread->tid);
    }

    proc_diag_record_fault(tf, cr2, status, what);
    proc_die_msg(msg);

    if ((tf->cs & 3) == 3) {
        if (!IS_WOW64) {
            proc_print_stack(tf);
        } else {
            u64 esp = WOW64_BASE + (u64)(u32)tf->rsp;
            u64 ebp = WOW64_BASE + (u64)(u32)tf->rbp;
            kprintf("  x86 regs: EAX=0x%08X ECX=0x%08X EDX=0x%08X EBX=0x%08X ESP=0x%08X EBP=0x%08X "
                    "ESI=0x%08X EDI=0x%08X\n",
                    (u32)tf->rax, (u32)tf->rcx, (u32)tf->rdx, (u32)tf->rbx, (u32)tf->rsp,
                    (u32)tf->rbp, (u32)tf->rsi, (u32)tf->rdi);
            int shown = 0;
            for (u32 i = 0; i < 32 && shown < 10; i++) {
                u64 sa = esp + (u64)i * 4ull;
                if (!vm_user_ok(sa, 4, 0)) {
                    break;
                }

                u32 v = *(const u32 *)sa;
                if (v >= (u32)(WOW64_USER_MIN - WOW64_BASE) &&
                    v < (u32)(WOW64_USER_MAX - WOW64_BASE)) {
                    const Module *cm = pe_mod_at(WOW64_BASE + (u64)v);
                    if (cm) {
                        kprintf("  [ESP+0x%02X] = 0x%08X (%s+0x%llX)\n", i * 4u, v, cm->name,
                                (WOW64_BASE + (u64)v) - cm->base);
                        shown++;
                    }
                }
            }
            for (int f = 0; f < 8 && ebp >= WOW64_USER_MIN && ebp < WOW64_USER_MAX - 8ull; f++) {
                if (!vm_user_ok(ebp, 8, 0)) {
                    break;
                }

                u32 next_ebp = *(const u32 *)ebp;
                u32 ret_eip = *(const u32 *)(ebp + 4);

                const Module *cm = (ret_eip >= (u32)(WOW64_USER_MIN - WOW64_BASE) &&
                                    ret_eip < (u32)(WOW64_USER_MAX - WOW64_BASE))
                                       ? pe_mod_at(WOW64_BASE + (u64)ret_eip)
                                       : NULL;
                if (cm) {
                    kprintf("  ebp#%d 0x%08X (%s+0x%llX)\n", f, ret_eip, cm->name,
                            (WOW64_BASE + (u64)ret_eip) - cm->base);
                } else {
                    kprintf("  ebp#%d 0x%08X\n", f, ret_eip);
                }

                if (next_ebp <= (u32)(ebp - WOW64_BASE)) {
                    break;
                }

                ebp = WOW64_BASE + (u64)next_ebp;
            }
        }
    }

    proc_exit(status);
}

/* va as module+offset, or the name of a system call stub. */
static void fmt_mod_off(const Process *p, u64 va, char *out, usize cap)
{
    for (u32 i = 0; i < p->nmods; i++) {
        const Module *m = &p->mods[i];
        if (va >= m->base && va < m->base + m->size) {
            ksnprintf(out, cap, "%s+0x%llx", m->name, va - m->base);
            return;
        }
    }

    u64 ts = p->is_wow64 ? (WOW64_THUNK_BASE + THUNK_SYS_OFF) : (X64_THUNK_BASE + THUNK_SYS_OFF);
    if (va >= ts && va < ts + (u64)g_nsyscalls * 16ull) {
        u32 nr = (u32)((va - ts) / 16ull);
        ksnprintf(out, cap, "sys:%s", g_syscalls[nr].name);
        return;
    }

    ksnprintf(out, cap, "0x%llx", p->is_wow64 ? (va & 0xFFFFFFFFull) : va);
}

/* Shell command "ps"; "ps -t" adds the state and last system call of each thread. */
void proc_list_ex(int show_threads)
{
    static const char *const st[4] = {"loading", "running", "exited", "failed"};
    static const char *const tst[5] = {"free", "run", "block", "susp", "dead"};
    kprintf("  PID   STATE    TYPE     THR NAME\n");
    for (int i = 0; i < MAX_PROCS; i++) {
        const Process *p = g_procs[i];
        if (!p) {
            continue;
        }

        kprintf("  %-5u %-8s %-8s %3d %s%s\n", p->pid, st[p->state], p->gui ? "gui" : "console",
                p->nthreads, p->name, p->is_wow64 ? " (x86)" : "");

        if (!show_threads) {
            continue;
        }

        for (int s = 0; s < MAX_PROC_THREADS; s++) {
            const Thread *t = p->threads[s];
            if (!t) {
                continue;
            }

            char u_rip[48];
            fmt_mod_off(p, t->user_rip, u_rip, sizeof u_rip);
            const char *ts = (t->state >= 0 && t->state < 5) ? tst[t->state] : "?";
            u64 ch = (u64)(usize)t->chan;
            kprintf("    tid=%-4u %-5s cpu=%-5llu chan=0x%08llx %s\n", t->tid, ts, t->cpu_ticks,
                    ch & 0xFFFFFFFFull, u_rip);
        }
    }
}

void proc_list(void) { proc_list_ex(0); }
