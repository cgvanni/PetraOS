/* mm.c -- physical page allocator and address spaces. */
#include "kernel.h"
#include "efi.h"
#include "pe.h"

#define ADDR_MASK       0x000FFFFFFFFFF000ull /* physical address bits of an entry */
#define ADDR_2M         0x000FFFFFFFE00000ull /* physical address bits of a 2 MB page entry */
#define PAGES_2M        512ull                /* 4 KB pages in a 2 MB page (PTEs in a page table) */
#define PAGE_1G         0x40000000ull
#define PAGE_512G       0x8000000000ull
#define MEM_LO          0x100000ull /* RAM below 1 MB is never used */
#define LOW_PAGES       (LOW_END / PAGE_SIZE)
#define MMIO_VIRT       0xFFFFFE8000000000ull   /* PML4[509]: device registers (mmio_map) */
#define USER_TBL        (PTE_P | PTE_W | PTE_U) /* flags of intermediate user tables */
#define MSR_EFER        0xC0000080
#define MSR_PAT         0x277
#define CR0_WP          (1ull << 16)
#define CR4_SMEP        (1ull << 20)
#define CR4_SMAP        (1ull << 21)
#define KUSER_SHARED_VA 0x7FFE0000ull
#define PE_DOS_MAGIC    0x5A4Du
#define PE_NT_MAGIC     0x00004550u
/* Committed user memory that has no page yet: an entry without PTE_P (the
   CPU ignores its other bits) that holds the page's protection (NP_KEEP)
   and one of two software bits. With PTE_PS it stands for a whole 2 MB
   block in a PD entry. vm_fault, vm_user_ok, vm_pin and vm_user_fill give
   such pages their memory. */
#define PTE_DZ          0x400ull /* bit 10: zero-filled on first use; counted in g_charged */
#define PTE_LZ          0x800ull /* bit 11: page of a file view (s_lazy), read on first use */
#define NP_KEEP         (PTE_U | PTE_W | PTE_NX)
#define RA_PAGES        128ull /* file-view read-ahead: 512 KB, one NVMe command */
#define COMMIT_SLACK    64ull  /* pages a commit leaves uncharged, for page tables */
#define PF_P            1ull   /* #PF error code: the page was present (protection fault) */

u32 *g_fb;

/* One bit per page of RAM, set = free. Memory below 4 GB is identity mapped
   and is what the kernel itself lives in: page tables, kernel stacks, window
   surfaces, DMA buffers. There, single pages are taken from the bottom and
   multi-page runs from the top, so the two kinds fragment each other as
   little as possible. Pages for user memory come from above 4 GB first (the
   kernel reaches those through the direct map), which keeps the low part
   free for the kernel on machines with a lot of RAM. A user mapping of a
   whole aligned 2 MB block takes a free 2 MB block (512 free bits in 8
   aligned bitmap words), searched from the top down: above 4 GB first, below
   4 GB only when no single page above 4 GB is left. */
static u64 *g_bitmap;
static u64 g_npages; /* bits in the bitmap */
static u64 g_pages_total, g_pages_free;
static u64 g_lo;              /* no free page below this index */
static u64 g_hi;              /* no free page in [g_hi, LOW_PAGES) */
static u64 g_hi_free;         /* no free page in [g_hi_free, g_hi) */
static u64 g_ulo = LOW_PAGES; /* no free page in [LOW_PAGES, g_ulo) */
static u64 g_blk_lo_top;      /* no free 2 MB block below 4 GB has an index >= this */
static u64 g_blk_hi_top;      /* no free 2 MB block above 4 GB has an index >= this */
/* Commit charge: pages promised to PTE_DZ entries and not yet given. Every
   allocation except the one that backs such an entry leaves that many free
   pages untouched (room), so memory runs out at commit time, not at the
   first touch. */
static u64 g_charged;

static u64 *g_kpml4, *g_kpdpt; /* kernel address space and its PML4[0] table */
u64 g_kpml4_cr3;               /* physical CR3 of g_kpml4 (read by arch.asm NMI) */
static u8 *g_kuser_shared;     /* KUSER_SHARED_DATA page (mapped RO at 0x7FFE0000) */
u8 *mm_kuser_shared(void) { return g_kuser_shared; }
static u64 g_nx;                    /* PTE_NX if EFER.NXE is on, else 0 */
static u64 g_wc;                    /* PTE bits for write-combining, 0 if no PAT */
static u64 g_pge;                   /* PTE_G if CPUID reports PGE, else 0 */
static int g_smep;                  /* 1 if CPUID.07H:EBX[7] (SMEP) is supported */
static int g_gb_pages;              /* 1 if CPU supports 1 GB pages (PDPE1GB) */
static u64 s_mmio_next = MMIO_VIRT; /* bump allocator cursor in PML4[509] */
#define g_pml4 (this_cpu()->as)     /* this CPU's current address space */
static u64 *walk(u64 *as, u64 va, int depth, u64 tf);

/* DMA pins (vm_pin): user ranges that vm_unmap refuses to unmap. A range is
   pinned while it overlaps any entry of its address space here. */
#define MAX_DMA_PINS 8192
typedef struct DmaPin {
    u64 *as;
    u64 va;
    u64 npages;
} DmaPin;
static DmaPin s_pins[MAX_DMA_PINS];
static int s_pin_hi; /* highest used slot + 1 */

/* File views mapped by vm_map_lazy: their PTE_LZ pages are read with fill()
   on first use. gen tells a view from a later one in the same slot. */
#define MAX_LAZY 256
typedef struct VmLazy {
    u64 *as;
    u64 va, npages;
    u64 bytes; /* view size: bytes past it read as zero */
    u64 off;   /* file offset of va */
    VmFill fill;
    void *ctx;
    u32 gen;
} VmLazy;
static VmLazy s_lazy[MAX_LAZY];
static u32 s_lazy_gen;

/* Pages of a frame-giving pass (back_range) may be zeroed with the BKL
   released (BK_UNLOCK) and file-view pages may be read, which blocks
   (BK_FILE). Both only where the caller holds no state that another thread
   could change meanwhile: a fault from ring 3, the start of a system call,
   or a loop that checks the user range again afterwards (disk_io). The
   frames being zeroed or read are in no page table yet; afterwards the
   entry is looked up again and the frames are used only if it is unchanged.
   proc_exit() waits for every other thread of the process to leave before
   as_destroy(), so the address space outlives the pass. */
#define BK_UNLOCK 1
#define BK_FILE   2

typedef struct PageRun {
    u64 idx;
    u64 cnt;
} PageRun;

/* 1 if n pages can be taken without touching the commit charge. */
static int room(u64 n) { return g_pages_free >= g_charged + n; }

static void mark(u64 i, u64 n, int free)
{
    while (n) {
        u64 b = i & 63, k = 64 - b < n ? 64 - b : n;
        u64 m = (k == 64 ? ~0ull : (1ull << k) - 1) << b;

        if (free) {
            g_bitmap[i >> 6] |= m;
        } else {
            g_bitmap[i >> 6] &= ~m;
        }

        i += k;
        n -= k;
    }
}

/* Return pages [i, i + n) to the free pool and move the search hints. */
static void put_back(u64 i, u64 n)
{
    u64 blk_end = (i + n - 1) / PAGES_2M + 1; /* index of the 2 MB block after the last page */
    mark(i, n, 1);
    g_pages_free += n;

    if (i < LOW_PAGES) {
        u64 t = blk_end < LOW_PAGES / PAGES_2M ? blk_end : LOW_PAGES / PAGES_2M;
        u64 hi = i + n < g_hi ? i + n : g_hi;

        if (i < g_lo) {
            g_lo = i;
        }

        if (hi > g_hi_free) {
            g_hi_free = hi;
        }

        if (t > g_blk_lo_top) {
            g_blk_lo_top = t;
        }
    }

    if (i + n > LOW_PAGES) {
        u64 u = i > LOW_PAGES ? i : LOW_PAGES;
        if (u < g_ulo) {
            g_ulo = u;
        }

        if (blk_end > g_blk_hi_top) {
            g_blk_hi_top = blk_end;
        }
    }
}

/* First free page with index in [from, to), taken; ~0 if there is none. */
static u64 take_first(u64 from, u64 to)
{
    for (u64 w = from >> 6; w < (to + 63) >> 6; w++) {
        unsigned long b;

        if (!_BitScanForward64(&b, g_bitmap[w])) {
            continue;
        }

        g_bitmap[w] &= ~(1ull << b);
        g_pages_free--;
        return w * 64 + b;
    }
    return ~0ull;
}

void *page_alloc(void)
{
    if (!room(1)) {
        return NULL;
    }

    u64 i = take_first(g_lo, g_hi);
    if (i == ~0ull) {
        return NULL;
    }

    g_lo = i + 1;
    __stosq((u64 *)(i * PAGE_SIZE), 0, PAGE_SIZE / 8);
    return (void *)(i * PAGE_SIZE);
}

void page_free(void *p) { pages_free(p, 1); }

/* The highest run of n free pages below g_hi_free: scanned downwards a bitmap
   word at a time, bit by bit only in words that are partly free. */
void *pages_alloc(u64 n, int zero)
{
    u64 top = g_hi_free; /* end of the free run being followed */
    u64 i = ~0ull;
    int saw_free = 0;

    if (!n || !room(n)) {
        return NULL;
    }

    for (u64 w = (g_hi_free + 63) / 64; w-- > MEM_LO / PAGE_SIZE / 64 && i == ~0ull;) {
        u64 bits = g_bitmap[w];
        if (bits == ~0ull) { /* bits at and above g_hi are never set */
            saw_free = 1;

            if (top - w * 64 >= n) {
                i = top - n;
            }

            continue;
        }

        if (!bits) {
            top = w * 64;

            if (!saw_free) {
                g_hi_free = top;
            }

            continue;
        }

        saw_free = 1;
        for (int b = 63; b >= 0; b--) {
            if (!((bits >> b) & 1)) {
                top = w * 64 + (u64)b;
            } else if (top - (w * 64 + (u64)b) >= n) {
                i = top - n;
                break;
            }
        }
    }

    if (i == ~0ull) {
        return NULL;
    }

    mark(i, n, 0);
    g_pages_free -= n;

    if (zero) {
        __stosq((u64 *)(i * PAGE_SIZE), 0, n * (PAGE_SIZE / 8));
    }

    return (void *)(i * PAGE_SIZE);
}

void pages_free(void *p, u64 n) { put_back((u64)p / PAGE_SIZE, n); }

/* Allocate npages physically contiguous pages aligned to align_pages (power of 2)
   within page index range [lo, hi). Returns starting page index, or ~0ull. */
static u64 alloc_run_aligned(u64 lo, u64 hi, u64 npages, u64 align_pages)
{
    if (!npages || !align_pages || (align_pages & (align_pages - 1)) || hi < lo + npages) {
        return ~0ull;
    }

    u64 base = (hi - npages) & ~(align_pages - 1);
    while (base >= lo) {
        u64 p = base + npages;
        int ok = 1;
        while (p > base) {
            p--;

            if ((p & 63) == 63 && p >= base + 63 && g_bitmap[p >> 6] == ~0ull) {
                p -= 63;
                continue;
            }

            if (!((g_bitmap[p >> 6] >> (p & 63)) & 1ull)) {
                ok = 0;
                break;
            }
        }

        if (ok) {
            mark(base, npages, 0);
            g_pages_free -= npages;
            return base;
        }

        if (p < npages) {
            break;
        }

        u64 next = (p - npages) & ~(align_pages - 1);
        if (next >= base) {
            if (base < align_pages) {
                break;
            }

            next = base - align_pages;
        }

        base = next;
    }
    return ~0ull;
}

void *dma_alloc(u64 npages, u64 align_pages, u32 flags, u64 *phys_out)
{
    if (phys_out) {
        *phys_out = 0;
    }

    if (!npages || !align_pages || (align_pages & (align_pages - 1)) || !room(npages)) {
        return NULL;
    }

    u64 idx = ~0ull;

    if ((flags & DMA_HIGH) && !(flags & DMA_LOW4G) && g_npages > LOW_PAGES) {
        idx = alloc_run_aligned(LOW_PAGES, g_npages, npages, align_pages);
    }

    if (idx == ~0ull) {
        idx = alloc_run_aligned(MEM_LO / PAGE_SIZE, g_hi, npages, align_pages);
    }

    if (idx == ~0ull) {
        return NULL;
    }

    u64 phys = idx * PAGE_SIZE;
    void *va = idx >= LOW_PAGES ? (void *)(DMAP_BASE + phys) : (void *)phys;

    if (flags & DMA_ZERO) {
        __stosq((u64 *)va, 0, npages * (PAGE_SIZE / 8));
    }

    if (phys_out) {
        *phys_out = phys;
    }

    return va;
}

void dma_free(void *va, u64 npages)
{
    if (!va || !npages) {
        return;
    }

    u64 a = (u64)va;
    u64 phys = a >= DMAP_BASE ? a - DMAP_BASE : a;

    u64 idx = phys / PAGE_SIZE;
    if (idx + npages > g_npages) {
        return;
    }

    put_back(idx, npages);
}

/* Take up to n unzeroed user pages in at most max_runs physically contiguous
   runs (above 4 GB first, then below). Returns total pages taken. */
static u64 take_upages(PageRun *runs, u32 max_runs, u64 n, u32 *nruns_out)
{
    u64 done = 0;
    u32 nr = 0;
    while (done < n && nr < max_runs && g_ulo < g_npages) {
        u64 i = take_first(g_ulo, g_npages), k = 1;
        if (i == ~0ull) {
            g_ulo = g_npages;
            break;
        }

        while (done + k < n && i + k < g_npages &&
               ((g_bitmap[(i + k) >> 6] >> ((i + k) & 63)) & 1)) {
            k++;
        }
        mark(i + 1, k - 1, 0);
        g_pages_free -= k - 1;
        g_ulo = i + k;
        runs[nr].idx = i;
        runs[nr].cnt = k;
        nr++;
        done += k;
    }
    while (done < n && nr < max_runs) {
        u64 i = take_first(g_lo, g_hi), k = 1;
        if (i == ~0ull) {
            break;
        }

        while (done + k < n && i + k < g_hi && ((g_bitmap[(i + k) >> 6] >> ((i + k) & 63)) & 1)) {
            k++;
        }
        mark(i + 1, k - 1, 0);
        g_pages_free -= k - 1;
        g_lo = i + k;
        runs[nr].idx = i;
        runs[nr].cnt = k;
        nr++;
        done += k;
    }
    *nruns_out = nr;
    return done;
}

/* Fill the n entries at e with fresh zeroed user pages and the entry flags
   f. Pages come from above 4 GB while there are any (taken in physically
   consecutive runs, each zeroed with one store string), then from below.
   Each page is zeroed before its entry is written: another thread of the
   process may use the entry as soon as it exists. Returns the number of
   entries filled, less than n only if memory runs out. */
