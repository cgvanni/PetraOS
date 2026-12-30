/* exfat_dcache.inl -- 16 MB 4-way set-associative write-back file-data cache.
 * Included once by kernel/fs/exfat.c. All callers hold g_fs.
 *
 * Keyed by 4 KB-aligned volume byte offset (pos & ~(CPAGE - 1)).
 * - Allocates up to 4 x 4 MB chunks (16 MB = 4096 pages), degrading cleanly
 *   to 8 MB or 4 MB on low-RAM guests.
 * - Multi-page read coalescing: on misses, reads up to 16 consecutive missing
 *   4 KB pages (64 KB) in a single USB/NVMe transfer.
 * - Write-back for writes <= 64 KB: coalesces tiny 1-4 KB SQLite/browser writes
 *   in RAM and flushes contiguous runs (up to 64 KB per transfer) in sorted
 *   offset order before metadata commits (fs_close / fs_sync / fs_end / shrink).
 *   VolumeDirty = 1 is set on disk before the first write, preserving full
 *   exFAT crash consistency.
 */

#define DCACHE_MAX_CHUNKS 4u
#define DCACHE_CHUNK_PGS  1024u /* 4 MB per chunk */
#define DCACHE_WAYS       4u
#define DCACHE_MAX_PAGES  (DCACHE_MAX_CHUNKS * DCACHE_CHUNK_PGS) /* 4096 pages = 16 MB */
#define DCACHE_MAX_READ   65536ull
#define DCACHE_MAX_WRITE  65536ull
#define DCACHE_STAGE_PGS  16u /* 64 KB coalescing buffer */
#define DCACHE_MAX_FAILS  8u  /* poison dirty page after N write errors */

typedef struct DPage {
    u64 pos;
    u32 lru;
    u8 valid;
    u8 dirty;
    u8 fail_cnt;
    u8 poisoned; /* 1 if writeback failed MAX_FAILS times: never evict */
} DPage;

static DPage g_dp[DCACHE_MAX_PAGES];
static u8 *g_dcache_chunk[DCACHE_MAX_CHUNKS];
static u8 *g_dcache_stage;
static u32 g_dcache_nchunks;
static u32 g_dcache_sets;  /* power of 2: 256, 512, or 1024 */
static u32 g_dcache_pages; /* g_dcache_sets * DCACHE_WAYS */
static u32 g_dcache_lru;
static u32 g_dcache_dirty_cnt;

typedef struct DFlushItem {
    u64 pos;
    u32 idx;
} DFlushItem;
static DFlushItem g_dflush[DCACHE_MAX_PAGES];

static u8 *dcache_ptr(u32 idx)
{
    return g_dcache_chunk[idx >> 10] + ((usize)(idx & (DCACHE_CHUNK_PGS - 1u)) << 12);
}

static void dcache_drop(void)
{
    for (u32 i = 0; i < DCACHE_MAX_PAGES; i++) {
        g_dp[i].valid = 0;
        g_dp[i].dirty = 0;
        g_dp[i].fail_cnt = 0;
        g_dp[i].poisoned = 0;
    }
    g_dcache_dirty_cnt = 0;
}

static void dcache_alloc(void)
{
    if (g_dcache_nchunks) {
        return;
    }

    u32 n = 0;
    for (u32 i = 0; i < DCACHE_MAX_CHUNKS; i++) {
        u8 *p = (u8 *)pages_alloc(DCACHE_CHUNK_PGS, 0);
        if (!p) {
            break;
        }

        g_dcache_chunk[n++] = p;
    }

    /* Keep chunk count a power of 2 (1, 2, or 4) so set indexing is a bitmask. */
    if (n == 3) {
        pages_free(g_dcache_chunk[2], DCACHE_CHUNK_PGS);
        g_dcache_chunk[2] = NULL;
        n = 2;
    }

    if (n) {
        g_dcache_stage = (u8 *)pages_alloc(DCACHE_STAGE_PGS, 0);
        if (!g_dcache_stage) {
            for (u32 i = 0; i < n; i++) {
                pages_free(g_dcache_chunk[i], DCACHE_CHUNK_PGS);
                g_dcache_chunk[i] = NULL;
            }
            n = 0;
        }
    }

    g_dcache_nchunks = n;
    g_dcache_pages = n * DCACHE_CHUNK_PGS;
    g_dcache_sets = g_dcache_pages / DCACHE_WAYS;
    dcache_drop();
}

static void dcache_free(void)
{
    dcache_drop();
    for (u32 i = 0; i < g_dcache_nchunks; i++) {
        if (g_dcache_chunk[i]) {
            pages_free(g_dcache_chunk[i], DCACHE_CHUNK_PGS);
            g_dcache_chunk[i] = NULL;
        }
    }

    if (g_dcache_stage) {
        pages_free(g_dcache_stage, DCACHE_STAGE_PGS);
        g_dcache_stage = NULL;
    }

    g_dcache_nchunks = 0;
    g_dcache_pages = 0;
    g_dcache_sets = 0;
}

