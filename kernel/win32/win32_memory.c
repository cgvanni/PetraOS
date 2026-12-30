/* win32_memory.c -- kernel32.dll: heaps and virtual memory.
 */
#include "win32_int.h"

#define MEM_COMMIT                 0x1000u
#define MEM_RESERVE                0x2000u
#define MEM_DECOMMIT               0x4000u
#define MEM_RELEASE                0x8000u
#define REG_PROT_MASK              0x07FFu
#define REG_KERNEL_OWNED           0x8000u
#define HEAP_REALLOC_IN_PLACE_ONLY 0x10u
#define g_regions                  (g_proc->w.regions)

/* --------------------------------------------------------------- heap */
/* Segregated free-list + boundary-tag coalescing allocator at HEAP_BASE.
   Every block is 16-byte aligned, total size >= 32 (multiple of 16):
     Allocated: hdr[0] = total | BLK_USED | (prev_free ? BLK_PF : 0), hdr[1] = req_size
     Free:      hdr[0] = total, hdr[1] = next_free, [b+16] = prev_free, [b+total-8] = total
   Headers live in user memory and are validated before every dereference. */

#define BLK_USED   1ull
#define BLK_PF     2ull
#define BLK_PINNED 4ull /* kernel-owned block (e.g. clipboard); ring-3 cannot free/realloc */
#define BLK_SZ     (~15ull)
#define MIN_BLK    32ull

static int heap_class(u64 total)
{
    if (total <= 272) {
        return (int)((total - 32) / 16); /* 0..15: exact 16B bins */
    }

    if (total <= 512) {
        return 16;
    }

    if (total <= 1024) {
        return 17;
    }

    if (total <= 2048) {
        return 18;
    }

    if (total <= 4096) {
        return 19;
    }

    if (total <= 16384) {
        return 20;
    }

    if (total <= 65536) {
        return 21;
    }

    if (total <= 262144) {
        return 22;
    }

    return 23;
}

static int heap_grow(u64 end) /* end <= VALLOC_BASE */
{
    u64 ne = (end + 0xFFFF) & ~0xFFFFull;

    if (end <= g_heap_end) {
        return 1;
    }

    if (ne > VALLOC_BASE || !vm_map(g_heap_end, (ne - g_heap_end) / PAGE_SIZE, PTE_W | PTE_NX)) {
        return 0;
    }

    g_heap_end = ne;
    return 1;
}

static int heap_valid_hdr(u64 b, u64 *tag_out)
{
    if (b < HEAP_BASE || b + MIN_BLK > g_heap_top || (b & 15) || !uok(b, 24, 1)) {
        return 0;
    }

    u64 tag = *(const u64 *)b, sz = tag & BLK_SZ;

    if (sz < MIN_BLK || sz > g_heap_top - b) {
        return 0;
    }

    *tag_out = tag;
    return 1;
}

static void heap_set_pf(u64 nxt, int pf)
{
    u64 tag;

    if (nxt < g_heap_top && heap_valid_hdr(nxt, &tag)) {
        if (pf) {
            *(u64 *)nxt = tag | BLK_PF;
        } else {
            *(u64 *)nxt = tag & ~BLK_PF;
        }
    }
}

static void heap_insert(u64 b, u64 total)
{
    int c = heap_class(total);
    u64 head = g_heap_free[c];

    if (!uok(b, 24, 1) || !uok(b + total - 8, 8, 1)) {
        return;
    }

    ((u64 *)b)[0] = total;
    ((u64 *)b)[1] = head;
    *(u64 *)(b + 16) = 0;
    *(u64 *)(b + total - 8) = total;

    if (head && head >= HEAP_BASE && head + MIN_BLK <= g_heap_top && !(head & 15) &&
        uok(head + 16, 8, 1)) {
        *(u64 *)(head + 16) = b;
    }

    g_heap_free[c] = b;
    heap_set_pf(b + total, 1);
}

static void heap_unlink(u64 b, u64 total)
{
    int c = heap_class(total);
    u64 next = ((const u64 *)b)[1], prev = *(const u64 *)(b + 16);

    if (prev && prev >= HEAP_BASE && prev + MIN_BLK <= g_heap_top && !(prev & 15) &&
        uok(prev, 16, 1)) {
        ((u64 *)prev)[1] = next;
    } else if (g_heap_free[c] == b) {
        g_heap_free[c] = next;
    }

    if (next && next >= HEAP_BASE && next + MIN_BLK <= g_heap_top && !(next & 15) &&
        uok(next + 16, 8, 1)) {
        *(u64 *)(next + 16) = prev;
    }
}

