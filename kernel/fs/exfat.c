/* exfat.c -- the file system: exFAT volume on NVMe/SATA/USB (selecting the
 * boot disk's "PETRAOS" volume when multiple are present, or refusing if
 * ambiguous), after Microsoft's "exFAT file system specification".
 *
 * On-disk layout (offsets in sectors from the start of the volume):
 *   0..11   main boot region: boot sector, 8 extended boot sectors, OEM
 *           parameters, reserved, and a sector full of the boot checksum
 *   12..23  backup boot region
 *   FatOffset          the FAT: one u32 per cluster (2.. = next cluster,
 *                      0xFFFFFFFF = end of chain); clusters start at 2
 *   ClusterHeapOffset  cluster 2, 3, ... ClusterCount + 1
 * Everything else lives in clusters and is found from the root directory
 * (whose first cluster is in the boot sector): the allocation bitmap (one
 * bit per cluster, 1 = in use), the up-case table (for case-insensitive
 * names) and the volume label. A directory is an array of 32-byte entries;
 * a file or subdirectory is an entry *set*: a File entry (0x85: attributes,
 * times, number of secondaries, checksum of the set), a Stream Extension
 * (0xC0: lengths, first cluster, NoFatChain flag, name length and hash),
 * then File Name entries (0xC1) of 15 UTF-16 characters each. A stream
 * marked NoFatChain occupies consecutive clusters and the FAT is not used
 * for it; otherwise its clusters are a FAT chain. Bytes between
 * ValidDataLength and DataLength are allocated but read as zeros.
 *
 * Metadata (FAT, bitmap, directories) goes through a small write-back cache
 * of 4 KB pages, flushed before every fs_* call returns. File data goes
 * directly between the caller's buffer and the disk, a run of consecutive
 * clusters at a time; only a partial sector at either end is staged.
 * Every fs_* call holds g_fs for its whole duration. Everything read from
 * the disk is checked before use: a corrupt volume gives FS_EIO.
 */
#include "fs_util.h"

#define CPAGE               4096  /* cache page                        */
#define MCACHE_MAX_CHUNKS   4u    /* up to 4 x 4 MB = 16 MB metadata cache */
#define MCACHE_CHUNK_PGS    1024u /* 4 MB per chunk                    */
#define MCACHE_WAYS         4u
#define MCACHE_MAX_PAGES    (MCACHE_MAX_CHUNKS * MCACHE_CHUNK_PGS) /* 4096 pages = 16 MB */
#define MCACHE_FALLBACK_PGS 256u /* 1 MB fallback on very low-RAM guests */
#define MCACHE_STAGE_PGS    16u  /* 64 KB read-ahead coalescing buffer */
#define MCACHE_MAX_FAILS    8u   /* poison dirty page after N write errors */
#define ZERO_BYTES          (512 * 1024)
#define NNODES              4096
#define NFILES              4096
#define STREAM_EXT_MAX      64    /* cached FAT-chain runs per open file */
#define DENT_SETS           1024u /* 2-way directory entry lookup cache (2048 entries) */
#define DENT_WAYS           2u
#define DFREE_SLOTS         64u /* per-directory first-free-entry hints */

#define E_FILE   0x85
#define E_NAME   0xC1
#define E_BITMAP 0x81
#define E_UPCASE 0x82
#define E_LABEL  0x83

#define G16(p) (*(u16 *)(p))
#define G32(p) (*(u32 *)(p))
#define G64(p) (*(u64 *)(p))

/* Cached contiguous runs of a FAT-chained open file so backward and random
   seeks resolve in O(log R) without re-walking the FAT from the first cluster. */
typedef struct StreamExt {
    u32 vidx[STREAM_EXT_MAX];
    u32 clus[STREAM_EXT_MAX];
    u32 len[STREAM_EXT_MAX];
    u32 count;
} StreamExt;

/* A chain of clusters: a file's or directory's data. The cursor remembers
   one position of a FAT chain so that sequential access does not walk the
   chain from the start every time. Open file nodes also attach `ext`. */
typedef struct Stream {
    u32 first;             /* 0 = no clusters                     */
    u32 nofat;             /* consecutive clusters, FAT unused    */
    u64 size;              /* DataLength in bytes                 */
    u32 cur_idx, cur_clus; /* cluster number of cluster index cur_idx; 0 = none */
    StreamExt *ext;        /* optional run cache (open file nodes only) */
} Stream;

/* A directory entry set found on disk, or the root (key 0). */
typedef struct Entry {
    Stream dir;       /* the directory that holds the set    */
    u32 index, count; /* entry index of its File entry, entries in the set */
    u64 key;          /* volume byte offset of the File entry: identifies the file */
    u32 attr;
    Stream data;
    u64 valid; /* ValidDataLength                     */
    u32 mtime, mtime10;
} Entry;

typedef struct Node { /* an open file, shared by all its handles */
    int refs;
    int dead;             /* 1 if volume unmounted while still open */
    u8 used;              /* 1 while allocated (refs > 0 or orphaned dirty) */
    u8 dirty;             /* 1 if e.data/e.valid/e.mtime not yet stored to dir entry */
    u8 orphan_tries;      /* failed entry_store retries while orphaned (refs == 0) */
    u8 delete_on_close;   /* 1: unlink this exact Node entry when refs hits 0 (FS-7) */
    u64 orphan_last_tick; /* g_ticks of last non-strict orphan retry (FS-2) */
    Entry e;
    StreamExt ext;
} Node;

struct FsFile {
    Node *n;
    u32 flags;
};

typedef struct Vol {
    u64 part_lba, part_sectors; /* mounted partition LBA bounds (write fence) */
    u64 off, bytes;             /* volume position and length on the disk, bytes */
    u32 sshift, cshift;         /* log2 of bytes per sector / per cluster */
    u64 fat, heap;              /* byte offsets in the volume: active FAT, cluster 2 */
    u64 fat_bytes, bm_bytes;    /* byte lengths of active FAT and allocation bitmap */
    u32 count;                  /* clusters                              */
    u32 root;                   /* first cluster of the root directory  */
    u64 rootsize;
    u64 bitmap;        /* byte offset of the allocation bitmap */
    u32 free, hint;    /* free clusters; where allocation searches start */
    u16 vflags;        /* VolumeFlags from boot sector offset 106 */
    u32 vol_serial;    /* VolumeSerialNumber from boot sector offset 100 */
    int dirty;         /* 1 = set on disk, 0 = clean, -1 = unknown (force rewrite) */
    u8 dirty_at_mount; /* 1 if VolumeDirty was set at mount or a flush failed (never clear) */
    u8 ro_fault;       /* 1 if a FAT/bitmap page was poisoned: refuse new allocs */
    u8 poisoned_meta_or_data; /* 1 if any FAT/bitmap or dcache page was poisoned: hold dir pages &
                                 fail sync */
    u8 unflushed_writes;      /* 1 if any blk_write() ran since the last completed blk_flush() */
    u8 unflushed_data_alloc;  /* 1 if a data or FAT/bitmap write ran since the last completed
                                 blk_flush() */
    char label[12];
} Vol;

static Vol g_vol_main;
static Vol *g_vp = &g_vol_main;
#define V (*g_vp)

static KMutex g_fs;
static int g_mounted;
static u16 g_mount_gen; /* monotonic mount generation mixed into fs_key() */
static int g_disk_init_done;
static u16 *g_upcase; /* 65536 entries                        */
static u8 *g_zero;    /* ZERO_BYTES of zeros                  */
static u8 *g_scratch; /* one page: partial sectors, boot sector */
static Node g_nodes[NNODES];
static FsFile g_files[NFILES];

static int disk_select(int index);
static int blk_read(u64 lba, u64 count, void *buf);
static int blk_write(u64 lba, u64 count, const void *buf);
static int blk_flush(void);
static int blk_flush_barrier(void);
static int blk_flush_data_barrier(void);

static u32 clsize(void) { return 1u << V.cshift; }
static int cl_ok(u32 c) { return c >= 2 && c - 2 < V.count; }
static u64 cl_pos(u32 c) { return V.heap + ((u64)(c - 2) << V.cshift); }
static u32 ncl(u64 bytes) { return (u32)((bytes + clsize() - 1) >> V.cshift); }

/* ------------------------------------------------------------ disk access */

/* Whole sectors at a volume byte offset. dir_meta == 1 for directory-entry
   page writeback so unflushed_data_alloc tracks only file data and FAT/bitmap. */
static int dev_rw_ex(int write, u64 pos, u64 len, void *buf, int dir_meta)
{
    u32 bs = g_disk.block_size;
    if (!g_disk.present || !bs) {
        return 0;
    }

    if (pos > V.bytes || len > V.bytes - pos) {
        return 0;
    }

    if (((V.off + pos) % bs) != 0 || (len % bs) != 0) {
        return 0;
    }

    u64 lba = (V.off + pos) / bs;

    if (!write) {
        return blk_read(lba, len / bs, buf);
    }

    if (!dir_meta) {
        V.unflushed_data_alloc = 1;
    }

    return blk_write(lba, len / bs, buf);
}

static int dev_rw(int write, u64 pos, u64 len, void *buf)
{
    return dev_rw_ex(write, pos, len, buf, 0);
}

/* ------------------------------------------------------------ metadata cache */

typedef struct CPage {
    u64 pos; /* volume byte offset, CPAGE aligned     */
    u32 lru;
    u8 valid, dirty; /* dirty: one bit per sector             */
    u8 fail_cnt;
    u8 poisoned; /* 1 if writeback failed MAX_FAILS times: never evict */
} CPage;

static CPage g_cp[MCACHE_MAX_PAGES];
static u8 *g_mchunk[MCACHE_MAX_CHUNKS];
static u8 *g_mstage;
static u32 g_mcache_nchunks;
static u32 g_mcache_pages; /* 256, 1024, 2048, or 4096              */
static u32 g_mcache_sets;  /* g_mcache_pages / MCACHE_WAYS          */
static u32 g_mcache_dirty_cnt;
static u32 g_lru, g_last;

typedef struct Dent {
    u32 dir_first;
    u32 idx;
    u16 hash;
    u8 nlen;
    u8 valid;
} Dent;
static Dent g_dent[DENT_SETS * DENT_WAYS];
static u32 g_dent_rr;

typedef struct DFreeHint {
    u32 dir_first;
    u32 free_idx;
    u8 valid;
} DFreeHint;
static DFreeHint g_dfree[DFREE_SLOTS];

static u8 *mcache_ptr(u32 idx)
{
    if (g_mcache_nchunks == 0) {
        return g_mchunk[0] + ((usize)idx << 12);
    }

    return g_mchunk[idx >> 10] + ((usize)(idx & (MCACHE_CHUNK_PGS - 1u)) << 12);
}

static u32 mcache_set_base(u64 p0)
{
    return (u32)(((p0 >> 12) & (g_mcache_sets - 1u)) * MCACHE_WAYS);
}

static u32 mcache_find(u64 p0)
{
    if (!g_mcache_pages) {
        return 0;
    }

    u32 base = mcache_set_base(p0);
    for (u32 w = 0; w < MCACHE_WAYS; w++) {
        u32 idx = base + w;
        if (g_cp[idx].valid && g_cp[idx].pos == p0) {
            return idx;
        }
    }
    return g_mcache_pages;
}

static u32 mcache_pick_victim(u64 p0)
{
    u32 base = mcache_set_base(p0);
    u32 vic = g_mcache_pages;
    for (u32 w = 0; w < MCACHE_WAYS; w++) {
        u32 idx = base + w;
        if (!g_cp[idx].valid) {
            return idx;
        }

        if (g_cp[idx].poisoned) {
            continue;
        }

        if (vic == g_mcache_pages) {
            vic = idx;
        } else if (g_cp[vic].dirty && !g_cp[idx].dirty) {
            vic = idx;
        } else if ((g_cp[vic].dirty != 0) == (g_cp[idx].dirty != 0) &&
                   (i32)(g_cp[idx].lru - g_cp[vic].lru) < 0) {
            vic = idx;
        }
    }
    return vic;
}

static int mcache_alloc(void)
{
    if (g_mcache_pages) {
        return 1;
    }

    u32 n = 0;
    for (u32 i = 0; i < MCACHE_MAX_CHUNKS; i++) {
        u8 *p = (u8 *)pages_alloc(MCACHE_CHUNK_PGS, 0);
        if (!p) {
            break;
        }

        g_mchunk[n++] = p;
    }

    if (n == 3) {
        pages_free(g_mchunk[2], MCACHE_CHUNK_PGS);
        g_mchunk[2] = NULL;
        n = 2;
    }

    if (n > 0) {
        g_mcache_nchunks = n;
        g_mcache_pages = n * MCACHE_CHUNK_PGS;
    } else {
        /* Fallback to 1 MB metadata cache on low-RAM guests. */
        u8 *p = (u8 *)pages_alloc(MCACHE_FALLBACK_PGS, 0);
        if (!p) {
            return 0;
        }

        g_mchunk[0] = p;
        g_mcache_nchunks = 0;
        g_mcache_pages = MCACHE_FALLBACK_PGS;
    }

    g_mcache_sets = g_mcache_pages / MCACHE_WAYS;
    g_mstage =
        (u8 *)pages_alloc(MCACHE_STAGE_PGS, 0); /* optional: read-ahead works when non-NULL */
    return 1;
}

static void mcache_free(void)
{
    if (g_mcache_nchunks > 0) {
        for (u32 i = 0; i < g_mcache_nchunks; i++) {
            if (g_mchunk[i]) {
                pages_free(g_mchunk[i], MCACHE_CHUNK_PGS);
                g_mchunk[i] = NULL;
            }
        }
    } else if (g_mchunk[0]) {
        pages_free(g_mchunk[0], MCACHE_FALLBACK_PGS);
        g_mchunk[0] = NULL;
    }

    if (g_mstage) {
        pages_free(g_mstage, MCACHE_STAGE_PGS);
        g_mstage = NULL;
    }

    g_mcache_nchunks = 0;
    g_mcache_pages = 0;
    g_mcache_sets = 0;
    g_mcache_dirty_cnt = 0;
    g_last = 0;
}

static void dent_drop(void)
{
    memset(g_dent, 0, sizeof g_dent);
    memset(g_dfree, 0, sizeof g_dfree);
}

static u32 dent_set_base(u32 dir_first, u16 hash, u8 nlen)
{
    u32 h = dir_first * 2654435761u ^ ((u32)hash << 8) ^ (u32)nlen;
    return (h & (DENT_SETS - 1u)) * DENT_WAYS;
}

static void dent_put(u32 dir_first, u16 hash, u32 nlen, u32 idx)
{
    if (!dir_first || nlen > 255u) {
        return;
    }

    u32 base = dent_set_base(dir_first, hash, (u8)nlen);
    for (u32 w = 0; w < DENT_WAYS; w++) {
        Dent *de = &g_dent[base + w];
        if (de->valid && de->dir_first == dir_first && de->hash == hash && de->nlen == (u8)nlen &&
            de->idx == idx) {
            return;
        }

        if (!de->valid) {
            de->dir_first = dir_first;
            de->idx = idx;
            de->hash = hash;
            de->nlen = (u8)nlen;
            de->valid = 1;
            return;
        }
    }
    Dent *de = &g_dent[base + (g_dent_rr++ & (DENT_WAYS - 1u))];
    de->dir_first = dir_first;
    de->idx = idx;
    de->hash = hash;
    de->nlen = (u8)nlen;
    de->valid = 1;
}

static void dent_inval_entry(u32 dir_first, u32 idx)
{
    if (!dir_first) {
        return;
    }

    for (u32 i = 0; i < DENT_SETS * DENT_WAYS; i++) {
        if (g_dent[i].valid && g_dent[i].dir_first == dir_first && g_dent[i].idx == idx) {
            g_dent[i].valid = 0;
        }
    }
}

