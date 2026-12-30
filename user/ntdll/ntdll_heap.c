/* ntdll_heap.c -- the heap in user mode.
 */
#include "ntdll_int.h"

/* --------------------------------------------------- User-mode Heap */
/* Allocations <= 16 KB use 64 KB slabs divided into 23 size classes with
   per-thread caches in TEB+0x1A00 (no locks or syscalls on cache hit).
   Allocations of UHEAP_DIRECT_MIN bytes or more use VirtualAlloc directly and
   return their pages on HeapFree. The slabs and the sizes in between come from
   the kernel's coalescing heap at [0x10_0000_0000, 0x20_0000_0000)
   (_PetraKernelHeapAlloc), which also holds the kernel's own blocks (CoTaskMem,
   BSTR, FormatMessage, Gdip). Every VirtualAlloc takes one of the process's
   MAX_REGIONS (4096) region entries; the heap takes none per slab or per
   medium block, so many live blocks cannot use up the table and make the
   program's own VirtualAlloc calls fail.
   A block whose header holds UHEAP_MAGIC belongs to this heap; any other
   pointer in the kernel heap's range is a kernel heap block (its header is
   a size below 64 GB, so it can never equal UHEAP_MAGIC << 32). */

#define KHEAP_LO            0x0000001000000000ULL
#define KHEAP_HI            0x0000002000000000ULL
#define UHEAP_MAGIC         0x50484541ULL
#define UHEAP_LARGE_CLS     0xFFu
#define UHEAP_NCLASSES      23
#define UHEAP_SLAB_BYTES    65536u
#define UHEAP_TCACHE_MAX    16u
#define UHEAP_DIRECT_MIN    0x400000u
#define UHEAP_SHRINK_MIN    65536u
#define TEB_OFF_TCACHE      0x1A00u
#define TEB_OFF_SCRATCH_MSG 0x1F80u /* TEB_SCRATCH_MSG in kernel\core\pe.h */

typedef struct _UHEAP_HDR {
    ULONG64 magic_cls; /* (UHEAP_MAGIC << 32) | cls */
    ULONG64 req_size;
} UHEAP_HDR;

typedef struct _UHEAP_TCACHE {
    PVOID head[UHEAP_NCLASSES];
    USHORT count[UHEAP_NCLASSES];
    USHORT fls_armed;
} UHEAP_TCACHE;
typedef char uheap_tcache_fits_teb_assert
    [(TEB_OFF_TCACHE + sizeof(UHEAP_TCACHE) <= TEB_OFF_SCRATCH_MSG) ? 1 : -1];

static const SIZE_T g_uheap_sz[UHEAP_NCLASSES] = {16,   32,   48,   64,   80,   96,   112,  128,
                                                  160,  192,  224,  256,  320,  384,  512,  768,
                                                  1024, 1536, 2048, 3072, 4096, 8192, 16384};

static __forceinline USHORT uheap_tcache_limit(int cls)
{
    if (cls < 19) {
        return UHEAP_TCACHE_MAX; /* <= 2 KB: up to 16 blocks/thread */
    }

    if (cls < 21) {
        return 8u; /* 3..4 KB: up to 8 blocks/thread  */
    }

    return 4u; /* 8..16 KB: up to 4 blocks/thread */
}

static SRWLOCK g_uheap_lock[UHEAP_NCLASSES];
static PVOID g_uheap_free[UHEAP_NCLASSES];

typedef LPVOID(WINAPI *PFN_KHeapAlloc)(HANDLE, DWORD, SIZE_T);
typedef BOOL(WINAPI *PFN_KHeapFree)(HANDLE, DWORD, LPVOID);
typedef LPVOID(WINAPI *PFN_KHeapReAlloc)(HANDLE, DWORD, LPVOID, SIZE_T);
typedef SIZE_T(WINAPI *PFN_KHeapSize)(HANDLE, DWORD, LPCVOID);