static u64 upages_fill(u64 *e, u64 n, u64 f)
{
    u64 done = 0;

    if (!room(n)) {
        n = g_pages_free > g_charged ? g_pages_free - g_charged : 0;
    }

    while (done < n && g_ulo < g_npages) {
        u64 i = take_first(g_ulo, g_npages), k = 1;
        if (i == ~0ull) {
            g_ulo = g_npages;
            break;
        }

        while (done + k < n && i + k < g_npages &&
               ((g_bitmap[(i + k) >> 6] >> ((i + k) & 63)) & 1)) {
            k++;
        }
        mark(i + 1, k - 1, 0);
        g_pages_free -= k - 1;
        g_ulo = i + k;
        __stosq((u64 *)(DMAP_BASE + i * PAGE_SIZE), 0, k * (PAGE_SIZE / 8));
        for (u64 j = 0; j < k; j++) {
            e[done + j] = (i + j) * PAGE_SIZE | f;
        }
        done += k;
    }
    for (; done < n; done++) {
        u64 *p = page_alloc();
        if (!p) {
            break;
        }

        e[done] = (u64)p | f;
    }
    return done;
}

/* The free 2 MB block with the highest index in [lo, *top), taken; ~0 if
   there is none. *top is lowered to what the search has shown to be used. */
static u64 take_block(u64 *top, u64 lo)
{
    for (u64 b = *top; b-- > lo;) {
        const u64 *w = &g_bitmap[b * (PAGES_2M / 64)];
        if ((w[0] & w[1] & w[2] & w[3] & w[4] & w[5] & w[6] & w[7]) == ~0ull) {
            mark(b * PAGES_2M, PAGES_2M, 0);
            g_pages_free -= PAGES_2M;
            *top = b;
            return b * PAGES_2M;
        }
    }

    if (*top > lo) {
        *top = lo;
    }

    return ~0ull;
}

/* An unzeroed 2 MB block for a user mapping: its physical address, 0 if none. */
static u64 take_ublock(void)
{
    u64 i = take_block(&g_blk_hi_top, LOW_PAGES / PAGES_2M);
    if (i == ~0ull && g_ulo >= g_npages) {
        i = take_block(&g_blk_lo_top, 0);
    }

    return i == ~0ull ? 0 : i * PAGE_SIZE;
}

/* A zeroed 2 MB block for a user mapping: its physical address, 0 if none. */
static u64 ublock_alloc(void)
{
    if (!room(PAGES_2M)) {
        return 0;
    }

    u64 phys = take_ublock();
    if (!phys) {
        return 0;
    }

    __stosq((u64 *)mm_phys_to_va(phys), 0, PAGES_2M * (PAGE_SIZE / 8));
    return phys;
}

static void zero_run_unlocked(u64 phys, u64 npages)
{
    bkl_unlock();
    _enable();
    __stosq((u64 *)mm_phys_to_va(phys), 0, npages * (PAGE_SIZE / 8));
    _disable();
    bkl_lock();
}

void *mm_phys_to_va(u64 phys) { return phys < LOW_END ? (void *)phys : (void *)(DMAP_BASE + phys); }

u64 mm_free_pages(void) { return g_pages_free; }
u64 mm_charged_pages(void) { return g_charged; }
u64 mm_total_pages(void) { return g_pages_total; }

/* Entry for va at depth 0 (PML4E) .. 3 (PTE) in address space as. A missing
   intermediate table is created with flags tf, or NULL is returned when tf
   is 0 (or no memory). Never called below an entry that maps a large page. */
static u64 *walk(u64 *as, u64 va, int depth, u64 tf)
{
    u64 *t = as;
    for (int lvl = 0; lvl < depth; lvl++) {
        u64 *e = &t[(va >> (39 - 9 * lvl)) & 511];
        if (!(*e & PTE_P)) {
            u64 *nt;

            if (!tf || (nt = page_alloc()) == NULL) {
                return NULL;
            }

            *e = (u64)nt | tf;
        }

        t = (u64 *)(*e & ADDR_MASK);
    }
    return &t[(va >> (39 - 9 * depth)) & 511];
}

/* User mappings are 4 KB pages in page tables, or 2 MB pages: a PD entry with
   PTE_PS (bit 7, which is PAT in a 4 KB entry and never set there). The
   functions below go through a range one PD entry at a time.
   pd_entry: the PD entry of user address va in address space as, or NULL if
   the PML4 or PDPT entry above it is missing. *span is set to the number of
   pages from va to the end of what that entry (or the missing one) covers. */
static u64 *pd_entry(u64 *as, u64 va, u64 *span)
{
    u64 e = as[(va >> 39) & 511];
    if (!(e & PTE_P)) {
        *span = (PAGE_512G - (va & (PAGE_512G - 1))) / PAGE_SIZE;
        return NULL;
    }

    e = ((u64 *)(e & ADDR_MASK))[(va >> 30) & 511];
    if (!(e & PTE_P)) {
        *span = (PAGE_1G - (va & (PAGE_1G - 1))) / PAGE_SIZE;
        return NULL;
    }

    *span = PAGES_2M - ((va >> 12) & 511);
    return &((u64 *)(e & ADDR_MASK))[(va >> 21) & 511];
}

/* The PTE of va in the page table that the PD entry pde points to. */
static u64 *pt_entry(u64 pde, u64 va) { return &((u64 *)(pde & ADDR_MASK))[(va >> 12) & 511]; }

static u64 pte_flags(u64 flags) { return PTE_P | PTE_U | (flags & (PTE_W | g_nx)); }

/* va page aligned and [va, va + npages pages) inside [USER_MIN, USER_MAX). */
static int range_ok(u64 va, u64 npages)
{
    return !(va & (PAGE_SIZE - 1)) && va >= USER_MIN && va <= USER_MAX &&
           npages <= (USER_MAX - va) / PAGE_SIZE;
}

/* Ensure the 2 MB PD entry covering va in g_kpml4 is backed by a 4 KB page
   table, splitting a 2 MB large-page PDE if needed. Returns the PTE pointer
   for va, or NULL if unmapped or out of memory. Sibling entries keep the
   existing PDE attributes (such as PTE_G and g_nx) without PTE_PS. */
static u64 *kernel_split_4k(u64 va)
{
    u64 *d = walk(g_kpml4, va, 2, 0);
    if (!d || !(*d & PTE_P)) {
        return NULL;
    }

    if (*d & PTE_PS) {
        u64 x = *d;

        u64 *pt = page_alloc();
        if (!pt) {
            return NULL;
        }

        u64 base = x & ADDR_2M;
        u64 fl = x & ~(ADDR_MASK | PTE_PS);
        for (u64 k = 0; k < PAGES_2M; k++) {
            pt[k] = (base + k * PAGE_SIZE) | fl;
        }
        _WriteBarrier();
        *d = (u64)pt | PTE_P | PTE_W;
    }

    return pt_entry(*d, va);
}

/* Apply W^X 4 KB page permissions to the running kernel PE32+ image in both
   the 0..4 GB identity map (no PTE_G) and DMAP_BASE + 0..4 GB (with g_pge,
   used by WoW64 trap and syscall stubs while CR3 = wow64_as). */