static void dent_inval_dir(u32 dir_first)
{
    if (!dir_first) {
        return;
    }

    for (u32 i = 0; i < DENT_SETS * DENT_WAYS; i++) {
        if (g_dent[i].valid && g_dent[i].dir_first == dir_first) {
            g_dent[i].valid = 0;
        }
    }
}

static u32 dfree_get(u32 dir_first)
{
    if (!dir_first) {
        return 0;
    }

    for (u32 i = 0; i < DFREE_SLOTS; i++) {
        if (g_dfree[i].valid && g_dfree[i].dir_first == dir_first) {
            return g_dfree[i].free_idx;
        }
    }
    return 0;
}

static void dfree_set(u32 dir_first, u32 idx)
{
    if (!dir_first) {
        return;
    }

    u32 slot = dir_first & (DFREE_SLOTS - 1u);
    for (u32 i = 0; i < DFREE_SLOTS; i++) {
        if (g_dfree[i].valid && g_dfree[i].dir_first == dir_first) {
            g_dfree[i].free_idx = idx;
            return;
        }
    }
    g_dfree[slot].dir_first = dir_first;
    g_dfree[slot].free_idx = idx;
    g_dfree[slot].valid = 1;
}

static void dfree_lower(u32 dir_first, u32 idx)
{
    if (!dir_first) {
        return;
    }

    for (u32 i = 0; i < DFREE_SLOTS; i++) {
        if (g_dfree[i].valid && g_dfree[i].dir_first == dir_first) {
            if (idx < g_dfree[i].free_idx) {
                g_dfree[i].free_idx = idx;
            }

            return;
        }
    }
}

static void dfree_inval_dir(u32 dir_first)
{
    if (!dir_first) {
        return;
    }

    for (u32 i = 0; i < DFREE_SLOTS; i++) {
        if (g_dfree[i].valid && g_dfree[i].dir_first == dir_first) {
            g_dfree[i].valid = 0;
        }
    }
}

static int is_alloc_page(u64 pos);

static int page_writeback(u32 i)
{
    CPage *p = &g_cp[i];
    if (!p->dirty) {
        return 1;
    }

    u32 spp = CPAGE >> V.sshift;
    u8 *base = mcache_ptr(i);
    int dir_meta = !is_alloc_page(p->pos);
    for (u32 s = 0; s < spp;) {
        if (!(p->dirty >> s & 1)) {
            s++;
            continue;
        }

        u32 e = s;
        while (e < spp && (p->dirty >> e & 1)) {
            e++;
        }

        if (!dev_rw_ex(1, p->pos + ((u64)s << V.sshift), (u64)(e - s) << V.sshift,
                       base + (s << V.sshift), dir_meta)) {
            p->fail_cnt++;

            if ((u32)p->fail_cnt >= MCACHE_MAX_FAILS) {
                /* FS-3 / FS-4 / FS-5: ANY poisoned metadata page (FAT, bitmap, OR directory)
                   puts the volume into read-only fault mode and makes fs_sync fail.
                   Never drop/invalidate dirty metadata from RAM while live Nodes exist. */
                V.dirty_at_mount = 1;

                if (!V.ro_fault) {
                    kprintf("exfat: mcache: metadata page poisoned at off=%llu -- switching C: to "
                            "read-only fault mode\n",
                            p->pos);
                }

                V.ro_fault = 1;
                V.poisoned_meta_or_data = 1;

                if (p->dirty && g_mcache_dirty_cnt) {
                    g_mcache_dirty_cnt--;
                }

                p->dirty = 0;
                p->poisoned = 1;
                p->fail_cnt = 0;
            }

            return 0;
        }

        for (u32 k = s; k < e; k++) {
            p->dirty &= (u8) ~(1u << k);
        }
        s = e;
    }

    if (g_mcache_dirty_cnt) {
        g_mcache_dirty_cnt--;
    }

    p->dirty = 0;
    p->poisoned = 0;
    p->fail_cnt = 0;
    return 1;
}

/* Set or clear VolumeDirty (bit 1 of VolumeFlags at boot sector offset 106).
   Per exFAT spec 3.1.14/3.1.15, bytes 106..107 are excluded from the boot
   checksum, so toggling VolumeDirty never invalidates the checksum, and
   clearing it restores main boot sector == backup boot sector.
   On-disk state:
   - Before any metadata modification: VolumeDirty is set to 1 and flushed to
     media (blk_flush), so any power loss before clean commit is detectable by
     Windows / chkdsk.
   - After all dirty metadata is written in consistency order and committed to
     media (blk_flush): VolumeDirty is cleared to 0 and flushed. */
static int vol_set_dirty(int dirty)
{
    if (!g_mounted || !g_disk.present) {
        return 0;
    }

    if (!dirty && V.dirty_at_mount) {
        return 1;
    }

    if (V.dirty == dirty) {
        return 1;
    }

    u32 S = 1u << V.sshift;
    if (!dev_rw(0, 0, S, g_scratch)) {
        return 0;
    }

    u16 fl = G16(g_scratch + 106);

    if (dirty) {
        fl |= 2u;
    } else {
        fl &= (u16)~2u;
    }

    *(u16 *)(g_scratch + 106) = fl;

    if (!dev_rw(1, 0, S, g_scratch)) {
        return 0;
    }

    if (!blk_flush()) {
        /* Sector 0 write may have reached media while flush failed: treat on-disk
           VolumeDirty state as unknown so a subsequent vol_set_dirty(1) rewrites. */
        V.dirty = -1;
        return 0;
    }

    V.vflags = fl;
    V.dirty = dirty;
    return 1;
}

/* 1 if cache page at `pos` overlaps the active FAT or Allocation Bitmap. */
static int is_alloc_page(u64 pos)
{
    u64 end = pos + CPAGE;
    if (pos < V.fat + V.fat_bytes && end > V.fat) {
        return 1;
    }

    if (pos < V.bitmap + V.bm_bytes && end > V.bitmap) {
        return 1;
    }

    return 0;
}

static int cache_flush_kind(int alloc_only)
{
    if (!alloc_only && V.poisoned_meta_or_data) {
        return 0;
    }

    if (!g_mcache_dirty_cnt) {
        return 1;
    }

    int ok = 1;
    for (u32 i = 0; i < g_mcache_pages; i++) {
        if (g_cp[i].valid && g_cp[i].dirty && is_alloc_page(g_cp[i].pos) == alloc_only) {
            if (!page_writeback(i)) {
                ok = 0;
            }
        }
    }
    return ok;
}

/* Ordered metadata flush for growth / creation:
   1. Flush all dirty file data (dcache) and dirty FAT / Allocation Bitmap pages.
   2. If any directory pages are dirty and any data or FAT/bitmap writes are
      unflushed in the drive's write cache, issue blk_flush_data_barrier() so the
      drive cannot reorder directory entries ahead of the data, FAT, or bitmap.
   3. Flush all dirty Directory pages. */
static int dcache_flush(void);

static int cache_flush(void)
{
    if (!dcache_flush()) {
        return 0;
    }

    if (!cache_flush_kind(1)) {
        return 0;
    }

    if (!g_mcache_dirty_cnt) {
        return 1;
    }

    if (!blk_flush_data_barrier()) {
        return 0;
    }

    return cache_flush_kind(0);
}

static int data_rw(int write, u64 pos, u64 len, void *buf);
#include "exfat_dcache.inl"

static void cache_drop(void)
{
    for (u32 i = 0; i < MCACHE_MAX_PAGES; i++) {
        g_cp[i].valid = g_cp[i].dirty = g_cp[i].fail_cnt = g_cp[i].poisoned = 0;
    }
    g_mcache_dirty_cnt = 0;
    g_last = 0;
    dent_drop();
    dcache_drop();
}

/* Evict one metadata cache slot while preserving exFAT write ordering. */
static int mcache_evict(u32 v)
{
    if (v >= g_mcache_pages || g_cp[v].poisoned) {
        return 0;
    }

    if (g_cp[v].valid && g_cp[v].dirty) {
        /* Preserve write order on eviction: never write a dirty directory
           page before dirty file data or FAT/bitmap pages that describe its clusters
           are flushed to media, or after any FAT/bitmap or data page has been poisoned. */
        if (!is_alloc_page(g_cp[v].pos) && (V.poisoned_meta_or_data || !dcache_flush() ||
                                            !cache_flush_kind(1) || !blk_flush_data_barrier())) {
            return 0;
        }

        if (!page_writeback(v)) {
            return 0;
        }
    }

    g_cp[v].valid = 0;
    g_cp[v].dirty = 0;
    g_cp[v].fail_cnt = 0;
    g_cp[v].poisoned = 0;
    return 1;
}

/* The cached page at pos (CPAGE aligned), read in if needed. If ra_end > pos + CPAGE,
   coalesces up to MCACHE_STAGE_PGS consecutive missing 4 KB pages in one disk read.
   The pointer is good until the next cache_get(). NULL on I/O error. */
static u8 *cache_get_ra(u64 pos, u32 *slot, u64 ra_end)
{
    if (!g_mcache_pages) {
        return NULL;
    }

    if (g_last < g_mcache_pages && g_cp[g_last].valid && g_cp[g_last].pos == pos) {
        *slot = g_last;
        g_cp[*slot].lru = ++g_lru;
        return mcache_ptr(*slot);
    }

    u32 hit = mcache_find(pos);
    if (hit < g_mcache_pages) {
        *slot = g_last = hit;
        g_cp[hit].lru = ++g_lru;
        return mcache_ptr(hit);
    }

    if (pos >= V.bytes) {
        return NULL;
    }

    /* Coalesce sequential missing pages within [pos, ra_end) into a single disk read. */
    if (g_mstage && ra_end > pos + CPAGE && pos + CPAGE <= V.bytes) {
        u64 lim = ra_end <= V.bytes ? ra_end : V.bytes;
        u32 run = 1;
        while (run < MCACHE_STAGE_PGS && pos + (u64)(run + 1) * CPAGE <= lim) {
            if (mcache_find(pos + (u64)run * CPAGE) < g_mcache_pages) {
                break;
            }

            run++;
        }

        if (run > 1) {
            u64 rlen = (u64)run * CPAGE;
            if (!dcache_flush_range(pos, rlen)) {
                return NULL;
            }

            if (!dev_rw(0, pos, rlen, g_mstage)) {
                return NULL;
            }

            u32 first_slot = g_mcache_pages;
            for (u32 r = 0; r < run; r++) {
                u64 rp = pos + (u64)r * CPAGE;

                u32 v = mcache_pick_victim(rp);
                if (!mcache_evict(v)) {
                    if (r == 0) {
                        return NULL;
                    }

                    break;
                }

                memcpy(mcache_ptr(v), g_mstage + (usize)r * CPAGE, CPAGE);
                g_cp[v].pos = rp;
                g_cp[v].valid = 1;
                g_cp[v].dirty = 0;
                g_cp[v].fail_cnt = 0;
                g_cp[v].poisoned = 0;
                g_cp[v].lru = ++g_lru;

                if (r == 0) {
                    first_slot = v;
                }
            }
            *slot = g_last = first_slot;
            return mcache_ptr(first_slot);
        }
    }

    u32 v = mcache_pick_victim(pos);
    if (!mcache_evict(v)) {
        return NULL;
    }

    u64 len = V.bytes - pos < CPAGE ? V.bytes - pos : CPAGE;

    /* Flush any buffered dirty data pages overlapping this metadata read (e.g. freshly zeroed dir
     * cluster). */
    if (!dcache_flush_range(pos, len)) {
        return NULL;
    }

    if (!dev_rw(0, pos, len, mcache_ptr(v))) {
        return NULL;
    }

    g_cp[v].pos = pos;
    g_cp[v].valid = 1;
    g_cp[v].dirty = 0;
    g_cp[v].fail_cnt = 0;
    g_cp[v].poisoned = 0;
    g_cp[v].lru = ++g_lru;
    *slot = g_last = v;
    return mcache_ptr(v);
}

static u8 *cache_get(u64 pos, u32 *slot) { return cache_get_ra(pos, slot, 0); }

/* Copy metadata bytes at a volume offset out of / into the cache. */
static int meta_rw(int write, u64 pos, void *buf, u32 len)
{
    u8 *b = buf;
    while (len) {
        u32 slot, in = (u32)(pos & (CPAGE - 1)), k = CPAGE - in;

        if (k > len) {
            k = len;
        }

        u8 *pg = cache_get(pos - in, &slot);
        if (!pg) {
            return 0;
        }

        if (write) {
            if (!dcache_flush_range(pos - in, CPAGE)) {
                return 0;
            }

            memcpy(pg + in, b, k);
            u8 was_dirty = g_cp[slot].dirty;
            for (u32 s = in >> V.sshift; s <= (in + k - 1) >> V.sshift; s++) {
                g_cp[slot].dirty |= (u8)(1 << s);
            }

            if (!was_dirty && g_cp[slot].dirty) {
                g_mcache_dirty_cnt++;
            }

            dcache_invalidate_range(pos, k);
        } else {
            memcpy(b, pg + in, k);
        }

        pos += k;
        b += k;
        len -= k;
    }
    return 1;
}

/* Whole sectors of data, bypassing the cache but keeping it coherent:
   cached copies of what is written are updated, and dirty cached sectors
   are written out before the disk is read under them. */
static int data_rw(int write, u64 pos, u64 len, void *buf)
{
    if (write || g_mcache_dirty_cnt) {
        u64 p0 = pos & ~(u64)(CPAGE - 1);
        u64 end = pos + len;
        while (p0 < end) {
            u32 idx = mcache_find(p0);
            if (idx < g_mcache_pages) {
                CPage *p = &g_cp[idx];

                if (write) {
                    u64 a = p0 > pos ? p0 : pos;
                    u64 b = p0 + CPAGE < end ? p0 + CPAGE : end;
                    memcpy(mcache_ptr(idx) + (a - p0), (u8 *)buf + (a - pos), b - a);
                } else if (p->dirty) {
                    if (!is_alloc_page(p->pos) &&
                        (V.poisoned_meta_or_data || !dcache_flush() || !cache_flush_kind(1) ||
                         !blk_flush_data_barrier())) {
                        return 0;
                    }

                    if (p->dirty && !page_writeback(idx)) {
                        return 0;
                    }
                }
            }

            p0 += CPAGE;
        }
    }

    if (write) {
        /* Flush any partial dirty dcache pages overlapping this direct write first. */
        if (!dcache_flush_range(pos, len)) {
            return 0;
        }
    } else {
        /* Direct read (>64 KB) must see any buffered dirty writes first. */
        if (!dcache_flush_range(pos, len)) {
            return 0;
        }
    }

    int ok = dev_rw(write, pos, len, buf);

    if (write) {
        if (ok) {
            dcache_write_update(pos, len, (const u8 *)buf);
        } else {
            dcache_invalidate_range(pos, len);
        }
    }

    return ok;
}

/* Any byte range of the volume: partial sectors at the ends are staged in
   g_scratch, the middle goes straight to/from buf. zero: write zeros (buf
   is not used). */
static int data_io(int write, u64 pos, u64 len, u8 *buf, int zero)
{
    if (!write && !zero) {
        int cr = dcache_read(pos, len, buf);
        if (cr >= 0) {
            return cr;
        }
    } else if (write && !zero) {
        int cw = dcache_write(pos, len, buf, 0);
        if (cw >= 0) {
            return cw;
        }
    }

    u32 S = 1u << V.sshift;
    while (len) {
        u64 in = pos & (S - 1), k;
        if (in || len < S) {
            k = S - in < len ? S - in : len;

            if (!data_rw(0, pos - in, S, g_scratch)) {
                return 0;
            }

            if (!write) {
                if (!disk_copy_out(buf, g_scratch + in, k)) {
                    return 0;
                }
            } else {
                if (zero) {
                    memset(g_scratch + in, 0, k);
                } else {
                    memcpy(g_scratch + in, buf, k);
                }

                if (!data_rw(1, pos - in, S, g_scratch)) {
                    return 0;
                }
            }
        } else {
            k = len & ~(u64)(S - 1);
            if (zero && k > ZERO_BYTES) {
                k = ZERO_BYTES;
            }

            if (!data_rw(write, pos, k, zero ? g_zero : buf)) {
                return 0;
            }
        }

        pos += k;
        len -= k;

        if (!zero) {
            buf += k;
        }
    }
    return 1;
}