static volatile LONG g_kheap_init = 0;
static PFN_KHeapAlloc g_pKHeapAlloc = NULL;
static PFN_KHeapFree g_pKHeapFree = NULL;
static PFN_KHeapReAlloc g_pKHeapReAlloc = NULL;
static PFN_KHeapSize g_pKHeapSize = NULL;

static void ensure_kheap_procs(void)
{
    if (g_kheap_init) {
        return;
    }

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        g_pKHeapAlloc = (PFN_KHeapAlloc)GetProcAddress(k32, "_PetraKernelHeapAlloc");
        g_pKHeapFree = (PFN_KHeapFree)GetProcAddress(k32, "_PetraKernelHeapFree");
        g_pKHeapReAlloc = (PFN_KHeapReAlloc)GetProcAddress(k32, "_PetraKernelHeapReAlloc");
        g_pKHeapSize = (PFN_KHeapSize)GetProcAddress(k32, "_PetraKernelHeapSize");
    }

    _InterlockedExchange(&g_kheap_init, 1);
}

static __forceinline int uheap_ptr_valid_range(LPCVOID p)
{
    ULONG64 a = (ULONG64)p;
    if (a >= KHEAP_LO && a < KHEAP_HI) {
        return (a & 15u) == 0u && a >= KHEAP_LO + 16u;
    }

    /* Direct VirtualAlloc blocks (UHEAP_LARGE_CLS) live in [KHEAP_HI, X64_VALLOC_END)
       and always sit at page_base + 32, so lpMem - 32 is on the same mapped page. */
    if (a >= KHEAP_HI && a < X64_VALLOC_END) {
        return (a & 0xFFFu) == 0x20u;
    }

    return 0;
}

static __forceinline int uheap_is_kernel(LPCVOID p)
{
    ULONG64 a = (ULONG64)p;
    return a >= KHEAP_LO + 16u && a < KHEAP_HI && (a & 15u) == 0u &&
           (((const UHEAP_HDR *)p)[-1].magic_cls >> 32) != UHEAP_MAGIC;
}

static LPVOID kheap_alloc(HANDLE heap, DWORD flags, SIZE_T bytes)
{
    ensure_kheap_procs();
    return g_pKHeapAlloc ? g_pKHeapAlloc(heap, flags, bytes) : NULL;
}

static __forceinline UHEAP_TCACHE *uheap_tcache(void)
{
    return (UHEAP_TCACHE *)(__readgsqword(0x30) + TEB_OFF_TCACHE);
}

BOOL WINAPI FlsSetValue(DWORD dwFlsIndex, PVOID lpFlsData);

typedef DWORD(WINAPI *PFN_FlsAlloc)(PFLS_CALLBACK_FUNCTION);
static INIT_ONCE g_uheap_fls_once = INIT_ONCE_STATIC_INIT;
static DWORD g_uheap_fls = FLS_OUT_OF_INDEXES;

void ntdll_heap_thread_detach(void)
{
    UHEAP_TCACHE *tc = uheap_tcache();
    for (int cls = 0; cls < UHEAP_NCLASSES; cls++) {
        PVOID head = tc->head[cls];
        USHORT cnt = tc->count[cls];
        tc->head[cls] = NULL;
        tc->count[cls] = 0;

        if (!head || !cnt) {
            continue;
        }

        PVOID tail = head;
        for (USHORT i = 1; i < cnt && *(PVOID *)tail; i++) {
            tail = *(PVOID *)tail;
        }
        AcquireSRWLockExclusive(&g_uheap_lock[cls]);
        *(PVOID *)tail = g_uheap_free[cls];
        g_uheap_free[cls] = head;
        ReleaseSRWLockExclusive(&g_uheap_lock[cls]);
    }
    tc->fls_armed = 0;
}

static VOID WINAPI uheap_fls_cb(PVOID lpFlsData)
{
    (void)lpFlsData;
    ntdll_heap_thread_detach();
}