u64 heap_alloc(u64 size, u32 flags)
{
    if (size > VALLOC_BASE - HEAP_BASE - 32) {
        return 0;
    }

    /* Windows NT Heap routes >= 512 KB allocations through VirtualAlloc (always zeroed). */
    if (size >= (512u << 10)) {
        flags |= HEAP_ZERO_MEMORY;
    }

    u64 need = (size + 16 + 15) & ~15ull;
    if (need < MIN_BLK) {
        need = MIN_BLK;
    }

    /* Search segregated free lists starting from the fitting size class. */
    for (int c = heap_class(need); c < HEAP_CLASSES; c++) {
        u64 b = g_heap_free[c];
        for (int steps = 0; b && steps < 64; steps++) {
            u64 tag;

            if (!heap_valid_hdr(b, &tag) || (tag & BLK_USED)) {
                g_heap_free[c] = 0; /* corrupt user list: abandon bin */
                break;
            }

            u64 bsz = tag & BLK_SZ;
            u64 nxt_free = ((const u64 *)b)[1];

            if (bsz >= need) {
                heap_unlink(b, bsz);

                if (bsz - need >= MIN_BLK) {
                    heap_insert(b + need, bsz - need);
                    bsz = need;
                } else {
                    heap_set_pf(b + bsz, 0);
                }

                ((u64 *)b)[0] = bsz | BLK_USED;
                ((u64 *)b)[1] = size;

                if (flags & HEAP_ZERO_MEMORY) {
                    if (!uok(b + 16, size, 1)) {
                        return 0;
                    }

                    memset((void *)(b + 16), 0, size);
                }

                return b + 16;
            }

            b = nxt_free;
        }
    }

    /* No free block: bump from g_heap_top. */
    u64 b = g_heap_top;
    if (need > VALLOC_BASE - b) {
        return 0;
    }

    if (!heap_grow(b + need) || !uok(b, 16, 1)) {
        return 0;
    }

    if ((flags & HEAP_ZERO_MEMORY) && !uok(b + 16, size, 1)) {
        return 0;
    }

    ((u64 *)b)[0] = need | BLK_USED;
    ((u64 *)b)[1] = size;

    if (flags & HEAP_ZERO_MEMORY) {
        memset((void *)(b + 16), 0, size);
    }

    g_heap_top = b + need;
    return b + 16;
}

int heap_block(u64 p, u64 *total_out, u64 *req_out, u64 *pf_out)
{
    u64 b = p - 16, tag;

    if (p < HEAP_BASE + 16 || p > g_heap_top || (p & 15)) {
        return 0;
    }

    if (!heap_valid_hdr(b, &tag) || !(tag & BLK_USED)) {
        return 0;
    }

    u64 total = tag & BLK_SZ, req = ((const u64 *)b)[1];
    if (req > total - 16) {
        return 0;
    }

    if (total_out) {
        *total_out = total;
    }

    if (req_out) {
        *req_out = req;
    }

    if (pf_out) {
        *pf_out = tag & BLK_PF;
    }

    return 1;
}

static void heap_free_blk(u64 b, u64 total, u64 pf)
{
    /* Coalesce with next physical block if free. */
    if (b + total < g_heap_top) {
        u64 ntag;

        if (heap_valid_hdr(b + total, &ntag) && !(ntag & BLK_USED)) {
            u64 nsz = ntag & BLK_SZ;
            heap_unlink(b + total, nsz);
            total += nsz;
        }
    }

    /* Coalesce with previous physical block if free. */
    if (pf && b >= HEAP_BASE + MIN_BLK && uok(b - 8, 8, 0)) {
        u64 psz = *(const u64 *)(b - 8), ptag;
        if (psz >= MIN_BLK && !(psz & 15) && psz <= b - HEAP_BASE &&
            heap_valid_hdr(b - psz, &ptag) && !(ptag & BLK_USED) && (ptag & BLK_SZ) == psz) {
            heap_unlink(b - psz, psz);
            b -= psz;
            total += psz;
        }
    }

    if (b + total == g_heap_top) {
        g_heap_top = b;
    } else {
        heap_insert(b, total);
    }
}

u64 HeapCreate(u64 *a)
{
    (void)a;
    return HEAP_BASE;
}

/* HeapCreate returns the one heap of the process; its memory is released at the end of the process.
 */
u64 HeapDestroy(u64 *a)
{
    (void)a;
    return 1;
}

/* Does not look at the heap. sqlite3.dll uses it only in debug checks. */
u64 HeapValidate(u64 *a)
{
    (void)a;
    return 1;
}

u64 HeapCompact(u64 *a)
{
    (void)a;
    return 1u << 20;
}

/* Kernel-internal LocalFree helper (frees blocks allocated by kernel heap_alloc). */
u64 LocalFree(u64 *a)
{
    u64 p = a[0], total, req, pf;
    if (!p) {
        return 0;
    }

    if (!heap_block(p, &total, &req, &pf)) {
        return p;
    }

    if (((const u64 *)(p - 16))[0] & BLK_PINNED) {
        return p;
    }

    heap_free_blk(p - 16, total, pf);
    return 0; /* NULL = success */
}

/* _PetraKernelHeapAlloc(heap, flags, size): ntdll's HeapAlloc takes its slabs and
   medium blocks from this heap, so they use no VirtualAlloc region. */
u64 HeapAlloc(u64 *a)
{
    u64 p = heap_alloc(a[2], (u32)a[1]);
    return p ? p : fail(ERROR_NOT_ENOUGH_MEMORY);
}

/* Kernel-owned user-heap block (pinned so ring-3 GlobalFree/HeapFree/HeapReAlloc
   cannot recycle it into a live uheap slab while the kernel caches the pointer). */