/* ------------------------------------------------------------ FAT and bitmap */

static int fat_get(u32 c, u32 *next) { return meta_rw(0, V.fat + (u64)c * 4, next, 4); }

static int fat_set(u32 c, u32 v) { return meta_rw(1, V.fat + (u64)c * 4, &v, 4); }

/* FAT chain for the consecutive clusters start..start+n-1, ending the chain. */
static int fat_run(u32 start, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        if (!fat_set(start + i, i + 1 < n ? start + i + 1 : EOC)) {
            return 0;
        }
    }
    return 1;
}

/* Mark clusters c..c+n-1 used or free, keeping V.free right. */
static int bm_mark(u32 c, u32 n, int used)
{
    if (used && V.ro_fault) {
        return 0;
    }

    u32 b = c - 2;
    while (n) {
        u8 x, m = 0;
        u32 k = 0;

        if (!meta_rw(0, V.bitmap + (b >> 3), &x, 1)) {
            return 0;
        }

        for (u32 bit = b & 7; bit < 8 && k < n; bit++, k++) {
            m |= (u8)(1 << bit);
        }
        u8 nx = used ? (u8)(x | m) : (u8)(x & ~m);
        for (u8 d = (u8)(x ^ nx); d; d &= (u8)(d - 1)) {
            if (used) {
                V.free--;
            } else {
                V.free++;
            }
        }

        if (nx != x && !meta_rw(1, V.bitmap + (b >> 3), &nx, 1)) {
            return 0;
        }

        b += k;
        n -= k;
    }
    return 1;
}

/* First cluster in [from, end) whose bit is clear (want_free) or set.
   1 = found, 0 = none, -1 = I/O error. */