static u32 dcache_set_base(u64 p0)
{
    return (u32)(((p0 >> 12) & (g_dcache_sets - 1u)) * DCACHE_WAYS);
}

static u32 dcache_find(u64 p0)
{
    u32 base = dcache_set_base(p0);
    for (u32 w = 0; w < DCACHE_WAYS; w++) {
        u32 idx = base + w;
        if (g_dp[idx].valid && g_dp[idx].pos == p0) {
            return idx;
        }
    }
    return g_dcache_pages;
}

static int dcache_writeback_one(u32 idx)
{
    if (!g_dp[idx].valid || !g_dp[idx].dirty) {
        return 1;
    }

    u64 p0 = g_dp[idx].pos;

    u64 len = V.bytes - p0 < CPAGE ? V.bytes - p0 : CPAGE;
    if (!dev_rw(1, p0, len, dcache_ptr(idx))) {
        g_dp[idx].fail_cnt++;

        if ((u32)g_dp[idx].fail_cnt >= DCACHE_MAX_FAILS) {
            V.dirty_at_mount = 1;
            V.ro_fault = 1;
            V.poisoned_meta_or_data = 1;
            /* Never poison more than 2 of the 4 ways in a set; drop a 3rd failing page. */
            u32 base = (idx / DCACHE_WAYS) * DCACHE_WAYS;
            u32 npois = 0;
            for (u32 w = 0; w < DCACHE_WAYS; w++) {
                u32 j = base + w;
                if (j != idx && g_dp[j].valid && g_dp[j].poisoned) {
                    npois++;
                }
            }

            if (!g_dp[idx].poisoned && npois >= 2u) {
                kprintf("exfat: dcache: dropping dirty page at off=%llu after %u write failures "
                        "(set poison cap)\n",
                        p0, (u32)g_dp[idx].fail_cnt);
                g_dp[idx].valid = 0;
                g_dp[idx].dirty = 0;
                g_dp[idx].poisoned = 0;
                g_dp[idx].fail_cnt = 0;
            } else {
                kprintf("exfat: dcache: poisoning dirty page at off=%llu after %u write failures\n",
                        p0, (u32)g_dp[idx].fail_cnt);
                g_dp[idx].dirty = 0;
                g_dp[idx].poisoned = 1;
                g_dp[idx].fail_cnt = 0;
            }

            if (g_dcache_dirty_cnt) {
                g_dcache_dirty_cnt--;
            }
        }

        return 0;
    }

    g_dp[idx].dirty = 0;
    g_dp[idx].poisoned = 0;
    g_dp[idx].fail_cnt = 0;

    if (g_dcache_dirty_cnt) {
        g_dcache_dirty_cnt--;
    }

    return 1;
}

static u32 dcache_pick_victim(u64 p0)
{
    u32 base = dcache_set_base(p0);
    u32 vic = g_dcache_pages;
    for (u32 w = 0; w < DCACHE_WAYS; w++) {
        u32 idx = base + w;
        if (!g_dp[idx].valid) {
            return idx;
        }

        if (g_dp[idx].poisoned) {
            continue;
        }

        /* Prefer evicting clean LRU pages before dirty pages. */
        if (vic == g_dcache_pages) {
            vic = idx;
        } else if (g_dp[vic].dirty && !g_dp[idx].dirty) {
            vic = idx;
        } else if (g_dp[vic].dirty == g_dp[idx].dirty && (i32)(g_dp[idx].lru - g_dp[vic].lru) < 0) {
            vic = idx;
        }
    }
    return vic;
}