u64 w32_halloc(u64 size)
{
    u64 p = heap_alloc(size, 0);
    if (p) {
        ((u64 *)(p - 16))[0] |= BLK_PINNED;
    }

    return p;
}

int w32_hset_size(u64 p, u64 size)
{
    u64 total, old, pf;

    if (!heap_block(p, &total, &old, &pf) || size > total - 16) {
        return 0;
    }

    if (!(((const u64 *)(p - 16))[0] & BLK_PINNED)) {
        return 0;
    }

    ((u64 *)(p - 16))[1] = size;
    return 1;
}

u64 HeapFree(u64 *a)
{
    u64 p = a[2], total, req, pf;
    if (!p) {
        return 1;
    }

    if (!heap_block(p, &total, &req, &pf)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (((const u64 *)(p - 16))[0] & BLK_PINNED) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    heap_free_blk(p - 16, total, pf);
    return 1;
}

/* HeapReAlloc(heap, flags, p, size) */
u64 HeapReAlloc(u64 *a)
{
    u32 flags = (u32)a[1];

    u64 p = a[2], size = a[3], total, old, pf;
    if (!heap_block(p, &total, &old, &pf)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (((const u64 *)(p - 16))[0] & BLK_PINNED) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (size > VALLOC_BASE - HEAP_BASE - 32) {
        return 0;
    }

    u64 b = p - 16, need = (size + 16 + 15) & ~15ull;

    if (need < MIN_BLK) {
        need = MIN_BLK;
    }

    if (need <= total) {
        if ((flags & HEAP_ZERO_MEMORY) && size > old) {
            if (!uok(p + old, size - old, 1)) {
                return 0;
            }

            memset((void *)(p + old), 0, size - old);
        }

        /* RT-5: split excess tail based on actual block capacity `total` so repeated
           gradual shrinks release memory back to the free lists or g_heap_top. */
        if (total - need >= 32768ull && need <= (total >> 1)) {
            u64 rem = total - need;
            ((u64 *)b)[0] = need | BLK_USED | pf;
            ((u64 *)b)[1] = size;
            heap_free_blk(b + need, rem, 0);
            return p;
        }

        ((u64 *)b)[1] = size;
        return p;
    }

    if (b + total == g_heap_top) { /* top block: grow in place */
        if (need > VALLOC_BASE - b || !heap_grow(b + need)) {
            return 0;
        }

        if ((flags & HEAP_ZERO_MEMORY) && size > old) {
            if (!uok(p + old, size - old, 1)) {
                return 0;
            }

            memset((void *)(p + old), 0, size - old);
        }

        ((u64 *)b)[0] = need | BLK_USED | pf;
        ((u64 *)b)[1] = size;
        g_heap_top = b + need;
        return p;
    }

    /* Try absorbing a free next neighbor in place. */
    u64 ntag;

    if (heap_valid_hdr(b + total, &ntag) && !(ntag & BLK_USED)) {
        u64 combined = total + (ntag & BLK_SZ);
        if (combined >= need) {
            heap_unlink(b + total, ntag & BLK_SZ);

            if (combined - need >= MIN_BLK) {
                heap_insert(b + need, combined - need);
                combined = need;
            } else {
                heap_set_pf(b + combined, 0);
            }

            ((u64 *)b)[0] = combined | BLK_USED | pf;
            ((u64 *)b)[1] = size;

            if ((flags & HEAP_ZERO_MEMORY) && size > old) {
                if (!uok(p + old, size - old, 1)) {
                    return 0;
                }

                memset((void *)(p + old), 0, size - old);
            }

            return p;
        }
    }

    if (flags & HEAP_REALLOC_IN_PLACE_ONLY) {
        return 0;
    }

    u64 n = heap_alloc(size, flags);
    if (!n || !uok(n, old, 1)) {
        return 0;
    }

    memcpy((void *)n, (const void *)p, old);

    /* Re-read pf in case heap_alloc allocated the free block right before p! */
    if (heap_block(p, &total, &old, &pf)) {
        heap_free_blk(b, total, pf);
    }

    return n;
}

/* ----------------------------------------------------- virtual memory */
VadAux s_vad[MAX_PROCS];

VadAux *vad_get(void)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        if (s_vad[i].owner == g_proc) {
            return &s_vad[i];
        }
    }
    for (int i = 0; i < MAX_PROCS; i++) {
        if (!s_vad[i].owner) {
            memset(&s_vad[i], 0, sizeof s_vad[i]);
            s_vad[i].owner = g_proc;
            return &s_vad[i];
        }
    }
    return NULL;
}

static void vad_ov_clear(VadAux *v, u64 lo, u64 hi)
{
    if (!v) {
        return;
    }

    for (u32 i = 0; i < v->nov;) {
        if (lo <= v->ov[i].lo && hi >= v->ov[i].hi) {
            v->ov[i] = v->ov[--v->nov];
        } else if (lo < v->ov[i].hi && hi > v->ov[i].lo) {
            if (lo > v->ov[i].lo && hi < v->ov[i].hi) {
                if (v->nov < MAX_PROT_OV) {
                    v->ov[v->nov].lo = hi;
                    v->ov[v->nov].hi = v->ov[i].hi;
                    v->ov[v->nov].prot = v->ov[i].prot;
                    v->nov++;
                }

                v->ov[i].hi = lo;
            } else if (lo <= v->ov[i].lo) {
                v->ov[i].lo = hi;
            } else {
                v->ov[i].hi = lo;
            }

            i++;
        } else {
            i++;
        }
    }
}