static int bm_scan(u32 from, u32 end, int want_free, u32 *out)
{
    u64 b = from - 2, e = end - 2;
    while (b < e) {
        u64 pos = V.bitmap + (b >> 3);
        u32 slot, i = (u32)(pos & (CPAGE - 1));

        u8 *pg = cache_get(pos - i, &slot);
        if (!pg) {
            return -1;
        }

        for (; i < CPAGE && b < e; i++) {
            u8 x = want_free ? pg[i] : (u8)~pg[i]; /* look for a 0 bit in x */
            if (x == 0xFF) {
                b = (b | 7) + 1;
                continue;
            }

            for (u32 k = (u32)(b & 7); k < 8 && b < e; k++, b++) {
                if (!(x >> k & 1)) {
                    *out = (u32)b + 2;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* The first free run in [from, end): *start and its length, at most max. */
static int bm_run(u32 from, u32 end, u32 max, u32 *start, u32 *len)
{
    int r = bm_scan(from, end, 1, start);
    if (r <= 0) {
        return r;
    }

    u32 lim = end - *start > max ? *start + max : end, u;

    r = bm_scan(*start, lim, 0, &u);
    if (r < 0) {
        return r;
    }

    *len = (r ? u : lim) - *start;
    return 1;
}

/* A free run of n clusters starting in [from, end of the heap), else in
   [2, from). 1 = found, 0 = none, -1 = I/O error. */
static int bm_find(u32 from, u32 n, u32 *start)
{
    u32 end = V.count + 2;

    if (!cl_ok(from)) {
        from = 2;
    }

    for (int pass = 0; pass < 2; pass++) {
        /* the second pass may look past `from` for a run starting before it */
        u32 a = pass ? 2 : from, b = pass ? (end - from > n ? from + n : end) : end, s, len;
        while (a < b) {
            int r = bm_run(a, b, n, &s, &len);
            if (r <= 0) {
                if (r < 0) {
                    return -1;
                }

                break;
            }

            if (len == n) {
                *start = s;
                return 1;
            }

            a = s + len + 1; /* s + len is in use */
        }
    }
    return 0;
}

/* ------------------------------------------------------------ streams */

/* Populate `ext` with contiguous FAT runs up to `want_idx`, and look up
   `want_idx` in `ext` by binary search. Returns run index or -1 if beyond
   cached runs (when the file has more than STREAM_EXT_MAX runs). */
static int ext_lookup(Stream *s, u32 want_idx)
{
    StreamExt *e = s->ext;
    if (!e) {
        return -1;
    }

    /* Extend cache if want_idx lies past the last cached run and room remains. */
    while (e->count < STREAM_EXT_MAX) {
        u32 next_vidx = e->count ? e->vidx[e->count - 1] + e->len[e->count - 1] : 0;
        if (next_vidx > want_idx) {
            break;
        }

        u32 start_c;

        if (!e->count) {
            start_c = s->first;
            if (!cl_ok(start_c)) {
                return -1;
            }
        } else {
            u32 prev_last = e->clus[e->count - 1] + e->len[e->count - 1] - 1;
            if (!fat_get(prev_last, &start_c) || !cl_ok(start_c)) {
                break;
            }
        }

        u32 run_len = 1, cur = start_c, nxt;
        while (fat_get(cur, &nxt) && nxt == cur + 1 && cl_ok(nxt)) {
            cur = nxt;
            run_len++;

            if (next_vidx + run_len >= ncl(s->size)) {
                break;
            }
        }
        e->vidx[e->count] = next_vidx;
        e->clus[e->count] = start_c;
        e->len[e->count] = run_len;
        e->count++;
    }

    if (!e->count) {
        return -1;
    }

    u32 last_end = e->vidx[e->count - 1] + e->len[e->count - 1];
    if (want_idx >= last_end) {
        return -1;
    }

    u32 lo = 0, hi = e->count;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (e->vidx[mid] + e->len[mid] <= want_idx) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    if (lo < e->count && want_idx >= e->vidx[lo] && want_idx < e->vidx[lo] + e->len[lo]) {
        return (int)lo;
    }

    return -1;
}

/* The cluster at index idx of a stream. 0 = I/O error or corrupt chain. */
static int stream_cluster(Stream *s, u32 idx, u32 *out)
{
    if (!s->first || idx >= ncl(s->size)) {
        return 0;
    }

    if (s->nofat) {
        *out = s->first + idx;
        return cl_ok(*out);
    }

    if (s->ext) {
        int r = ext_lookup(s, idx);
        if (r >= 0) {
            *out = s->ext->clus[r] + (idx - s->ext->vidx[r]);
            s->cur_idx = idx;
            s->cur_clus = *out;
            return cl_ok(*out);
        }
    }

    u32 i = 0, c = s->first;

    if (s->cur_clus && s->cur_idx <= idx) {
        i = s->cur_idx;
        c = s->cur_clus;
    } else if (s->ext && s->ext->count > 0) {
        u32 last = s->ext->count - 1;

        u32 end_idx = s->ext->vidx[last] + s->ext->len[last] - 1;
        if (end_idx <= idx) {
            i = end_idx;
            c = s->ext->clus[last] + s->ext->len[last] - 1;
        }
    }

    for (; i < idx; i++) {
        if (!fat_get(c, &c) || !cl_ok(c)) {
            return 0;
        }
    }

    if (!cl_ok(c)) {
        return 0;
    }

    s->cur_idx = idx;
    s->cur_clus = c;
    *out = c;
    return 1;
}

/* Cluster at idx and how many physically consecutive clusters (at most
   max) the stream has from there. */
static int stream_run(Stream *s, u32 idx, u32 max, u32 *c, u32 *n)
{
    if (!s->nofat && s->ext) {
        int r = ext_lookup(s, idx);
        if (r >= 0) {
            u32 off = idx - s->ext->vidx[r];

            u32 avail = s->ext->len[r] - off;
            if (avail > max) {
                avail = max;
            }

            *c = s->ext->clus[r] + off;
            *n = avail;
            s->cur_idx = idx + avail - 1;
            s->cur_clus = *c + avail - 1;
            return cl_ok(*c);
        }
    }

    if (!stream_cluster(s, idx, c)) {
        return 0;
    }

    if (s->nofat) {
        *n = max;
        return 1;
    }

    u32 k = 1, cur = *c, next;
    while (k < max) {
        if (!fat_get(cur, &next)) {
            return 0;
        }

        if (next != cur + 1 || !cl_ok(next)) {
            break;
        }

        cur = next;
        k++;
    }
    s->cur_idx = idx + k - 1;
    s->cur_clus = cur;
    *n = k;
    return 1;
}

/* Bytes [off, off+len) of a stream (within its clusters) to/from buf, a
   run of consecutive clusters at a time. */
static int stream_io(Stream *s, int write, u64 off, u64 len, u8 *buf, int zero)
{
    u32 total = ncl(s->size);
    while (len) {
        u32 idx = (u32)(off >> V.cshift), c, n;
        u64 in = off & (clsize() - 1), want = (in + len + clsize() - 1) >> V.cshift;

        if (want > total - idx) {
            want = total - idx;
        }

        if (!stream_run(s, idx, (u32)want, &c, &n)) {
            return 0;
        }

        u64 k = ((u64)n << V.cshift) - in;
        if (k > len) {
            k = len;
        }

        if (!data_io(write, cl_pos(c) + in, k, buf, zero)) {
            return 0;
        }

        off += k;
        len -= k;

        if (!zero) {
            buf += k;
        }
    }
    return 1;
}

/* Metadata of a stream (directory entries, the up-case table), cached. */
static int stream_meta(Stream *s, int write, u64 off, void *buf, u32 len)
{
    u8 *b = buf;
    while (len) {
        u32 c, in = (u32)(off & (clsize() - 1)), k = clsize() - in;

        if (k > len) {
            k = len;
        }

        if (!stream_cluster(s, (u32)(off >> V.cshift), &c) ||
            !meta_rw(write, cl_pos(c) + in, b, k)) {
            return 0;
        }

        off += k;
        b += k;
        len -= k;
    }
    return 1;
}

/* Give a stream that has `have` clusters `add` more. Preferably right after
   its last cluster; else one run elsewhere, searched from there; else as
   many runs as needed. A NoFatChain stream that cannot stay contiguous is
   first converted to a FAT chain. Nothing changes on FS_ENOSPC. */
static int stream_grow(Stream *s, u32 have, u32 add)
{
    u32 last = 0, st, u;

    if (!add) {
        return FS_OK;
    }

    if (V.ro_fault) {
        return FS_EIO;
    }

    if (add > V.free) {
        return FS_ENOSPC;
    }

    if (s->ext) {
        s->ext->count = 0;
    }

    if (have && !stream_cluster(s, have - 1, &last)) {
        return FS_EIO;
    }

    if (have && last - 2 + (u64)add < V.count) {
        int r = bm_scan(last + 1, last + 1 + add, 0, &u); /* anything in use right after? */
        if (r < 0) {
            return FS_EIO;
        }

        if (!r) {
            if (!bm_mark(last + 1, add, 1) ||
                (!s->nofat && (!fat_set(last, last + 1) || !fat_run(last + 1, add)))) {
                return FS_EIO;
            }

            V.hint = last + 1 + add;
            return FS_OK;
        }
    }

    int r = bm_find(have ? last + 1 : V.hint, add, &st);
    if (r < 0) {
        return FS_EIO;
    }

    if (r && !have) { /* a new stream: contiguous */
        if (!bm_mark(st, add, 1)) {
            return FS_EIO;
        }

        s->first = st;
        s->nofat = 1;
        V.hint = st + add;
        return FS_OK;
    }

    if (have && s->nofat) { /* becomes a FAT chain */
        if (!fat_run(s->first, have)) {
            return FS_EIO;
        }

        s->nofat = 0;
    }

    if (!have) {
        s->nofat = 0;
    }

    u32 prev = last, from = have ? last + 1 : V.hint, len;
    while (add) {
        if (r) {
            len = add; /* the run bm_find found */
            r = 0;
        } else {
            int q = bm_run(from, V.count + 2, add, &st, &len);
            if (q < 0) {
                return FS_EIO;
            }

            if (!q) {
                if (from == 2) {
                    return FS_EIO; /* bitmap and free count disagree */
                }

                from = 2;
                continue;
            }
        }

        if (!bm_mark(st, len, 1) || !fat_run(st, len) || (prev && !fat_set(prev, st))) {
            return FS_EIO;
        }

        if (!prev) {
            s->first = st;
        }

        prev = st + len - 1;
        add -= len;
        from = V.hint = st + len;
    }
    return FS_OK;
}

/* Keep the first `keep` of a stream's `have` clusters, free the rest. */
static int stream_shrink(Stream *s, u32 have, u32 keep)
{
    if (keep >= have) {
        return FS_OK;
    }

    s->cur_clus = 0;

    if (s->ext) {
        s->ext->count = 0;
    }

    if (s->nofat) {
        if (!bm_mark(s->first + keep, have - keep, 0)) {
            return FS_EIO;
        }
    } else {
        u32 c = s->first, next;

        if (keep) {
            if (!stream_cluster(s, keep - 1, &c) || !fat_get(c, &next) || !fat_set(c, EOC)) {
                return FS_EIO;
            }

            c = next;
        }

        for (u32 i = keep; i < have && cl_ok(c); i++) { /* a broken chain just stops */
            if (!fat_get(c, &next) || !bm_mark(c, 1, 0)) {
                return FS_EIO;
            }

            c = next;
        }
    }

    if (!keep) {
        s->first = 0;
        s->nofat = 0;
    }

    return FS_OK;
}

/* ------------------------------------------------------------ names and times */

static u16 up(u16 c) { return g_upcase[c]; }

static u16 name_hash(const u16 *name, u32 n)
{
    u16 h = 0;
    for (u32 i = 0; i < n; i++) {
        u16 c = up(name[i]);
        h = (u16)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c & 0xFF));
        h = (u16)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c >> 8));
    }
    return h;
}

static u16 set_checksum(const u8 *set, u32 count)
{
    u16 h = 0;
    for (u32 i = 0; i < count * 32; i++) {
        if (i != 2 && i != 3) {
            h = (u16)(((h & 1) ? 0x8000 : 0) + (h >> 1) + set[i]);
        }
    }
    return h;
}

static int name_ok(const u16 *name, u32 n)
{
    if (!n || (name[0] == '.' && (n == 1 || (n == 2 && name[1] == '.')))) {
        return 0;
    }

    for (u32 i = 0; i < n; i++) {
        u16 c = name[i];
        if (c < 0x20 || c == '"' || c == '*' || c == '/' || c == ':' || c == '<' || c == '>' ||
            c == '?' || c == '\\' || c == '|') {
            return 0;
        }
    }
    return 1;
}

/* exFAT timestamp of now (local time): year-1980:7 month:4 day:5 hour:5
   minute:6 seconds/2:5, plus a 10 ms count (0..199) for the odd second. */
static void now(u32 *ts, u32 *ms10)
{
    u32 y, mo, d, wd, s = rtc_seconds_today();
    rtc_date(&y, &mo, &d, &wd);

    if (y < 1980) {
        y = 1980;
    }

    if (y > 2107) {
        y = 2107;
    }

    if (mo < 1 || mo > 12) {
        mo = 1;
    }

    if (d < 1 || d > 31) {
        d = 1;
    }

    if (s > 86399) {
        s = 86399;
    }

    *ts = (y - 1980) << 25 | mo << 21 | d << 16 | (s / 3600) << 11 | (s / 60 % 60) << 5 |
          (s % 60) / 2;
    *ms10 = (s & 1) * 100;
}

/* Windows FILETIME: 100 ns units since 1601-01-01. */
static u64 filetime(u32 ts, u32 ms10)
{
    u64 y = 1980 + (ts >> 25), m = ts >> 21 & 15, d = ts >> 16 & 31;

    if (m < 1 || m > 12 || d < 1) {
        return 0;
    }

    /* days since 1600-03-01, counting March as the first month */
    u64 yy = y - 1600 - (m <= 2), mm = m > 2 ? m - 3 : m + 9;
    u64 days = yy * 365 + yy / 4 - yy / 100 + yy / 400 + (153 * mm + 2) / 5 + d - 1;
    days -= 306; /* 1600-03-01 -> 1601-01-01 */
    u64 secs = days * 86400 + (ts >> 11 & 31) * 3600 + (ts >> 5 & 63) * 60 + (ts & 31) * 2;
    return secs * 10000000 + (ms10 < 200 ? ms10 : 0) * 100000;
}

/* ------------------------------------------------------------ directories */

static void root_entry(Entry *e)
{
    memset(e, 0, sizeof *e);
    e->attr = FS_ATTR_DIR;
    e->data.first = V.root;
    e->data.size = V.rootsize;
    e->valid = V.rootsize;
}

/* Read and check the entry set whose File entry is at index idx.
   1 = a valid file entry set, 0 = something else (skip one entry), -1 = I/O error. */
static int load_set(Stream *d, u32 idx, u8 *set, u32 *count)
{
    u32 n = (u32)(d->size >> 5);

    if (!stream_meta(d, 0, (u64)idx << 5, set, 32)) {
        return -1;
    }

    if (set[0] != E_FILE) {
        return 0;
    }

    u32 sc = set[1];
    if (sc < 2 || sc > MAX_SET - 1 || sc >= n - idx) {
        return 0;
    }

    if (!stream_meta(d, 0, ((u64)idx + 1) << 5, set + 32, sc * 32)) {
        return -1;
    }

    u32 nl = set[32 + 3], nn = (nl + 14) / 15;
    if (set[32] != E_STREAM || !nl || nn > sc - 1) {
        return 0;
    }

    for (u32 i = 2; i <= sc; i++) {
        u8 t = set[i * 32];
        if (i < 2 + nn ? t != E_NAME : (t & 0xE0) != 0xE0) {
            return 0; /* names, then benign secondaries */
        }
    }

    if (set_checksum(set, sc + 1) != G16(set + 2)) {
        return 0;
    }

    *count = sc + 1;
    return 1;
}

static u16 set_char(const u8 *set, u32 i)
{
    return G16(set + (2 + i / 15) * 32 + 2 + (i % 15) * 2);
}

static int fill_entry(Stream *d, u32 idx, const u8 *set, u32 count, Entry *e)
{
    u32 c;
    memset(e, 0, sizeof *e);
    e->dir = *d;
    e->dir.cur_clus = 0;
    e->index = idx;
    e->count = count;

    if (!stream_cluster(d, (u32)(((u64)idx << 5) >> V.cshift), &c)) {
        return 0;
    }

    e->key = cl_pos(c) + (((u64)idx << 5) & (clsize() - 1));
    e->attr = G16(set + 4) & 0x37;
    e->mtime = G32(set + 12);
    e->mtime10 = set[21];
    e->data.nofat = set[33] >> 1 & 1;
    e->valid = G64(set + 40);
    e->data.first = G32(set + 52);
    e->data.size = G64(set + 56);
    return 1;
}

/* Is the stream of an entry usable: within the heap, sane lengths? */
static int entry_ok(const Entry *e)
{
    const Stream *s = &e->data;
    if (s->size > (u64)V.count << V.cshift || e->valid > s->size) {
        return 0;
    }

    if ((e->attr & FS_ATTR_DIR) && (s->size > MAX_DIR || (s->size & 31))) {
        return 0;
    }

    if (!s->size) {
        return 1;
    }

    if (!cl_ok(s->first)) {
        return 0;
    }

    return !s->nofat || s->first - 2 + (u64)ncl(s->size) <= V.count;
}

/* The next valid entry set at or after *idx; *idx moves past it.
   1 = found, 0 = end of directory, FS_EIO. */
static int dir_next(Stream *d, u32 *idx, u8 *set, Entry *e)
{
    u32 n = (u32)(d->size >> 5), count;
    while (*idx < n) {
        int r = load_set(d, *idx, set, &count);
        if (r < 0) {
            return FS_EIO;
        }

        if (r == 0) {
            if (set[0] == 0) {
                return 0; /* end-of-directory marker */
            }

            (*idx)++;
            continue;
        }

        if (!fill_entry(d, *idx, set, count, e)) {
            return FS_EIO;
        }

        *idx += count;
        return 1;
    }
    return 0;
}

static int dir_find(Stream *d, const u16 *name, u32 n, Entry *out)
{
    u8 set[MAX_SET * 32];
    u16 hash = name_hash(name, n);
    u32 total = (u32)(d->size >> 5);
    u32 count;

    /* 1. O(1) directory-entry hint probe (verified live against metadata cache). */
    if (d->first && n <= 255u) {
        u32 base = dent_set_base(d->first, hash, (u8)n);
        for (u32 w = 0; w < DENT_WAYS; w++) {
            Dent *de = &g_dent[base + w];
            if (!de->valid || de->dir_first != d->first || de->hash != hash || de->nlen != (u8)n ||
                de->idx >= total) {
                continue;
            }

            int lr = load_set(d, de->idx, set, &count);
            if (lr < 0) {
                return FS_EIO;
            }

            if (lr == 1 && set[35] == n && G16(set + 36) == hash) {
                u32 i = 0;
                while (i < n && up(set_char(set, i)) == up(name[i])) {
                    i++;
                }

                if (i == n) {
                    if (!fill_entry(d, de->idx, set, count, out)) {
                        return FS_EIO;
                    }

                    return entry_ok(out) ? FS_OK : FS_EIO;
                }
            }

            if (lr == 0) {
                de->valid = 0;
            }
        }
    }

    /* 2. Fast page-oriented scan with multi-page read-ahead: checks E_FILE + E_STREAM +
          (name_len, name_hash) directly on the cached page before running set_checksum. */
    u32 idx = 0;
    u32 cls = clsize();
    u32 c_cur = 0, c_run_start = 0, c_run_end = 0;
    u64 c_ra_end = 0;
    while (idx < total) {
        u64 byte_off = (u64)idx << 5;
        u32 cidx = (u32)(byte_off >> V.cshift);
        u32 in_cl = (u32)(byte_off & (cls - 1));
        u32 c;

        if (!c_cur || cidx < c_run_start || cidx >= c_run_end) {
            u32 max_cl = ncl(d->size) - cidx;
            if (max_cl > 16u) {
                max_cl = 16u;
            }

            u32 run_cl = 0;
            if (!stream_run(d, cidx, max_cl, &c, &run_cl)) {
                return FS_EIO;
            }

            c_cur = c;
            c_run_start = cidx;
            c_run_end = cidx + run_cl;
            c_ra_end = cl_pos(c) + ((u64)run_cl << V.cshift);
        } else {
            c = c_cur + (cidx - c_run_start);
        }

        u64 vol_off = cl_pos(c) + in_cl;
        u64 p0 = vol_off & ~(u64)(CPAGE - 1);
        u32 p_in = (u32)(vol_off & (CPAGE - 1));
        u32 slot;

        u8 *pg = cache_get_ra(p0, &slot, c_ra_end);
        if (!pg) {
            return FS_EIO;
        }

        /* Scan all remaining entries in this 4 KB page (capped to current cluster & dir size). */
        u32 cl_rem_bytes = cls - in_cl;
        u32 pg_rem_bytes = CPAGE - p_in;
        u32 chunk_bytes = cl_rem_bytes < pg_rem_bytes ? cl_rem_bytes : pg_rem_bytes;

        u32 max_here = idx + (chunk_bytes >> 5);
        if (max_here > total) {
            max_here = total;
        }

        while (idx < max_here) {
            u8 *ep = pg + p_in;

            u8 t = ep[0];
            if (t == 0) {
                return FS_ENOENT;
            }

            if (t != E_FILE) {
                idx++;
                p_in += 32;
                continue;
            }

            u32 sc = ep[1];
            if (sc < 2 || sc > MAX_SET - 1 || sc >= total - idx) {
                idx++;
                p_in += 32;
                continue;
            }

            /* Peek Stream Extension (idx + 1) without checksum unless length & hash match. */
            u8 st_buf[32];
            const u8 *sp;

            if (p_in + 32 < CPAGE && idx + 1 < max_here) {
                sp = ep + 32;
            } else {
                if (!stream_meta(d, 0, ((u64)idx + 1) << 5, st_buf, 32)) {
                    return FS_EIO;
                }

                sp = st_buf;
                /* Reload pg after stream_meta in case cache_get changed g_last/evicted. */
                pg = NULL;
            }

            if (sp[0] != E_STREAM) {
                idx++;
                p_in += 32;

                if (!pg) {
                    break;
                }

                continue;
            }

            if (sp[3] == n && G16(sp + 4) == hash) {
                int lr = load_set(d, idx, set, &count);
                if (lr < 0) {
                    return FS_EIO;
                }

                if (lr == 1) {
                    u32 i = 0;
                    while (i < n && up(set_char(set, i)) == up(name[i])) {
                        i++;
                    }

                    if (i == n) {
                        if (!fill_entry(d, idx, set, count, out)) {
                            return FS_EIO;
                        }

                        if (!entry_ok(out)) {
                            return FS_EIO;
                        }

                        dent_put(d->first, hash, n, idx);
                        return FS_OK;
                    }

                    idx += count;
                    break; /* re-enter outer loop to refresh page pointer */
                }

                idx++;
                break;
            }

            /* Non-matching file set: skip File + Stream (Name entries follow as != E_FILE). */
            idx += 2;
            p_in += 64;

            if (!pg) {
                break;
            }
        }
    }
    return FS_ENOENT;
}

/* Write an entry set back, with a fresh checksum. */
static int store_set(Stream *d, u32 idx, u8 *set, u32 count)
{
    *(u16 *)(set + 2) = set_checksum(set, count);
    return stream_meta(d, 1, (u64)idx << 5, set, count * 32) ? FS_OK : FS_EIO;
}

/* Write an entry's stream fields (and, if touch, a new modification time)
   into its entry set. The root has no entry set. */
static int entry_store(Entry *e, int touch)
{
    u8 set[MAX_SET * 32];
    u32 count;

    if (!e->key) {
        return FS_OK;
    }

    if (load_set(&e->dir, e->index, set, &count) != 1) {
        return FS_EIO;
    }

    set[33] =
        (u8)(1 | (e->data.nofat && e->data.first ? 2 : 0)); /* AllocationPossible, NoFatChain */
    G64(set + 40) = e->valid;
    G32(set + 52) = e->data.first;
    G64(set + 56) = e->data.size;

    if (touch) {
        now(&e->mtime, &e->mtime10);
        G32(set + 12) = G32(set + 16) = e->mtime;
        set[21] = (u8)e->mtime10;

        if (!(e->attr & FS_ATTR_DIR)) {
            G16(set + 4) |= FS_ATTR_ARCHIVE;
        }
    }

    return store_set(&e->dir, e->index, set, count);
}

/* A new entry set in set[]; returns its number of entries. */
static u32 make_set(u8 *set, const u16 *name, u32 n, u32 attr, const Stream *data, u64 valid)
{
    u32 nn = (n + 14) / 15, ts, ms10;
    memset(set, 0, (2 + nn) * 32);
    now(&ts, &ms10);
    set[0] = E_FILE;
    set[1] = (u8)(1 + nn);
    G16(set + 4) = (u16)attr;
    G32(set + 8) = G32(set + 12) = G32(set + 16) = ts;
    set[20] = set[21] = (u8)ms10;
    set[32] = E_STREAM;
    set[33] = (u8)(1 | (data->nofat && data->first ? 2 : 0));
    set[35] = (u8)n;
    G16(set + 36) = name_hash(name, n);
    G64(set + 40) = valid;
    G32(set + 52) = data->first;
    G64(set + 56) = data->size;
    for (u32 i = 0; i < nn; i++) {
        set[(2 + i) * 32] = E_NAME;
    }
    for (u32 i = 0; i < n; i++) {
        G16(set + (2 + i / 15) * 32 + 2 + (i % 15) * 2) = name[i];
    }
    return 2 + nn;
}

/* Room for count consecutive entries in a directory: unused entries, or
   new zeroed clusters at its end. Callers must call dfree_set() only after
   store_set() succeeds so a failed create never leaves a hint past a 0x00
   end-of-directory marker. */
static int dir_alloc(Entry *dir, u32 count, u32 *out)
{
    Stream *d = &dir->data;
    u32 n = (u32)(d->size >> 5), run = 0, start = 0;

    u32 i = dfree_get(d->first);
    if (i > n) {
        i = 0;
    }

    if (i > 0) {
        u8 prev_t = 0;
        if (!stream_meta(d, 0, ((u64)i - 1) << 5, &prev_t, 1)) {
            return FS_EIO;
        }

        if (prev_t == 0) {
            dfree_inval_dir(d->first);
            i = 0;
        }
    }

    u32 cls = clsize();
    while (i < n) {
        u64 byte_off = (u64)i << 5;
        u32 c;

        if (!stream_cluster(d, (u32)(byte_off >> V.cshift), &c)) {
            return FS_EIO;
        }

        u32 in_cl = (u32)(byte_off & (cls - 1));
        u64 vol_off = cl_pos(c) + in_cl;
        u64 p0 = vol_off & ~(u64)(CPAGE - 1);
        u32 p_in = (u32)(vol_off & (CPAGE - 1));
        u32 slot;

        u8 *pg = cache_get_ra(p0, &slot, cl_pos(c) + cls);
        if (!pg) {
            return FS_EIO;
        }

        u32 cl_rem = cls - in_cl;
        u32 pg_rem = CPAGE - p_in;

        u32 lim = i + ((cl_rem < pg_rem ? cl_rem : pg_rem) >> 5);
        if (lim > n) {
            lim = n;
        }

        int hit_end = 0;
        while (i < lim) {
            u8 t = pg[p_in];
            if (t & 0x80) {
                run = 0;
            } else {
                if (!run++) {
                    start = i;
                }

                if (t == 0) {
                    run = n - start; /* everything after the end marker is free */
                }

                if (run >= count) {
                    *out = start;
                    return FS_OK;
                }

                if (t == 0) {
                    hit_end = 1;
                    break;
                }
            }

            i++;
            p_in += 32;
        }

        if (hit_end) {
            break;
        }
    }

    if (!run) {
        start = n;
    }

    u32 have = ncl(d->size), add = ncl((u64)(count - run) * 32);

    u64 newsize = (u64)(have + add) << V.cshift;
    if (newsize > MAX_DIR) {
        return FS_ENOSPC;
    }

    int r = stream_grow(d, have, add);
    if (r) {
        return r;
    }

    d->size = newsize;

    if (!stream_io(d, 1, (u64)have << V.cshift, (u64)add << V.cshift, NULL, 1)) {
        return FS_EIO;
    }

    dir->valid = newsize;

    if (!dir->key) {
        V.rootsize = newsize;
    }

    *out = start;
    return entry_store(dir, 0);
}

static int dir_empty(Stream *d)
{
    u32 n = (u32)(d->size >> 5);
    for (u32 i = 0; i < n; i++) {
        u8 t;

        if (!stream_meta(d, 0, (u64)i << 5, &t, 1)) {
            return FS_EIO;
        }

        if (t == 0) {
            break;
        }

        if (t & 0x80) {
            return FS_ENOTEMPTY;
        }
    }
    return FS_OK;
}

/* Mark an entry set unused (the InUse bit of every entry). */
static int set_delete(Entry *e)
{
    dent_inval_entry(e->dir.first, e->index);
    dfree_lower(e->dir.first, e->index);
    for (u32 i = 0; i < e->count; i++) {
        u8 t;

        u64 off = ((u64)e->index + i) << 5;
        if (!stream_meta(&e->dir, 0, off, &t, 1)) {
            return FS_EIO;
        }

        t &= 0x7F;

        if (!stream_meta(&e->dir, 1, off, &t, 1)) {
            return FS_EIO;
        }
    }
    return FS_OK;
}

/* ------------------------------------------------------------ paths */

/* The next component of *p (Latin-1) as UTF-16 in name; its length, 0 at
   the end of the path, -1 if it is too long. */
static int next_comp(const char **p, u16 *name) { return fs_next_path_comp(p, name, FS_NAME_MAX); }

/* Resolve a path. last == NULL: *e = what the path names (the root for ""
   or "\"). Otherwise *e = the directory that holds the last component and
   last/lastlen get that component (FS_EINVAL for the root). A directory
   whose key is `avoid` may not be on the way (renaming a directory into
   itself). */
static int walk(const char *path, Entry *e, u16 *last, u32 *lastlen, u64 avoid)
{
    u16 name[FS_NAME_MAX];
    const char *p = path;
    root_entry(e);

    int n = next_comp(&p, name);
    if (n == 0) {
        return last ? FS_EINVAL : FS_OK;
    }

    for (;;) {
        if (n < 0 || !name_ok(name, (u32)n)) {
            return FS_EINVAL;
        }

        const char *q = p;
        while (*q == '\\' || *q == '/') {
            q++;
        }

        if (!(e->attr & FS_ATTR_DIR)) {
            return FS_ENOTDIR;
        }

        if (!*q && last) {
            memcpy(last, name, (usize)n * 2);
            *lastlen = (u32)n;
            return FS_OK;
        }

        Stream d = e->data;

        int r = dir_find(&d, name, (u32)n, e);
        if (r) {
            return r;
        }

        if (avoid && e->key == avoid) {
            return FS_EINVAL;
        }

        if (!*q) {
            return FS_OK;
        }

        n = next_comp(&p, name);
    }
}

static Node *node_find(u64 key)
{
    for (int i = 0; i < NNODES; i++) {
        if (g_nodes[i].used && !g_nodes[i].dead && g_nodes[i].e.key == key) {
            return &g_nodes[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ mounting */

#define MAX_DISKS 24
static u8 s_disk_has_ntfs[MAX_DISKS];

/* Returns 1 = exFAT, 0 = other valid signature, -1 = read error. */
static int is_exfat_dev(int disk_idx, u64 lba)
{
    const DiskDev *d = disk_get(disk_idx);
    if (!d || !d->dev.present || !d->dev.block_size || lba >= d->dev.nblocks) {
        return -1;
    }

    if (lba > (~0ull / d->dev.block_size)) {
        return -1;
    }

    char sig[8];

    if (!fs_dev_read_bytes(disk_idx, d->dev.block_size, d->dev.nblocks,
                           lba * (u64)d->dev.block_size + 3u, sig, 8, g_scratch)) {
        return -1;
    }

    if (memcmp(sig, "NTFS    ", 8) == 0 && disk_idx >= 0 && disk_idx < MAX_DISKS) {
        s_disk_has_ntfs[disk_idx] = 1;
    }

    return memcmp(sig, "EXFAT   ", 8) == 0 ? 1 : 0;
}

/* Scan partitions on `disk_idx` once (sharing fs_scan_partitions_ex for both
   boot-disk matching and exFAT candidate discovery). */
static int scan_disk_exfat(int disk_idx, FsPart *out, int max, int *is_boot_out, int *scan_err_out)
{
    if (disk_idx >= 0 && disk_idx < MAX_DISKS) {
        s_disk_has_ntfs[disk_idx] = 0;
    }

    FsPart all[16];
    FsDiskTable tbl;
    int np = fs_scan_partitions_ex(disk_idx, all, (int)ARRAY_LEN(all), g_scratch, &tbl);

    if (scan_err_out) {
        *scan_err_out = tbl.read_err ? 1 : 0;
    }

    if (is_boot_out) {
        *is_boot_out =
            (g_boot.boot_part_type == EFI_HD_SIG_MBR || g_boot.boot_part_type == EFI_HD_SIG_GUID)
                ? fs_table_matches_boot_part(&tbl, all, np, g_boot.boot_part_type,
                                             g_boot.boot_part_sig, g_boot.boot_part_lba,
                                             g_boot.boot_part_len)
                : 0;
    }

    int nc = 0;
    for (int k = 0; k < np && nc < max; k++) {
        int ex = is_exfat_dev(disk_idx, all[k].lba);
        if (ex < 0) {
            if (scan_err_out) {
                *scan_err_out = 1;
            }
        } else if (ex > 0) {
            out[nc++] = all[k];
        }
    }
    return nc;
}

/* Expand the up-case table into `dst`: a list of u16 where 0xFFFF n means
   "the next n characters map to themselves". Characters past its end are unchanged. */
static int load_upcase(u32 first, u64 len, u32 want_sum, u16 *dst)
{
    Stream s = {first, 0, len, 0, 0};
    u32 sum = 0, c = 0, skip = 0;

    if (!cl_ok(first) || len < 2 || len > 0x20000) {
        return 0;
    }

    for (u32 i = 0; i < 0x10000; i++) {
        dst[i] = (u16)i;
    }
    for (u64 off = 0; off < len; off += 2) {
        u8 b[2];

        if (!stream_meta(&s, 0, off, b, off + 1 < len ? 2 : 1)) {
            return 0;
        }

        for (u32 k = 0; k < 2 && off + k < len; k++) {
            sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + b[k];
        }

        if (off + 1 >= len) {
            break;
        }

        u16 v = (u16)(b[0] | b[1] << 8);

        if (skip) {
            c += v; /* count of identity mappings */
            skip = 0;
        } else if (v == 0xFFFF && off + 2 < len) {
            skip = 1;
        } else if (c < 0x10000) {
            dst[c++] = v;
        }
    }
    return sum == want_sum;
}

/* Popcount of a byte, for the free-space count. */
static u32 bits8(u8 x)
{
    x = (u8)(x - ((x >> 1) & 0x55));
    x = (u8)((x & 0x33) + ((x >> 2) & 0x33));
    return (x + (x >> 4)) & 0x0F;
}

static const char *mount_range(u64 lba, u64 len)
{
    u8 *b = g_scratch;

    u32 bs = g_disk.block_size;
    if (!g_disk.present || !bs || lba > g_disk.nblocks || len > g_disk.nblocks - lba ||
        lba > (~0ull / bs) || len > (~0ull / bs)) {
        return "exFAT volume: bad range";
    }

    if (!blk_read(lba, 1, b)) {
        return "exFAT volume: read error";
    }

    /* Boot sector: 64 PartitionOffset, 72 VolumeLength, 80 FatOffset, 84
       FatLength, 88 ClusterHeapOffset, 92 ClusterCount, 96 root cluster,
       104 revision, 106 VolumeFlags, 108 log2 bytes/sector, 109 log2
       sectors/cluster, 110 NumberOfFats. */
    u64 vlen = G64(b + 72);
    u32 fatoff = G32(b + 80), fatlen = G32(b + 84), heap = G32(b + 88), count = G32(b + 92);
    u32 root = G32(b + 96), serial = G32(b + 100), flags = G16(b + 106), ss = b[108], cs = b[109],
        nfats = b[110];

    if (ss < 9 || ss > 12 || cs > 25 - ss || (1u << ss) < bs || (nfats != 1 && nfats != 2) ||
        b[105] != 1 || b[510] != 0x55 || b[511] != 0xAA) {
        return "exFAT volume: unsupported boot sector";
    }

    u64 S = 1ull << ss;
    if (vlen > len * bs / S || fatoff < 24 || (u64)fatlen * S < ((u64)count + 2) * 4 ||
        heap < fatoff + (u64)fatlen * nfats || count == 0 || count > 0xFFFFFFF5u || heap > vlen ||
        count > (vlen - heap) >> cs || root < 2 || root - 2 >= count) {
        return "exFAT volume: bad boot sector";
    }

    /* Boot checksum over sectors 0..10 (except VolumeFlags and
       PercentInUse), stored repeatedly in sector 11. Read into a dedicated
       buffer so g_cbuf is never modified before validation. */
    u32 boot_bytes = (u32)(12 * S);
    u64 boot_pages = (boot_bytes + PAGE_SIZE - 1) / PAGE_SIZE;

    u8 *boot_buf = (u8 *)pages_alloc(boot_pages, 0);
    if (!boot_buf) {
        return "exFAT volume: out of memory";
    }

    if (!blk_read(lba, boot_bytes / bs, boot_buf)) {
        pages_free(boot_buf, boot_pages);
        return "exFAT volume: read error";
    }

    u32 sum = 0;
    for (u32 i = 0; i < (u32)(11 * S); i++) {
        if (i != 106 && i != 107 && i != 112) {
            sum = ((sum & 1) ? 0x80000000u : 0) + (sum >> 1) + boot_buf[i];
        }
    }
    u32 stored = G32(boot_buf + 11 * S);
    pages_free(boot_buf, boot_pages);

    if (stored != sum) {
        return "exFAT volume: bad boot checksum";
    }

    u16 *tmp_up = (u16 *)pages_alloc(0x20000 / PAGE_SIZE, 0);
    if (!tmp_up) {
        return "exFAT volume: out of memory";
    }

    Vol nv = {0};
    nv.part_lba = lba;
    nv.part_sectors = len;
    nv.off = lba * bs;
    nv.bytes = vlen * S;
    nv.sshift = ss;
    nv.cshift = ss + cs;
    nv.fat = (fatoff + (u64)(nfats == 2 && (flags & 1)) * fatlen) * S;
    nv.fat_bytes = ((u64)count + 2) * 4;
    nv.bm_bytes = ((u64)count + 7) / 8;
    nv.heap = heap * S;
    nv.count = count;
    nv.root = root;
    nv.vol_serial = serial;
    nv.vflags = (u16)flags;
    nv.dirty = (flags & 2u) != 0;
    nv.dirty_at_mount = (u8)nv.dirty;
    nv.ro_fault = 0;

    const char *err = NULL;
    cache_drop();
    g_vp = &nv;

    /* Root directory: its length is that of its FAT chain. */
    u32 n = 1, c = root;
    for (;;) {
        u32 next;

        if (!fat_get(c, &next)) {
            err = "exFAT volume: read error";
            goto fail;
        }

        if (next == EOC) {
            break;
        }

        if (!cl_ok(next) || ++n > count || (u64)n << V.cshift > MAX_DIR) {
            err = "exFAT volume: bad root directory";
            goto fail;
        }

        c = next;
    }
    V.rootsize = (u64)n << V.cshift;

    /* Allocation bitmap (the one of the active FAT), up-case table, label */
    Stream rs = {root, 0, V.rootsize, 0, 0};
    u32 bmfirst = 0, upfirst = 0, upsum = 0;
    u64 bmlen = 0, uplen = 0;
    V.label[0] = 0;
    for (u32 i = 0; i < V.rootsize >> 5; i++) {
        u8 e[32];

        if (!stream_meta(&rs, 0, (u64)i << 5, e, 32)) {
            err = "exFAT volume: read error";
            goto fail;
        }

        if (e[0] == 0) {
            break;
        }

        if (e[0] == E_BITMAP && (e[1] & 1) == (nfats == 2 ? (flags & 1) : 0)) {
            bmfirst = G32(e + 20);
            bmlen = G64(e + 24);
        } else if (e[0] == E_UPCASE) {
            upsum = G32(e + 4);
            upfirst = G32(e + 20);
            uplen = G64(e + 24);
        } else if (e[0] == E_LABEL) {
            u32 lcnt = e[1] < 11u ? (u32)e[1] : 11u;
            fs_utf16_to_name((const u16 *)(e + 2), lcnt, V.label, (u32)sizeof V.label);
        }
    }

    u32 bmcl = ncl(bmlen);
    if (!cl_ok(bmfirst) || bmlen < (count + 7) / 8 || bmfirst - 2 + (u64)bmcl > count) {
        err = "exFAT volume: bad allocation bitmap";
        goto fail;
    }

    for (u32 i = 0; i + 1 < bmcl; i++) { /* we address it as one run */
        u32 next;

        if (!fat_get(bmfirst + i, &next)) {
            err = "exFAT volume: read error";
            goto fail;
        }

        if (next != bmfirst + i + 1) {
            err = "exFAT volume: fragmented allocation bitmap";
            goto fail;
        }
    }
    V.bitmap = cl_pos(bmfirst);

    if (!load_upcase(upfirst, uplen, upsum, tmp_up)) {
        err = "exFAT volume: bad up-case table";
        goto fail;
    }

    /* Count free clusters page-by-page via g_scratch so we do not issue one
       meta_rw per byte or pollute the metadata cache with bitmap pages. */
    V.free = 0;
    u32 bm_total = (count + 7) / 8;
    u32 sec_sz = 1u << V.sshift;
    for (u32 off = 0; off < bm_total;) {
        u32 rem = bm_total - off;
        u32 chunk = rem > PAGE_SIZE ? PAGE_SIZE : rem;

        u32 rd = (chunk + sec_sz - 1) & ~(sec_sz - 1);
        if (!dev_rw(0, V.bitmap + off, rd, g_scratch)) {
            err = "exFAT volume: read error";
            goto fail;
        }

        for (u32 k = 0; k < chunk; k++) {
            u8 x = g_scratch[k];

            if (off + k == count / 8) {
                x |= (u8)(0xFF << (count & 7)); /* bits past the last cluster */
            }

            V.free += 8 - bits8(x);
        }
        off += chunk;
    }
    V.hint = 2;

    g_vol_main = nv;
    g_vp = &g_vol_main;
    g_mount_gen++;

    if (g_mount_gen == 0) {
        g_mount_gen = 1;
    }

    memcpy(g_upcase, tmp_up, 0x20000);
    pages_free(tmp_up, 0x20000 / PAGE_SIZE);
    return NULL;

fail:
    g_vp = &g_vol_main;
    cache_drop();
    pages_free(tmp_up, 0x20000 / PAGE_SIZE);
    return err;
}

/* ------------------------------------------------- unified disk registry */
static DiskDev s_all_disks[MAX_DISKS];
static u64 s_disk_gen[MAX_DISKS];
static u64 s_next_disk_gen = 1;
static int s_nall_disks;
static int s_active_disk = -1;

int disk_has_ntfs_candidate(void)
{
    for (int i = 0; i < s_nall_disks && i < MAX_DISKS; i++) {
        if (s_all_disks[i].dev.present && s_disk_has_ntfs[i]) {
            return 1;
        }
    }
    return 0;
}

int disk_register(const DiskDev *d)
{
    if (!d) {
        return -1;
    }

    /* Reuse detached/offline slots so repeated USB hotplug never leaks slots. */
    for (int i = 0; i < s_nall_disks; i++) {
        if (!s_all_disks[i].dev.present && !s_all_disks[i].read) {
            s_all_disks[i] = *d;
            s_disk_gen[i] = s_next_disk_gen++;
            return i;
        }
    }

    if (s_nall_disks >= MAX_DISKS) {
        return -1;
    }

    s_all_disks[s_nall_disks] = *d;
    s_disk_gen[s_nall_disks] = s_next_disk_gen++;
    return s_nall_disks++;
}

int disk_count(void) { return s_nall_disks; }

const char *disk_active_name(void)
{
    return (s_active_disk >= 0 && s_active_disk < s_nall_disks) ? s_all_disks[s_active_disk].name
                                                                : "";
}

const DiskDev *disk_get(int index)
{
    return (index >= 0 && index < s_nall_disks) ? &s_all_disks[index] : NULL;
}

int disk_read_dev(int index, u64 lba, u64 count, void *buf)
{
    if (index < 0 || index >= s_nall_disks) {
        return 0;
    }

    const DiskDev *d = &s_all_disks[index];
    if (!d->dev.present || !d->read) {
        return 0;
    }

    u64 p0 = g_perf_on ? perf_now() : 0;
    int r = d->read(d->ctx, lba, count, buf);

    if (p0) {
        perf_disk(0, count * d->dev.block_size, perf_now() - p0);
    }

    return r;
}

static int disk_select(int index)
{
    if (index < 0 || index >= s_nall_disks || !s_all_disks[index].dev.present) {
        s_active_disk = -1;
        memset(&g_disk, 0, sizeof g_disk);
        return 0;
    }

    s_active_disk = index;
    g_disk = s_all_disks[index].dev;
    return 1;
}

void disk_list(void)
{
    int shown = 0;
    for (int i = 0; i < s_nall_disks; i++) {
        const DiskDev *d = &s_all_disks[i];
        if (!d->dev.present && !d->read) {
            continue;
        }

        u64 mb = (d->dev.nblocks * d->dev.block_size) >> 20;
        kprintf("  %c %-6s (%s): %s, %llu MB, %uB blocks%s\n", i == s_active_disk ? '*' : ' ',
                d->name, d->loc, d->dev.model, mb, d->dev.block_size,
                d->dev.present ? "" : " [offline]");
        shown++;
    }

    if (!shown) {
        kprintf("  no storage disk found\n");
    }
}

static int blk_read(u64 lba, u64 count, void *buf)
{
    if (s_active_disk < 0 || s_active_disk >= s_nall_disks) {
        return 0;
    }

    const DiskDev *d = &s_all_disks[s_active_disk];
    if (!d->dev.present || !d->read) {
        return 0;
    }

    u64 p0 = g_perf_on ? perf_now() : 0;
    int r = d->read(d->ctx, lba, count, buf);

    if (p0) {
        perf_disk(0, count * d->dev.block_size, perf_now() - p0);
    }

    return r;
}

/* Private sector write: hard-fenced to the mounted PETRAOS partition range. */
static int blk_write(u64 lba, u64 count, const void *buf)
{
    if (!g_mounted || s_active_disk < 0 || s_active_disk >= s_nall_disks) {
        return 0;
    }

    const DiskDev *d = &s_all_disks[s_active_disk];
    if (!d->dev.present || !d->write) {
        return 0;
    }

    if (count == 0 || lba < V.part_lba || count > V.part_sectors ||
        lba - V.part_lba > V.part_sectors - count) {
        return 0;
    }

    V.unflushed_writes = 1;
    u64 p0 = g_perf_on ? perf_now() : 0;
    int r = d->write(d->ctx, lba, count, buf);

    if (p0) {
        perf_disk(1, count * d->dev.block_size, perf_now() - p0);
    }

    return r;
}

static int blk_flush(void)
{
    if (!g_mounted || s_active_disk < 0 || s_active_disk >= s_nall_disks) {
        return 0;
    }

    const DiskDev *d = &s_all_disks[s_active_disk];
    if (!d->dev.present || !d->flush) {
        return 0;
    }

    u64 p0 = g_perf_on ? perf_now() : 0;
    int r = d->flush(d->ctx);

    if (p0) {
        perf_disk(2, 0, perf_now() - p0);
    }

    if (r) {
        V.unflushed_writes = 0;
        V.unflushed_data_alloc = 0;
    } else {
        /* A failed flush may have lost cached writes whose RAM pages are already
           clean; never clear VolumeDirty for the remainder of this mount. */
        V.dirty_at_mount = 1;
    }

    return r;
}

/* Flush the drive's write cache only if at least one block write occurred since
   the last completed flush. */
static int blk_flush_barrier(void)
{
    if (!V.unflushed_writes) {
        return 1;
    }

    return blk_flush();
}

/* Flush the drive's write cache only if file data or FAT/bitmap writes occurred
   since the last completed flush (avoids directory-to-directory flushes). */
static int blk_flush_data_barrier(void)
{
    if (!V.unflushed_data_alloc) {
        return 1;
    }

    return blk_flush();
}

static void exfat_free_bufs(void)
{
    dcache_free();
    mcache_free();
    dent_drop();

    if (g_upcase) {
        pages_free(g_upcase, 0x20000 / PAGE_SIZE);
    }

    if (g_zero) {
        pages_free(g_zero, ZERO_BYTES / PAGE_SIZE);
    }

    if (g_scratch) {
        pages_free(g_scratch, 1);
    }

    g_zero = g_scratch = NULL;
    g_upcase = NULL;
}

typedef struct PetraMatch {
    int disk_idx;
    u64 lba;
    u64 len;
    u32 vol_serial;
} PetraMatch;

typedef struct MountChoiceInput {
    u8 boot_part_type;     /* 0 = unknown, 1 = MBR, 2 = GPT */
    int boot_disk_matches; /* number of disks matching boot partition ID */
    int boot_scan_err;     /* 1 if boot disk had a read or exFAT validation error */
    int total_matches;     /* total PETRAOS volumes across all disks */
    int on_boot_total;     /* PETRAOS volumes on the unique boot disk */
    int on_boot_idx;       /* matches[] index of the boot disk's PETRAOS volume */
} MountChoiceInput;

static int s_prev_c_mounted;
static u32 s_prev_c_serial;

/* Pure mount-selection policy (RULES.md 3.1). Returns index into matches[],
   or -1 with *reason_out explaining why mounting is refused. */
static int exfat_choose_mount(const MountChoiceInput *in, const char **reason_out)
{
    if (in->total_matches == 0) {
        if (reason_out) {
            *reason_out = "no exFAT volume labeled \"PETRAOS\"";
        }

        return -1;
    }

    if (in->boot_part_type != 0) {
        if (in->boot_disk_matches > 1) {
            if (reason_out) {
                *reason_out = "duplicate boot partition ID across disks";
            }

            return -1;
        }

        if (in->boot_disk_matches == 0) {
            if (reason_out) {
                *reason_out = "boot disk not present";
            }

            return -1;
        }

        if (in->on_boot_total == 1 && in->on_boot_idx >= 0) {
            return in->on_boot_idx;
        }

        if (in->on_boot_total > 1) {
            if (reason_out) {
                *reason_out = "boot disk has multiple PETRAOS volumes";
            }

            return -1;
        }

        /* Boot disk has 0 PETRAOS volumes: fall back to "the only other one" ONLY
           if scanning the boot disk succeeded cleanly without read/exFAT errors. */
        if (in->boot_scan_err) {
            if (reason_out) {
                *reason_out = "boot disk scan had I/O or exFAT error";
            }

            return -1;
        }

        if (in->total_matches == 1) {
            return 0;
        }

        if (reason_out) {
            *reason_out = "boot disk has no PETRAOS volume";
        }

        return -1;
    }

    /* Unknown boot partition ID (e.g., QEMU VVFAT or firmware without Hard Drive DP). */
    if (in->total_matches == 1) {
        return 0;
    }

    if (reason_out) {
        *reason_out = "boot disk not identified";
    }

    return -1;
}

/* Scan ALL present disks and partitions read-only for volumes labeled "PETRAOS",
 * sharing one GPT/MBR scan per disk for both boot-disk matching and exFAT probing.
 * Caller must hold g_fs. */
static int exfat_try_mount_locked(const char **err_out)
{
    if (g_mounted) {
        return 1;
    }

    if (!mcache_alloc()) {
        exfat_free_bufs();

        if (err_out) {
            *err_out = "out of memory";
        }

        return 0;
    }

    if (!g_upcase) {
        g_upcase = pages_alloc(0x20000 / PAGE_SIZE, 0);
    }

    if (!g_zero) {
        g_zero = pages_alloc(ZERO_BYTES / PAGE_SIZE, 1);
    }

    if (!g_scratch) {
        g_scratch = pages_alloc(1, 0);
    }

    if (!g_upcase || !g_zero || !g_scratch) {
        exfat_free_bufs();

        if (err_out) {
            *err_out = "out of memory";
        }

        return 0;
    }

    int boot_disk = -1;
    int boot_disk_matches = 0;
    int boot_scan_err = 0;
    PetraMatch matches[16];
    int nmatches = 0, total_matches = 0;
    int on_boot_idx = -1, on_boot_total = 0;

    for (int i = 0; i < s_nall_disks; i++) {
        if (!s_all_disks[i].dev.present) {
            continue;
        }

        if (install_disk_is_claimed(i)) {
            continue;
        }

        FsPart cands[16];
        int is_boot = 0, scan_err = 0;
        int nc = scan_disk_exfat(i, cands, (int)ARRAY_LEN(cands), &is_boot, &scan_err);

        if (is_boot) {
            boot_disk = i;
            boot_disk_matches++;

            if (scan_err) {
                boot_scan_err = 1;
            }
        }

        if (!nc) {
            continue;
        }

        disk_select(i);
        for (int k = 0; k < nc; k++) {
            const char *merr = mount_range(cands[k].lba, cands[k].len);
            if (merr) {
                if (is_boot) {
                    boot_scan_err = 1;
                }

                continue;
            }

            if (kstricmp(V.label, "PETRAOS") == 0) {
                int idx = -1;

                if (nmatches < (int)ARRAY_LEN(matches)) {
                    idx = nmatches;
                    matches[nmatches].disk_idx = i;
                    matches[nmatches].lba = cands[k].lba;
                    matches[nmatches].len = cands[k].len;
                    matches[nmatches].vol_serial = V.vol_serial;
                    nmatches++;
                }

                total_matches++;

                if (is_boot) {
                    if (on_boot_total == 0) {
                        on_boot_idx = idx;
                    }

                    on_boot_total++;
                }
            }
        }
    }

    if (boot_disk_matches > 1) {
        boot_disk = -1;
    }

    MountChoiceInput cin;
    cin.boot_part_type = g_boot.boot_part_type;
    cin.boot_disk_matches = boot_disk_matches;
    cin.boot_scan_err = boot_scan_err;
    cin.total_matches = total_matches;
    cin.on_boot_total = (boot_disk_matches == 1) ? on_boot_total : 0;
    cin.on_boot_idx = (boot_disk_matches == 1) ? on_boot_idx : -1;

    const char *reason = NULL;
    int chosen = exfat_choose_mount(&cin, &reason);

    /* After C: was detached, refuse to silently switch to a different volume
       when boot_part_type was unknown (or if vol_serial changed on a non-boot disk). */
    if (chosen >= 0 && s_prev_c_mounted && matches[chosen].vol_serial != s_prev_c_serial &&
        !(boot_disk_matches == 1 && matches[chosen].disk_idx == boot_disk)) {
        chosen = -1;
        reason = "refusing to switch C: to a different volume after detach";
    }

    if (chosen < 0) {
        cache_drop();
        memset(&V, 0, sizeof V);
        disk_select(-1);
        exfat_free_bufs();

        if (total_matches > 0) {
            kprintf("disk: WARNING: %d volume(s) labeled \"PETRAOS\" found (%s) -- REFUSING to "
                    "mount any\n",
                    total_matches, reason ? reason : "ambiguous");
            for (int m = 0; m < nmatches; m++) {
                const DiskDev *d = disk_get(matches[m].disk_idx);
                kprintf("disk:   conflict #%d: %s (%s) \"%s\" LBA %llu (%llu sectors)%s\n", m + 1,
                        d ? d->name : "?", d ? d->loc : "?", d ? d->dev.model : "?", matches[m].lba,
                        matches[m].len,
                        (boot_disk_matches == 1 && matches[m].disk_idx == boot_disk)
                            ? " [boot disk]"
                            : "");
            }
        }

        if (err_out) {
            *err_out = reason ? reason : "refused to mount PETRAOS";
        }

        return 0;
    }

    if (total_matches > 1 && boot_disk_matches == 1) {
        const DiskDev *bd = disk_get(boot_disk);
        kprintf("disk: %d PETRAOS volumes found; selecting boot disk %s (%s)\n", total_matches,
                bd ? bd->name : "?", bd ? bd->loc : "?");
    }

    /* Always drop cache, select the chosen disk, and re-run mount_range()
       so V, g_upcase, and g_cp are guaranteed to come from the matched PETRAOS volume. */
    cache_drop();
    memset(&V, 0, sizeof V);

    if (!disk_select(matches[chosen].disk_idx)) {
        exfat_free_bufs();

        if (err_out) {
            *err_out = "PETRAOS disk went offline";
        }

        return 0;
    }

    const char *merr = mount_range(matches[chosen].lba, matches[chosen].len);
    if (merr || kstricmp(V.label, "PETRAOS") != 0) {
        cache_drop();
        memset(&V, 0, sizeof V);
        disk_select(-1);
        exfat_free_bufs();

        if (err_out) {
            *err_out = merr ? merr : "PETRAOS mount verification failed";
        }

        return 0;
    }

    if (V.dirty_at_mount) {
        kprintf("exfat: the volume was not closed before (its VolumeDirty flag is set)\n");
    }

    g_mounted = 1;
    s_prev_c_mounted = 1;
    s_prev_c_serial = V.vol_serial;
    dcache_alloc();

    if (err_out) {
        *err_out = NULL;
    }

    return 1;
}

#include "bootstate_io.inl"
#include "install_io.inl"
#include "update_io.inl"

void disk_mark_offline(int index)
{
    if (index < 0 || index >= s_nall_disks) {
        return;
    }

    s_all_disks[index].dev.present = 0;

    if (index == s_active_disk) {
        g_disk.present = 0;
    }
}

void disk_handle_detach(int index)
{
    if (index < 0 || index >= s_nall_disks) {
        return;
    }

    char dname[16];
    kstrlcpy(dname, s_all_disks[index].name, sizeof dname);

    kmutex_lock(&g_fs);
    bootstate_on_disk_detach_locked(index);
    install_on_disk_detach_locked(index);
    update_on_disk_detach_locked(index);
    s_disk_gen[index] = s_next_disk_gen++;
    s_all_disks[index].dev.present = 0;

    if (index >= 0 && index < MAX_DISKS) {
        s_disk_has_ntfs[index] = 0;
    }

    int was_active = (index == s_active_disk && g_mounted);
    if (was_active) {
        g_mounted = 0;
        cache_drop();
        for (int i = 0; i < NNODES; i++) {
            if (g_nodes[i].refs > 0) {
                g_nodes[i].dead = 1;
            } else if (g_nodes[i].used) {
                g_nodes[i].used = 0;
                g_nodes[i].dirty = 0;
                g_nodes[i].dead = 0;
                g_nodes[i].orphan_tries = 0;
                g_nodes[i].ext.count = 0;
            }
        }
        disk_select(-1);
        exfat_free_bufs();
    }

    kmutex_unlock(&g_fs);

    if (was_active) {
        kprintf("disk: %s unplugged -- unmounted C:\n", dname);
    }

    ntfs_on_disk_detach(index);
    exfat_ro_on_disk_detach(index);

    /* Free slot for reuse now that neither C: nor W: references it. */
    s_all_disks[index].ctx = NULL;
    s_all_disks[index].read = NULL;
    s_all_disks[index].write = NULL;
    s_all_disks[index].flush = NULL;
}

int disk_hotplug_ready(void) { return g_disk_init_done; }

void disk_probe_bootstate(void)
{
    if (!g_disk_init_done) {
        return;
    }

    int need = 0;
    kmutex_lock(&g_fs);

    if (!s_bs_present) {
        bootstate_init_locked();
    }

    need = bootstate_needs_confirm();
    kmutex_unlock(&g_fs);

    if (need) {
        boot_confirm_kick();
    }
}

void disk_probe_exfat(void)
{
    if (!g_disk_init_done) {
        return;
    }

    const char *err = NULL;
    int need_confirm = 0;
    kmutex_lock(&g_fs);
    int ok = 0;

    if (!g_mounted) {
        ok = exfat_try_mount_locked(&err);
    }

    if (!s_bs_present) {
        bootstate_init_locked();
    }

    need_confirm = bootstate_needs_confirm();
    kmutex_unlock(&g_fs);

    if (ok) {
        u64 mb = (g_disk.nblocks * g_disk.block_size) >> 20;
        kprintf(
            "disk: hotplug mounted %s: %s, %llu MB, exFAT volume \"%s\" %llu MB (%llu MB free)\n",
            disk_active_name(), g_disk.model, mb, V.label, (u64)V.count << V.cshift >> 20,
            (u64)V.free << V.cshift >> 20);
    }

    if (need_confirm) {
        boot_confirm_kick();
    }
}

void disk_init(void)
{
    /* Register all storage devices in priority order: NVMe -> AHCI SATA -> USB MSC. */
    nvme_init_all();
    ahci_init_all();
    xhci_register_disks();

    int ndisks = disk_count();
    if (!ndisks) {
        g_disk_init_done = 1;
        kprintf("disk: none\n");
        return;
    }

    const char *err = NULL;
    kmutex_lock(&g_fs);
    int ok = exfat_try_mount_locked(&err);
    bootstate_init_locked();
    kmutex_unlock(&g_fs);

    if (ok) {
        u64 mb = g_disk.nblocks * g_disk.block_size >> 20;
        kprintf("disk: %s (%d found): %s, %llu MB, exFAT volume \"%s\" %llu MB (%llu MB free)\n",
                disk_active_name(), ndisks, g_disk.model, mb, V.label,
                (u64)V.count << V.cshift >> 20, (u64)V.free << V.cshift >> 20);
    } else {
        kprintf("disk: %d disk(s) found, %s\n", ndisks, err ? err : "not mounted");
    }

    /* NTFS (W:) is disabled by default; mounted only after ntfs.cfg opt-in or user approval. */
    g_disk_init_done = 1;
    exfat_ro_probe();
}

int fs_mounted(void) { return g_mounted; }

int fs_is_active_part(int disk_idx, u64 part_lba)
{
    return g_mounted && disk_idx == s_active_disk && part_lba == V.part_lba;
}

const char *fs_label(void) { return g_mounted ? V.label : ""; }

void fs_usage(u64 *total_bytes, u64 *free_bytes)
{
    *total_bytes = g_mounted ? (u64)V.count << V.cshift : 0;
    *free_bytes = g_mounted ? (u64)V.free << V.cshift : 0;
}

/* ------------------------------------------------------------ the API */

static int fs_begin(void)
{
    kmutex_lock(&g_fs);

    if (g_mounted && g_disk.present) {
        return 1;
    }

    kmutex_unlock(&g_fs);
    return 0;
}

static int any_dirty_node(void)
{
    for (int i = 0; i < NNODES; i++) {
        if (g_nodes[i].used && !g_nodes[i].dead && g_nodes[i].dirty) {
            return 1;
        }
    }
    return 0;
}

static int cache_is_dirty(void) { return g_mcache_dirty_cnt != 0; }

/* Push all deferred Node directory-entry updates into the metadata cache
   (in RAM only; no disk flush). Used so fs_stat/fs_readdir/fs_open see the
   latest size/mtime of open files being written, and retries orphaned dirty
   nodes (used && refs == 0) whose fs_close() entry_store failed.
   When `strict` is 0 (unrelated fs_open/fs_stat/fs_readdir callers), a failing
   orphan node is retried up to 8 times then dropped without wedging C:. */
static int flush_dirty_nodes_to_cache(int strict)
{
    int ok = 1;
    for (int i = 0; i < NNODES; i++) {
        if (g_nodes[i].used && !g_nodes[i].dead && g_nodes[i].dirty) {
            /* FS-2: rate-limit non-strict orphan retries to once per second so rapid
               fs_readdir/fs_stat calls cannot burn the retry budget during a brief hiccup. */
            if (!strict && g_nodes[i].refs == 0 && g_nodes[i].orphan_tries > 0 &&
                g_ticks - g_nodes[i].orphan_last_tick < HZ) {
                continue;
            }

            if (entry_store(&g_nodes[i].e, 0) != FS_OK) {
                if (g_nodes[i].refs == 0) {
                    g_nodes[i].orphan_tries++;
                    g_nodes[i].orphan_last_tick = g_ticks;

                    if (g_nodes[i].orphan_tries == 1) {
                        kprintf(
                            "exfat: orphan dirty node entry_store failed (key=%llu), retrying\n",
                            g_nodes[i].e.key);
                    }

                    if (g_nodes[i].orphan_tries >= 8) {
                        kprintf("exfat: dropping orphan dirty node (key=%llu) after %u failed "
                                "retries -- volume faulted\n",
                                g_nodes[i].e.key, (u32)g_nodes[i].orphan_tries);
                        V.dirty_at_mount = 1;
                        V.ro_fault = 1;
                        V.poisoned_meta_or_data = 1;
                        g_nodes[i].used = 0;
                        g_nodes[i].dirty = 0;
                        g_nodes[i].dead = 0;
                        g_nodes[i].orphan_tries = 0;
                        g_nodes[i].delete_on_close = 0;
                        g_nodes[i].ext.count = 0;
                    }

                    if (strict) {
                        ok = 0;
                    }
                } else {
                    if (strict) {
                        ok = 0;
                    }
                }

                continue;
            }

            g_nodes[i].dirty = 0;
            g_nodes[i].orphan_tries = 0;

            if (g_nodes[i].refs == 0) {
                g_nodes[i].used = 0;
                g_nodes[i].dead = 0;
                g_nodes[i].delete_on_close = 0;
                g_nodes[i].ext.count = 0;
            }
        }
    }
    return ok;
}

/* Read-only exit: never triggers a disk flush or clears VolumeDirty. */
static i64 fs_end_ro(i64 r)
{
    kmutex_unlock(&g_fs);
    return r;
}

/* Metadata-modifying commit (caller holds g_fs): flushes dirty data and
   metadata pages in strict order (data -> FAT/bitmap -> directory entries),
   flushes the device write cache (blk_flush), and clears VolumeDirty when
   no open file still has deferred metadata. */
static i64 fs_commit_locked(i64 r)
{
    if (g_mounted) {
        int meta_ok = 1;

        if (g_dcache_dirty_cnt) {
            if (!dcache_flush()) {
                meta_ok = 0;

                if (r >= 0) {
                    r = FS_EIO;
                }
            }
        }

        if (cache_is_dirty()) {
            if (!cache_flush()) {
                meta_ok = 0;

                if (r >= 0) {
                    r = FS_EIO;
                }
            }
        }

        if (V.ro_fault || V.poisoned_meta_or_data) {
            meta_ok = 0;

            if (r >= 0) {
                r = FS_EIO;
            }
        }

        if (meta_ok && !any_dirty_node() &&
            (V.unflushed_writes || (V.dirty && !V.dirty_at_mount))) {
            int blk_ok = blk_flush_barrier();
            if (!blk_ok) {
                if (r >= 0) {
                    r = FS_EIO;
                }
            } else if (V.dirty && !V.dirty_at_mount) {
                if (!vol_set_dirty(0) && r >= 0) {
                    r = FS_EIO;
                }
            }
        }
    }

    return r;
}

static i64 fs_end(i64 r)
{
    r = fs_commit_locked(r);
    kmutex_unlock(&g_fs);
    return r;
}

static int fh_ok(FsFile *f)
{
    return f >= g_files && f < g_files + NFILES && f == &g_files[f - g_files] && f->n &&
           !f->n->dead;
}

/* Set a file's length: free or allocate clusters. New bytes are not
   written: they lie beyond ValidDataLength and read as zeros. */
static int node_resize(Node *nd, u64 size)
{
    Entry *e = &nd->e;
    u32 have = ncl(e->data.size), want;

    if (size > (u64)V.count << V.cshift) {
        return FS_ENOSPC;
    }

    want = ncl(size);

    int r = want > have ? stream_grow(&e->data, have, want - have)
                        : stream_shrink(&e->data, have, want);
    if (r) {
        return r;
    }

    e->data.size = size;

    if (e->valid > size) {
        e->valid = size;
    }

    return FS_OK;
}

/* Shrink a file safely across power loss:
   1. Set VolumeDirty = 1 on disk.
   2. Write the updated directory entry (new smaller size, or first=0 if empty)
      and flush Directory pages + blk_flush(). On-disk state if power is lost
      here: directory entry no longer references the freed clusters; those
      clusters are still marked used in the bitmap (harmless leak, no dangling
      pointer, detectable via VolumeDirty = 1).
   3. Free the tail clusters in FAT and Bitmap (stream_shrink), then flush
      FAT/Bitmap pages + blk_flush(). On-disk state: consistent. */
static int node_shrink_ordered(Node *nd, u64 new_size)
{
    Entry *e = &nd->e;
    u32 have = ncl(e->data.size), want = ncl(new_size);
    Stream old_data = e->data;

    if (!vol_set_dirty(1)) {
        return FS_EIO;
    }

    /* Flush any buffered file data and pending FAT/bitmap allocations first. */
    if (!dcache_flush() || !cache_flush_kind(1) || !blk_flush_barrier()) {
        return FS_EIO;
    }

    e->data.size = new_size;

    if (e->valid > new_size) {
        e->valid = new_size;
    }

    if (want == 0) {
        e->data.first = 0;
        e->data.nofat = 0;
        e->data.cur_clus = 0;

        if (e->data.ext) {
            e->data.ext->count = 0;
        }
    }

    int r = entry_store(e, 1);
    if (r) {
        return r;
    }

    nd->dirty = 0;

    if (!cache_flush_kind(0) || !blk_flush_barrier()) {
        return FS_EIO;
    }

    if (want < have) {
        r = stream_shrink(&old_data, have, want);
        if (r) {
            return r;
        }

        if (want > 0) {
            e->data.cur_clus = 0;

            if (e->data.ext) {
                e->data.ext->count = 0;
            }
        }

        if (!cache_flush_kind(1) || !blk_flush_barrier()) {
            return FS_EIO;
        }
    }

    return FS_OK;
}

int fs_open(const char *path, u32 flags, FsFile **out)
{
    u8 set[MAX_SET * 32];
    Entry dir, e;
    u16 name[FS_NAME_MAX];
    u32 n, idx;
    *out = NULL;

    if (!fs_begin()) {
        return FS_ENODEV;
    }

    if ((flags & FS_O_TRUNC) && !(flags & FS_O_WRITE)) {
        return (int)fs_end_ro(FS_EINVAL);
    }

    if ((flags & (FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC)) &&
        (V.ro_fault || V.poisoned_meta_or_data)) {
        return (int)fs_end_ro(FS_EIO);
    }

    flush_dirty_nodes_to_cache(0);

    int r = walk(path, &dir, name, &n, 0);
    if (r) {
        return (int)fs_end_ro(r);
    }

    Stream d = dir.data;
    r = dir_find(&d, name, n, &e);
    int modified = 0;

    if (r == FS_ENOENT && (flags & FS_O_CREATE)) {
        if (!vol_set_dirty(1)) {
            return (int)fs_end(FS_EIO);
        }

        Stream empty = {0};

        u32 count = make_set(set, name, n, FS_ATTR_ARCHIVE, &empty, 0);
        if ((r = dir_alloc(&dir, count, &idx)) != 0 ||
            (r = store_set(&dir.data, idx, set, count)) != 0) {
            return (int)fs_end(r);
        }

        dfree_set(dir.data.first, idx + count);

        if (!fill_entry(&dir.data, idx, set, count, &e)) {
            return (int)fs_end(FS_EIO);
        }

        dent_put(dir.data.first, name_hash(name, n), n, idx);
        modified = 1;
    } else if (r) {
        return (int)fs_end_ro(r);
    } else if ((flags & (FS_O_CREATE | FS_O_EXCL)) == (FS_O_CREATE | FS_O_EXCL)) {
        return (int)fs_end_ro(FS_EEXIST);
    }

    if (e.attr & FS_ATTR_DIR) {
        return (int)(modified ? fs_end(FS_EISDIR) : fs_end_ro(FS_EISDIR));
    }

    FsFile *f = NULL;
    for (int i = 0; i < NFILES && !f; i++) {
        if (!g_files[i].n) {
            f = &g_files[i];
        }
    }
    Node *nd = node_find(e.key);
    for (int i = 0; i < NNODES && !nd; i++) {
        if (!g_nodes[i].used) {
            nd = &g_nodes[i];
            nd->refs = 0;
            nd->dead = 0;
            nd->dirty = 0;
            nd->orphan_tries = 0;
            nd->delete_on_close = 0;
            nd->orphan_last_tick = 0;
            nd->e = e;
            nd->ext.count = 0;
            nd->e.data.ext = &nd->ext;
        }
    }

    if (!f || !nd) {
        kprintf("exfat: fs_open: %s full (NFILES=%u NNODES=%u)\n",
                !f && !nd ? "g_files & g_nodes" : (!f ? "g_files" : "g_nodes"), (u32)NFILES,
                (u32)NNODES);
        return (int)(modified ? fs_end(FS_ENOMEM) : fs_end_ro(FS_ENOMEM));
    }

    if (flags & FS_O_TRUNC) {
        r = node_shrink_ordered(nd, 0);
        if (r) {
            return (int)fs_end(r);
        }

        modified = 1;
    }

    if (modified) {
        r = (int)fs_commit_locked(FS_OK);
        if (r != FS_OK) {
            kmutex_unlock(&g_fs);
            return r;
        }
    }

    nd->used = 1;
    nd->orphan_tries = 0;
    nd->refs++;
    f->n = nd;
    f->flags = flags;
    *out = f;
    return (int)fs_end_ro(FS_OK);
}

FsFile *fs_dup(FsFile *f)
{
    kmutex_lock(&g_fs);
    FsFile *out = NULL;

    if (g_mounted && fh_ok(f)) {
        for (int i = 0; i < NFILES; i++) {
            if (!g_files[i].n) {
                g_files[i].n = f->n;
                g_files[i].flags = f->flags;
                f->n->refs++;
                out = &g_files[i];
                break;
            }
        }

        if (!out) {
            kprintf("exfat: fs_dup: g_files full (NFILES=%u)\n", (u32)NFILES);
        }
    }

    kmutex_unlock(&g_fs);
    return out;
}

void fs_mark_delete_on_close(FsFile *f, int on)
{
    kmutex_lock(&g_fs);

    if (g_mounted && fh_ok(f)) {
        f->n->delete_on_close = on ? 1 : 0;
    }

    kmutex_unlock(&g_fs);
}

void fs_close(FsFile *f)
{
    kmutex_lock(&g_fs);

    if (f >= g_files && f < g_files + NFILES && f == &g_files[f - g_files] && f->n) {
        Node *nd = f->n;

        /* FS-7: if the last handle to a delete-on-close Node closes, delete its exact
           directory entry (by Node key/index, never by path) and free its clusters. */
        if (nd->refs == 1 && nd->delete_on_close && !nd->dead && g_mounted && g_disk.present &&
            !V.ro_fault && !V.poisoned_meta_or_data) {
            nd->dirty = 0;

            if (vol_set_dirty(1) && dcache_flush() && cache_flush_kind(1) && blk_flush_barrier()) {
                if (set_delete(&nd->e) == FS_OK && cache_flush_kind(0) && blk_flush_barrier()) {
                    stream_shrink(&nd->e.data, ncl(nd->e.data.size), 0);
                    fs_commit_locked(FS_OK);
                }
            }

            nd->refs = 0;
            nd->used = 0;
            nd->dead = 0;
            nd->delete_on_close = 0;
            nd->orphan_tries = 0;
            nd->ext.count = 0;
            f->n = NULL;
            kmutex_unlock(&g_fs);
            return;
        }

        /* Commit deferred metadata (Finding 13) before dropping the handle:
           entry_store (RAM metadata cache) -> dcache_flush -> FAT/Bitmap ->
           barrier flush -> Directory -> blk_flush -> clear VolumeDirty if no
           other open file has deferred metadata. */
        if (g_mounted && g_disk.present && !nd->dead && !V.ro_fault && !V.poisoned_meta_or_data &&
            (nd->dirty ||
             (nd->refs == 1 && (cache_is_dirty() || g_dcache_dirty_cnt || V.unflushed_writes)))) {
            int ok = 1, was_dirty = nd->dirty;

            if (was_dirty) {
                if (entry_store(&nd->e, 0) == FS_OK) {
                    nd->dirty = 0;
                } else {
                    ok = 0;
                    kprintf("exfat: fs_close: entry_store failed (key=%llu)\n", nd->e.key);
                }
            }

            if (!dcache_flush()) {
                ok = 0;
                kprintf("exfat: fs_close: dcache_flush failed (key=%llu)\n", nd->e.key);
            }

            if (ok && !cache_flush()) {
                ok = 0;
                kprintf("exfat: fs_close: cache_flush failed (key=%llu)\n", nd->e.key);
            } else if (ok && !any_dirty_node()) {
                if (!blk_flush_barrier()) {
                    ok = 0;
                    kprintf("exfat: fs_close: blk_flush failed (key=%llu)\n", nd->e.key);
                } else if (V.dirty && !V.dirty_at_mount) {
                    vol_set_dirty(0);
                }
            }

            if (!ok && nd->refs == 1) {
                V.dirty_at_mount = 1;
            }
        }

        if (--nd->refs == 0) {
            if (nd->dirty && !nd->dead && g_mounted && !V.ro_fault && !V.poisoned_meta_or_data) {
                /* Keep as an orphaned dirty node (used=1, refs=0, dirty=1) so
                   flush_dirty_nodes_to_cache() can retry entry_store and
                   fs_open() can reopen it without losing updated metadata. */
                nd->orphan_tries = 0;
                nd->orphan_last_tick = g_ticks;
                V.dirty_at_mount = 1;
            } else {
                nd->used = 0;
                nd->dead = 0;
                nd->dirty = 0;
                nd->delete_on_close = 0;
                nd->orphan_tries = 0;
                nd->ext.count = 0;
            }
        }

        f->n = NULL;
    }

    kmutex_unlock(&g_fs);
}

u64 fs_size(FsFile *f) { return fh_ok(f) ? f->n->e.data.size : 0; }

u64 fs_key(FsFile *f)
{
    if (!fh_ok(f) || !f->n->e.key) {
        return 0;
    }

    return ((u64)g_mount_gen << 48) | (f->n->e.key & 0x0000FFFFFFFFFFFFull);
}

i64 fs_read(FsFile *f, u64 off, void *buf, u64 n)
{
    if (!fs_begin()) {
        return FS_ENODEV;
    }

    if (!fh_ok(f)) {
        return fs_end_ro(FS_EINVAL);
    }

    Entry *e = &f->n->e;
    if (off >= e->data.size) {
        return fs_end_ro(0);
    }

    if (n > e->data.size - off) {
        n = e->data.size - off;
    }

    u64 disk = off < e->valid ? (e->valid - off < n ? e->valid - off : n) : 0;
    if (disk && !stream_io(&e->data, 0, off, disk, buf, 0)) {
        return fs_end_ro(FS_EIO);
    }

    if (!disk_copy_out((u8 *)buf + disk, NULL, n - disk)) {
        return fs_end_ro(FS_EIO); /* beyond ValidDataLength */
    }

    return fs_end_ro((i64)n);
}

/* WriteFile data path with batched metadata (Finding 13):
   1. On first write while volume is clean, sets VolumeDirty = 1 on disk and
      flushes sector 0 (blk_flush). If power is lost during subsequent batched
      writes, VolumeDirty = 1 alerts Windows / chkdsk.
   2. Allocates clusters in the metadata cache (bitmap/FAT) and writes file
      data directly to disk. Directory entry update (entry_store) and ordered
      metadata flush are deferred until fs_sync() or fs_close(). */
i64 fs_write(FsFile *f, u64 off, const void *buf, u64 n)
{
    if (!fs_begin()) {
        return FS_ENODEV;
    }

    if (V.ro_fault || V.poisoned_meta_or_data) {
        return fs_end_ro(FS_EIO);
    }

    if (!fh_ok(f) || !(f->flags & FS_O_WRITE) || off + n < off || (i64)(off + n) < 0) {
        return fs_end_ro(FS_EINVAL);
    }

    if (!n) {
        return fs_end_ro(0);
    }

    if (!vol_set_dirty(1)) {
        return fs_end_ro(FS_EIO);
    }

    Node *nd = f->n;
    Entry *e = &nd->e;
    u64 end = off + n;

    int r = FS_OK;
    if (end > e->data.size && (r = node_resize(nd, end)) != 0) {
        return fs_end_ro(r);
    }

    /* Bytes below ValidDataLength must be real: zero the gap first. */
    if (off > e->valid && !stream_io(&e->data, 1, e->valid, off - e->valid, NULL, 1)) {
        r = FS_EIO;
    } else if (!stream_io(&e->data, 1, off, n, (u8 *)buf, 0)) {
        r = FS_EIO;
    } else if (end > e->valid) {
        e->valid = end;
    }

    now(&e->mtime, &e->mtime10);
    nd->dirty = 1;
    kmutex_unlock(&g_fs);
    return r ? r : (i64)n;
}

int fs_truncate_checked(FsFile *f, u64 size, u64 (*min_size_cb)(u64 fkey))
{
    if (!fs_begin()) {
        return FS_ENODEV;
    }

    if (V.ro_fault || V.poisoned_meta_or_data) {
        return (int)fs_end_ro(FS_EIO);
    }

    if (!fh_ok(f) || !(f->flags & FS_O_WRITE)) {
        return (int)fs_end_ro(FS_EINVAL);
    }

    if (min_size_cb) {
        u64 fk = fs_key(f);
        if (fk && size < min_size_cb(fk)) {
            return (int)fs_end_ro(FS_EBUSY);
        }
    }

    Node *nd = f->n;
    int r;

    if (size < nd->e.data.size) {
        r = node_shrink_ordered(nd, size);
    } else {
        if (!vol_set_dirty(1)) {
            return (int)fs_end(FS_EIO);
        }

        r = node_resize(nd, size);
        if (!r) {
            r = entry_store(&nd->e, 1);
            if (!r) {
                nd->dirty = 0;
            }
        }
    }

    return (int)fs_end(r);
}

int fs_truncate(FsFile *f, u64 size) { return fs_truncate_checked(f, size, NULL); }

static void fill_stat(const Entry *e, const u8 *set, FsStat *st)
{
    u32 n = set ? set[35] : 0;
    st->size = (e->attr & FS_ATTR_DIR) ? 0 : e->data.size;
    st->attr = e->attr;
    st->mtime = e->key ? filetime(e->mtime, e->mtime10) : 0;
    for (u32 i = 0; i < n; i++) {
        st->name[i] = fs_u16_to_char(set_char(set, i));
    }
    st->name[n] = 0;
}

int fs_stat(const char *path, FsStat *st)
{
    u8 set[MAX_SET * 32];
    u32 count;
    Entry e;

    if (!fs_begin()) {
        return FS_ENODEV;
    }

    flush_dirty_nodes_to_cache(0);

    int r = walk(path, &e, NULL, NULL, 0);
    if (!r && e.key && load_set(&e.dir, e.index, set, &count) != 1) {
        r = FS_EIO;
    }

    if (!r) {
        fill_stat(&e, e.key ? set : NULL, st);
    }

    return (int)fs_end_ro(r);
}

int fs_readdir(const char *dir, u64 *cookie, FsStat *st)
{
    u8 set[MAX_SET * 32];
    Entry d, e;

    if (!fs_begin()) {
        return FS_ENODEV;
    }

    flush_dirty_nodes_to_cache(0);

    int r = walk(dir, &d, NULL, NULL, 0);
    if (!r && !(d.attr & FS_ATTR_DIR)) {
        r = FS_ENOTDIR;
    }

    if (r) {
        return (int)fs_end_ro(r);
    }

    u32 idx = *cookie > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)*cookie;

    r = dir_next(&d.data, &idx, set, &e);
    if (r == 1) {
        fill_stat(&e, set, st);
        *cookie = idx;
    }

    return (int)fs_end_ro(r);
}

int fs_mkdir(const char *path)
{
    u8 set[MAX_SET * 32];
    Entry dir, e;
    u16 name[FS_NAME_MAX];
    u32 n, idx;

    if (!fs_begin()) {
        return FS_ENODEV;
    }

    if (V.ro_fault || V.poisoned_meta_or_data) {
        return (int)fs_end_ro(FS_EIO);
    }

    int r = walk(path, &dir, name, &n, 0);
    if (r) {
        return (int)fs_end_ro(r);
    }

    Stream d = dir.data, s = {0};

    r = dir_find(&d, name, n, &e);
    if (r != FS_ENOENT) {
        return (int)fs_end_ro(r ? r : FS_EEXIST);
    }

    if (!vol_set_dirty(1)) {
        return (int)fs_end(FS_EIO);
    }

    u32 count = (n + 14) / 15 + 2;
    if ((r = dir_alloc(&dir, count, &idx)) != 0 || (r = stream_grow(&s, 0, 1)) != 0) {
        return (int)fs_end(r);
    }

    dent_inval_dir(s.first);
    dfree_inval_dir(s.first);
    s.size = clsize();

    /* Zero the new directory cluster before publishing its directory entry. */
    if (!stream_io(&s, 1, 0, clsize(), NULL, 1)) {
        return (int)fs_end(FS_EIO);
    }

    make_set(set, name, n, FS_ATTR_DIR, &s, s.size);

    r = store_set(&dir.data, idx, set, count);
    if (!r) {
        dfree_set(dir.data.first, idx + count);
        dent_put(dir.data.first, name_hash(name, n), n, idx);
    }

    return (int)fs_end(r);
}

/* Remove a file or empty directory safely across power loss:
   1. Set VolumeDirty = 1 on disk.
   2. Mark directory entry deleted (set_delete) and flush Directory pages +
      blk_flush(). On-disk state if power is lost here: entry is gone, its
      clusters are still marked used (harmless leak, no cross-linking).
   3. Free its clusters (stream_shrink) and flush FAT/Bitmap pages + blk_flush(). */
int fs_remove(const char *path)
{
    Entry e;

    if (!fs_begin()) {
        return FS_ENODEV;
    }

    if (V.ro_fault || V.poisoned_meta_or_data) {
        return (int)fs_end_ro(FS_EIO);
    }

    int r = walk(path, &e, NULL, NULL, 0);
    if (!r && !e.key) {
        r = FS_EINVAL; /* the root */
    }

    if (!r && node_find(e.key)) {
        r = FS_EBUSY;
    }

    if (!r && (e.attr & FS_ATTR_DIR)) {
        r = dir_empty(&e.data);
    }

    if (r) {
        return (int)fs_end_ro(r);
    }

    if (!vol_set_dirty(1)) {
        return (int)fs_end(FS_EIO);
    }

    if (!dcache_flush() || !cache_flush_kind(1) || !blk_flush_barrier()) {
        return (int)fs_end(FS_EIO);
    }

    u32 rm_dir_first = (e.attr & FS_ATTR_DIR) ? e.data.first : 0;

    r = set_delete(&e);
    if (!r && rm_dir_first) {
        dent_inval_dir(rm_dir_first);
        dfree_inval_dir(rm_dir_first);
    }

    if (!r && (!cache_flush_kind(0) || !blk_flush_barrier())) {
        r = FS_EIO;
    }

    if (!r) {
        r = stream_shrink(&e.data, ncl(e.data.size), 0);
    }

    return (int)fs_end(r);
}

/* Rename a file or directory safely across power loss:
   - Cross-directory (or grown set): write new entry set + flush FAT/Bitmap
     then Directory + blk_flush() BEFORE deleting old entry set. Power loss
     between the two leaves the file reachable under both names (never lost;
     detectable via VolumeDirty = 1). */
int fs_rename(const char *from, const char *to)
{
    u8 set[MAX_SET * 32], old[MAX_SET * 32];
    Entry src, dir, other;
    u16 name[FS_NAME_MAX];
    u32 n, count, idx;

    if (!fs_begin()) {
        return FS_ENODEV;
    }

    if (V.ro_fault || V.poisoned_meta_or_data) {
        return (int)fs_end_ro(FS_EIO);
    }

    int r = walk(from, &src, NULL, NULL, 0);
    if (!r && !src.key) {
        r = FS_EINVAL;
    }

    if (!r && node_find(src.key)) {
        r = FS_EBUSY;
    }

    if (!r) {
        r = walk(to, &dir, name, &n, (src.attr & FS_ATTR_DIR) ? src.key : 0);
    }

    if (r) {
        return (int)fs_end_ro(r);
    }

    Stream d = dir.data;

    r = dir_find(&d, name, n, &other);
    if (r == FS_OK && other.key != src.key) {
        r = FS_EEXIST; /* the same entry: a change of case */
    }

    if (r && r != FS_ENOENT) {
        return (int)fs_end_ro(r);
    }

    if (load_set(&src.dir, src.index, old, &count) != 1) {
        return (int)fs_end_ro(FS_EIO);
    }

    if (!vol_set_dirty(1)) {
        return (int)fs_end(FS_EIO);
    }

    u32 nc = make_set(set, name, n, src.attr, &src.data, src.valid);
    memcpy(set + 4, old + 4, 28);          /* attributes and times */
    memcpy(set + 32 + 1, old + 32 + 1, 2); /* stream flags */

    if (dir.data.first == src.dir.first && nc <= count) {
        /* Same directory and it fits: rewrite in place, drop the rest. */
        dent_inval_entry(src.dir.first, src.index);

        if ((r = store_set(&src.dir, src.index, set, nc)) == 0) {
            dent_put(src.dir.first, name_hash(name, n), n, src.index);
            src.index += nc;
            src.count = count - nc;
            r = set_delete(&src);
        }

        return (int)fs_end(r);
    }

    if ((r = dir_alloc(&dir, nc, &idx)) == 0 && (r = store_set(&dir.data, idx, set, nc)) == 0) {
        dfree_set(dir.data.first, idx + nc);
        dent_put(dir.data.first, name_hash(name, n), n, idx);

        if (!cache_flush() || !blk_flush_barrier()) {
            r = FS_EIO;
        } else {
            r = set_delete(&src);
        }
    }

    return (int)fs_end(r);
}

int fs_sync(void)
{
    if (!fs_begin()) {
        return FS_ENODEV;
    }

    int ok = !V.ro_fault && !V.poisoned_meta_or_data && dcache_flush() &&
             flush_dirty_nodes_to_cache(1) && cache_flush() && blk_flush_barrier() && !V.ro_fault &&
             !V.poisoned_meta_or_data;
    if (ok && V.dirty && !V.dirty_at_mount) {
        ok = vol_set_dirty(0);
    }

    kmutex_unlock(&g_fs);
    return ok ? FS_OK : FS_EIO;
}

/* fs_sync for a caller that will not come back (the hot kernel reload, kexec.c): the lock
   of the volume stays taken. A program that is still running waits in its next file call
   and cannot change C: after this flush, so the volume on the disk is the closed one. */
int fs_sync_freeze_timeout(u32 timeout_ms)
{
    if (!kmutex_lock_timeout(&g_fs, timeout_ms)) {
        return FS_EBUSY;
    }

    if (!g_mounted || !g_disk.present) {
        kmutex_unlock(&g_fs);
        return FS_ENODEV;
    }

    int ok = !V.ro_fault && !V.poisoned_meta_or_data && dcache_flush() &&
             flush_dirty_nodes_to_cache(1) && cache_flush() && blk_flush() && !V.ro_fault &&
             !V.poisoned_meta_or_data;
    if (ok && V.dirty && !V.dirty_at_mount) {
        ok = vol_set_dirty(0);
    }

    return ok ? FS_OK : FS_EIO;
}

int fs_sync_freeze(void)
{
    if (!fs_begin()) {
        return FS_ENODEV;
    }

    int ok = !V.ro_fault && !V.poisoned_meta_or_data && dcache_flush() &&
             flush_dirty_nodes_to_cache(1) && cache_flush() && blk_flush() && !V.ro_fault &&
             !V.poisoned_meta_or_data;
    if (ok && V.dirty && !V.dirty_at_mount) {
        ok = vol_set_dirty(0);
    }

    return ok ? FS_OK : FS_EIO;
}