static BOOL CALLBACK uheap_fls_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        PFN_FlsAlloc pFlsAlloc = (PFN_FlsAlloc)(void *)GetProcAddress(k32, "FlsAlloc");
        if (pFlsAlloc) {
            g_uheap_fls = pFlsAlloc(uheap_fls_cb);
        }
    }

    return TRUE;
}

static void uheap_arm_fls(UHEAP_TCACHE *tc)
{
    if (tc->fls_armed) {
        return;
    }

    tc->fls_armed = 1;
    DWORD saved = nt_get_last_error();
    InitOnceExecuteOnce(&g_uheap_fls_once, uheap_fls_init, NULL, NULL);

    if (g_uheap_fls != FLS_OUT_OF_INDEXES) {
        FlsSetValue(g_uheap_fls, (PVOID)1);
    }

    nt_set_last_error(saved);
}

static int uheap_class(SIZE_T sz)
{
    if (sz <= 128) {
        return (int)((sz <= 16 ? 0 : (sz - 1) >> 4));
    }

    for (int i = 8; i < UHEAP_NCLASSES; i++) {
        if (sz <= g_uheap_sz[i]) {
            return i;
        }
    }
    return -1;
}

static PVOID uheap_alloc_global(int cls)
{
    SIZE_T payload = g_uheap_sz[cls];
    SIZE_T stride = payload + 16;
    USHORT tc_lim = uheap_tcache_limit(cls);
    int refill = (cls < 21) ? 7 : 1;
    AcquireSRWLockExclusive(&g_uheap_lock[cls]);

    if (!g_uheap_free[cls]) {
        ReleaseSRWLockExclusive(&g_uheap_lock[cls]);
        SIZE_T n = UHEAP_SLAB_BYTES / stride;

        BYTE *slab = (BYTE *)kheap_alloc(GetProcessHeap(), 0, UHEAP_SLAB_BYTES);
        if (!slab) {
            return NULL;
        }

        PVOID head = NULL;
        for (SIZE_T i = 0; i < n; i++) {
            BYTE *blk = slab + i * stride;
            UHEAP_HDR *h = (UHEAP_HDR *)blk;
            h->magic_cls = (UHEAP_MAGIC << 32) | (ULONG64)(ULONG)cls;
            h->req_size = 0;
            PVOID user = blk + 16;
            *(PVOID *)user = head;
            head = user;
        }
        AcquireSRWLockExclusive(&g_uheap_lock[cls]);
        /* Link new slab chain onto global free list (find tail of slab chain = slab+16). */
        *(PVOID *)(slab + 16) = g_uheap_free[cls];
        g_uheap_free[cls] = head;
    }

    /* Refill batch into tcache in one lock acquisition. */
    UHEAP_TCACHE *tc = uheap_tcache();
    PVOID ret = g_uheap_free[cls];
    g_uheap_free[cls] = *(PVOID *)ret;
    for (int k = 0; k < refill && g_uheap_free[cls] && tc->count[cls] < tc_lim; k++) {
        PVOID b = g_uheap_free[cls];
        g_uheap_free[cls] = *(PVOID *)b;
        *(PVOID *)b = tc->head[cls];
        tc->head[cls] = b;
        tc->count[cls]++;
    }
    ReleaseSRWLockExclusive(&g_uheap_lock[cls]);

    if (tc->count[cls] > 0 && !tc->fls_armed) {
        uheap_arm_fls(tc);
    }

    return ret;
}