static void mm_protect_kernel_image(void)
{
    u64 base = g_boot.kernel_base;

    u64 sz = g_boot.kernel_size;
    if (!base || (base & (PAGE_SIZE - 1)) || sz < 0x40 || base > LOW_END || sz > LOW_END - base) {
        panic("mm: invalid kernel image bounds");
    }

    const u8 *img = (const u8 *)base;

    u16 dos_magic = (u16)((u16)img[0] | ((u16)img[1] << 8));
    if (dos_magic != PE_DOS_MAGIC) {
        panic("mm: invalid kernel DOS header");
    }

    u64 e_lfanew = (u64)(*(const u32 *)(img + 0x3C));
    if (e_lfanew > sz || sz - e_lfanew < 4ull + (u64)IMAGE_SIZEOF_FILE_HEADER) {
        panic("mm: invalid kernel PE header offset");
    }

    if (*(const u32 *)(img + e_lfanew) != PE_NT_MAGIC) {
        panic("mm: invalid kernel PE signature");
    }

    const FileHdr *fh = (const FileHdr *)(img + e_lfanew + 4);
    u64 nsec = fh->NumberOfSections;
    u64 opt_sz = fh->SizeOfOptionalHeader;

    u64 hdr_end = e_lfanew + 4ull + (u64)IMAGE_SIZEOF_FILE_HEADER;
    if (opt_sz < (u64)OPT64_FIXED || opt_sz > sz - hdr_end) {
        panic("mm: invalid kernel PE optional header size");
    }

    if (*(const u16 *)(img + hdr_end) != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        panic("mm: kernel image is not PE32+");
    }

    u64 sec_off = hdr_end + opt_sz;
    if (!nsec || nsec > 64 || nsec > (sz - sec_off) / (u64)IMAGE_SIZEOF_SECTION_HEADER) {
        panic("mm: invalid kernel PE section table");
    }

    const SecHdr *secs = (const SecHdr *)(img + sec_off);
    u64 img_end = (sz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    for (u64 off = 0; off < img_end; off += PAGE_SIZE) {
        u64 page_lo = off;
        u64 page_hi = off + PAGE_SIZE;
        int has_exec = 0, has_write = 0;

        for (u64 i = 0; i < nsec; i++) {
            u64 sec_lo = secs[i].VirtualAddress;

            u64 span = secs[i].VirtualSize;
            if (secs[i].SizeOfRawData > span) {
                span = secs[i].SizeOfRawData;
            }

            if (!span || sec_lo >= img_end) {
                continue;
            }

            u64 sec_hi = span > img_end - sec_lo ? img_end : sec_lo + span;
            if (page_lo < sec_hi && page_hi > sec_lo) {
                if (secs[i].Characteristics & IMAGE_SCN_MEM_WRITE) {
                    has_write = 1;
                }

                if (secs[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) {
                    has_exec = 1;
                }
            }
        }

        /* Never map a page writable and executable at the same time. */
        u64 flags;

        if (has_write) {
            flags = PTE_P | PTE_W | g_nx;
        } else if (has_exec) {
            flags = PTE_P;
        } else {
            flags = PTE_P | g_nx;
        }

        u64 phys = base + off;
        if (phys != KUSER_SHARED_VA) {
            u64 *id_pte = kernel_split_4k(phys);
            if (!id_pte) {
                panic("mm: out of memory protecting kernel identity map");
            }

            *id_pte = phys | flags;
        }

        u64 *dm_pte = kernel_split_4k(DMAP_BASE + phys);
        if (!dm_pte) {
            panic("mm: out of memory protecting kernel direct map");
        }

        *dm_pte = phys | flags | g_pge;
    }
}

void mm_set_kernel_exec(u64 phys, int exec)
{
    if ((phys & (PAGE_SIZE - 1)) || phys >= LOW_END || phys == KUSER_SHARED_VA) {
        return;
    }

    u64 *pte = kernel_split_4k(phys);
    if (!pte) {
        return;
    }

    *pte = phys | (exec ? PTE_P : (PTE_P | PTE_W | g_nx));
    __invlpg((void *)phys);

    if (cpu_count() > 1) {
        cpu_tlb_shootdown(NULL);
    }
}

int mm_smep_enabled(void) { return (__readcr4() & CR4_SMEP) != 0; }

u64 mm_kernel_pte(u64 va)
{
    if (!g_kpml4) {
        return 0;
    }

    u64 e = g_kpml4[(va >> 39) & 511];
    if (!(e & PTE_P)) {
        return 0;
    }

    u64 *t = (u64 *)(e & ADDR_MASK);

    e = t[(va >> 30) & 511];
    if (!(e & PTE_P)) {
        return 0;
    }

    if (e & PTE_PS) {
        return e;
    }

    t = (u64 *)(e & ADDR_MASK);

    e = t[(va >> 21) & 511];
    if (!(e & PTE_P)) {
        return 0;
    }

    if (e & PTE_PS) {
        return e;
    }

    t = (u64 *)(e & ADDR_MASK);

    e = t[(va >> 12) & 511];
    if (!(e & PTE_P)) {
        return 0;
    }

    return e;
}

void mm_init(void)
{
    u64 top = 0, need, at = 0;
    int r[4];

    if (g_boot.kernel_base + g_boot.kernel_size > LOW_END) {
        panic("mm: the kernel was loaded above 4 GB");
    }

    /* The page bitmap covers everything up to the end of the highest free
       region and is carved out of the first free region below 4 GB that
       can hold it (1 bit per page: 32 KB per GB of RAM). */
    for (u64 off = 0; off + sizeof(EfiMemDesc) <= g_boot.mmap_size; off += g_boot.mmap_desc_size) {
        const EfiMemDesc *d = (const EfiMemDesc *)(g_boot.mmap + off);
        if (d->type == EfiConventionalMemory && d->phys_start + d->num_pages * PAGE_SIZE > top) {
            top = d->phys_start + d->num_pages * PAGE_SIZE;
        }
    }
    g_npages = (top / PAGE_SIZE + 63) & ~63ull;
    need = (g_npages / 8 + PAGE_SIZE - 1) / PAGE_SIZE;
    for (u64 off = 0; !at && off + sizeof(EfiMemDesc) <= g_boot.mmap_size;
         off += g_boot.mmap_desc_size) {
        const EfiMemDesc *d = (const EfiMemDesc *)(g_boot.mmap + off);

        u64 lo = d->phys_start < MEM_LO ? MEM_LO : d->phys_start,
            hi = d->phys_start + d->num_pages * PAGE_SIZE;
        if (d->type == EfiConventionalMemory && hi <= LOW_END && lo < hi &&
            hi - lo >= need * PAGE_SIZE) {
            at = lo;
        }
    }

    if (!at) {
        panic("mm: no room for the page bitmap (%llu pages)", need);
    }

    g_bitmap = (u64 *)at;
    memset(g_bitmap, 0, need * PAGE_SIZE);

    /* Free = EfiConventionalMemory from 1 MB up, minus the bitmap itself. */
    for (u64 off = 0; off + sizeof(EfiMemDesc) <= g_boot.mmap_size; off += g_boot.mmap_desc_size) {
        const EfiMemDesc *d = (const EfiMemDesc *)(g_boot.mmap + off);
        if (d->type != EfiConventionalMemory) {
            continue;
        }

        u64 lo = (d->phys_start + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        u64 hi = d->phys_start + d->num_pages * PAGE_SIZE;

        if (lo < MEM_LO) {
            lo = MEM_LO;
        }

        if (lo >= hi) {
            continue;
        }

        u64 n = (hi - lo) / PAGE_SIZE;
        mark(lo / PAGE_SIZE, n, 1);
        g_pages_total += n;

        if (hi <= LOW_END && hi / PAGE_SIZE > g_hi) {
            g_hi = hi / PAGE_SIZE;
        } else if (lo < LOW_END && hi > LOW_END) {
            g_hi = LOW_PAGES;
        }
    }
    mark(at / PAGE_SIZE, need, 0);
    g_pages_total -= need;
    /* Reserve physical page 0x7FFE0000 so the kernel allocator never hands out
       the identity VA where Windows KUSER_SHARED_DATA is mapped for user mode. */
    {
        u64 kp = 0x7FFE0000ull / PAGE_SIZE;
        if (kp < g_npages && ((g_bitmap[kp >> 6] >> (kp & 63)) & 1ull)) {
            mark(kp, 1, 0);
            g_pages_total--;
        }
    }
    g_pages_free = g_pages_total;
    g_lo = MEM_LO / PAGE_SIZE;
    g_hi_free = g_hi;
    g_blk_lo_top = g_hi / PAGES_2M;
    g_blk_hi_top = g_npages / PAGES_2M;

    if (g_pages_free < 64) {
        panic("mm: only %llu free pages", g_pages_free);
    }

    __cpuid(r, 0x80000001);
    g_gb_pages = (r[3] >> 26) & 1; /* EDX bit 26: 1 GB pages */
    int gb_pages = g_gb_pages;

    if (r[3] & (1 << 20)) { /* EDX bit 20: NX */
        g_nx = PTE_NX;
    }

    /* Write-combining for the framebuffer (PAT) and global pages (PGE) for the
       permanent kernel mappings (identity 0..4 GB, direct map, framebuffer).
       MMIO_VIRT is not global so mmio_unmap's CR3-reload shootdown flushes it. */
    __cpuid(r, 1);

    if (r[3] & (1 << 16)) { /* EDX bit 16: PAT */
        g_wc = PTE_PWT;
    }

    if (r[3] & (1 << 13)) { /* EDX bit 13: PGE */
        g_pge = PTE_G;
    }

    __cpuid(r, 0);

    if ((u32)r[0] >= 7u) {
        __cpuidex(r, 7, 0);

        if ((u32)r[1] & (1u << 7)) { /* EBX bit 7: SMEP */
            g_smep = 1;
        }
    }

    /* PML4[0] -> PDPT; PDPT[0..3] -> PDs of 2 MB supervisor pages = identity
       0..4 GB (RW + NX by default; mm_protect_kernel_image() sets RX/RO on
       kernel image pages). PML4[0] carries U|W because PDPT[4..511] (4..512 GB)
       is user space; the kernel PDPT entries lack U, which keeps 0..4 GB
       supervisor. Do not set PTE_G on 0..4 GB: WoW64 shadow CR3 maps 32-bit
       user space at 0..4 GB, and CR3 writes never flush global TLB entries.
       Upper-half DMAP_BASE and FB_VIRT remain global (PTE_G). */
    g_kpml4 = page_alloc();
    g_kpdpt = page_alloc();
    g_kpml4[0] = (u64)g_kpdpt | USER_TBL;
    for (u64 i = 0; i < 4; i++) {
        u64 *pd = page_alloc();
        g_kpdpt[i] = (u64)pd | PTE_P | PTE_W;
        for (u64 j = 0; j < 512; j++) {
            pd[j] = (i * 512 + j) * PAGE_2M | PTE_P | PTE_W | PTE_PS | g_nx;
        }
    }

    /* Map Windows KUSER_SHARED_DATA read-only at 0x7FFE0000 (shared across all
       address spaces). Split only PDPT[1] -> PD[511] (0x7FE00000..0x7FFFFFFF)
       into 4 KB pages and set PTE_U only along the path to PT[480], keeping
       the remaining 511 pages in that 2 MB block and all other 0..4 GB
       identity pages strictly supervisor-only and non-executable. */
    g_kuser_shared = page_alloc();
    if (g_kuser_shared) {
        u64 *pd1 = (u64 *)(g_kpdpt[1] & ADDR_MASK);

        u64 *pt = page_alloc();
        if (pt) {
            for (u64 k = 0; k < 512; k++) {
                pt[k] = (0x7FE00000ull + k * PAGE_SIZE) | PTE_P | PTE_W | g_nx;
            }
            pt[480] = (u64)g_kuser_shared | PTE_P | PTE_U | g_nx;
            pd1[511] = (u64)pt | PTE_P | PTE_W | PTE_U;
            g_kpdpt[1] |= PTE_U;
        }

        *(u32 *)(g_kuser_shared + 0x004) =
            0x01000000u; /* TickCountMultiplier (1 ms per tick, HZ=1000) */
        *(u32 *)(g_kuser_shared + 0x260) = 19045u; /* NtBuildNumber */
        *(u32 *)(g_kuser_shared + 0x264) = 1u;     /* NtProductWinNt */
        *(u8 *)(g_kuser_shared + 0x268) = 1u;      /* ProductTypeIsValid */
        *(u16 *)(g_kuser_shared + 0x26A) =
            PROCESSOR_ARCHITECTURE_AMD64;       /* NativeProcessorArchitecture */
        *(u32 *)(g_kuser_shared + 0x26C) = 10u; /* NtMajorVersion */
        *(u32 *)(g_kuser_shared + 0x270) = 0u;  /* NtMinorVersion */
        {
            u8 *pf = g_kuser_shared + 0x274; /* ProcessorFeatures[64] */
            int r0[4] = {0, 0, 0, 0}, r1[4] = {0, 0, 0, 0}, r7[4] = {0, 0, 0, 0};
            __cpuid(r0, 0);
            __cpuid(r1, 1);

            if (r0[0] >= 7) {
                __cpuidex(r7, 7, 0);
            }

            u64 xcr0 = cpu_xcr0();
            pf[PF_COMPARE_EXCHANGE_DOUBLE] = (u8)(((u32)r1[3] >> 8) & 1u);
            pf[PF_MMX_INSTRUCTIONS_AVAILABLE] = (u8)(((u32)r1[3] >> 23) & 1u);
            pf[PF_XMMI_INSTRUCTIONS_AVAILABLE] = 1u; /* SSE */
            pf[PF_RDTSC_INSTRUCTION_AVAILABLE] = 1u;
            pf[PF_PAE_ENABLED] = 1u;
            pf[PF_XMMI64_INSTRUCTIONS_AVAILABLE] = 1u; /* SSE2 */
            pf[PF_NX_ENABLED] = g_nx ? 1u : 0u;
            pf[PF_SSE3_INSTRUCTIONS_AVAILABLE] = (u8)((u32)r1[2] & 1u);
            pf[PF_COMPARE_EXCHANGE128] = (u8)(((u32)r1[2] >> 13) & 1u);
            pf[PF_XSAVE_ENABLED] = xcr0 ? 1u : 0u;
            pf[PF_FASTFAIL_AVAILABLE] = 1u;
            pf[PF_SSSE3_INSTRUCTIONS_AVAILABLE] = (u8)(((u32)r1[2] >> 9) & 1u);
            pf[PF_SSE4_1_INSTRUCTIONS_AVAILABLE] = (u8)(((u32)r1[2] >> 19) & 1u);
            pf[PF_SSE4_2_INSTRUCTIONS_AVAILABLE] = (u8)(((u32)r1[2] >> 20) & 1u);
            pf[PF_AVX_INSTRUCTIONS_AVAILABLE] =
                ((xcr0 & (XCR0_SSE | XCR0_AVX)) == (XCR0_SSE | XCR0_AVX)) ? 1u : 0u;
            pf[PF_AVX2_INSTRUCTIONS_AVAILABLE] =
                (r0[0] >= 7 && (xcr0 & (XCR0_SSE | XCR0_AVX)) == (XCR0_SSE | XCR0_AVX) &&
                 (((u32)r7[1] >> 5) & 1u))
                    ? 1u
                    : 0u;
            pf[PF_AVX512F_INSTRUCTIONS_AVAILABLE] = (r0[0] >= 7 &&
                                                     (xcr0 & (XCR0_SSE | XCR0_AVX | XCR0_AVX512)) ==
                                                         (XCR0_SSE | XCR0_AVX | XCR0_AVX512) &&
                                                     (((u32)r7[1] >> 16) & 1u))
                                                        ? 1u
                                                        : 0u;
        }
        *(i64 *)(g_kuser_shared + 0x300) = 1000000ll; /* QpcFrequency (1 MHz, matches QPF) */
        *(u32 *)(g_kuser_shared + 0x3C0) = 1u;        /* ActiveProcessorCount (updated on tick) */
    }

    /* The upper half of every address space is the kernel's and is the same
       in all of them: as_create() copies PML4[256..511], so every entry
       used there must exist from now on.
       Direct map of 0..4 GB (RW + NX global pages by default;
       mm_protect_kernel_image() maps kernel .text RX so WoW64 trap/syscall
       entries execute safely while CR3 = wow64_as), plus RAM above 4 GB. */
    for (u64 i = 0; i < 4; i++) {
        u64 *pd = page_alloc();
        *walk(g_kpml4, DMAP_BASE + i * PAGE_1G, 1, PTE_P | PTE_W) = (u64)pd | PTE_P | PTE_W;
        for (u64 j = 0; j < 512; j++) {
            pd[j] = (i * 512 + j) * PAGE_2M | PTE_P | PTE_W | PTE_PS | g_nx | g_pge;
        }
    }
    for (u64 phys = LOW_END; phys < top; phys += gb_pages ? PAGE_1G : PAGE_2M) {
        *walk(g_kpml4, DMAP_BASE + phys, gb_pages ? 1 : 2, PTE_P | PTE_W) =
            phys | PTE_P | PTE_W | PTE_PS | g_nx | g_pge;
    }
    walk(g_kpml4, MMIO_VIRT, 1, PTE_P | PTE_W); /* PML4[509] and its table, filled by mmio_map */
    g_kpml4_cr3 = (u64)g_kpml4;

    /* Framebuffer at FB_VIRT (PML4[510]), supervisor 2 MB non-executable pages. */
    if (g_boot.fb_base) {
        u64 phys = g_boot.fb_base & ~(PAGE_2M - 1);
        u64 end = g_boot.fb_base + (u64)g_boot.fb_pitch * g_boot.fb_height * 4;
        for (u64 off = 0; phys + off < end; off += PAGE_2M) {
            *walk(g_kpml4, FB_VIRT + off, 2, PTE_P | PTE_W) =
                (phys + off) | PTE_P | PTE_W | PTE_PS | g_wc | g_nx | g_pge;
        }
        g_fb = (u32 *)(FB_VIRT + (g_boot.fb_base & (PAGE_2M - 1)));
    }

    mm_protect_kernel_image();
    mm_init_cpu();
}

/* Per-CPU part: paging features and the kernel address space. */
void mm_init_cpu(void)
{
    if (g_nx) {
        __writemsr(MSR_EFER, __readmsr(MSR_EFER) | EFER_NXE);
    }

    if (g_wc) {
        __writemsr(MSR_PAT, (__readmsr(MSR_PAT) & ~0xFF00ull) | 0x0100);
    }

    __writecr0(__readcr0() | CR0_WP);
    /* SMAP off so the kernel may touch user pages. Turning PGE off around the
       CR3 load flushes any global TLB entries the firmware left, then PGE and
       SMEP are enabled once g_kpml4 is active. */
    u64 cr4 = __readcr4() & ~CR4_SMAP;
    __writecr4(cr4 & ~CR4_PGE);
    g_pml4 = g_kpml4;
    __writecr3((u64)g_kpml4);

    if (g_pge) {
        cr4 |= CR4_PGE;
    }

    if (g_smep) {
        cr4 |= CR4_SMEP;
    }

    __writecr4(cr4);
}

static int table_empty(const u64 *t)
{
    for (int i = 0; i < 512; i++) {
        if (t[i] & PTE_P) {
            return 0;
        }
    }
    return 1;
}

static void *mmio_map_flags(u64 phys, u64 size, u64 cache_bits)
{
    const u64 mmio_end = MMIO_VIRT + PAGE_512G; /* PML4[509]: 512 GB */

    if (!size) {
        return NULL;
    }

    u64 p = phys & ~(PAGE_SIZE - 1);

    u64 end = (phys + size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (end <= p) {
        return NULL;
    }

    u64 span = end - p;
    int use_1g = g_gb_pages && span >= PAGE_1G && !(p & (PAGE_1G - 1));
    int use_2m = !use_1g && span >= PAGE_2M && !(p & (PAGE_2M - 1));
    u64 old_next = s_mmio_next;

    u64 va = use_1g   ? ((s_mmio_next + PAGE_1G - 1) & ~(PAGE_1G - 1))
             : use_2m ? ((s_mmio_next + PAGE_2M - 1) & ~(PAGE_2M - 1))
                      : s_mmio_next;
    if (va < MMIO_VIRT || va + span + PAGE_SIZE > mmio_end || va + span < va) {
        return NULL;
    }

    u64 cur = va;

    if (use_1g) {
        while (p + PAGE_1G <= end) {
            u64 *e = walk(g_kpml4, cur, 1, PTE_P | PTE_W);
            if (!e) {
                goto oom;
            }

            *e = p | PTE_P | PTE_W | PTE_PS | cache_bits | g_nx;
            p += PAGE_1G;
            cur += PAGE_1G;
        }
    }

    if (use_1g || use_2m) {
        while (p + PAGE_2M <= end) {
            u64 *e = walk(g_kpml4, cur, 2, PTE_P | PTE_W);
            if (!e) {
                goto oom;
            }

            *e = p | PTE_P | PTE_W | PTE_PS | cache_bits | g_nx;
            p += PAGE_2M;
            cur += PAGE_2M;
        }
    }

    while (p < end) {
        u64 *e = walk(g_kpml4, cur, 3, PTE_P | PTE_W);
        if (!e) {
            goto oom;
        }

        *e = p | PTE_P | PTE_W | cache_bits | g_nx;
        p += PAGE_SIZE;
        cur += PAGE_SIZE;
    }
    s_mmio_next = cur + PAGE_SIZE; /* an unmapped guard page between two devices */
    return (void *)(va + (phys & (PAGE_SIZE - 1)));

oom:
    if (cur > va) {
        mmio_unmap((void *)va, cur - va);
    }

    s_mmio_next = old_next;
    return NULL;
}

void *mmio_map(u64 phys, u64 size)
{
    return mmio_map_flags(phys, size, PTE_PCD | PTE_PWT); /* PAT entry 3: uncacheable */
}

void *mmio_map_wc(u64 phys, u64 size)
{
    return mmio_map_flags(phys, size, g_wc ? g_wc : (PTE_PCD | PTE_PWT));
}

void mmio_unmap(void *addr, u64 size)
{
    const u64 mmio_end = MMIO_VIRT + PAGE_512G;

    if (!addr || !size) {
        return;
    }

    u64 a = (u64)addr;
    if (a < MMIO_VIRT || a >= mmio_end) {
        return;
    }

    u64 va = a & ~(PAGE_SIZE - 1);

    u64 end = (a + size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (end <= va || end > mmio_end) {
        return;
    }

    int any = 0;
    u64 cur = va;
    while (cur < end) {
        u64 *e1 = walk(g_kpml4, cur, 1, 0);
        if (!e1 || !(*e1 & PTE_P)) {
            cur = (cur + PAGE_1G) & ~(PAGE_1G - 1);
            continue;
        }

        if (*e1 & PTE_PS) {
            *e1 = 0;
            __invlpg((void *)cur);
            any = 1;
            cur = (cur + PAGE_1G) & ~(PAGE_1G - 1);
            continue;
        }

        u64 *pd = (u64 *)(*e1 & ADDR_MASK);

        u64 *e2 = &pd[(cur >> 21) & 511];
        if (!(*e2 & PTE_P)) {
            cur = (cur + PAGE_2M) & ~(PAGE_2M - 1);
            continue;
        }

        if (*e2 & PTE_PS) {
            *e2 = 0;
            __invlpg((void *)cur);
            any = 1;

            cur = (cur + PAGE_2M) & ~(PAGE_2M - 1);
            if (((cur & (PAGE_1G - 1)) == 0 || cur >= end) && table_empty(pd)) {
                page_free(pd);
                *e1 = 0;
            }

            continue;
        }

        u64 *pt = (u64 *)(*e2 & ADDR_MASK);

        u64 *e3 = &pt[(cur >> 12) & 511];
        if (*e3 & PTE_P) {
            *e3 = 0;
            __invlpg((void *)cur);
            any = 1;
        }

        cur += PAGE_SIZE;

        if (((cur & (PAGE_2M - 1)) == 0 || cur >= end) && table_empty(pt)) {
            page_free(pt);
            *e2 = 0;

            if (((cur & (PAGE_1G - 1)) == 0 || cur >= end) && table_empty(pd)) {
                page_free(pd);
                *e1 = 0;
            }
        }
    }

    if (end + PAGE_SIZE == s_mmio_next) {
        s_mmio_next = va;
    }

    if (any) {
        cpu_tlb_shootdown(NULL);
    }
}

int mm_has_1g_pages(void) { return g_gb_pages; }

/* ------------------------------------------------------ address spaces */

u64 *as_kernel(void) { return g_kpml4; }

u64 *as_create(void)
{
    u64 *as = page_alloc(), *pdpt = page_alloc();
    if (!as || !pdpt) {
        if (as) {
            page_free(as);
        }

        if (pdpt) {
            page_free(pdpt);
        }

        return NULL;
    }

    for (int i = 0; i < 4; i++) { /* share the kernel's 0..4 GB */
        pdpt[i] = g_kpdpt[i];
    }
    as[0] = (u64)pdpt | USER_TBL;
    for (int i = 256; i < 512; i++) { /* and its upper half */
        as[i] = g_kpml4[i];
    }
    return as;
}

/* Create a 32-bit WoW64 ring-3 shadow PML4 for `as`.
   Pre-allocates 4 PDs at WOW64_BASE..WOW64_BASE+4GB inside `as` (PDPT[16..19])
   and aliases them directly at 0..4 GB (PDPT[0..3]) in the returned shadow PML4.
   Maps KUSER_SHARED_DATA read-only (PTE_DEV) at WOW64_BASE + 0x7FFE0000 so 32-bit
   user code sees it at 0x7FFE0000. The shadow PML4 shares PML4[256..511] (DMAP_BASE)
   so hardware trap/IRQ/NMI/INT80 transitions reach the kernel trampoline safely. */
u64 *as_create_wow64(u64 *as)
{
    if (!as || !(as[0] & PTE_P)) {
        return NULL;
    }

    u64 *pdpt = (u64 *)(as[0] & ADDR_MASK);
    u64 base_idx = (WOW64_BASE >> 30) & 511; /* 16 for 16 GB */
    for (int i = 0; i < 4; i++) {
        if (pdpt[base_idx + (u64)i] & PTE_P) {
            return NULL; /* refuse to overwrite existing mappings */
        }
    }
    u64 *was = page_alloc(), *wpdpt = page_alloc();
    u64 *pds[4] = {NULL, NULL, NULL, NULL};
    int ok = (was != NULL && wpdpt != NULL);
    for (int i = 0; i < 4 && ok; i++) {
        pds[i] = page_alloc();
        if (!pds[i]) {
            ok = 0;
        }
    }

    if (!ok) {
        for (int i = 0; i < 4; i++) {
            if (pds[i]) {
                page_free(pds[i]);
            }
        }

        if (wpdpt) {
            page_free(wpdpt);
        }

        if (was) {
            page_free(was);
        }

        return NULL;
    }

    for (int i = 0; i < 4; i++) {
        u64 entry = (u64)pds[i] | USER_TBL;
        pdpt[base_idx + (u64)i] = entry;
        wpdpt[i] = entry;
    }
    was[0] = (u64)wpdpt | USER_TBL;
    for (int i = 256; i < 512; i++) {
        was[i] = g_kpml4[i];
    }

    /* Map KUSER_SHARED_DATA read-only at WOW64_BASE + 0x7FFE0000 (-> 0x7FFE0000 in 32-bit).
       Tag with PTE_DEV so as_destroy() never frees g_kuser_shared. */
    if (g_kuser_shared) {
        u64 *pt = walk(as, WOW64_BASE + 0x7FFE0000ull, 3, USER_TBL);
        if (pt) {
            *pt = (u64)g_kuser_shared | PTE_P | PTE_U | PTE_DEV | g_nx;
        }
    }

    return was;
}

void as_destroy_wow64(u64 *wow64_as)
{
    if (!wow64_as) {
        return;
    }

    /* Only free the shadow PML4 and its PDPT; the 4 shared PDs belong to Process.as
       and are freed by as_destroy(p->as). */
    if (wow64_as[0] & PTE_P) {
        page_free((void *)(wow64_as[0] & ADDR_MASK));
    }

    page_free(wow64_as);
}

void as_switch(u64 *as)
{
    if (as == g_pml4) {
        return;
    }

    g_pml4 = as;
    __writecr3((u64)as);
}

/* Free table t (lvl 1 = PDPT, 2 = PD, 3 = PT), everything below it, and the
   user pages it maps. A PD may hold 2 MB pages; PTE_DEV pages are not RAM.
   The charge of PTE_DZ entries (2 MB ones only in a PD) is given back. */
static void free_table(u64 *t, int lvl)
{
    for (int i = 0; i < 512; i++) {
        u64 e = t[i];
        if (!(e & PTE_P)) {
            if (e & PTE_DZ) {
                g_charged -= lvl == 2 ? PAGES_2M : 1;
            }

            continue;
        }

        if (lvl == 2 && (e & PTE_PS)) {
            put_back((e & ADDR_2M) / PAGE_SIZE, PAGES_2M);
        } else if (lvl < 3) {
            free_table((u64 *)(e & ADDR_MASK), lvl + 1);
        } else if (!(e & PTE_DEV)) {
            put_back((e & ADDR_MASK) / PAGE_SIZE, 1);
        }
    }
    page_free(t);
}

static void lazy_drop(u64 *as, u64 va, u64 npages);

void as_destroy(u64 *as)
{
    vm_unpin_as(as);
    lazy_drop(as, 0, ~0ull / PAGE_SIZE);
    cpu_leave_as(as); /* idle CPUs may still have it loaded */
    u64 *pdpt0 = (u64 *)(as[0] & ADDR_MASK);
    for (int i = 4; i < 512; i++) { /* 4..512 GB; PDPT[0..3] are the kernel PDs */
        if (pdpt0[i] & PTE_P) {
            free_table((u64 *)(pdpt0[i] & ADDR_MASK), 2);
        }
    }
    page_free(pdpt0);
    for (int i = 1; i < 256; i++) { /* 512 GB .. 128 TB */
        if (as[i] & PTE_P) {
            free_table((u64 *)(as[i] & ADDR_MASK), 1);
        }
    }
    page_free(as);
}

static u64 count_table_bytes(const u64 *t, int level)
{
    u64 total = 0;
    for (int i = 0; i < 512; i++) {
        u64 e = t[i];
        if (!(e & PTE_P)) {
            continue;
        }

        if (level == 3) {
            if (!(e & PTE_DEV)) {
                total += PAGE_SIZE;
            }
        } else if (level == 2 && (e & PTE_PS)) {
            if (!(e & PTE_DEV)) {
                total += PAGE_2M;
            }
        } else {
            total += count_table_bytes((const u64 *)(e & ADDR_MASK), level + 1);
        }
    }
    return total;
}

u64 as_resident_bytes(u64 *as)
{
    if (!as || !(as[0] & PTE_P)) {
        return 0;
    }

    u64 total = 0;
    const u64 *pdpt0 = (const u64 *)(as[0] & ADDR_MASK);
    for (int i = 4; i < 512; i++) {
        if (pdpt0[i] & PTE_P) {
            total += count_table_bytes((const u64 *)(pdpt0[i] & ADDR_MASK), 2);
        }
    }
    for (int i = 1; i < 256; i++) {
        if (as[i] & PTE_P) {
            total += count_table_bytes((const u64 *)(as[i] & ADDR_MASK), 1);
        }
    }
    return total;
}

/* -------------------------------------------------------- user mappings */

/* An entry in use: mapped, or committed without a page yet. */
static int used(u64 e) { return (e & (PTE_P | PTE_DZ | PTE_LZ)) != 0; }

/* vm_query's value of an entry: a committed page counts as present. */
static u64 qbits(u64 e) { return used(e) ? (e & (PTE_W | PTE_NX)) | PTE_P : 0; }

/* 1 if every page of [va, va + npages pages) is committed (and writable if write). */
static int range_committed(u64 va, u64 npages, int write)
{
    for (u64 i = 0, span; i < npages; i += span) {
        u64 a = va + i * PAGE_SIZE, *d = pd_entry(g_pml4, a, &span);

        if (span > npages - i) {
            span = npages - i;
        }

        if (!d || !used(*d)) {
            return 0;
        }

        if (*d & PTE_PS) { /* 2 MB page, or 2 MB block without a page */
            if (write && !(*d & PTE_W)) {
                return 0;
            }

            continue;
        }

        const u64 *e = pt_entry(*d, a);
        for (u64 j = 0; j < span; j++) {
            if (!used(e[j]) || (write && !(e[j] & PTE_W))) {
                return 0;
            }
        }
    }
    return 1;
}

/* Replace the 2 MB entry *d (a 2 MB page, or a block without a page) by a
   page table with the same 512 mappings and flags. 0 if out of memory. */
static int split_large(u64 *d)
{
    u64 x = *d, *pt;
    if (x & PTE_DZ) {
        g_charged -= PAGES_2M; /* the table serves charged pages: it may use their room */
    }

    pt = page_alloc();

    if (x & PTE_DZ) {
        g_charged += PAGES_2M;
    }

    if (!pt) {
        return 0;
    }

    if (x & PTE_P) {
        u64 phys = x & ADDR_2M, fl = x & ~(ADDR_MASK | PTE_PS);
        for (u64 j = 0; j < PAGES_2M; j++) {
            pt[j] = (phys + j * PAGE_SIZE) | fl;
        }
    } else {
        for (u64 j = 0; j < PAGES_2M; j++) {
            pt[j] = x & ~PTE_PS;
        }
    }

    *d = (u64)pt | USER_TBL;
    return 1;
}

/* Split the 2 MB entries that [va, va + npages pages) covers only in part:
   they can only be the first and the last. 0 if out of memory. */
static int split_edges(u64 va, u64 npages)
{
    u64 end = va + npages * PAGE_SIZE;
    for (int k = 0; k < 2 && npages; k++) {
        u64 a = k ? end - PAGE_SIZE : va, blk = a & ~(PAGE_2M - 1), span;

        u64 *d = pd_entry(g_pml4, a, &span);
        if (!d || !(*d & PTE_PS) || !used(*d) || (blk >= va && blk + PAGE_2M <= end)) {
            continue;
        }

        if (!split_large(d)) {
            return 0;
        }
    }
    return 1;
}

/* Clear the entries of [va, va + npages pages), which contains every 2 MB
   entry it touches (split_edges), free the RAM pages they map and the page
   tables that become empty, and give back the charge of PTE_DZ entries.
   Returns 1 if a present entry or a table went away; the caller then
   flushes (flush_range) before the BKL is released, so no CPU uses a freed
   page or table once another owner can get it. */
static int unmap_range(u64 va, u64 npages)
{
    int any = 0;
    for (u64 i = 0, span; i < npages; i += span) {
        u64 a = va + i * PAGE_SIZE, *d = pd_entry(g_pml4, a, &span);

        if (span > npages - i) {
            span = npages - i;
        }

        if (!d || !used(*d)) {
            continue;
        }

        if (!(*d & PTE_P)) { /* a 2 MB block without a page */
            if (*d & PTE_DZ) {
                g_charged -= PAGES_2M;
            }

            *d = 0;
            continue;
        }

        if (*d & PTE_PS) {
            put_back((*d & ADDR_2M) / PAGE_SIZE, PAGES_2M);
            *d = 0;
            any = 1;
            continue;
        }

        u64 *e = pt_entry(*d, a);
        for (u64 j = 0; j < span; j++) {
            u64 x = e[j];
            if (x & PTE_P) {
                if (!(x & PTE_DEV)) {
                    put_back((x & ADDR_MASK) / PAGE_SIZE, 1);
                }

                any = 1;
            } else if (x & PTE_DZ) {
                g_charged--;
            }

            e[j] = 0;
        }

        if (span == PAGES_2M) { /* the whole table is empty now */
            page_free((void *)(*d & ADDR_MASK));
            *d = 0;
            any = 1;
        }
    }
    return any;
}

/* After entries of [va, va + npages pages) changed: flush them from this
   CPU's TLB (one INVLPG per page, or a CR3 reload above 32 pages; INVLPG
   also drops a 2 MB entry that contains the page and all cached paging-
   structure entries) and once from the other CPUs (cpu_tlb_shootdown).
   An entry that was not present needs no flush: no CPU caches it. */
static void flush_range(u64 va, u64 npages)
{
    if (npages > 32) {
        __writecr3(__readcr3()); /* flushes all user entries; permanent kernel maps are global */
    } else {
        for (u64 i = 0; i < npages; i++) {
            __invlpg((void *)(va + i * PAGE_SIZE));
        }
    }

    cpu_tlb_shootdown(g_pml4);

    if (g_perf_on) {
        perf_flush(npages > 32);
    }
}

int vm_range_free(u64 va, u64 npages)
{
    if (!range_ok(va, npages)) {
        return 0;
    }

    for (u64 i = 0, span; i < npages; i += span) {
        u64 a = va + i * PAGE_SIZE, *d = pd_entry(g_pml4, a, &span);

        if (span > npages - i) {
            span = npages - i;
        }

        if (!d || !used(*d)) {
            continue;
        }

        if (*d & PTE_PS) {
            return 0;
        }

        const u64 *e = pt_entry(*d, a);
        for (u64 j = 0; j < span; j++) {
            if (used(e[j])) {
                return 0;
            }
        }
    }
    return 1;
}

/* Walks the tables once per 2 MB block. A whole aligned 2 MB block whose PD
   entry is empty gets one 2 MB page when a free 2 MB block of RAM exists;
   the rest gets 4 KB pages, allocated and zeroed in runs. */
int vm_map(u64 va, u64 npages, u64 flags)
{
    u64 f = pte_flags(flags), i = 0;

    if (!vm_range_free(va, npages)) {
        return 0;
    }

    while (i < npages) {
        u64 a = va + i * PAGE_SIZE, k = PAGES_2M - ((a >> 12) & 511), pg, *d, *e, got;

        if (k > npages - i) {
            k = npages - i;
        }

        if (k == PAGES_2M) {
            d = walk(g_pml4, a, 2, USER_TBL);
            if (!d) {
                break;
            }

            if (!(*d & PTE_P)) {
                int unlock_ok = g_thread && proc_is_loading();
                if (unlock_ok && room(PAGES_2M) && (pg = take_ublock()) != 0) {
                    zero_run_unlocked(pg, PAGES_2M);

                    d = walk(g_pml4, a, 2, USER_TBL);
                    if (!d || used(*d)) {
                        put_back(pg / PAGE_SIZE, PAGES_2M);
                        break;
                    }

                    *d = pg | f | PTE_PS;
                    i += k;

                    if (this_cpu()->need_resched) {
                        sched_yield();
                    }

                    continue;
                } else if (!unlock_ok && (pg = ublock_alloc()) != 0) {
                    *d = pg | f | PTE_PS;
                    i += k;
                    continue;
                }
            }
        }

        e = walk(g_pml4, a, 3, USER_TBL);
        got = e ? upages_fill(e, k, f) : 0;
        i += got;

        if (got < k) {
            break;
        }
    }

    if (i == npages) {
        return 1;
    }

    /* Out of memory: undo the pages mapped so far (another thread of the
       process may have touched them). */
    if (unmap_range(va, i)) {
        flush_range(va, i);
    }

    return 0;
}

/* Commit [va, va + npages pages): pages not committed yet become PTE_DZ
   entries (one 2 MB entry for a whole empty 2 MB block) and are charged;
   committed pages get the new protection, with at most one TLB shootdown.
   No page is allocated: vm_fault and the vm_user_ok family do that on
   first use. Fails without a change if the charge does not fit in the free
   memory, a page is a PTE_DEV page or a page table cannot be allocated. */
int vm_commit(u64 va, u64 npages, u64 flags)
{
    const u64 keep = ADDR_MASK | PTE_DEV | PTE_PCD | PTE_PWT;
    u64 f = pte_flags(flags), dz = (f & NP_KEEP) | PTE_DZ, need = 0, i, k, span, *d;
    int any = 0;

    if (!range_ok(va, npages)) {
        return 0;
    }

    if (!npages) {
        return 1;
    }

    for (i = 0; i < npages; i += span) {
        u64 a = va + i * PAGE_SIZE;
        d = pd_entry(g_pml4, a, &span);

        if (span > npages - i) {
            span = npages - i;
        }

        if (!d || !used(*d)) {
            need += span;
            continue;
        }

        if (*d & PTE_PS) {
            if (*d & PTE_DEV) {
                return 0;
            }

            continue;
        }

        const u64 *e = pt_entry(*d, a);
        for (u64 j = 0; j < span; j++) {
            if ((e[j] & PTE_P) && (e[j] & PTE_DEV)) {
                return 0;
            }

            need += !used(e[j]);
        }
    }

    if (!room(need + need / PAGES_2M + COMMIT_SLACK) || !split_edges(va, npages)) {
        return 0;
    }

    for (i = 0; i < npages; i += k) { /* page tables first: no entry changes if one is missing */
        u64 a = va + i * PAGE_SIZE;

        k = PAGES_2M - ((a >> 12) & 511);
        if (k > npages - i) {
            k = npages - i;
        }

        d = pd_entry(g_pml4, a, &span);
        if (d && (*d & PTE_PS)) { /* a whole 2 MB entry (split_edges split the others) */
            continue;
        }

        if (!walk(g_pml4, a, k == PAGES_2M && (!d || !used(*d)) ? 2 : 3, USER_TBL)) {
            return 0;
        }
    }
    for (i = 0; i < npages; i += k) {
        u64 a = va + i * PAGE_SIZE, *e;

        k = PAGES_2M - ((a >> 12) & 511);
        if (k > npages - i) {
            k = npages - i;
        }

        d = pd_entry(g_pml4, a, &span);
        if (!(*d & PTE_P)) { /* a whole block: empty, or without a page */
            if (!used(*d)) {
                g_charged += PAGES_2M;
            }

            *d = ((*d & PTE_LZ) ? (f & NP_KEEP) | PTE_LZ : dz) | PTE_PS;
            continue;
        }

        if (*d & PTE_PS) {
            *d = (*d & keep) | PTE_PS | f;
            any = 1;
            continue;
        }

        e = pt_entry(*d, a);
        for (u64 j = 0; j < k; j++) {
            u64 x = e[j];
            if (x & PTE_P) {
                e[j] = (x & keep) | f;
                any = 1;
            } else if (x & PTE_LZ) {
                e[j] = (f & NP_KEEP) | PTE_LZ;
            } else {
                g_charged += !(x & PTE_DZ);
                e[j] = dz;
            }
        }
    }

    if (any) {
        flush_range(va, npages);
    }

    return 1;
}

/* ---------------------------------------- giving committed pages memory */

/* Give the k PTE_DZ entries e[0..k-1] zeroed pages (the BKL stays held).
   Returns how many got one: fewer than k only when memory ran out. */
static u64 back_zero(u64 *e, u64 k)
{
    PageRun runs[16];
    u32 nr = 0;
    u64 got = take_upages(runs, 16, k, &nr), pos = 0;
    for (u32 r = 0; r < nr; r++) {
        __stosq((u64 *)mm_phys_to_va(runs[r].idx * PAGE_SIZE), 0, runs[r].cnt * (PAGE_SIZE / 8));
        for (u64 j = 0; j < runs[r].cnt; j++, pos++) {
            e[pos] = (runs[r].idx + j) * PAGE_SIZE | (e[pos] & NP_KEEP) | PTE_P;
        }
    }
    g_charged -= got;
    return got;
}

/* Give the 2 MB block at blk, whose PD entry holds x (PTE_DZ | PTE_PS), a
   zeroed 2 MB page. Without a free 2 MB block of RAM the entry is split
   into 512 PTE_DZ entries, which the caller then handles. Returns 1 when
   done or when the entry changed while the BKL was released (the caller
   looks again), 0 if out of memory. */
static int back_block(u64 blk, u64 x, int mode)
{
    u64 span, *d, phys = take_ublock();

    if (!phys) {
        d = pd_entry(g_pml4, blk, &span);
        return d && *d == x ? split_large(d) : 1;
    }

    if (mode & BK_UNLOCK) {
        zero_run_unlocked(phys, PAGES_2M);
    } else {
        __stosq((u64 *)mm_phys_to_va(phys), 0, PAGES_2M * (PAGE_SIZE / 8));
    }

    d = pd_entry(g_pml4, blk, &span);
    if (!d || *d != x) {
        put_back(phys / PAGE_SIZE, PAGES_2M);
        return 1;
    }

    *d = phys | (x & NP_KEEP) | PTE_P | PTE_PS;
    g_charged -= PAGES_2M;
    return 1;
}

static VmLazy *lazy_find(u64 va)
{
    for (int i = 0; i < MAX_LAZY; i++) {
        VmLazy *z = &s_lazy[i];
        if (z->as == g_pml4 && va >= z->va && va - z->va < z->npages * PAGE_SIZE) {
            return z;
        }
    }
    return NULL;
}

/* Forget the file views of as that lie inside [va, va + npages pages). */
static void lazy_drop(u64 *as, u64 va, u64 npages)
{
    for (int i = 0; i < MAX_LAZY; i++) {
        VmLazy *z = &s_lazy[i];
        if (z->as == as && z->va >= va &&
            z->va - va + z->npages * PAGE_SIZE <= npages * PAGE_SIZE) {
            z->as = NULL;
        }
    }
}

/* Read the file-view page at a (a PTE_LZ entry in a page table), and up to
   RA_PAGES - 1 unread pages after it in the same view and page table, into
   new pages. Blocks in fill(). Returns 1 when done or when the view or the
   entries changed meanwhile (the caller looks again), 0 if there is no such
   view, memory ran out, or the read failed. */
static int fill_lazy(u64 a)
{
    VmLazy *z = lazy_find(a);
    u64 span, *d = pd_entry(g_pml4, a, &span), *e, k = 1, pos = 0;

    if (!z || !d || (*d & (PTE_P | PTE_PS)) != PTE_P) {
        return 0;
    }

    e = pt_entry(*d, a);
    u64 vpos = a - z->va, max = z->npages - vpos / PAGE_SIZE;

    if (max > span) {
        max = span;
    }

    if (max > RA_PAGES) {
        max = RA_PAGES;
    }

    while (k < max && (e[k] & (PTE_P | PTE_LZ)) == PTE_LZ) {
        k++;
    }

    if (!room(k)) { /* file pages are not charged: leave the charged ones */
        k = g_pages_free > g_charged ? g_pages_free - g_charged : 0;
    }

    PageRun runs[16];
    u32 nr = 0, gen = z->gen, r;

    u64 got = k ? take_upages(runs, 16, k, &nr) : 0;
    if (!got) {
        kprintf("mm: no free page for a file-view page at %p\n", (void *)a);
        return 0;
    }

    VmFill fill = z->fill;
    void *ctx = z->ctx;
    u64 fo = z->off + vpos, bytes = z->bytes;
    int st = 1; /* 1 read, 0 failed, 2 the view went away */
    for (r = 0; r < nr; r++) {
        u8 *dst = (u8 *)mm_phys_to_va(runs[r].idx * PAGE_SIZE);
        u64 len = runs[r].cnt * PAGE_SIZE, want = 0;
        i64 n = 0;

        if (r && (lazy_find(a) != z || z->gen != gen)) {
            st = 2;
            break;
        }

        if (vpos + pos < bytes) {
            want = bytes - (vpos + pos) < len ? bytes - (vpos + pos) : len;
        }

        if (want) {
            n = fill(ctx, fo + pos, dst, want);
        }

        if (n < 0 || (u64)n > want) {
            st = 0;
            break;
        }

        if ((u64)n < len) {
            memset(dst + n, 0, len - (u64)n); /* past the view or the end of the file */
        }

        pos += len;
    }

    d = pd_entry(g_pml4, a, &span);
    if (st != 1 || lazy_find(a) != z || z->gen != gen || !d || (*d & (PTE_P | PTE_PS)) != PTE_P) {
        for (r = 0; r < nr; r++) {
            put_back(runs[r].idx, runs[r].cnt);
        }

        if (!st) {
            kprintf("mm: reading a file-view page at %p failed\n", (void *)a);
        }

        return st != 0;
    }

    e = pt_entry(*d, a);
    pos = 0;
    for (r = 0; r < nr; r++) {
        for (u64 j = 0; j < runs[r].cnt; j++, pos++) {
            if ((e[pos] & (PTE_P | PTE_LZ)) == PTE_LZ) {
                e[pos] = (runs[r].idx + j) * PAGE_SIZE | (e[pos] & NP_KEEP) | PTE_P;
            } else {
                put_back(runs[r].idx + j, 1);
            }
        }
    }
    return 1;
}

/* A system call met a file-view page that is not read yet (vm_user_ok and
   vm_pin cannot block): note the range for vm_fill_pending. */
static int note_fill(u64 va, u64 npages)
{
    Thread *t = g_thread;
    if (t && !t->fill_len) {
        t->fill_va = va;
        t->fill_len = npages * PAGE_SIZE;
    }

    return -1;
}

/* Give every page of [va, va + npages pages) its memory (mode: BK_*).
   Returns 1 when all of them are present (and writable if write); 0 when
   a page is not committed (or not writable) or memory ran out; -1 when a
   file-view page is left unread because mode lacks BK_FILE (note_fill). */
static int back_range(u64 va, u64 npages, int write, int mode)
{
    u64 i = 0;
    while (i < npages) {
        u64 a = va + i * PAGE_SIZE, span, *d = pd_entry(g_pml4, a, &span), x, *e, j = 0;

        if (span > npages - i) {
            span = npages - i;
        }

        if (!d || !used(*d) || (write && !(*d & PTE_W))) {
            return 0;
        }

        x = *d;
        if ((x & (PTE_P | PTE_PS)) == (PTE_P | PTE_PS)) {
            i += span;
            continue;
        }

        if (!(x & PTE_P)) { /* a 2 MB block without a page: then look again */
            if ((x & PTE_LZ) ? !split_large(d) : !back_block(a & ~(PAGE_2M - 1), x, mode)) {
                return 0;
            }

            continue;
        }

        e = pt_entry(x, a);
        while (j < span && (e[j] & PTE_P) && (!write || (e[j] & PTE_W))) {
            j++;
        }
        i += j;

        if (j == span) {
            continue;
        }

        x = e[j];
        if (write && !(x & PTE_W)) {
            return 0;
        }

        if (x & PTE_DZ) {
            u64 k = 1;
            while (j + k < span && (e[j + k] & PTE_DZ) && (!write || (e[j + k] & PTE_W))) {
                k++;
            }

            if (!back_zero(&e[j], k)) {
                kprintf("mm: no free page for committed memory at %p\n",
                        (void *)(va + i * PAGE_SIZE));
                return 0;
            }

            continue;
        }

        if (!(x & PTE_LZ)) {
            return 0;
        }

        if (!(mode & BK_FILE)) {
            return note_fill(va + i * PAGE_SIZE, npages - i);
        }

        if (!fill_lazy(va + i * PAGE_SIZE)) {
            return 0;
        }
    }
    return 1;
}

int vm_fault(u64 va, u64 err)
{
    if ((err & PF_P) || va < USER_MIN || va >= USER_MAX) {
        return 0;
    }

    return back_range(va & ~(PAGE_SIZE - 1), 1, 0, BK_UNLOCK | BK_FILE) > 0;
}

int vm_user_ok(u64 va, u64 len, int write)
{
    if (!len) {
        return 1;
    }

    if (va < USER_MIN || va >= USER_MAX || len > USER_MAX - va) {
        return 0;
    }

    u64 lo = va & ~(PAGE_SIZE - 1);
    return back_range(lo, (va + len - lo + PAGE_SIZE - 1) / PAGE_SIZE, write, 0) > 0;
}

int vm_user_fill(u64 va, u64 len, int write)
{
    if (!len) {
        return 1;
    }

    if (va < USER_MIN || va >= USER_MAX || len > USER_MAX - va) {
        return 0;
    }

    u64 lo = va & ~(PAGE_SIZE - 1);
    return back_range(lo, (va + len - lo + PAGE_SIZE - 1) / PAGE_SIZE, write, BK_UNLOCK | BK_FILE) >
           0;
}

int vm_fill_pending(void)
{
    Thread *t = g_thread;
    u64 va = t->fill_va, n = t->fill_len / PAGE_SIZE;
    t->fill_len = 0;
    return n && back_range(va, n, 0, BK_UNLOCK | BK_FILE) > 0;
}

int vm_map_lazy(u64 va, u64 bytes, u64 flags, VmFill fill, void *ctx, u64 off)
{
    u64 npages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE, lz = (pte_flags(flags) & NP_KEEP) | PTE_LZ, i,
        k;
    VmLazy *z = NULL;

    if (!bytes || !vm_range_free(va, npages)) {
        return 0;
    }

    for (int s = 0; s < MAX_LAZY && !z; s++) {
        if (!s_lazy[s].as) {
            z = &s_lazy[s];
        }
    }

    if (!z) {
        kprintf("mm: vm_map_lazy: all %d file-view slots are in use\n", MAX_LAZY);
        return 0;
    }

    for (i = 0; i < npages; i += k) {
        u64 a = va + i * PAGE_SIZE, *d, *e = NULL;

        k = PAGES_2M - ((a >> 12) & 511);
        if (k > npages - i) {
            k = npages - i;
        }

        d = walk(g_pml4, a, 2, USER_TBL);
        if (d && k == PAGES_2M && !(*d & PTE_P)) {
            *d = lz | PTE_PS;
            continue;
        }

        if (d) {
            e = walk(g_pml4, a, 3, USER_TBL);
        }

        if (!e) {
            if (unmap_range(va, i)) {
                flush_range(va, i);
            }

            return 0;
        }

        for (u64 j = 0; j < k; j++) {
            e[j] = lz;
        }
    }
    z->va = va;
    z->npages = npages;
    z->bytes = bytes;
    z->off = off;
    z->fill = fill;
    z->ctx = ctx;
    z->gen = ++s_lazy_gen;
    z->as = g_pml4;
    return 1;
}

/* ------------------------------------------------------- the rest */

int vm_map_phys(u64 va, u64 phys, u64 npages, u64 flags)
{
    if ((phys & (PAGE_SIZE - 1)) || !vm_range_free(va, npages)) {
        return 0;
    }

    u64 cache = 0, i = 0;

    if ((flags & VM_CACHE_UC) == VM_CACHE_UC) {
        cache = PTE_PCD | PTE_PWT;
    } else if (flags & VM_CACHE_WC) {
        cache = g_wc ? g_wc : (PTE_PCD | PTE_PWT);
    }

    u64 f = pte_flags(flags) | PTE_DEV | cache;
    while (i < npages) {
        u64 a = va + i * PAGE_SIZE, k = PAGES_2M - ((a >> 12) & 511);

        if (k > npages - i) {
            k = npages - i;
        }

        u64 *e = walk(g_pml4, a, 3, USER_TBL);
        if (!e) {
            break;
        }

        for (u64 j = 0; j < k; j++) {
            e[j] = ((phys + (i + j) * PAGE_SIZE) & ADDR_MASK) | f;
        }
        i += k;
    }

    if (i == npages) {
        return 1;
    }

    if (unmap_range(va, i)) {
        flush_range(va, i);
    }

    return 0;
}

int vm_protect(u64 va, u64 npages, u64 flags)
{
    const u64 keep = ADDR_MASK | PTE_DEV | PTE_PCD | PTE_PWT | PTE_D;
    u64 f = pte_flags(flags);
    int any = 0;

    /* all-or-nothing: check first; a split changes no mapping */
    if (!range_ok(va, npages) || !range_committed(va, npages, 0) || !split_edges(va, npages)) {
        return 0;
    }

    for (u64 i = 0, span; i < npages; i += span) { /* device pages keep the driver's protection */
        u64 a = va + i * PAGE_SIZE, *d = pd_entry(g_pml4, a, &span);

        if (span > npages - i) {
            span = npages - i;
        }

        if (*d & PTE_PS) {
            if (*d & PTE_DEV) {
                return 0;
            }

            continue;
        }

        u64 *e = pt_entry(*d, a);
        for (u64 j = 0; j < span; j++) {
            if (e[j] & PTE_DEV) {
                return 0;
            }
        }
    }

    for (u64 i = 0, span; i < npages; i += span) {
        u64 a = va + i * PAGE_SIZE, *d = pd_entry(g_pml4, a, &span), x;

        if (span > npages - i) {
            span = npages - i;
        }

        x = *d;
        if (x & PTE_PS) {
            if (x & PTE_P) {
                u64 cur = x;
                while (cur & PTE_P) {
                    u64 nxt = (cur & keep) | PTE_PS | f;

                    u64 prev = (u64)_InterlockedCompareExchange64((volatile long long *)d,
                                                                  (long long)nxt, (long long)cur);
                    if (prev == cur) {
                        break;
                    }

                    cur = prev;
                }
                any = 1;
            } else {
                *d = (x & (PTE_DZ | PTE_LZ | PTE_PS)) | (f & NP_KEEP);
            }

            continue;
        }

        u64 *e = pt_entry(x, a);
        for (u64 j = 0; j < span; j++) {
            x = e[j];
            if (x & PTE_P) {
                u64 cur = x;
                while (cur & PTE_P) {
                    u64 nxt = (cur & keep) | f;

                    u64 prev = (u64)_InterlockedCompareExchange64((volatile long long *)&e[j],
                                                                  (long long)nxt, (long long)cur);
                    if (prev == cur) {
                        break;
                    }

                    cur = prev;
                }
                any = 1;
            } else {
                e[j] = (x & (PTE_DZ | PTE_LZ)) | (f & NP_KEEP);
            }
        }
    }

    if (any) {
        flush_range(va, npages); /* a stale read-only entry elsewhere would fault */
    }

    return 1;
}

void vm_clear_dirty(u64 va, u64 npages)
{
    int any = 0;

    if (!range_ok(va, npages)) {
        return;
    }

    for (u64 i = 0, span; i < npages; i += span) {
        u64 a = va + i * PAGE_SIZE, *d = pd_entry(g_pml4, a, &span);

        if (span > npages - i) {
            span = npages - i;
        }

        if (!d || !(*d & PTE_P)) {
            continue;
        }

        if (*d & PTE_PS) {
            if (!split_large(d)) {
                /* Leave PTE_D intact if we only cover part of the 2 MB page. */
                if (span == PAGES_2M && (*d & PTE_D)) {
                    _InterlockedAnd64((volatile long long *)d, (long long)~PTE_D);
                    any = 1;
                }

                continue;
            }
        }

        u64 *e = pt_entry(*d, a);
        for (u64 j = 0; j < span; j++) {
            if ((e[j] & (PTE_P | PTE_D)) == (PTE_P | PTE_D)) {
                _InterlockedAnd64((volatile long long *)&e[j], (long long)~PTE_D);
                any = 1;
            }
        }
    }

    if (any) {
        flush_range(va, npages);
    }
}

void vm_mark_dirty(u64 va, u64 npages)
{
    if (!range_ok(va, npages)) {
        return;
    }

    for (u64 i = 0, span; i < npages; i += span) {
        u64 a = va + i * PAGE_SIZE, *d = pd_entry(g_pml4, a, &span);

        if (span > npages - i) {
            span = npages - i;
        }

        if (!d || !(*d & PTE_P)) {
            continue;
        }

        if (*d & PTE_PS) {
            _InterlockedOr64((volatile long long *)d, (long long)PTE_D);
            continue;
        }

        u64 *e = pt_entry(*d, a);
        for (u64 j = 0; j < span; j++) {
            if (e[j] & PTE_P) {
                _InterlockedOr64((volatile long long *)&e[j], (long long)PTE_D);
            }
        }
    }
}

int vm_page_dirty(u64 va)
{
    u64 span, *d;

    if (va < USER_MIN || va >= USER_MAX) {
        return 0;
    }

    d = pd_entry(g_pml4, va, &span);
    if (!d || !(*d & PTE_P)) {
        return 0;
    }

    u64 e = (*d & PTE_PS) ? *d : *pt_entry(*d, va);
    return (e & (PTE_P | PTE_D)) == (PTE_P | PTE_D);
}

u64 vm_query(u64 va)
{
    u64 span, *d;

    if (va < USER_MIN || va >= USER_MAX) {
        return 0;
    }

    d = pd_entry(g_pml4, va, &span);
    if (!d || !used(*d)) {
        return 0;
    }

    return qbits((*d & PTE_PS) ? *d : *pt_entry(*d, va));
}

u64 vm_query_run(u64 va, u64 npages, u64 mask)
{
    u64 want = vm_query(va) & mask;

    if (!range_ok(va, npages)) {
        return 0;
    }

    for (u64 i = 0, span; i < npages; i += span) {
        u64 a = va + i * PAGE_SIZE, *d = pd_entry(g_pml4, a, &span);

        if (span > npages - i) {
            span = npages - i;
        }

        if (!d || !(*d & PTE_P) || (*d & PTE_PS)) {
            if ((d ? qbits(*d) & mask : 0) != want) {
                return i;
            }

            continue;
        }

        const u64 *e = pt_entry(*d, a);
        for (u64 j = 0; j < span; j++) {
            if ((qbits(e[j]) & mask) != want) {
                return i + j;
            }
        }
    }
    return npages;
}

u64 vm_virt_to_phys(u64 *as, u64 va)
{
    u64 *t = as ? as : g_pml4;
    if (!t) {
        return 0;
    }

    u64 e = t[(va >> 39) & 511];
    if (!(e & PTE_P)) {
        return 0;
    }

    t = (u64 *)(e & ADDR_MASK);

    e = t[(va >> 30) & 511];
    if (!(e & PTE_P)) {
        return 0;
    }

    if (e & PTE_PS) {
        return (e & 0x000FFFFFC0000000ull) | (va & (PAGE_1G - 1));
    }

    t = (u64 *)(e & ADDR_MASK);

    e = t[(va >> 21) & 511];
    if (!(e & PTE_P)) {
        return 0;
    }

    if (e & PTE_PS) {
        return (e & ADDR_2M) | (va & (PAGE_2M - 1));
    }

    t = (u64 *)(e & ADDR_MASK);

    e = t[(va >> 12) & 511];
    if (!(e & PTE_P)) {
        return 0;
    }

    return (e & ADDR_MASK) | (va & (PAGE_SIZE - 1));
}

/* Committed pages of the range get their memory first (without blocking: a
   file-view page not read yet makes it fail, see note_fill). Device mappings
   (PTE_DEV, such as BAR0 VRAM) are rejected so they cannot be pinned as host RAM. */
int vm_pin(u64 va, u64 npages, int write)
{
    if (!npages || !range_ok(va, npages) || back_range(va, npages, write, 0) <= 0) {
        return 0;
    }

    for (u64 i = 0; i < npages; i++) {
        u64 a = va + i * PAGE_SIZE;

        u64 *d = walk(g_pml4, a, 2, 0);
        if (!d || !(*d & PTE_P)) {
            return 0;
        }

        if (*d & PTE_PS) {
            if (*d & PTE_DEV) {
                return 0;
            }
        } else {
            const u64 *e = pt_entry(*d, a);
            if (!(*e & PTE_P) || (*e & PTE_DEV)) {
                return 0;
            }
        }
    }
    for (int i = 0; i < MAX_DMA_PINS; i++) {
        if (!s_pins[i].as) {
            s_pins[i].as = g_pml4;
            s_pins[i].va = va;
            s_pins[i].npages = npages;

            if (i + 1 > s_pin_hi) {
                s_pin_hi = i + 1;
            }

            return i + 1;
        }
    }
    kprintf("mm: vm_pin: all %d pin slots are in use\n", MAX_DMA_PINS);
    return 0;
}

int vm_unpin(int pin_id)
{
    if (pin_id < 1 || pin_id > MAX_DMA_PINS) {
        return 0;
    }

    DmaPin *p = &s_pins[pin_id - 1];
    if (!p->as || p->as != g_pml4) {
        return 0;
    }

    p->as = NULL;
    p->va = 0;
    p->npages = 0;
    while (s_pin_hi > 0 && !s_pins[s_pin_hi - 1].as) {
        s_pin_hi--;
    }
    return 1;
}

int vm_range_pinned(u64 va, u64 npages)
{
    if (!npages || !range_ok(va, npages)) {
        return 0;
    }

    u64 end = va + npages * PAGE_SIZE;
    for (int i = 0; i < s_pin_hi; i++) {
        const DmaPin *p = &s_pins[i];
        if (p->as == g_pml4 && va < p->va + p->npages * PAGE_SIZE && p->va < end) {
            return 1;
        }
    }
    return 0;
}

void vm_unpin_as(u64 *as)
{
    if (!as) {
        return;
    }

    for (int i = 0; i < s_pin_hi; i++) {
        if (s_pins[i].as == as) {
            s_pins[i].as = NULL;
            s_pins[i].va = 0;
            s_pins[i].npages = 0;
        }
    }
    while (s_pin_hi > 0 && !s_pins[s_pin_hi - 1].as) {
        s_pin_hi--;
    }
}

/* The pages are freed before the other CPUs have flushed: no CPU can
   allocate them meanwhile (the BKL is held until cpu_tlb_shootdown has its
   acknowledgements), and stale entries are only used by ring 3 code. */
int vm_unmap(u64 va, u64 npages)
{
    if (!range_ok(va, npages) || vm_range_pinned(va, npages) || !split_edges(va, npages)) {
        return 0;
    }

    if (unmap_range(va, npages)) {
        flush_range(va, npages);
    }

    lazy_drop(g_pml4, va, npages);
    return 1;
}

/* Part of mmtest: memmove in both directions with overlaps of 1 to 600 bytes,
   memcmp, pages_alloc. Returns a mask of the checks that failed. */
static u32 lib_selftest(void)
{
    static u8 buf[700], ref[700], tmp[700];
    static const u16 dists[] = {1, 3, 7, 8, 9, 31, 64, 200, 511, 512, 600};
    static const u8 pos[] = {0, 7, 8, 9, 63, 99};
    /* called through pointers: real calls into lib.c, not /Oi intrinsics */
    void *(*volatile move)(void *, const void *, usize) = memmove;
    int (*volatile cmp)(const void *, const void *, usize) = memcmp;
    u32 fail = 0;

    for (u32 k = 0; k < sizeof dists / sizeof dists[0]; k++) {
        for (u32 m = 0; m < 4; m++) {
            u64 dist = dists[k], n = (m & 2) ? 640 - dist : 5, back = m & 1;
            u64 di = 30 + (back ? dist : 0), si = 30 + (back ? 0 : dist);
            for (u64 i = 0; i < sizeof buf; i++) {
                buf[i] = ref[i] = (u8)(i * 13 + 5);
            }
            for (u64 i = 0; i < n; i++) {
                tmp[i] = ref[si + i];
            }
            for (u64 i = 0; i < n; i++) {
                ref[di + i] = tmp[i];
            }
            move(buf + di, buf + si, n);
            for (u64 i = 0; i < sizeof buf; i++) {
                if (buf[i] != ref[i]) {
                    fail |= back ? 2 : 1;
                    break;
                }
            }
        }
    }

    for (u64 i = 0; i < 100; i++) {
        buf[i] = ref[i] = (u8)(i + 1);
    }

    if (cmp(buf, ref, 100)) {
        fail |= 4;
    }

    for (u32 k = 0; k < sizeof pos; k++) {
        u32 p = pos[k];
        ref[p] = 0x80; /* above every byte of buf: compared unsigned */

        if (cmp(buf, ref, 100) >= 0 || cmp(ref, buf, 100) <= 0 || cmp(buf, ref, p)) {
            fail |= 8;
        }

        ref[p] = buf[p];
    }

    u64 f = mm_free_pages();

    u8 *r1 = pages_alloc(3, 1), *r2 = pages_alloc(70, 1);
    if (!r1 || !r2 || mm_free_pages() != f - 73 || r1[0] || r1[3 * PAGE_SIZE - 1] || r2[0] ||
        r2[70 * PAGE_SIZE - 1] ||
        ((u64)r1 < (u64)r2 + 70 * PAGE_SIZE && (u64)r2 < (u64)r1 + 3 * PAGE_SIZE)) {
        fail |= 16;
    }

    if (r1) {
        pages_free(r1, 3);
    }

    if (r2) {
        pages_free(r2, 70);
    }

    if (mm_free_pages() != f) {
        fail |= 32;
    }

    return fail;
}

/* Part of mmtest (section 4), in the current address space as: a mapping that gets 2 MB
   pages; vm_protect of 3 pages inside one; vm_unmap of 4 pages across the
   boundary of two (both split, the third stays one 2 MB page); fresh pages
   read as zero; contents and physical addresses survive the splits. */
static u32 large_selftest(u64 *as)
{
    const u64 base = USER_MIN + PAGE_1G, n = 3 * PAGES_2M + 16, mask = PTE_P | PTE_W | PTE_NX;
    const u64 hole = base + PAGE_2M - 2 * PAGE_SIZE, rw = PTE_P | PTE_W | g_nx;
    u64 span, *d, ph7;
    u32 fail = 0;

    if (!vm_map(base, n, PTE_W | PTE_NX)) {
        return 1;
    }

    d = pd_entry(as, base, &span);
    if (!d || !(*d & PTE_PS)) {
        fail |= 2;
    }

    /* Global pages: CR4.PGE and upper-half DMAP PTE_G set when supported;
       0..4 GB identity and user mappings are never global (WoW64 shares 0..4 GB VA). */
    if (g_pge) {
        u64 dm_pte = mm_kernel_pte(DMAP_BASE);

        u64 id_pte = mm_kernel_pte(0);
        if (!(__readcr4() & CR4_PGE) || !(dm_pte & PTE_G) || (id_pte & PTE_G) ||
            (d && (*d & PTE_G))) {
            fail |= (1u << 19);
        }
    }

    for (u64 i = 0; i < n * (PAGE_SIZE / 8); i++) {
        if (((u64 *)base)[i]) {
            fail |= 4;
            break;
        }
    }
    for (u64 p = 0; p < n; p++) {
        *(u64 *)(base + p * PAGE_SIZE) = p + 1;
    }

    if (vm_query_run(base, n, mask) != n) {
        fail |= 8;
    }

    ph7 = vm_virt_to_phys(as, base + 7 * PAGE_SIZE);

    /* Pin spanning a 2 MB page boundary, GART-style vm_virt_to_phys, unmap refusal,
       unpinned-prefix split preserving pinned phys, and partial unpin. */
    {
        u64 pva = base + 10 * PAGE_SIZE;
        u64 ph10 = vm_virt_to_phys(as, pva);
        int pin1 = vm_pin(pva, PAGES_2M + 4, 1);

        int pin2 = vm_pin(base + PAGE_2M - 2 * PAGE_SIZE, 8, 1);
        if (!pin1 || !pin2 || !ph10) {
            fail |= (1u << 17);
        }

        for (u64 k = 0; k < 16; k++) {
            if (vm_virt_to_phys(as, pva + k * PAGE_SIZE) != ph10 + k * PAGE_SIZE) {
                fail |= (1u << 17);
            }
        }

        if (!vm_virt_to_phys(as, base + PAGE_2M + 3 * PAGE_SIZE)) {
            fail |= (1u << 17);
        }

        if (vm_unmap(base, 2 * PAGES_2M) != 0 || vm_unmap(pva, 1) != 0 ||
            vm_unmap(base + PAGE_2M, 4) != 0) {
            fail |= (1u << 17);
        }

        /* Unmapping unpinned prefix splits the 2 MB page without moving the pinned frames. */
        if (!vm_unmap(base, 4) || vm_virt_to_phys(as, pva) != ph10 || *(u64 *)pva != 11) {
            fail |= (1u << 17);
        }

        if (!vm_map(base, 4, PTE_W | PTE_NX)) {
            fail |= (1u << 17);
        } else {
            for (u64 p = 0; p < 4; p++) {
                *(u64 *)(base + p * PAGE_SIZE) = p + 1;
            }
        }

        if (!vm_unpin(pin1) || vm_range_pinned(pva, 4) ||
            !vm_range_pinned(base + PAGE_2M - 2 * PAGE_SIZE, 8) ||
            vm_unmap(base + PAGE_2M - 2 * PAGE_SIZE, 8) != 0) {
            fail |= (1u << 17);
        }

        if (!vm_unpin(pin2) || vm_range_pinned(base, n)) {
            fail |= (1u << 17);
        }
    }

    if (!vm_protect(base + 5 * PAGE_SIZE, 3, PTE_NX)) {
        fail |= 16;
    }

    if (vm_query(base + 5 * PAGE_SIZE) != (PTE_P | g_nx) ||
        vm_query(base + 7 * PAGE_SIZE) != (PTE_P | g_nx) || vm_query(base + 4 * PAGE_SIZE) != rw ||
        vm_query(base + 8 * PAGE_SIZE) != rw) {
        fail |= 32;
    }

    if (vm_query_run(base, n, mask) != 5 || vm_query_run(base + 5 * PAGE_SIZE, n - 5, mask) != 3 ||
        vm_query_run(base, n, PTE_P) != n) {
        fail |= 64;
    }

    if (vm_user_ok(base + 4 * PAGE_SIZE, 2 * PAGE_SIZE, 1) ||
        !vm_user_ok(base + 4 * PAGE_SIZE, 2 * PAGE_SIZE, 0) ||
        !vm_user_ok(base, 5 * PAGE_SIZE, 1)) {
        fail |= 128;
    }

    if (vm_virt_to_phys(as, base + 7 * PAGE_SIZE) != ph7) {
        fail |= 256;
    }

    if (!vm_unmap(hole, 4) || !vm_range_free(hole, 4) || vm_query(hole + 3 * PAGE_SIZE) ||
        vm_user_ok(hole - PAGE_SIZE, 2 * PAGE_SIZE, 0) || vm_query_run(hole, 8, PTE_P) != 4) {
        fail |= 512;
    }

    for (u64 p = 0; p < n; p++) {
        if ((p < 510 || p > 513) && *(u64 *)(base + p * PAGE_SIZE) != p + 1) {
            fail |= 1024;
        }
    }

    if (!vm_map(hole, 4, PTE_W | PTE_NX)) {
        fail |= 2048;
    } else {
        for (u64 i = 0; i < 4 * (PAGE_SIZE / 8); i++) {
            if (((u64 *)hole)[i]) {
                fail |= 4096;
            }
        }
        for (u64 p = 510; p <= 513; p++) {
            *(u64 *)(base + p * PAGE_SIZE) = p + 1;
        }
    }

    if (!vm_protect(base, n, PTE_W | PTE_NX) || vm_query_run(base, n, mask) != n) {
        fail |= 8192;
    }

    d = pd_entry(as, base + 2 * PAGE_2M, &span);
    if (!(fail & 2) && (!d || !(*d & PTE_PS))) {
        fail |= 16384;
    }

    for (u64 p = 0; p < n; p++) {
        if (*(u64 *)(base + p * PAGE_SIZE) != p + 1) {
            fail |= 32768;
        }
    }

    if (!vm_unmap(base, n) || !vm_range_free(base, n) || vm_query_run(base, n, PTE_P) != n) {
        fail |= 65536;
    }

    /* vm_commit over a mixed range (mapped + unmapped + 2 MB hole + mapped). */
    if (!vm_map(base, 16, PTE_NX) || !vm_map(base + 2 * PAGE_2M, 8, PTE_NX) ||
        !vm_commit(base, 2 * PAGES_2M + 16, PTE_W | PTE_NX) ||
        vm_query_run(base, 2 * PAGES_2M + 16, mask) != 2 * PAGES_2M + 16) {
        fail |= (1u << 18);
    }

    d = pd_entry(as, base + PAGE_2M, &span);
    if (!d || !(*d & PTE_PS)) {
        fail |= (1u << 18);
    }

    if (!vm_unmap(base, 2 * PAGES_2M + 16)) {
        fail |= (1u << 18);
    }

    return fail;
}

/* Part of mmtest (section 5): committed pages without memory (PTE_DZ) and a
   file view read on first use (PTE_LZ), in the current address space as.
   Returns a mask of the checks that failed. */
static i64 test_fill(void *ctx, u64 off, void *dst, u64 len)
{
    (void)ctx;
    for (u64 i = 0; i < len; i++) {
        ((u8 *)dst)[i] = (u8)((off + i) * 7 + (off + i) / 4096);
    }
    return (i64)len;
}

static u32 lazy_selftest(u64 *as)
{
    const u64 base = USER_MIN + 2 * PAGE_1G, n = 2 * PAGES_2M + 8, rw = PTE_P | PTE_W | g_nx;
    const u64 b2 = base + PAGE_2M, last = base + (n - 1) * PAGE_SIZE;
    u64 f0 = mm_free_pages(), c0 = g_charged, f1, span, *d;
    u32 fail = 0;
    int pin;

    if (!vm_commit(base, n, PTE_W | PTE_NX)) {
        return 1;
    }

    d = pd_entry(as, base, &span);
    if (f0 - mm_free_pages() > 4 || g_charged != c0 + n || !d || (*d & PTE_P) || !(*d & PTE_DZ) ||
        !(*d & PTE_PS)) {
        fail |= 2; /* charged; no memory but page tables */
    }

    if (vm_query(base + 5 * PAGE_SIZE) != rw ||
        vm_query_run(base, n, PTE_P | PTE_W | PTE_NX) != n || vm_virt_to_phys(as, base) ||
        !vm_range_free(base + n * PAGE_SIZE, 1) || vm_range_free(last, 1)) {
        fail |= 4;
    }

    if (vm_commit(base + 8 * PAGE_1G, (g_pages_free - g_charged) + 1, PTE_W) ||
        g_charged != c0 + n) {
        fail |= 8; /* more than the free memory: refused */
    }

    /* a check gives the 2 MB block a page; the kernel may then touch it */
    if (!vm_user_ok(base + 100, 8, 1) || (*d & (PTE_P | PTE_PS)) != (PTE_P | PTE_PS) ||
        g_charged != c0 + n - PAGES_2M || *(u64 *)(base + 100) || *(u64 *)(base + PAGE_2M - 8)) {
        fail |= 16;
    }

    /* protecting a part of a block without a page splits it, no page is given */
    f1 = mm_free_pages();
    if (!vm_protect(b2 + 3 * PAGE_SIZE, 2, PTE_NX) ||
        vm_query(b2 + 3 * PAGE_SIZE) != (PTE_P | g_nx) || vm_query(b2 + 5 * PAGE_SIZE) != rw ||
        g_charged != c0 + n - PAGES_2M || f1 - mm_free_pages() != 1) {
        fail |= 32;
    }

    if (vm_user_ok(b2 + 3 * PAGE_SIZE, 8, 1) || vm_virt_to_phys(as, b2 + 3 * PAGE_SIZE)) {
        fail |= 64; /* a write check of read-only pages gives no page */
    }

    pin = vm_pin(b2, 4, 0);
    if (!pin || !vm_virt_to_phys(as, b2 + 3 * PAGE_SIZE) ||
        vm_virt_to_phys(as, b2 + 4 * PAGE_SIZE) || g_charged != c0 + n - PAGES_2M - 4 ||
        *(u64 *)(b2 + 3 * PAGE_SIZE)) {
        fail |= 128; /* vm_pin gives 4 KB pages */
    }

    vm_unpin(pin);

    if (!vm_fault(last + 8, 2) || g_charged != c0 + n - PAGES_2M - 5 || *(u64 *)last ||
        vm_virt_to_phys(as, last - PAGE_SIZE)) {
        fail |= 256; /* the fault path: one page */
    }

    if (vm_fault(base + n * PAGE_SIZE, 0) || vm_fault(base, PF_P) || !vm_fault(base, 0)) {
        fail |= 512; /* not committed; protection fault; present already */
    }

    if (!vm_unmap(b2 + 8 * PAGE_SIZE, 8) || g_charged != c0 + n - PAGES_2M - 13 ||
        vm_query(b2 + 8 * PAGE_SIZE)) {
        fail |= 1024; /* decommit gives the charge back */
    }

    if (!vm_unmap(base, n) || g_charged != c0 || f0 - mm_free_pages() > 2) {
        fail |= 2048; /* all memory back but 2 page tables */
    }

    /* A file view of 3 pages + 100 bytes at file offset 8192: nothing is
       read until a page is used; vm_user_ok notes the range instead of
       blocking, vm_fill_pending reads it (all pages: read-ahead), bytes past
       the view read as zero, vm_unmap forgets the view. */
    if (!vm_map_lazy(base + 4 * PAGE_SIZE, 3 * PAGE_SIZE + 100, PTE_NX, test_fill, NULL, 8192)) {
        return fail | 4096;
    }

    f1 = mm_free_pages();

    if (vm_query(base + 4 * PAGE_SIZE) != (PTE_P | g_nx) ||
        vm_virt_to_phys(as, base + 4 * PAGE_SIZE) || vm_query(base + 8 * PAGE_SIZE) ||
        g_charged != c0) {
        fail |= 8192;
    }

    g_thread->fill_len = 0;
    if (vm_user_ok(base + 4 * PAGE_SIZE + 10, 4, 0) || g_thread->fill_va != base + 4 * PAGE_SIZE ||
        !vm_fill_pending() || g_thread->fill_len ||
        !vm_user_ok(base + 4 * PAGE_SIZE, 3 * PAGE_SIZE + 100, 0)) {
        fail |= 16384;
    }

    for (u64 i = 0; i < 4 * PAGE_SIZE; i++) {
        u8 want = i < 3 * PAGE_SIZE + 100 ? (u8)((8192 + i) * 7 + (8192 + i) / 4096) : 0;
        if (((u8 *)(base + 4 * PAGE_SIZE))[i] != want) {
            fail |= 32768;
            break;
        }
    }

    if (vm_user_ok(base + 4 * PAGE_SIZE, 8, 1) || !vm_unmap(base + 4 * PAGE_SIZE, 4) ||
        mm_free_pages() != f1) {
        fail |= 65536; /* read-only view; unmapped with its pages */
    }

    for (int i = 0; i < MAX_LAZY; i++) {
        if (s_lazy[i].as == as) {
            fail |= 131072;
        }
    }
    return fail;
}

/* Verify kernel W^X page permissions below 4 GB and in DMAP_BASE, SMEP
   enablement, KUSER_SHARED_DATA protection, FB_VIRT NX, and mm_set_kernel_exec. */
static __declspec(align(4096)) u8 s_wx_test_page[PAGE_SIZE];

static u32 wx_smep_selftest(void)
{
    const u64 perm_mask = PTE_P | PTE_W | PTE_U | PTE_NX;
    const u64 ro_nx = PTE_P | g_nx;
    const u64 rw_nx = PTE_P | PTE_W | g_nx;
    u32 fail = 0;

    u64 text_va = ((u64)(usize)&mm_init) & ~(PAGE_SIZE - 1);
    u64 data_va = ((u64)(usize)&g_kpml4_cr3) & ~(PAGE_SIZE - 1);
    u64 ro_va = ((u64)(usize)&g_kexec_hdr) & ~(PAGE_SIZE - 1);
    u64 hdr_va = g_boot.kernel_base;

    u64 t_id = mm_kernel_pte(text_va), t_dm = mm_kernel_pte(DMAP_BASE + text_va);
    if ((t_id & (perm_mask | PTE_PS | PTE_G)) != PTE_P ||
        (t_dm & (perm_mask | PTE_PS | PTE_G)) != (PTE_P | g_pge)) {
        fail |= 1u;
    }

    u64 d_id = mm_kernel_pte(data_va), d_dm = mm_kernel_pte(DMAP_BASE + data_va);
    if ((d_id & (perm_mask | PTE_PS | PTE_G)) != rw_nx ||
        (d_dm & (perm_mask | PTE_PS | PTE_G)) != (rw_nx | g_pge)) {
        fail |= 2u;
    }

    u64 r_id = mm_kernel_pte(ro_va), r_dm = mm_kernel_pte(DMAP_BASE + ro_va);
    if ((r_id & (perm_mask | PTE_PS | PTE_G)) != ro_nx ||
        (r_dm & (perm_mask | PTE_PS | PTE_G)) != (ro_nx | g_pge)) {
        fail |= 4u;
    }

    u64 h_id = mm_kernel_pte(hdr_va), h_dm = mm_kernel_pte(DMAP_BASE + hdr_va);
    if ((h_id & (perm_mask | PTE_PS | PTE_G)) != ro_nx ||
        (h_dm & (perm_mask | PTE_PS | PTE_G)) != (ro_nx | g_pge)) {
        fail |= 8u;
    }

    if (g_kuser_shared) {
        u64 ku = mm_kernel_pte(KUSER_SHARED_VA);
        u64 sib_va = KUSER_SHARED_VA + PAGE_SIZE;
        u64 sib = mm_kernel_pte(sib_va);

        int sib_in_img =
            sib_va >= g_boot.kernel_base && sib_va - g_boot.kernel_base < g_boot.kernel_size;
        if ((ku & (perm_mask | PTE_PS)) != (PTE_P | PTE_U | g_nx) || (sib & PTE_U) ||
            (!sib_in_img && (sib & (perm_mask | PTE_PS)) != rw_nx)) {
            fail |= 16u;
        }

        mm_set_kernel_exec(KUSER_SHARED_VA, 1);

        if (mm_kernel_pte(KUSER_SHARED_VA) != ku) {
            fail |= 16u;
        }
    }

    if (g_boot.fb_base) {
        u64 fb = mm_kernel_pte(FB_VIRT);
        if ((fb & (perm_mask | PTE_G)) != (rw_nx | g_pge)) {
            fail |= 32u;
        }
    }

    if (mm_smep_enabled() != g_smep || (g_smep && !(__readcr4() & CR4_SMEP))) {
        fail |= 64u;
    }

    if (mm_kernel_pte(USER_MIN) != 0) {
        fail |= 128u;
    }

    void *pg = page_alloc();
    if (!pg) {
        fail |= 256u;
    } else {
        u64 pva = (u64)(usize)pg;
        if ((mm_kernel_pte(pva) & perm_mask) != rw_nx ||
            (mm_kernel_pte(DMAP_BASE + pva) & (perm_mask | PTE_G)) != (rw_nx | g_pge)) {
            fail |= 256u;
        }

        page_free(pg);
    }

    /* Toggle an already-split .bss page RW+NX -> RX -> RW+NX without splitting a new 2 MB PDE. */
    u64 tva = (u64)(usize)s_wx_test_page;
    u64 f_before = mm_free_pages();

    if ((mm_kernel_pte(tva) & (perm_mask | PTE_PS | PTE_G)) != rw_nx) {
        fail |= 256u;
    }

    mm_set_kernel_exec(tva, 1);

    if ((mm_kernel_pte(tva) & (perm_mask | PTE_PS | PTE_G)) != PTE_P) {
        fail |= 512u;
    }

    mm_set_kernel_exec(tva, 0);

    if ((mm_kernel_pte(tva) & (perm_mask | PTE_PS | PTE_G)) != rw_nx) {
        fail |= 1024u;
    }

    if (mm_free_pages() != f_before) {
        fail |= 2048u;
    }

    return fail;
}

int mm_selftest(void)
{
    u64 free0 = mm_free_pages();
    u32 wx = wx_smep_selftest();
    int fail = 0;
    u32 more = lib_selftest();

    /* 1. mmio_map / mmio_map_wc / mmio_unmap (4 KB, 2 MB, 1 GB) */
    void *m4 = mmio_map(0xFEC00000ull, PAGE_SIZE);
    if (!m4 || vm_virt_to_phys(as_kernel(), (u64)m4) != 0xFEC00000ull) {
        fail |= 1;
    }

    mmio_unmap(m4, PAGE_SIZE);

    if (m4 && vm_virt_to_phys(as_kernel(), (u64)m4) != 0) {
        fail |= 2;
    }

    void *m2 = mmio_map_wc(0x200000000ull, 4 * PAGE_2M);
    if (!m2 || vm_virt_to_phys(as_kernel(), (u64)m2 + 0x12345) != 0x200012345ull) {
        fail |= 4;
    }

    mmio_unmap(m2, 4 * PAGE_2M);

    if (m2 && vm_virt_to_phys(as_kernel(), (u64)m2) != 0) {
        fail |= 8;
    }

    u64 before_1g = mm_free_pages();

    void *m1g = mmio_map_wc(0x400000000ull, 2 * PAGE_1G);
    if (!m1g || vm_virt_to_phys(as_kernel(), (u64)m1g + 0x12345678ull) != 0x412345678ull) {
        fail |= 16;
    }

    if (g_gb_pages && mm_free_pages() != before_1g) {
        fail |= 32; /* 1 GB pages use 0 extra PD/PT pages */
    }

    mmio_unmap(m1g, 2 * PAGE_1G);

    if (m1g && vm_virt_to_phys(as_kernel(), (u64)m1g) != 0) {
        fail |= 64;
    }

    if (mm_free_pages() != free0) {
        fail |= 128;
    }

    /* 2. dma_alloc / dma_free (aligned < 4 GB, 2 MB align, and DMA_HIGH >= 4 GB) */
    u64 p1 = 0, p2 = 0, p3 = 0;

    u64 *d1 = (u64 *)dma_alloc(16, 16, DMA_LOW4G | DMA_ZERO, &p1);
    if (!d1 || p1 >= LOW_END || (p1 & (16 * PAGE_SIZE - 1)) || (u64)d1 != p1 || d1[0] != 0 ||
        d1[16 * 512 - 1] != 0) {
        fail |= 256;
    }

    dma_free(d1, 16);

    u8 *d2 = (u8 *)dma_alloc(512, 512, DMA_LOW4G, &p2);
    if (!d2 || (p2 & (PAGE_2M - 1)) || (u64)d2 != p2) {
        fail |= 512;
    }

    dma_free(d2, 512);

    u64 *d3 = (u64 *)dma_alloc(64, 64, DMA_HIGH | DMA_ZERO, &p3);
    if (!d3 || (p3 & (64 * PAGE_SIZE - 1)) || vm_virt_to_phys(as_kernel(), (u64)d3) != p3 ||
        d3[0] != 0) {
        fail |= 1024;
    }

    int got_high = p3 >= LOW_END;
    if (g_npages > LOW_PAGES + 128 && !got_high) {
        fail |= 2048;
    }

    if (d3) {
        d3[0] = 0x1122334455667788ull;
        if (d3[0] != 0x1122334455667788ull) {
            fail |= 4096;
        }
    }

    dma_free(d3, 64);

    if (mm_free_pages() != free0) {
        fail |= 8192;
    }

    /* 3. vm_map_phys (PTE_DEV), vm_virt_to_phys, overlapping vm_pin/vm_unpin, as_destroy */
    u64 dphys = 0;
    u64 *dva = (u64 *)dma_alloc(4, 1, DMA_LOW4G | DMA_ZERO, &dphys);

    u64 *as = as_create();
    if (!dva || !as) {
        if (dva) {
            dma_free(dva, 4);
        }

        if (as) {
            as_destroy(as);
        }

        kprintf("mmtest: FAIL OOM\n");
        return 0;
    }

    dva[0] = 0xDEADBEEFCAFEBABEull;
    u64 *saved_as = g_pml4;
    as_switch(as);

    u64 uva_dev = USER_MIN + 0x100000ull;
    u64 uva_ram = USER_MIN + 0x200000ull;

    if (!vm_map_phys(uva_dev, dphys, 4, PTE_W | PTE_NX | VM_CACHE_WC)) {
        fail |= 16384;
    }

    if (vm_virt_to_phys(as, uva_dev + 0x123) != dphys + 0x123) {
        fail |= 32768;
    }

    if (*(u64 *)uva_dev != 0xDEADBEEFCAFEBABEull) {
        fail |= 65536;
    }

    u64 free_pre_dev_unmap = mm_free_pages();
    if (!vm_unmap(uva_dev, 4) || mm_free_pages() != free_pre_dev_unmap) {
        fail |= (1 << 17);
    }

    /* Re-map device phys so as_destroy also exercises PTE_DEV preservation. */
    if (!vm_map_phys(uva_dev, dphys, 4, PTE_W | PTE_NX | VM_CACHE_UC)) {
        fail |= (1 << 18);
    }

    if (vm_protect(uva_dev, 1, PTE_NX)) {
        fail |= (1 << 30); /* refused on PTE_DEV pages */
    }

    if (!vm_map(uva_ram, 4, PTE_W | PTE_NX)) {
        fail |= (1 << 19);
    }

    u64 rphys = vm_virt_to_phys(as, uva_ram + 0x456);
    if (!rphys || (rphys & 0xFFF) != 0x456) {
        fail |= (1 << 20);
    }

    int pin1 = vm_pin(uva_ram, 4, 1);

    int pin2 = vm_pin(uva_ram + PAGE_SIZE, 2, 1);
    if (!pin1 || !pin2) {
        fail |= (1 << 21);
    }

    if (!vm_range_pinned(uva_ram, 4) || vm_unmap(uva_ram, 4) != 0) {
        fail |= (1 << 22);
    }

    if (!vm_unpin(pin1)) {
        fail |= (1 << 23);
    }

    if (vm_range_pinned(uva_ram, 1) || !vm_range_pinned(uva_ram + PAGE_SIZE, 2) ||
        vm_unmap(uva_ram, 4) != 0) {
        fail |= (1 << 24);
    }

    if (!vm_unpin(pin2)) {
        fail |= (1 << 25);
    }

    if (vm_range_pinned(uva_ram, 4) || !vm_unmap(uva_ram, 4)) {
        fail |= (1 << 26);
    }

    /* Leave one pinned user page across as_destroy to verify automatic cleanup. */
    if (!vm_map(uva_ram, 2, PTE_W | PTE_NX) || !vm_pin(uva_ram, 2, 1)) {
        fail |= (1 << 27);
    }

    /* 4. 2 MB pages, split by vm_protect and vm_unmap of parts of them */
    more |= large_selftest(as) << 8;

    /* ... and one left mapped across as_destroy */
    if (!vm_map(USER_MIN + PAGE_1G, PAGES_2M, PTE_W | PTE_NX)) {
        more |= 1u << 31;
    }

    /* 5. committed pages without memory, file views read on first use; one
       of each left across as_destroy, which gives back the charge */
    u64 charged0 = g_charged;
    u32 lazy = lazy_selftest(as) | (wx << 18);

    if (!vm_commit(USER_MIN + 3 * PAGE_1G, PAGES_2M + 3, PTE_W) ||
        !vm_map_lazy(USER_MIN + 4 * PAGE_1G, PAGE_SIZE, 0, test_fill, NULL, 0)) {
        lazy |= 1u << 30;
    }

    as_switch(saved_as);
    as_destroy(as);

    if (g_charged != charged0) {
        lazy |= 1u << 31;
    }

    if (dva[0] != 0xDEADBEEFCAFEBABEull) {
        fail |= (1 << 28);
    }

    dma_free(dva, 4);

    if (mm_free_pages() != free0) {
        fail |= (1 << 29);
    }

    kprintf("mmtest: 1GB=%d high_dma=%d leaked=%lld -> %s (mask 0x%x 0x%x 0x%x)\n", g_gb_pages,
            got_high, (i64)(free0 - mm_free_pages()), fail || more || lazy ? "FAIL" : "PASS", fail,
            more, lazy);
    return fail == 0 && more == 0 && lazy == 0;
}