static int dcache_flush(void)
{
    if (!g_dcache_nchunks || !g_dcache_dirty_cnt) {
        return 1;
    }

    u32 n = 0;
    for (u32 i = 0; i < g_dcache_pages; i++) {
        if (g_dp[i].valid && g_dp[i].dirty) {
            g_dflush[n].pos = g_dp[i].pos;
            g_dflush[n].idx = i;
            n++;
        }
    }
    /* Shellsort by volume offset so physically adjacent pages coalesce. */
    for (u32 gap = n >> 1; gap > 0; gap >>= 1) {
        for (u32 i = gap; i < n; i++) {
            DFlushItem tmp = g_dflush[i];
            u32 j = i;
            while (j >= gap && g_dflush[j - gap].pos > tmp.pos) {
                g_dflush[j] = g_dflush[j - gap];
                j -= gap;
            }
            g_dflush[j] = tmp;
        }
    }
    int ok = 1;
    u32 i = 0;
    while (i < n) {
        u64 start = g_dflush[i].pos;
        u32 run = 1;
        while (i + run < n && run < DCACHE_STAGE_PGS &&
               g_dflush[i + run].pos == start + (u64)run * CPAGE &&
               start + (u64)(run + 1) * CPAGE <= V.bytes) {
            run++;
        }

        if (run == 1) {
            if (!dcache_writeback_one(g_dflush[i].idx)) {
                ok = 0;
            }
        } else {
            for (u32 r = 0; r < run; r++) {
                memcpy(g_dcache_stage + (usize)r * CPAGE, dcache_ptr(g_dflush[i + r].idx), CPAGE);
            }

            if (!dev_rw(1, start, (u64)run * CPAGE, g_dcache_stage)) {
                /* Coalesced write failed: retry page-by-page so healthy pages flush
                   and only persistently failing pages accumulate fail_cnt. */
                for (u32 r = 0; r < run; r++) {
                    if (!dcache_writeback_one(g_dflush[i + r].idx)) {
                        ok = 0;
                    }
                }
            } else {
                for (u32 r = 0; r < run; r++) {
                    u32 idx = g_dflush[i + r].idx;
                    if (g_dp[idx].dirty) {
                        g_dp[idx].dirty = 0;
                        g_dp[idx].poisoned = 0;
                        g_dp[idx].fail_cnt = 0;

                        if (g_dcache_dirty_cnt) {
                            g_dcache_dirty_cnt--;
                        }
                    }
                }
            }
        }

        i += run;
    }
    return ok;
}

static int dcache_flush_range(u64 pos, u64 len)
{
    if (!g_dcache_nchunks || !g_dcache_dirty_cnt || !len) {
        return 1;
    }

    u64 p = pos & ~(u64)(CPAGE - 1);
    u64 end = pos + len;
    int ok = 1;
    while (p < end) {
        u32 idx = dcache_find(p);
        if (idx < g_dcache_pages && g_dp[idx].dirty) {
            if (!dcache_writeback_one(idx)) {
                ok = 0;
            }
        }

        p += CPAGE;
    }
    return ok;
}

static void dcache_invalidate_range(u64 pos, u64 len)
{
    if (!g_dcache_nchunks || !len) {
        return;
    }

    u64 p = pos & ~(u64)(CPAGE - 1);
    u64 end = pos + len;
    while (p < end) {
        u32 idx = dcache_find(p);
        if (idx < g_dcache_pages && !g_dp[idx].poisoned) {
            if (g_dp[idx].dirty && g_dcache_dirty_cnt) {
                g_dcache_dirty_cnt--;
            }

            g_dp[idx].valid = 0;
            g_dp[idx].dirty = 0;
            g_dp[idx].fail_cnt = 0;
        }

        p += CPAGE;
    }
}

static void dcache_write_update(u64 pos, u64 len, const u8 *buf)
{
    if (!g_dcache_nchunks || !len) {
        return;
    }

    u64 p = pos & ~(u64)(CPAGE - 1);
    u64 end = pos + len;
    while (p < end) {
        u32 idx = dcache_find(p);
        if (idx < g_dcache_pages) {
            u64 a = p > pos ? p : pos;
            u64 b = p + CPAGE < end ? p + CPAGE : end;
            memcpy(dcache_ptr(idx) + (usize)(a - p), buf + (usize)(a - pos), (usize)(b - a));

            if (a == p && b == p + CPAGE) {
                g_dp[idx].poisoned = 0;

                if (g_dp[idx].dirty) {
                    g_dp[idx].dirty = 0;
                    g_dp[idx].fail_cnt = 0;

                    if (g_dcache_dirty_cnt) {
                        g_dcache_dirty_cnt--;
                    }
                }
            }
        }

        p += CPAGE;
    }
}