LPVOID WINAPI HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes)
{
    int cls = uheap_class(dwBytes);
    if (cls >= 0) {
        UHEAP_TCACHE *tc = uheap_tcache();

        PVOID p = tc->head[cls];
        if (p) {
            tc->head[cls] = *(PVOID *)p;
            tc->count[cls]--;
        } else {
            p = uheap_alloc_global(cls);
            if (!p) {
                nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
                return NULL;
            }
        }

        UHEAP_HDR *h = (UHEAP_HDR *)((BYTE *)p - 16);
        h->magic_cls = (UHEAP_MAGIC << 32) | (ULONG64)(ULONG)cls;
        h->req_size = dwBytes;

        if (dwFlags & HEAP_ZERO_MEMORY) {
            mzero(p, dwBytes);
        }

        return p;
    }

    if (dwBytes > 0x0000000F00000000ULL) {
        nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    /* > 16 KB and < 4 MB: kernel coalescing heap at exact requested size.
       >= 4 MB: direct VirtualAlloc (with kernel heap fallback). */
    SIZE_T total = (dwBytes + 32ULL + 4095ULL) & ~4095ULL;

    BYTE *base = dwBytes >= UHEAP_DIRECT_MIN
                     ? (BYTE *)VirtualAlloc(NULL, total, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)
                     : NULL;
    if (!base) {
        LPVOID p = kheap_alloc(hHeap, dwFlags, dwBytes);
        if (!p) {
            nt_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        }

        return p;
    }

    /* Large allocation: direct VirtualAlloc with 32-byte header. */
    *(ULONG64 *)base = (ULONG64)total;
    UHEAP_HDR *h = (UHEAP_HDR *)(base + 16);
    h->magic_cls = (UHEAP_MAGIC << 32) | (ULONG64)UHEAP_LARGE_CLS;
    h->req_size = dwBytes;
    return base + 32; /* VirtualAlloc already zeroes fresh pages */
}

BOOL WINAPI HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem)
{
    if (!lpMem) {
        return TRUE;
    }

    if (!uheap_ptr_valid_range(lpMem)) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    if (uheap_is_kernel(lpMem)) {
        ensure_kheap_procs();
        return g_pKHeapFree ? g_pKHeapFree(hHeap, dwFlags, lpMem) : FALSE;
    }

    UHEAP_HDR *h = (UHEAP_HDR *)((BYTE *)lpMem - 16);
    if ((h->magic_cls >> 32) != UHEAP_MAGIC) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    ULONG cls = (ULONG)(h->magic_cls & 0xFFFFFFFFULL);
    if (cls == UHEAP_LARGE_CLS) {
        h->magic_cls = 0;
        return VirtualFree((BYTE *)lpMem - 32, 0, MEM_RELEASE);
    }

    if (cls >= UHEAP_NCLASSES) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    UHEAP_TCACHE *tc = uheap_tcache();

    USHORT tc_lim = uheap_tcache_limit((int)cls);
    if (tc->count[cls] >= tc_lim) {
        /* Flush half of the tcache bucket back to the global class list. */
        USHORT flush_n = (USHORT)(tc_lim >> 1);
        if (flush_n < 1u) {
            flush_n = 1u;
        }

        PVOID batch_head = tc->head[cls];
        PVOID batch_tail = batch_head;
        for (USHORT k = 1u; k < flush_n; k++) {
            batch_tail = *(PVOID *)batch_tail;
        }
        tc->head[cls] = *(PVOID *)batch_tail;
        tc->count[cls] = (USHORT)(tc->count[cls] - flush_n);
        AcquireSRWLockExclusive(&g_uheap_lock[cls]);
        *(PVOID *)batch_tail = g_uheap_free[cls];
        g_uheap_free[cls] = batch_head;
        ReleaseSRWLockExclusive(&g_uheap_lock[cls]);
    }

    *(PVOID *)lpMem = tc->head[cls];
    tc->head[cls] = lpMem;
    tc->count[cls]++;

    if (!tc->fls_armed) {
        uheap_arm_fls(tc);
    }

    return TRUE;
}