static void vad_ov_set(VadAux *v, u64 lo, u64 hi, u32 prot)
{
    if (!v) {
        return;
    }

    vad_ov_clear(v, lo, hi);

    if (v->nov < MAX_PROT_OV) {
        v->ov[v->nov].lo = lo;
        v->ov[v->nov].hi = hi;
        v->ov[v->nov].prot = prot;
        v->nov++;
    }
}

static u32 vad_ov_at(const VadAux *v, u64 page)
{
    if (!v) {
        return 0;
    }

    for (u32 i = 0; i < v->nov; i++) {
        if (page >= v->ov[i].lo && page < v->ov[i].hi) {
            return v->ov[i].prot;
        }
    }
    return 0;
}

/* g_regions[0..g_nregions-1] is kept sorted by lo (non-overlapping).
   Returns the smallest index i with g_regions[i].hi > addr, or g_nregions. */
static u32 region_lower_bound(u64 addr)
{
    u32 lo = 0, hi = g_nregions;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (g_regions[mid].hi <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static int region_find(u64 lo, u64 hi)
{
    u32 i = region_lower_bound(lo);
    if (i < g_nregions && lo >= g_regions[i].lo && hi <= g_regions[i].hi) {
        return (int)i;
    }

    return -1;
}

static int region_overlaps(u64 lo, u64 hi)
{
    u32 i = region_lower_bound(lo);
    return i < g_nregions && g_regions[i].lo < hi;
}

int w32_region_overlaps(u64 base, u64 size)
{
    if (!g_proc || !size) {
        return 0;
    }

    if (size > ~0ull - base) {
        return 1;
    }

    return region_overlaps(base, base + size);
}

static int overlaps_loading_module(u64 lo, u64 hi)
{
    if (!g_proc) {
        return 0;
    }

    for (u32 i = 0; i < g_nmods; i++) {
        if (!g_mods[i].loading) {
            continue;
        }

        u64 mlo = g_mods[i].base;

        u64 mhi = mlo + ((g_mods[i].size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
        if (lo < mhi && hi > mlo) {
            return 1;
        }
    }
    return 0;
}

/* The caller has made room with regions_room(). */
static void region_insert(u64 lo, u64 hi, u16 alloc_prot)
{
    u32 i = region_lower_bound(lo);
    if (i < g_nregions) {
        memmove(&g_regions[i + 1], &g_regions[i], (g_nregions - i) * sizeof(g_regions[0]));
        memmove(&g_region_prot[i + 1], &g_region_prot[i],
                (g_nregions - i) * sizeof(g_region_prot[0]));
    }

    g_regions[i].lo = lo;
    g_regions[i].hi = hi;
    g_region_prot[i] = alloc_prot;
    g_nregions++;
    limit_used(g_proc, LIM_REGIONS, g_nregions, MAX_REGIONS);
}

static void region_remove(VadAux *v, u32 r)
{
    u64 rhi = g_regions[r].hi;
    g_nregions--;

    if (r < g_nregions) {
        memmove(&g_regions[r], &g_regions[r + 1], (g_nregions - r) * sizeof(g_regions[0]));
        memmove(&g_region_prot[r], &g_region_prot[r + 1],
                (g_nregions - r) * sizeof(g_region_prot[0]));
    }

    if (v) {
        v->va_freed = 1;
    }

    if (((rhi + 0xFFFF) & ~0xFFFFull) == g_valloc_next) {
        u32 i = region_lower_bound(VALLOC_END);
        u64 top = VALLOC_BASE;
        while (i > 0) {
            i--;

            if (g_regions[i].hi <= VALLOC_BASE) {
                break;
            }

            if (g_regions[i].hi <= VALLOC_END) {
                top = g_regions[i].hi;
                break;
            }
        }
        g_valloc_next = (top + 0xFFFF) & ~0xFFFFull;
    }
}

/* Single linear scan over gaps between sorted regions in [VALLOC_BASE, VALLOC_END). */
static u64 valloc_pick_gap(u64 span, u64 align)
{
    u64 npages = span / PAGE_SIZE;
    u64 cursor = VALLOC_BASE;
    u32 i = region_lower_bound(VALLOC_BASE);
    for (; i <= g_nregions; i++) {
        u64 lim = (i < g_nregions && g_regions[i].lo < VALLOC_END) ? g_regions[i].lo : VALLOC_END;

        u64 cand = (cursor + align) & ~align;
        if (cand >= VALLOC_BASE && cand < lim && span <= lim - cand &&
            vm_range_free(cand, npages)) {
            return cand;
        }

        if (i == g_nregions || g_regions[i].hi >= VALLOC_END) {
            break;
        }

        if (g_regions[i].hi > cursor) {
            cursor = g_regions[i].hi;
        }
    }
    return 0;
}

/* Pick a 64 KB-aligned VA range of `span` bytes in [VALLOC_BASE, VALLOC_END),
   reusing freed gaps when available. Returns 0 on failure. A span of 2 MB or
   more is 2 MB aligned, so that vm_map can use 2 MB pages for all of it. */
static u64 valloc_pick_va(VadAux *v, u64 span)
{
    u64 npages = span / PAGE_SIZE;
    u64 align = span >= 0x200000ull ? 0x1FFFFFull : 0xFFFFull;

    if (v && v->va_freed) {
        u64 gap = valloc_pick_gap(span, align);
        if (gap) {
            return gap;
        }

        v->va_freed = 0;
    }

    u64 next = (g_valloc_next + align) & ~align;
    if (next >= VALLOC_BASE && next <= VALLOC_END && span <= VALLOC_END - next &&
        !region_overlaps(next, next + span) && vm_range_free(next, npages)) {
        return next;
    }

    return valloc_pick_gap(span, align);
}

/* PAGE_* -> PTE flags. Tracks PAGE_NOACCESS (0x01) and PAGE_GUARD (0x100) via VadAux. */
static int prot_flags(u32 prot, u64 *fl)
{
    if (prot & ~0x7FFu) {
        return 0;
    }

    switch (prot & 0xFFu) {
    case 0x01:
    case 0x02: *fl = PTE_NX; return 1;
    case 0x04:
    case 0x08: *fl = PTE_W | PTE_NX; return 1;
    case 0x10:
    case 0x20: *fl = 0; return 1;
    case 0x40:
    case 0x80: *fl = PTE_W; return 1;
    }
    return 0;
}

static int prot_needs_ov(u32 prot)
{
    return (prot & 0xFFu) == PAGE_NOACCESS || (prot & 0x100u) != 0;
}

static u32 pte_to_prot(u64 pte, const VadAux *v, u64 page)
{
    u32 ov = vad_ov_at(v, page);
    if (ov) {
        return ov;
    }

    if (!pte) {
        return PAGE_NOACCESS;
    }

    return (pte & PTE_NX) ? ((pte & PTE_W) ? PAGE_READWRITE : PAGE_READONLY)
                          : ((pte & PTE_W) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ);
}

static u64 regions_pages(u32 cap)
{
    return ((u64)cap * (sizeof(g_regions[0]) + sizeof(g_region_prot[0])) + PAGE_SIZE - 1) /
           PAGE_SIZE;
}

/* Room for one more region: 1 if there is. The usual case is one comparison. A full table
   moves into a block of twice the size, at most 9 times in the life of a process; the block
   never shrinks and is freed when the process ends. With MAX_REGIONS entries in use, or
   without kernel memory for the new block, there is no room and the call fails; the first
   case is logged once per process (limits.c). */
static int regions_room(void)
{
    if (g_nregions < g_region_cap) {
        return 1;
    }

    if (g_region_cap >= MAX_REGIONS) {
        limit_full(g_proc, LIM_REGIONS, MAX_REGIONS);
        return 0;
    }

    u32 cap = g_region_cap ? g_region_cap * 2 : REGIONS_FIRST;

    u8 *blk = pages_alloc(regions_pages(cap), 0);
    if (!blk) {
        return 0;
    }

    u16 *prot = (u16 *)(blk + (u64)cap * sizeof(g_regions[0]));

    if (g_nregions) {
        memcpy(blk, g_regions, g_nregions * sizeof(g_regions[0]));
        memcpy(prot, g_region_prot, g_nregions * sizeof(prot[0]));
    }

    if (g_regions) {
        pages_free(g_regions, regions_pages(g_region_cap));
    }

    g_regions = (void *)blk;
    g_region_prot = prot;
    g_region_cap = cap;
    return 1;
}

/* The process ends (win32_proc_exit). */
void regions_proc_exit(struct Process *p)
{
    if (p->w.regions) {
        pages_free(p->w.regions, regions_pages(p->w.region_cap));
    }

    p->w.regions = NULL;
    p->w.region_prot = NULL;
    p->w.nregions = p->w.region_cap = 0;
}

/* VirtualAlloc(addr, size, type, protect).
   MEM_RESERVE alone reserves VA in g_regions without mapping physical pages;
   MEM_COMMIT commits the subrange (vm_commit: charged now, memory on first
   use), so a commit larger than the free memory fails here. */
static u64 virtual_alloc_impl(u64 *a, int kernel_owned)
{
    u64 addr = a[0], size = a[1], fl, lo, hi;

    u32 type = (u32)a[2], prot = (u32)a[3];
    if (!size || !(type & (MEM_COMMIT | MEM_RESERVE)) || !prot_flags(prot, &fl)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (size > VALLOC_END - VALLOC_BASE) {
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    VadAux *v = vad_get();
    u64 pte_fl = prot_needs_ov(prot) ? PTE_NX : fl;

    if (addr) {
        u64 umax = IS_WOW64 ? WOW64_USER_MAX : USER_MAX;
        if (addr >= umax) {
            return fail(ERROR_INVALID_ADDRESS);
        }

        lo = addr & ~((type & MEM_RESERVE) ? 0xFFFFull : PAGE_SIZE - 1);

        hi = (addr + size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        if (hi <= lo || !pe_va_ok(lo, hi - lo, 0)) {
            return fail(ERROR_INVALID_ADDRESS);
        }

        if (!(type & MEM_RESERVE)) { /* commit inside an existing region */
            int r = region_find(lo, hi);
            if (r < 0 || (!kernel_owned && (g_region_prot[r] & REG_KERNEL_OWNED))) {
                return fail(ERROR_INVALID_ADDRESS);
            }

            if (!vm_commit(lo, (hi - lo) / PAGE_SIZE, pte_fl)) {
                return fail(ERROR_NOT_ENOUGH_MEMORY);
            }

            if (prot_needs_ov(prot)) {
                vad_ov_set(v, lo, hi, prot);
            } else {
                vad_ov_clear(v, lo, hi);
            }

            if (!kernel_owned && g_proc &&
                ((prot & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                          PAGE_EXECUTE_WRITECOPY)) != 0u ||
                 !(pte_fl & PTE_NX))) {
                proc_taint_code(g_proc);
            }

            return lo;
        }

        if (!regions_room()) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        if (region_overlaps(lo, hi) || !vm_range_free(lo, (hi - lo) / PAGE_SIZE)) {
            return fail(ERROR_INVALID_ADDRESS);
        }
    } else {
        u64 span = (size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

        if (!regions_room()) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        lo = valloc_pick_va(v, span);
        if (!lo) {
            return fail(ERROR_NOT_ENOUGH_MEMORY);
        }

        hi = lo + span;
    }

    region_insert(lo, hi, (u16)((prot & REG_PROT_MASK) | (kernel_owned ? REG_KERNEL_OWNED : 0u)));

    if (lo >= VALLOC_BASE && lo < VALLOC_END && hi > g_valloc_next) {
        g_valloc_next = (hi + 0xFFFF) & ~0xFFFFull;
    }

    if ((type & MEM_COMMIT) && !vm_commit(lo, (hi - lo) / PAGE_SIZE, pte_fl)) {
        int r = region_find(lo, hi);
        if (r >= 0) {
            region_remove(v, (u32)r);
        }

        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    if ((type & MEM_COMMIT) && prot_needs_ov(prot)) {
        vad_ov_set(v, lo, hi, prot);
    }

    if (!kernel_owned && g_proc &&
        ((prot & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                  PAGE_EXECUTE_WRITECOPY)) != 0u ||
         !(pte_fl & PTE_NX))) {
        proc_taint_code(g_proc);
    }

    return lo;
}

u64 VirtualAlloc(u64 *a) { return virtual_alloc_impl(a, 0); }

/* VirtualFree(addr, size, type). MEM_RELEASE frees a whole region and needs
   its base address; MEM_DECOMMIT frees pages inside one region (size 0 = all
   of it when addr is the base). Only VirtualAlloc regions can be freed;
   kernel-owned regions (file views, DIB sections, etc.) cannot be freed or
   decommitted directly by ring 3. */
static u64 virtual_free_impl(u64 *a, int kernel_ok)
{
    u64 addr = a[0], size = a[1], lo, hi;
    u32 type = (u32)a[2];
    int r;

    if (!addr || (type != MEM_RELEASE && type != MEM_DECOMMIT) || (type == MEM_RELEASE && size)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    lo = addr & ~(PAGE_SIZE - 1);

    u64 umax = IS_WOW64 ? WOW64_USER_MAX : USER_MAX;
    if (lo >= umax || size > umax - lo) {
        return fail(ERROR_INVALID_ADDRESS);
    }

    hi = size ? (addr + size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1) : lo + PAGE_SIZE;

    r = region_find(lo, hi);
    if (r < 0 || (!size && lo != g_regions[r].lo)) {
        return fail(ERROR_INVALID_ADDRESS);
    }

    if (!size) {
        hi = g_regions[r].hi;
    }

    if (!kernel_ok && (g_region_prot[r] & REG_KERNEL_OWNED)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!kernel_ok && overlaps_loading_module(lo, hi)) {
        return fail(ERROR_ACCESS_DENIED);
    }

    if (vm_range_pinned(lo, (hi - lo) / PAGE_SIZE)) {
        return fail(ERROR_BUSY);
    }

    if (!vm_unmap(lo, (hi - lo) / PAGE_SIZE)) {
        return fail(ERROR_INVALID_ADDRESS);
    }

    VadAux *v = vad_get();
    vad_ov_clear(v, lo, hi);

    if (type == MEM_RELEASE) {
        region_remove(v, (u32)r);
    }

    return 1;
}

u64 VirtualFree(u64 *a) { return virtual_free_impl(a, 0); }

/* GlobalMemoryStatusEx(MEMORYSTATUSEX *): 64 bytes, dwLength set by the caller.
   There is no paging file: the commit limit is the RAM, and what can still
   be committed is the free memory minus the committed pages not used yet. */
u64 GlobalMemoryStatusEx(u64 *a)
{
    u64 total = mm_total_pages() * PAGE_SIZE, avail = mm_free_pages() * PAGE_SIZE;
    u64 commit = mm_charged_pages() * PAGE_SIZE;

    if (!uok(a[0], sizeof(WinMemoryStatusEx), 1)) {
        return fail(ERROR_NOACCESS);
    }

    if (*(const u32 *)a[0] != (u32)sizeof(WinMemoryStatusEx)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    u64 *m = (u64 *)a[0];
    *(u32 *)(a[0] + 4) = (u32)((total - avail) * 100 / total); /* dwMemoryLoad */
    m[1] = total;                                              /* ullTotalPhys     */
    m[2] = avail;                                              /* ullAvailPhys     */
    m[3] = total;                               /* ullTotalPageFile: there is no paging */
    m[4] = avail > commit ? avail - commit : 0; /* ullAvailPageFile */
    m[5] = VALLOC_END - VALLOC_BASE;            /* ullTotalVirtual  */
    m[6] = VALLOC_END - g_valloc_next;          /* ullAvailVirtual  */
    m[7] = 0;
    return 1;
}

/* GlobalMemoryStatus(MEMORYSTATUS *): 56 bytes on x64 (dwLength + dwMemoryLoad + 6 SIZE_T). */
u64 GlobalMemoryStatus(u64 *a)
{
    u64 total = mm_total_pages() * PAGE_SIZE, avail = mm_free_pages() * PAGE_SIZE;
    u64 commit = mm_charged_pages() * PAGE_SIZE;

    if (!uok(a[0], sizeof(WinMemoryStatus), 1)) {
        return fail(ERROR_NOACCESS);
    }

    u32 *d = (u32 *)a[0];
    u64 *m = (u64 *)a[0];
    d[0] = (u32)sizeof(WinMemoryStatus);
    d[1] = (u32)((total - avail) * 100 / total);
    m[1] = total;
    m[2] = avail;
    m[3] = total;
    m[4] = avail > commit ? avail - commit : 0;
    m[5] = VALLOC_END - VALLOC_BASE;
    m[6] = VALLOC_END - g_valloc_next;
    return 1;
}

u64 VirtualAllocEx(u64 *a)
{
    if (a[0] != H_PROCESS) {
        return fail(ERROR_ACCESS_DENIED);
    }

    return VirtualAlloc(a + 1);
}

u64 VirtualFreeEx(u64 *a)
{
    if (a[0] != H_PROCESS) {
        return fail(ERROR_ACCESS_DENIED);
    }

    return VirtualFree(a + 1);
}

/* The kernel writes into this memory without vm_user_ok: it gets its
   memory now (the BKL may be released while it is zeroed). */
u64 w32_valloc(u64 size)
{
    u64 a[4] = {0, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE};

    u64 base = virtual_alloc_impl(a, 1);
    if (base && !vm_user_fill(base, size, 1)) {
        w32_vfree(base);
        return fail(ERROR_NOT_ENOUGH_MEMORY);
    }

    return base;
}

u64 w32_vreserve(u64 size, u32 prot)
{
    u64 a[4] = {0, size, MEM_RESERVE, prot};
    return virtual_alloc_impl(a, 1);
}

int w32_vfree(u64 base)
{
    u64 a[3] = {base, 0, MEM_RELEASE};
    return (int)virtual_free_impl(a, 1);
}

/* VirtualProtect(addr, size, new, &old). Thunk, info, and loading-module pages are refused. */
u64 VirtualProtect(u64 *a)
{
    u64 addr = a[0], size = a[1], po = a[3], fl, lo, hi, pte;

    u32 prot = (u32)a[2], old;
    if (!prot_flags(prot, &fl)) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(po, 4, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 umax = IS_WOW64 ? WOW64_USER_MAX : USER_MAX;
    if (!size || addr >= umax || size > umax - addr) {
        return fail(ERROR_INVALID_ADDRESS);
    }

    lo = addr & ~(PAGE_SIZE - 1);

    hi = (addr + size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (overlaps_loading_module(lo, hi)) {
        return fail(ERROR_ACCESS_DENIED);
    }

    /* committed (vm_query_run counts pages without memory yet; uok would give them memory) */
    if (vm_query_run(lo, (hi - lo) / PAGE_SIZE, PTE_P) != (hi - lo) / PAGE_SIZE ||
        (lo < THUNK_END && hi > INFO_BASE)) {
        return fail(ERROR_INVALID_ADDRESS);
    }

    VadAux *v = vad_get();
    pte = vm_query(lo); /* old protection of the first page */
    old = pte_to_prot(pte, v, lo);

    u64 pte_fl = prot_needs_ov(prot) ? PTE_NX : fl;
    if (!vm_protect(lo, (hi - lo) / PAGE_SIZE, pte_fl)) {
        return fail(ERROR_INVALID_ADDRESS);
    }

    if (prot_needs_ov(prot)) {
        vad_ov_set(v, lo, hi, prot);
    } else {
        vad_ov_clear(v, lo, hi);
    }

    if (g_proc && ((prot & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                            PAGE_EXECUTE_WRITECOPY)) != 0u ||
                   !(pte_fl & PTE_NX))) {
        proc_taint_code(g_proc);
    }

    return uput(po, &old, 4) ? 1 : fail(ERROR_NOACCESS); /* po may now be read-only */
}

u64 VirtualProtectEx(u64 *a)
{
    if (a[0] != H_PROCESS) {
        return fail(ERROR_ACCESS_DENIED);
    }

    return VirtualProtect(a + 1);
}

/* VirtualQuery(addr, MEMORY_BASIC_INFORMATION *, len): 48 bytes on x64. */
u64 VirtualQuery(u64 *a)
{
    u64 addr = a[0] & ~(PAGE_SIZE - 1), buf = a[1], len = a[2];
    u8 mbi[48];

    if (len < sizeof mbi) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    if (!uok(buf, sizeof mbi, 1)) {
        return fail(ERROR_NOACCESS);
    }

    u64 umin = IS_WOW64 ? WOW64_USER_MIN : USER_MIN;

    u64 umax = IS_WOW64 ? WOW64_USER_MAX : USER_MAX;
    if (addr < umin || addr >= umax) {
        return fail(ERROR_INVALID_PARAMETER);
    }

    VadAux *v = vad_get();
    int r = region_find(addr, addr + PAGE_SIZE);
    u64 pte = vm_query(addr);
    u32 ov = vad_ov_at(v, addr);
    /* RegionSize: the pages from addr up to the first one that differs in
       its region (end of addr's region; for free memory, the start of the
       next region), its vm_query() value, or its protection override. */
    u64 lim = (r >= 0) ? g_regions[r].hi : umax;

    if (r < 0 && !pte) {
        u32 nxt = region_lower_bound(addr);
        if (nxt < g_nregions && g_regions[nxt].lo < lim) {
            lim = g_regions[nxt].lo;
        }
    }

    if (v) {
        for (u64 b = addr;;) { /* next protection-override boundary with a different override */
            u64 nb = lim;
            for (u32 i = 0; i < v->nov; i++) {
                if (v->ov[i].lo > b && v->ov[i].lo < nb) {
                    nb = v->ov[i].lo;
                }

                if (v->ov[i].hi > b && v->ov[i].hi < nb) {
                    nb = v->ov[i].hi;
                }
            }

            if (nb >= lim || vad_ov_at(v, nb) != ov) {
                lim = nb;
                break;
            }

            b = nb;
        }
    }

    u64 rsz = vm_query_run(addr, (lim - addr) / PAGE_SIZE, PTE_P | PTE_W | PTE_NX) * PAGE_SIZE;
    memset(mbi, 0, sizeof mbi);
    *(u64 *)(mbi + 0) = addr; /* BaseAddress */

    if (r >= 0) {
        u32 rp = g_region_prot[r] & REG_PROT_MASK;
        u32 ap = rp ? rp : PAGE_READWRITE;
        *(u64 *)(mbi + 8) = g_regions[r].lo; /* AllocationBase */
        *(u32 *)(mbi + 16) = ap;             /* AllocationProtect */
        *(u64 *)(mbi + 24) = rsz;            /* RegionSize */
        *(u32 *)(mbi + 32) = pte ? MEM_COMMIT : MEM_RESERVE;
        *(u32 *)(mbi + 36) = pte ? pte_to_prot(pte, v, addr) : 0u;
        *(u32 *)(mbi + 40) = MEM_PRIVATE;
    } else {
        u32 prot = pte ? pte_to_prot(pte, v, addr) : PAGE_NOACCESS;
        u64 abase = pte ? addr : 0;
        u32 mtype = pte ? MEM_PRIVATE : 0;

        if (pte) {
            u64 tebs[MAX_PROC_THREADS];
            int nt = proc_thread_tebs(tebs, MAX_PROC_THREADS);
            int matched = 0;
            for (int i = 0; i < nt; i++) {
                u64 s_hi = IS_WOW64 ? (WOW64_BASE + *(const u32 *)(tebs[i] + 0x04))
                                    : *(const u64 *)(tebs[i] + 0x08);

                u64 s_lo = IS_WOW64 ? (WOW64_BASE + *(const u32 *)(tebs[i] + 0x08))
                                    : *(const u64 *)(tebs[i] + 0x10);
                if (addr >= s_lo && addr < s_hi) {
                    abase = s_lo;

                    if (addr + rsz > s_hi) {
                        rsz = s_hi - addr;
                    }

                    matched = 1;
                    break;
                }
            }

            if (!matched) {
                for (u32 i = 0; i < g_nmods; i++) {
                    u64 m_lo = g_mods[i].base;

                    u64 m_hi = m_lo + ((g_mods[i].size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
                    if (addr >= m_lo && addr < m_hi) {
                        abase = m_lo;
                        mtype = MEM_IMAGE;

                        if (addr + rsz > m_hi) {
                            rsz = m_hi - addr;
                        }

                        break;
                    }
                }
            }
        }

        *(u64 *)(mbi + 8) = abase;            /* AllocationBase */
        *(u32 *)(mbi + 16) = pte ? prot : 0u; /* AllocationProtect */
        *(u64 *)(mbi + 24) = rsz;             /* RegionSize */
        *(u32 *)(mbi + 32) = pte ? MEM_COMMIT : MEM_FREE;
        *(u32 *)(mbi + 36) = prot; /* Protect */
        *(u32 *)(mbi + 40) = mtype;
    }

    memcpy((void *)buf, mbi, sizeof mbi);
    return sizeof mbi;
}