static int dcache_write(u64 pos, u64 len, const u8 *buf, int zero)
{
    if (!g_dcache_nchunks || !len || len > DCACHE_MAX_WRITE) {
        return -1;
    }

    u32 S = 1u << V.sshift;
    if (S > CPAGE || (CPAGE % S) != 0) {
        return -1;
    }

    u64 end_aligned = (pos + len + CPAGE - 1) & ~(u64)(CPAGE - 1);
    if (end_aligned < pos || end_aligned > V.bytes) {
        return -1;
    }

    while (len) {
        u64 p0 = pos & ~(u64)(CPAGE - 1);
        u64 in = pos - p0;

        u64 k = CPAGE - in;
        if (k > len) {
            k = len;
        }

        u32 hit = dcache_find(p0);
        if (hit == g_dcache_pages) {
            u32 vic = dcache_pick_victim(p0);
            if (vic >= g_dcache_pages || g_dp[vic].poisoned) {
                return -1;
            }

            if (g_dp[vic].valid && g_dp[vic].dirty && !dcache_writeback_one(vic)) {
                return 0;
            }

            g_dp[vic].valid = 0;
            g_dp[vic].dirty = 0;
            g_dp[vic].fail_cnt = 0;
            g_dp[vic].poisoned = 0;

            if (in != 0 || k < CPAGE) {
                if (!data_rw(0, p0, CPAGE, dcache_ptr(vic))) {
                    return 0;
                }
            }

            g_dp[vic].pos = p0;
            g_dp[vic].valid = 1;
            hit = vic;
        }

        if (zero) {
            memset(dcache_ptr(hit) + (usize)in, 0, (usize)k);
        } else {
            memcpy(dcache_ptr(hit) + (usize)in, buf, (usize)k);
        }

        if (!g_dp[hit].dirty) {
            g_dp[hit].dirty = 1;
            g_dcache_dirty_cnt++;
        }

        g_dp[hit].lru = ++g_dcache_lru;
        /* Keep metadata cache coherent if a cached sector overlaps. */
        {
            u32 mi = mcache_find(p0);
            if (mi < g_mcache_pages) {
                memcpy(mcache_ptr(mi) + (usize)in, dcache_ptr(hit) + (usize)in, (usize)k);
            }
        }
        pos += k;

        if (!zero) {
            buf += k;
        }

        len -= k;
    }
    return 1;
}

static int dcache_read(u64 pos, u64 len, u8 *buf)
{
    if (!g_dcache_nchunks || !len || len > DCACHE_MAX_READ) {
        return -1;
    }

    u32 S = 1u << V.sshift;
    if (S > CPAGE || (CPAGE % S) != 0) {
        return -1;
    }

    u64 end_aligned = (pos + len + CPAGE - 1) & ~(u64)(CPAGE - 1);
    if (end_aligned < pos || end_aligned > V.bytes) {
        return -1;
    }

    while (len) {
        u64 p0 = pos & ~(u64)(CPAGE - 1);
        u64 in = pos - p0;

        u64 k = CPAGE - in;
        if (k > len) {
            k = len;
        }

        u32 hit = dcache_find(p0);
        if (hit == g_dcache_pages) {
            /* Coalesce consecutive missing pages in this read into one transfer. */
            u32 run = 1;
            while (run < DCACHE_STAGE_PGS && p0 + (u64)run * CPAGE < end_aligned) {
                if (dcache_find(p0 + (u64)run * CPAGE) < g_dcache_pages) {
                    break;
                }

                run++;
            }

            if (run == 1) {
                u32 vic = dcache_pick_victim(p0);
                if (vic >= g_dcache_pages || g_dp[vic].poisoned) {
                    return -1;
                }

                if (g_dp[vic].valid && g_dp[vic].dirty && !dcache_writeback_one(vic)) {
                    return 0;
                }

                g_dp[vic].valid = 0;
                g_dp[vic].dirty = 0;
                g_dp[vic].fail_cnt = 0;
                g_dp[vic].poisoned = 0;

                if (!data_rw(0, p0, CPAGE, dcache_ptr(vic))) {
                    return 0;
                }

                g_dp[vic].pos = p0;
                g_dp[vic].valid = 1;
                hit = vic;
            } else {
                if (!data_rw(0, p0, (u64)run * CPAGE, g_dcache_stage)) {
                    return 0;
                }

                for (u32 r = 0; r < run; r++) {
                    u64 rp = p0 + (u64)r * CPAGE;

                    u32 vic = dcache_pick_victim(rp);
                    if (vic >= g_dcache_pages || g_dp[vic].poisoned) {
                        if (r == 0) {
                            return -1;
                        }

                        break;
                    }

                    if (g_dp[vic].valid && g_dp[vic].dirty && !dcache_writeback_one(vic)) {
                        if (r == 0) {
                            return 0;
                        }

                        break;
                    }

                    memcpy(dcache_ptr(vic), g_dcache_stage + (usize)r * CPAGE, CPAGE);
                    g_dp[vic].pos = rp;
                    g_dp[vic].valid = 1;
                    g_dp[vic].dirty = 0;
                    g_dp[vic].fail_cnt = 0;
                    g_dp[vic].poisoned = 0;
                    g_dp[vic].lru = ++g_dcache_lru;

                    if (r == 0) {
                        hit = vic;
                    }
                }
            }
        }

        g_dp[hit].lru = ++g_dcache_lru;

        if (!disk_copy_out(buf, dcache_ptr(hit) + (usize)in, k)) {
            return 0;
        }

        pos += k;
        buf += k;
        len -= k;
    }
    return 1;
}