SIZE_T WINAPI HeapSize(HANDLE hHeap, DWORD dwFlags, LPCVOID lpMem)
{
    if (!lpMem || !uheap_ptr_valid_range(lpMem)) {
        return (SIZE_T)-1;
    }

    if (uheap_is_kernel(lpMem)) {
        ensure_kheap_procs();
        return g_pKHeapSize ? g_pKHeapSize(hHeap, dwFlags, lpMem) : (SIZE_T)-1;
    }

    const UHEAP_HDR *h = (const UHEAP_HDR *)((const BYTE *)lpMem - 16);
    if ((h->magic_cls >> 32) != UHEAP_MAGIC) {
        return (SIZE_T)-1;
    }

    return (SIZE_T)h->req_size;
}

LPVOID WINAPI HeapReAlloc(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem, SIZE_T dwBytes)
{
    if (!lpMem || !uheap_ptr_valid_range(lpMem)) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    if (uheap_is_kernel(lpMem)) {
        ensure_kheap_procs();

        if (!(dwFlags & HEAP_REALLOC_IN_PLACE_ONLY) && g_pKHeapSize && g_pKHeapFree) {
            SIZE_T old_sz = g_pKHeapSize(hHeap, 0, lpMem);
            if (old_sz != (SIZE_T)-1 && dwBytes < old_sz &&
                (old_sz - dwBytes) >= UHEAP_SHRINK_MIN && dwBytes <= (old_sz >> 1)) {
                /* Large shrink: move into a right-sized block and return the old block to the
                 * kernel heap. */
                LPVOID np = HeapAlloc(hHeap, dwFlags, dwBytes);
                if (np) {
                    mcopy(np, lpMem, dwBytes);
                    g_pKHeapFree(hHeap, 0, lpMem);
                    return np;
                }
            }
        }

        return g_pKHeapReAlloc ? g_pKHeapReAlloc(hHeap, dwFlags, lpMem, dwBytes) : NULL;
    }

    UHEAP_HDR *h = (UHEAP_HDR *)((BYTE *)lpMem - 16);
    if ((h->magic_cls >> 32) != UHEAP_MAGIC) {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    ULONG cls = (ULONG)(h->magic_cls & 0xFFFFFFFFULL);
    SIZE_T old_sz = (SIZE_T)h->req_size;
    SIZE_T cap = 0;

    if (cls == UHEAP_LARGE_CLS) {
        cap = (SIZE_T)(*(const ULONG64 *)((const BYTE *)lpMem - 32) - 32ULL);
        if (!(dwFlags & HEAP_REALLOC_IN_PLACE_ONLY) && dwBytes < cap &&
            (cap - dwBytes) >= UHEAP_SHRINK_MIN && dwBytes <= (cap >> 1)) {
            /* Large shrink of direct VirtualAlloc block: reallocate smaller and release pages. */
            LPVOID np = HeapAlloc(hHeap, dwFlags, dwBytes);
            if (np) {
                mcopy(np, lpMem, old_sz < dwBytes ? old_sz : dwBytes);
                HeapFree(hHeap, 0, lpMem);
                return np;
            }
        }
    } else if (cls < UHEAP_NCLASSES) {
        cap = g_uheap_sz[cls];
    } else {
        nt_set_last_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    if (dwBytes <= cap) {
        if ((dwFlags & HEAP_ZERO_MEMORY) && dwBytes > old_sz) {
            mzero((BYTE *)lpMem + old_sz, dwBytes - old_sz);
        }

        h->req_size = dwBytes;
        return lpMem;
    }

    if (dwFlags & HEAP_REALLOC_IN_PLACE_ONLY) {
        return NULL;
    }

    LPVOID np = HeapAlloc(hHeap, dwFlags, dwBytes);
    if (!np) {
        return NULL;
    }

    mcopy(np, lpMem, old_sz < dwBytes ? old_sz : dwBytes);
    HeapFree(hHeap, 0, lpMem);
    return np;
}

HLOCAL WINAPI LocalAlloc(UINT uFlags, SIZE_T uBytes)
{
    return (HLOCAL)HeapAlloc(GetProcessHeap(), (uFlags & LMEM_ZEROINIT) ? HEAP_ZERO_MEMORY : 0,
                             uBytes ? uBytes : 1);
}

HLOCAL WINAPI LocalFree(HLOCAL hMem)
{
    if (!hMem) {
        return NULL;
    }

    return HeapFree(GetProcessHeap(), 0, (LPVOID)hMem) ? NULL : hMem;
}

SIZE_T WINAPI LocalSize(HLOCAL hMem)
{
    SIZE_T sz = HeapSize(GetProcessHeap(), 0, (LPCVOID)hMem);
    return sz == (SIZE_T)-1 ? 0 : sz;
}

HLOCAL WINAPI LocalReAlloc(HLOCAL hMem, SIZE_T uBytes, UINT uFlags)
{
    return (HLOCAL)HeapReAlloc(GetProcessHeap(), (uFlags & LMEM_ZEROINIT) ? HEAP_ZERO_MEMORY : 0,
                               (LPVOID)hMem, uBytes);
}

LPVOID WINAPI LocalLock(HLOCAL hMem) { return (LPVOID)hMem; }

BOOL WINAPI LocalUnlock(HLOCAL hMem)
{
    (void)hMem;
    return TRUE;
}

HGLOBAL WINAPI GlobalAlloc(UINT uFlags, SIZE_T dwBytes)
{
    return (HGLOBAL)LocalAlloc(uFlags, dwBytes);
}

HGLOBAL WINAPI GlobalFree(HGLOBAL hMem) { return (HGLOBAL)LocalFree((HLOCAL)hMem); }

HGLOBAL WINAPI GlobalReAlloc(HGLOBAL hMem, SIZE_T dwBytes, UINT uFlags)
{
    return (HGLOBAL)LocalReAlloc((HLOCAL)hMem, dwBytes, uFlags);
}

SIZE_T WINAPI GlobalSize(HGLOBAL hMem) { return LocalSize((HLOCAL)hMem); }

LPVOID WINAPI GlobalLock(HGLOBAL hMem) { return (LPVOID)hMem; }

BOOL WINAPI GlobalUnlock(HGLOBAL hMem)
{
    (void)hMem;
    return TRUE;
}

BOOL WINAPI HeapLock(HANDLE hHeap)
{
    (void)hHeap;
    return TRUE;
}

BOOL WINAPI HeapUnlock(HANDLE hHeap)
{
    (void)hHeap;
    return TRUE;
}

/* --------------------------------------------------- Rtl* Heap */

PVOID NTAPI RtlAllocateHeap(PVOID HeapHandle, ULONG Flags, SIZE_T Size)
{
    return HeapAlloc((HANDLE)HeapHandle, Flags, Size);
}

PVOID NTAPI RtlReAllocateHeap(PVOID HeapHandle, ULONG Flags, PVOID BaseAddress, SIZE_T Size)
{
    return HeapReAlloc((HANDLE)HeapHandle, Flags, BaseAddress, Size);
}

BOOLEAN NTAPI RtlFreeHeap(PVOID HeapHandle, ULONG Flags, PVOID BaseAddress)
{
    return (BOOLEAN)(HeapFree((HANDLE)HeapHandle, Flags, BaseAddress) != 0);
}

SIZE_T NTAPI RtlSizeHeap(PVOID HeapHandle, ULONG Flags, PVOID BaseAddress)
{
    return HeapSize((HANDLE)HeapHandle, Flags, BaseAddress);
}

PVOID NTAPI RtlCreateHeap(ULONG Flags, PVOID HeapBase, SIZE_T ReserveSize, SIZE_T CommitSize,
                          PVOID Lock, PVOID Parameters)
{
    (void)HeapBase;
    (void)Lock;
    (void)Parameters;
    return (PVOID)HeapCreate(Flags, CommitSize, ReserveSize);
}

PVOID NTAPI RtlDestroyHeap(PVOID HeapHandle)
{
    return HeapDestroy((HANDLE)HeapHandle) ? NULL : HeapHandle;
}
