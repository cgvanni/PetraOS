/* ntfs.c -- strictly READ-ONLY NTFS driver for PetraOS (mounted as W:).
 *
 * SAFETY INVARIANT: This driver has NO write code path whatsoever. It ONLY
 * calls disk_read_dev() and NEVER modifies a single byte on the underlying
 * NVMe/SATA/USB storage device. Designed so Windows NTFS SSDs can be mounted
 * safely at full NVMe speed for reading large GGUF models and Windows apps.
 *
 * Supports:
 *   - GPT and MBR partition discovery (selects the largest valid NTFS volume).
 *   - MFT record reading with USA (Update Sequence Array) fixup verification
 *     and fragmented $MFT data-run support.
 *   - Variable-length signed data-run decoding (resident & non-resident $DATA,
 *     sparse runs, ValidDataLength/init_size zero-tail, >4 GB 64-bit files).
 *   - $ATTRIBUTE_LIST (0x20) (both resident & non-resident) for large or
 *     heavily fragmented files and directories.
 *   - Directory lookup & enumeration via $INDEX_ROOT (0x90) + $INDEX_ALLOCATION
 *     (0xA0) + $BITMAP (0xB0) with USA fixups and case-insensitive UTF-16 matching.
 */
#include "fs_util.h"
#include "ntfs_wof.h"

#define NTFS_MAX_OPEN      1024
#define NTFS_MFT_MAX_RUNS  2048  /* fragmented $MFT runs */
#define NTFS_FILE_MAX_RUNS 16384 /* per open file (temp 384 KB, shrunk on open) */
#define NTFS_MAX_REC_SZ    4096
#define NTFS_MAX_INDX_SZ   16384
#define NTFS_IO_BYTES      (64 * 1024) /* s_io_buf: staged blocks for partial-block reads */
#define NTFS_MFT_CACHE_N   256
#define NTFS_INDX_CACHE_N  128
#define NTFS_DIR_MAX_RUNS  512

#define AT_STD_INFO      0x10u
#define AT_ATTR_LIST     0x20u
#define AT_FILE_NAME     0x30u
#define AT_VOLUME_NAME   0x60u
#define AT_DATA          0x80u
#define AT_INDEX_ROOT    0x90u
#define AT_INDEX_ALLOC   0xA0u
#define AT_BITMAP        0xB0u
#define AT_REPARSE_POINT 0xC0u
#define AT_END           0xFFFFFFFFu

#define G16(p) (*(const u16 *)(p))
#define G32(p) (*(const u32 *)(p))
#define G64(p) (*(const u64 *)(p))

typedef struct NtfsRun {
    u64 vcn; /* starting virtual cluster number */
    i64 lcn; /* logical cluster number, -1 = sparse */
    u64 len; /* length in clusters */
} NtfsRun;

typedef struct NtfsRunList {
    NtfsRun *runs;
    u32 count;
    u32 cap;
} NtfsRunList;

struct NtfsFile {
    int used;
    u32 gen; /* mount generation when opened */
    u64 mft_rec;
    u64 data_size;
    u64 init_size;
    int resident;
    u8 *res_buf;   /* 1 page if resident */
    NtfsRun *runs; /* inline_runs (run_pages==0) or pages_alloc(run_pages) */
    NtfsRun inline_runs[4];
    u32 nruns;
    u32 run_pages;
    int wof; /* 1 = WOF-compressed (WofCompressedData ADS) */
    u32 wof_alg;
    u32 wof_chunk_sz;
    u64 wof_comp_sz;
    u64 wof_comp_isz;
    u32 wof_cached_chunk; /* ~0u = none */
    u8 *wof_cache;        /* pages_alloc(wof_cache_pages) */
    u32 wof_cache_pages;
};

typedef struct MftCacheSlot {
    u64 rec_no;
    u64 lru;
    u8 valid;
} MftCacheSlot;

typedef struct IndxCacheSlot {
    u64 dir_rec;
    u64 blk_idx;
    u64 lru;
    u8 valid;
} IndxCacheSlot;

typedef struct NtfsDirCache {
    int valid;
    u64 dir_rec;
    char path[260];
    int has_root;
    u32 root_sz;
    u32 collation;
    u8 root_buf[NTFS_MAX_REC_SZ];
    int has_alloc;
    u64 alloc_sz;
    u64 alloc_isz;
    NtfsRun alloc_runs[NTFS_DIR_MAX_RUNS];
    u32 alloc_nruns;
    int has_bmp;
    u64 bmp_sz;
} NtfsDirCache;

static struct {
    int mounted;
    int disk_idx;
    u32 disk_bs;       /* underlying disk block size */
    u64 part_off;      /* partition byte offset on disk */
    u64 part_bytes;    /* partition total bytes */
    u32 bps;           /* NTFS bytes per sector */
    u32 spc;           /* sectors per cluster */
    u32 clus_size;     /* bytes per cluster */
    u32 mft_rec_size;  /* usually 1024 */
    u32 indx_rec_size; /* usually 4096 */
    u64 mft_lcn;       /* starting LCN of $MFT */
    u64 total_bytes;
    char label[64];
    NtfsRun mft_runs[NTFS_MFT_MAX_RUNS];
    u32 mft_nruns;
} NV;

static KMutex g_ntfs;
static u8 *s_io_buf; /* NTFS_IO_BYTES: staged sectors for partial-sector reads */
static int s_io_disk =
    -1; /* s_io_buf holds blocks [s_io_lba, +s_io_n) of this disk; -1 = nothing */
static u64 s_io_lba, s_io_n;
static u8 *s_mft_buf;        /* 4 KB temp MFT record */
static u8 *s_mft_ext;        /* 4 KB temp extension MFT record */
static u8 *s_indx_buf;       /* 16 KB temp INDX block */
static u8 *s_alist_buf;      /* 64 KB temp $ATTRIBUTE_LIST */
static u8 *s_bmp_buf;        /* 64 KB temp $BITMAP */
static u8 *s_wof_comp_buf;   /* 32 KB temp WOF compressed chunk buffer */
static NtfsRun *s_open_runs; /* NTFS_FILE_MAX_RUNS scratch for ntfs_open (held under g_ntfs) */
static u8 *s_mft_cache_data; /* NTFS_MFT_CACHE_N * 4 KB */
static MftCacheSlot s_mft_cache[NTFS_MFT_CACHE_N];
static u64 s_mft_lru;
static u8 *s_indx_cache_data; /* NTFS_INDX_CACHE_N * NV.indx_rec_size */
static u32 s_indx_cache_pages;
static IndxCacheSlot s_indx_cache[NTFS_INDX_CACHE_N];
static u64 s_indx_lru;
static NtfsDirCache s_dir_cache;
static NtfsFile s_files[NTFS_MAX_OPEN];
static u32 s_ntfs_gen;

/* ------------------------------------------- Low-Level Read-Only Disk I/O */

/* Read `len` bytes at `vol_off` inside the partition [part_off, +part_bytes).
   STRICTLY READ-ONLY. Whole blocks go from the disk straight into dst, one
   request for all of them (the driver splits it into commands). A partial
   block at either end comes from s_io_buf: a request that fits in it is
   read whole into it with the blocks after it (later small reads nearby are
   served from there), otherwise only the one partial block is read. */
static int ntfs_dev_read(int disk_idx, u32 disk_bs, u64 part_off, u64 part_bytes, u64 vol_off,
                         u64 len, void *dst)
{
    if (!len) {
        return 1;
    }

    if (vol_off > part_bytes || len > part_bytes - vol_off) {
        return 0;
    }

    u64 abs_off = part_off + vol_off, part_end = (part_off + part_bytes) / disk_bs;
    u8 *out = (u8 *)dst;
    while (len > 0) {
        u64 lba = abs_off / disk_bs;

        u32 lead = (u32)(abs_off % disk_bs);
        if (lead == 0 && len >= disk_bs) {
            u64 nblk = len / disk_bs, bytes = nblk * disk_bs;
            if (!disk_read_dev(disk_idx, lba, nblk, out)) {
                return 0;
            }

            out += bytes;
            abs_off += bytes;
            len -= bytes;
            continue;
        }

        if (s_io_disk != disk_idx || lba < s_io_lba || lba >= s_io_lba + s_io_n) {
            u64 n = 1, max = NTFS_IO_BYTES / disk_bs;

            if ((u64)lead + len <= NTFS_IO_BYTES) {
                n = part_end - lba < max ? part_end - lba : max;
            }

            s_io_disk = -1;

            if (!n || !disk_read_dev(disk_idx, lba, n, s_io_buf)) {
                return 0;
            }

            s_io_disk = disk_idx;
            s_io_lba = lba;
            s_io_n = n;
        }

        u64 in = (lba - s_io_lba) * disk_bs + lead, take = s_io_n * disk_bs - in;

        if (take > len) {
            take = len;
        }

        if (!disk_copy_out(out, s_io_buf + in, take)) {
            return 0;
        }

        out += take;
        abs_off += take;
        len -= take;
    }
    return 1;
}

static int vol_read(u64 vol_off, u64 len, void *dst)
{
    return ntfs_dev_read(NV.disk_idx, NV.disk_bs, NV.part_off, NV.part_bytes, vol_off, len, dst);
}

/* Apply NTFS Update Sequence Array (USA) fixups to a FILE or INDX record. */
static int ntfs_apply_usa(u8 *rec, u32 rec_size, u32 expected_magic)
{
    if (rec_size < 512 || G32(rec) != expected_magic) {
        return 0;
    }

    u16 usa_off = G16(rec + 4);
    u16 usa_cnt = G16(rec + 6);

    u32 nsec = rec_size / 512;
    if (usa_cnt < 2 || (u32)(usa_cnt - 1) > nsec) {
        return 0;
    }

    if ((u32)usa_off + (u32)usa_cnt * 2u > rec_size) {
        return 0;
    }

    const u16 *usa = (const u16 *)(rec + usa_off);
    u16 seq = usa[0];
    for (u32 i = 0; i < (u32)(usa_cnt - 1); i++) {
        u16 *tail = (u16 *)(rec + (i + 1) * 512 - 2);
        if (*tail != seq) {
            return 0;
        }

        *tail = usa[i + 1];
    }
    return 1;
}

/* Decode NTFS variable-length data runs into `rl`, starting at `start_vcn`. */
static int ntfs_decode_runs(const u8 *p, u32 max_len, u64 start_vcn, NtfsRunList *rl)
{
    u32 pos = 0;
    u64 vcn = start_vcn;
    i64 cur_lcn = 0;
    while (pos < max_len) {
        u8 hdr = p[pos++];
        if (hdr == 0) {
            break;
        }

        u32 len_sz = hdr & 0x0Fu;

        u32 off_sz = hdr >> 4;
        if (len_sz == 0 || len_sz > 8 || off_sz > 8 || pos + len_sz + off_sz > max_len) {
            return 0;
        }

        u64 rlen = 0;
        for (u32 i = 0; i < len_sz; i++) {
            rlen |= (u64)p[pos++] << (i * 8);
        }
        i64 lcn = -1;

        if (off_sz > 0) {
            u64 raw = 0;
            for (u32 i = 0; i < off_sz; i++) {
                raw |= (u64)p[pos++] << (i * 8);
            }

            /* Sign-extend off_sz-byte signed delta */
            if (off_sz < 8 && (raw & (1ull << (off_sz * 8 - 1)))) {
                raw |= (~0ull) << (off_sz * 8);
            }

            cur_lcn += (i64)raw;

            if (cur_lcn < 0) {
                return 0;
            }

            lcn = cur_lcn;
        }

        if (rlen == 0) {
            continue;
        }

        /* Every run lies inside the volume, so byte offsets computed from
           it (cluster * clus_size) cannot overflow. */
        u64 max_cl = NV.total_bytes / NV.clus_size;
        if (rlen > max_cl || rlen > (~0ull - vcn)) {
            return 0;
        }

        if (lcn >= 0 && ((u64)lcn > max_cl || rlen > max_cl - (u64)lcn)) {
            return 0;
        }

        if (rl->count < rl->cap) {
            rl->runs[rl->count].vcn = vcn;
            rl->runs[rl->count].lcn = lcn;
            rl->runs[rl->count].len = rlen;
            rl->count++;
        } else {
            kprintf("ntfs: an attribute has more than %u data runs: not supported\n", rl->cap);
            return 0; /* run table full */
        }

        vcn += rlen;
    }
    return 1;
}

/* Read `n` bytes at `off` from a decoded run list (respecting sparse runs & init_size). */
static int ntfs_runs_read(const NtfsRun *runs, u32 nruns, u64 data_size, u64 init_size, u64 off,
                          void *dst, u64 n)
{
    if (off >= data_size || !n) {
        return 1;
    }

    if (n > data_size - off) {
        n = data_size - off;
    }

    if (init_size > data_size) {
        init_size = data_size;
    }

    u8 *out = (u8 *)dst;
    u32 cs = NV.clus_size;
    u32 ridx = 0;
    while (n > 0) {
        if (off >= init_size) {
            return disk_copy_out(out, NULL, n);
        }

        u64 vcn = off / cs;
        u32 cl_off = (u32)(off % cs);

        /* Advance ridx (linear scan with hint; binary search if needed) */
        if (ridx >= nruns || vcn < runs[ridx].vcn || vcn >= runs[ridx].vcn + runs[ridx].len) {
            u32 lo = 0, hi = nruns;
            while (lo < hi) {
                u32 mid = lo + (hi - lo) / 2;
                if (runs[mid].vcn + runs[mid].len <= vcn) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            ridx = lo;
        }

        if (ridx >= nruns || vcn < runs[ridx].vcn || vcn >= runs[ridx].vcn + runs[ridx].len) {
            /* Unmapped hole -> read as zero */
            u64 take = cs - cl_off;
            if (take > n) {
                take = n;
            }

            if (!disk_copy_out(out, NULL, take)) {
                return 0;
            }

            out += take;
            off += take;
            n -= take;
            continue;
        }

        const NtfsRun *r = &runs[ridx];
        u64 rem_in_run = (r->vcn + r->len - vcn) * (u64)cs - cl_off;

        u64 take = n < rem_in_run ? n : rem_in_run;
        if (off + take > init_size) {
            take = init_size - off;
        }

        if (r->lcn < 0) {
            if (!disk_copy_out(out, NULL, take)) {
                return 0;
            }
        } else {
            u64 vol_off = ((u64)r->lcn + (vcn - r->vcn)) * (u64)cs + cl_off;
            if (!vol_read(vol_off, take, out)) {
                return 0;
            }
        }

        out += take;
        off += take;
        n -= take;
    }
    return 1;
}

/* ------------------------------------------- MFT Record Access & Attributes */

static int ntfs_read_mft_raw(u64 rec_no, u8 *dst)
{
    u64 mft_off = rec_no * (u64)NV.mft_rec_size;

    if (NV.mft_nruns > 0) {
        if (!ntfs_runs_read(NV.mft_runs, NV.mft_nruns, ~0ull, ~0ull, mft_off, dst,
                            NV.mft_rec_size)) {
            return 0;
        }
    } else {
        /* Bootstrap before $MFT runs are parsed (record 0 is at mft_lcn). */
        if (!vol_read(NV.mft_lcn * (u64)NV.clus_size + mft_off, NV.mft_rec_size, dst)) {
            return 0;
        }
    }

    return ntfs_apply_usa(dst, NV.mft_rec_size, 0x454C4946u /* "FILE" */);
}

static int ntfs_read_mft(u64 rec_no, u8 *dst)
{
    for (u32 i = 0; i < NTFS_MFT_CACHE_N; i++) {
        if (s_mft_cache[i].valid && s_mft_cache[i].rec_no == rec_no) {
            s_mft_cache[i].lru = ++s_mft_lru;
            memcpy(dst, s_mft_cache_data + (usize)i * NTFS_MAX_REC_SZ, NV.mft_rec_size);
            return 1;
        }
    }

    if (!ntfs_read_mft_raw(rec_no, dst)) {
        return 0;
    }

    u32 vic = 0;
    for (u32 i = 0; i < NTFS_MFT_CACHE_N; i++) {
        if (!s_mft_cache[i].valid) {
            vic = i;
            break;
        }

        if (s_mft_cache[i].lru < s_mft_cache[vic].lru) {
            vic = i;
        }
    }
    s_mft_cache[vic].valid = 1;
    s_mft_cache[vic].rec_no = rec_no;
    s_mft_cache[vic].lru = ++s_mft_lru;
    memcpy(s_mft_cache_data + (usize)vic * NTFS_MAX_REC_SZ, dst, NV.mft_rec_size);
    return 1;
}

static int attr_name_eq(const u8 *attr, const char *ascii_name)
{
    u8 nlen = attr[9];

    u32 want = ascii_name ? (u32)kstrlen(ascii_name) : 0u;
    if (nlen != want) {
        return 0;
    }

    if (!want) {
        return 1;
    }

    u16 noff = G16(attr + 10);
    if ((u32)noff + want * 2u > G32(attr + 4)) {
        return 0;
    }

    const u16 *w = (const u16 *)(attr + noff);
    for (u32 i = 0; i < want; i++) {
        if (w[i] != (u8)ascii_name[i]) {
            return 0;
        }
    }
    return 1;
}

/* Find first attribute matching (type, optional ascii_name) inside a single MFT record. */
static const u8 *mft_find_attr(const u8 *rec, u32 type, const char *name, u32 start_off)
{
    u32 off = start_off ? start_off : G16(rec + 20);

    u32 lim = G32(rec + 24);
    if (lim > NV.mft_rec_size) {
        lim = NV.mft_rec_size;
    }

    while (off + 16 <= lim) {
        u32 at = G32(rec + off);
        if (at == AT_END || at == 0) {
            break;
        }

        u32 alen = G32(rec + off + 4);
        if (alen < 16 || alen > lim - off) {
            break;
        }

        if (at == type && attr_name_eq(rec + off, name)) {
            return rec + off;
        }

        off += alen;
    }
    return NULL;
}

/* Load a resident OR non-resident attribute's full raw data into `buf[cap]`. Returns byte len or
 * -1. */
static i64 attr_read_simple(const u8 *attr, u8 *buf, u32 cap)
{
    u32 alen = G32(attr + 4);

    if (attr[8] == 0) {
        if (alen < 24) {
            return -1;
        }

        u32 vlen = G32(attr + 16);

        u16 voff = G16(attr + 20);
        if ((u64)voff + vlen > alen || vlen > cap) {
            return -1;
        }

        memcpy(buf, attr + voff, vlen);
        return (i64)vlen;
    }

    if (alen < 64) {
        return -1;
    }

    u16 roff = G16(attr + 32);
    u64 dsz = G64(attr + 48);
    u64 isz = G64(attr + 56);

    if (roff >= alen || dsz > cap) {
        return -1;
    }

    NtfsRun tmp_runs[128];

    NtfsRunList rl = {tmp_runs, 0, 128};
    if (!ntfs_decode_runs(attr + roff, alen - roff, G64(attr + 16), &rl)) {
        return -1;
    }

    if (!ntfs_runs_read(rl.runs, rl.count, dsz, isz, 0, buf, dsz)) {
        return -1;
    }

    return (i64)dsz;
}

/* Collect a stream's complete metadata & data runs (handling $ATTRIBUTE_LIST 0x20!).
   If resident: copies data into `res_out[res_cap]`, sets `*is_res = 1`, `*data_sz = len`.
   If non-resident: decodes ALL runs (across base + extension MFT records) into `rl`.
   Returns 1 if found, 0 if not found, -1 on error (e.g. compressed/encrypted/too fragmented). */
static int ntfs_load_stream(const u8 *base_rec, u64 base_rec_no, u32 type, const char *name,
                            int *is_res, u64 *data_sz, u64 *init_sz, u8 *res_out, u32 res_cap,
                            NtfsRunList *rl)
{
    *is_res = 0;
    *data_sz = 0;
    *init_sz = 0;

    if (rl) {
        rl->count = 0;
    }

    /* Fast path: attribute lives directly in base_rec and there is no $ATTRIBUTE_LIST. */
    const u8 *alist = mft_find_attr(base_rec, AT_ATTR_LIST, NULL, 0);
    if (!alist) {
        const u8 *a = mft_find_attr(base_rec, type, name, 0);
        if (!a) {
            return 0;
        }

        u32 alen = G32(a + 4);

        u16 aflags = G16(a + 12);
        if (aflags & 0x4001u) {
            return -1; /* compressed or encrypted not supported */
        }

        if (a[8] == 0) {
            if (alen < 24) {
                return -1;
            }

            u32 vlen = G32(a + 16);

            u16 voff = G16(a + 20);
            if ((u64)voff + vlen > alen) {
                return -1;
            }

            *is_res = 1;
            *data_sz = vlen;
            *init_sz = vlen;

            if (res_out) {
                if (vlen > res_cap) {
                    return -1;
                }

                memcpy(res_out, a + voff, vlen);
            }

            return 1;
        }

        if (alen < 64) {
            return -1;
        }

        u16 roff = G16(a + 32);
        if (roff >= alen) {
            return -1;
        }

        *data_sz = G64(a + 48);
        *init_sz = G64(a + 56);

        if (rl && !ntfs_decode_runs(a + roff, alen - roff, G64(a + 16), rl)) {
            return -1;
        }

        return 1;
    }

    /* Full path: walk $ATTRIBUTE_LIST (entries are ordered by (type, name, lowest_vcn)!). */
    i64 al_len = attr_read_simple(alist, s_alist_buf, 65536);
    if (al_len < 0) {
        return -1;
    }

    int found = 0;
    u32 want_nlen = name ? (u32)kstrlen(name) : 0u;
    u32 pos = 0;
    while (pos + 26 <= (u32)al_len) {
        const u8 *e = s_alist_buf + pos;
        u32 etype = G32(e + 0);

        u16 erlen = G16(e + 4);
        if (erlen < 26 || erlen > (u32)al_len - pos) {
            break;
        }

        pos += erlen;

        if (etype != type) {
            continue;
        }

        u8 enlen = e[6], enoff = e[7];
        if (enlen != want_nlen) {
            continue;
        }

        if (want_nlen > 0) {
            if ((u32)enoff + want_nlen * 2u > erlen) {
                continue;
            }

            const u16 *w = (const u16 *)(e + enoff);
            int eq = 1;
            for (u32 i = 0; i < want_nlen; i++) {
                if (w[i] != (u8)name[i]) {
                    eq = 0;
                    break;
                }
            }

            if (!eq) {
                continue;
            }
        }

        u64 ext_no = G64(e + 16) & 0x0000FFFFFFFFFFFFull;
        u64 want_vcn = G64(e + 8);
        const u8 *rec = base_rec;

        if (ext_no != base_rec_no) {
            if (!ntfs_read_mft(ext_no, s_mft_ext)) {
                return -1;
            }

            rec = s_mft_ext;
        }

        /* Find matching attribute with matching lowest_vcn in rec */
        u32 off = G16(rec + 20);

        u32 lim = G32(rec + 24);
        if (lim > NV.mft_rec_size) {
            lim = NV.mft_rec_size;
        }

        while (off + 16 <= lim) {
            const u8 *a = rec + off;

            u32 at = G32(a);
            if (at == AT_END || at == 0) {
                break;
            }

            u32 alen = G32(a + 4);
            if (alen < 16 || alen > lim - off) {
                break;
            }

            off += alen;

            if (at != type || !attr_name_eq(a, name)) {
                continue;
            }

            if (a[8] == 0) {
                if (alen < 24) {
                    return -1;
                }

                u32 vlen = G32(a + 16);

                u16 voff = G16(a + 20);
                if ((u64)voff + vlen > alen) {
                    return -1;
                }

                *is_res = 1;
                *data_sz = vlen;
                *init_sz = vlen;

                if (res_out) {
                    if (vlen > res_cap) {
                        return -1;
                    }

                    memcpy(res_out, a + voff, vlen);
                }

                return 1;
            }

            if (alen < (want_vcn == 0 ? 64u : 40u)) {
                return -1;
            }

            if (G64(a + 16) != want_vcn) {
                continue;
            }

            if (G16(a + 12) & 0x4001u) {
                return -1;
            }

            u16 roff = G16(a + 32);
            if (roff >= alen) {
                return -1;
            }

            if (want_vcn == 0) {
                *data_sz = G64(a + 48);
                *init_sz = G64(a + 56);
            }

            if (rl && !ntfs_decode_runs(a + roff, alen - roff, want_vcn, rl)) {
                return -1;
            }

            found = 1;
            break;
        }
    }
    return found;
}

/* ------------------------------------------- Directory Lookup & Enumeration */

/* Case-insensitive lexicographical comparison of Latin-1 `s[0..slen-1]`
   against UTF-16 `w[0..wlen-1]` (NTFS COLLATION_FILENAME).
   Returns < 0 if want < key, 0 if equal, > 0 if want > key. */
static int ntfs_cmp_name_ci(const char *s, u32 slen, const u16 *w, u32 wlen)
{
    u32 n = slen < wlen ? slen : wlen;
    for (u32 i = 0; i < n; i++) {
        u16 a = fs_upcase_u16((u8)s[i]);

        u16 b = fs_upcase_u16(w[i]);
        if (a != b) {
            return a < b ? -1 : 1;
        }
    }

    if (slen != wlen) {
        return slen < wlen ? -1 : 1;
    }

    return 0;
}

/* Read and USA-fixup INDX block `blk_idx` of `dc->dir_rec`, using the LRU
   INDX cache. Returns a pointer to the cached block (valid until next
   ntfs_read_indx call), or NULL on I/O or USA error. */
static const u8 *ntfs_read_indx(const NtfsDirCache *dc, u64 blk_idx, int *io_err)
{
    *io_err = 0;
    u32 bsz = NV.indx_rec_size;

    if (s_indx_cache_data) {
        for (u32 i = 0; i < NTFS_INDX_CACHE_N; i++) {
            if (s_indx_cache[i].valid && s_indx_cache[i].dir_rec == dc->dir_rec &&
                s_indx_cache[i].blk_idx == blk_idx) {
                s_indx_cache[i].lru = ++s_indx_lru;
                return s_indx_cache_data + (usize)i * bsz;
            }
        }
    }

    if (!ntfs_runs_read(dc->alloc_runs, dc->alloc_nruns, dc->alloc_sz, dc->alloc_isz,
                        blk_idx * (u64)bsz, s_indx_buf, bsz)) {
        *io_err = 1;
        return NULL;
    }

    if (!ntfs_apply_usa(s_indx_buf, bsz, 0x58444E49u /* "INDX" */)) {
        return NULL;
    }

    if (!s_indx_cache_data) {
        return s_indx_buf;
    }

    u32 vic = 0;
    for (u32 i = 0; i < NTFS_INDX_CACHE_N; i++) {
        if (!s_indx_cache[i].valid) {
            vic = i;
            break;
        }

        if (s_indx_cache[i].lru < s_indx_cache[vic].lru) {
            vic = i;
        }
    }
    u8 *dst = s_indx_cache_data + (usize)vic * bsz;
    memcpy(dst, s_indx_buf, bsz);
    s_indx_cache[vic].valid = 1;
    s_indx_cache[vic].dir_rec = dc->dir_rec;
    s_indx_cache[vic].blk_idx = blk_idx;
    s_indx_cache[vic].lru = ++s_indx_lru;
    return dst;
}

/* Load a directory's $INDEX_ROOT, $INDEX_ALLOCATION runs and $BITMAP into
   s_dir_cache (no-op if already loaded for `dir_rec`). */
static int ntfs_dir_load(u64 dir_rec)
{
    if (s_dir_cache.valid && s_dir_cache.dir_rec == dir_rec) {
        return FS_OK;
    }

    if (!ntfs_read_mft(dir_rec, s_mft_buf)) {
        return FS_EIO;
    }

    if (!(G16(s_mft_buf + 22) & 2u)) {
        return FS_ENOTDIR;
    }

    s_dir_cache.valid = 0;
    s_dir_cache.path[0] = 0;
    s_dir_cache.dir_rec = dir_rec;
    s_dir_cache.has_root = 0;
    s_dir_cache.root_sz = 0;
    s_dir_cache.collation = 0;
    s_dir_cache.has_alloc = 0;
    s_dir_cache.alloc_sz = 0;
    s_dir_cache.alloc_isz = 0;
    s_dir_cache.alloc_nruns = 0;
    s_dir_cache.has_bmp = 0;
    s_dir_cache.bmp_sz = 0;

    int is_res = 0;
    u64 rsz = 0, isz = 0;

    int r = ntfs_load_stream(s_mft_buf, dir_rec, AT_INDEX_ROOT, "$I30", &is_res, &rsz, &isz,
                             s_dir_cache.root_buf, NTFS_MAX_REC_SZ, NULL);
    if (r < 0) {
        return FS_EIO;
    }

    if (r == 1 && is_res && rsz >= 32) {
        s_dir_cache.has_root = 1;
        s_dir_cache.root_sz = (u32)rsz;
        s_dir_cache.collation = G32(s_dir_cache.root_buf + 4);
    }

    NtfsRunList drl = {s_dir_cache.alloc_runs, 0, NTFS_DIR_MAX_RUNS};
    u64 asz = 0, aisz = 0;

    int ar = ntfs_load_stream(s_mft_buf, dir_rec, AT_INDEX_ALLOC, "$I30", &is_res, &asz, &aisz,
                              NULL, 0, &drl);
    if (ar < 0) {
        return FS_EIO;
    }

    if (ar == 1 && !is_res && asz > 0) {
        /* Clamp alloc_sz to the actual extent covered by decoded data runs,
           volume size, and a 64 MB directory cap so malformed metadata cannot spin. */
        u64 runs_max_vcn = 0;
        for (u32 i = 0; i < drl.count; i++) {
            u64 end_vcn = drl.runs[i].vcn + drl.runs[i].len;
            if (end_vcn > runs_max_vcn) {
                runs_max_vcn = end_vcn;
            }
        }

        u64 runs_max_bytes = (NV.clus_size && runs_max_vcn <= (~0ull / NV.clus_size))
                                 ? (runs_max_vcn * (u64)NV.clus_size)
                                 : NV.total_bytes;
        if (asz > runs_max_bytes) {
            asz = runs_max_bytes;
        }

        if (asz > NV.total_bytes) {
            asz = NV.total_bytes;
        }

        if (asz > (64ull << 20)) {
            asz = (64ull << 20);
        }

        if (aisz > asz) {
            aisz = asz;
        }

        s_dir_cache.has_alloc = (asz > 0);
        s_dir_cache.alloc_sz = asz;
        s_dir_cache.alloc_isz = aisz;
        s_dir_cache.alloc_nruns = drl.count;

        int bmp_res = 0;
        u64 bmp_sz = 0, bmp_isz = 0;
        NtfsRun bmp_runs[64];
        NtfsRunList brl = {bmp_runs, 0, 64};

        int br = ntfs_load_stream(s_mft_buf, dir_rec, AT_BITMAP, "$I30", &bmp_res, &bmp_sz,
                                  &bmp_isz, s_bmp_buf, 65536, &brl);
        if (br == 1) {
            if (bmp_res) {
                s_dir_cache.has_bmp = 1;
                s_dir_cache.bmp_sz = bmp_sz;
            } else if (bmp_sz <= 65536 &&
                       ntfs_runs_read(brl.runs, brl.count, bmp_sz, bmp_isz, 0, s_bmp_buf, bmp_sz)) {
                s_dir_cache.has_bmp = 1;
                s_dir_cache.bmp_sz = bmp_sz;
            }
        }

        if (s_dir_cache.has_bmp) {
            u64 bsz = NV.indx_rec_size;
            u64 bmp_bits = s_dir_cache.bmp_sz <= (~0ull / 8ull) ? s_dir_cache.bmp_sz * 8ull : ~0ull;

            u64 bmp_max_bytes = (bsz && bmp_bits <= (~0ull / bsz)) ? bmp_bits * bsz : ~0ull;
            if (s_dir_cache.alloc_sz > bmp_max_bytes) {
                s_dir_cache.alloc_sz = bmp_max_bytes;
                if (s_dir_cache.alloc_isz > s_dir_cache.alloc_sz) {
                    s_dir_cache.alloc_isz = s_dir_cache.alloc_sz;
                }
            }

            if (s_dir_cache.alloc_sz == 0) {
                s_dir_cache.has_alloc = 0;
            }
        }
    }

    s_dir_cache.valid = 1;
    return FS_OK;
}

/* Linear scan of one IndexNodeHeader for `want_name` (fallback for non-ASCII). */
static int scan_node_linear(const u8 *node, u32 node_max, const char *want_name, u32 want_len,
                            u64 *found_rec)
{
    if (node_max < 16) {
        return 0;
    }

    u32 eoff = G32(node + 0);

    u32 esz = G32(node + 4);
    if (eoff < 16 || esz > node_max || eoff >= esz) {
        return 0;
    }

    u32 pos = eoff;
    while (pos + 16 <= esz) {
        const u8 *ie = node + pos;
        u16 elen = G16(ie + 8);
        u16 klen = G16(ie + 10);
        u32 eflg = G32(ie + 12);

        if (elen < 16 || elen > esz - pos) {
            break;
        }

        if (eflg & 2u) {
            break;
        }

        pos += elen;

        if (klen < 66 || 16u + klen > elen) {
            continue;
        }

        u64 mref = G64(ie + 0) & 0x0000FFFFFFFFFFFFull;
        const u8 *fn = ie + 16;
        u8 nlen = fn[64];

        u8 ns = fn[65];
        if (mref < 16 || ns == 2) {
            continue;
        }

        if (66u + (u32)nlen * 2u > klen) {
            continue;
        }

        if (fs_utf16_eq_name_ci((const u16 *)(fn + 66), nlen, want_name, want_len, NULL)) {
            *found_rec = mref;
            return 1;
        }
    }
    return 0;
}

/* Search one IndexNodeHeader in B+ tree order.
   Returns: 1 = found (*found_rec set), 2 = descend into *sub_vcn, 0 = not found. */
static int btree_search_node(const u8 *node, u32 node_max, const char *want_name, u32 want_len,
                             u64 *found_rec, u64 *sub_vcn)
{
    if (node_max < 16) {
        return 0;
    }

    u32 eoff = G32(node + 0);

    u32 esz = G32(node + 4);
    if (eoff < 16 || esz > node_max || eoff >= esz) {
        return 0;
    }

    u32 pos = eoff;
    while (pos + 16 <= esz) {
        const u8 *ie = node + pos;
        u16 elen = G16(ie + 8);
        u16 klen = G16(ie + 10);
        u32 eflg = G32(ie + 12);

        if (elen < 16 || elen > esz - pos) {
            break;
        }

        if (eflg & 2u) { /* INDEX_ENTRY_END */
            if ((eflg & 1u) && elen >= 24) {
                *sub_vcn = G64(ie + elen - 8);
                return 2;
            }

            return 0;
        }

        pos += elen;

        if (klen < 66 || 16u + klen > elen) {
            continue;
        }

        const u8 *fn = ie + 16;

        u8 nlen = fn[64];
        if (66u + (u32)nlen * 2u > klen) {
            continue;
        }

        int cmp = ntfs_cmp_name_ci(want_name, want_len, (const u16 *)(fn + 66), nlen);
        if (cmp == 0) {
            u64 mref = G64(ie + 0) & 0x0000FFFFFFFFFFFFull;
            if (mref >= 16) {
                *found_rec = mref;
                return 1;
            }

            return 0; /* hide NTFS $MFT..$Extend metadata */
        }

        if (cmp < 0) {
            if ((eflg & 1u) && elen >= 24) {
                *sub_vcn = G64(ie + elen - 8);
                return 2;
            }

            return 0;
        }
    }
    return 0;
}

/* Look up `want_name` in directory `dir_rec` by descending the $I30 B+ tree.
   Returns 1 = found, 0 = not found, < 0 = error. */
static int ntfs_dir_lookup(u64 dir_rec, const char *want_name, u32 want_len, u64 *found_rec)
{
    int lr = ntfs_dir_load(dir_rec);
    if (lr != FS_OK) {
        return lr;
    }

    if (!s_dir_cache.has_root) {
        return 0;
    }

    if (s_dir_cache.collation == 1) {
        const u8 *node = s_dir_cache.root_buf + 16;
        u32 node_max = s_dir_cache.root_sz - 16;
        u32 bsz = NV.indx_rec_size;
        u64 vcn_unit = (bsz >= NV.clus_size) ? (u64)NV.clus_size : 512ull;

        for (u32 depth = 0; depth < 32; depth++) {
            u64 sub_vcn = 0;

            int r = btree_search_node(node, node_max, want_name, want_len, found_rec, &sub_vcn);
            if (r == 1) {
                return 1;
            }

            if (r == 0) {
                break;
            }

            if (!s_dir_cache.has_alloc || sub_vcn > (~0ull / vcn_unit)) {
                break;
            }

            u64 byte_off = sub_vcn * vcn_unit;
            if ((byte_off % bsz) != 0 || byte_off > s_dir_cache.alloc_sz ||
                bsz > s_dir_cache.alloc_sz - byte_off) {
                break;
            }

            int io_err = 0;
            const u8 *blk = ntfs_read_indx(&s_dir_cache, byte_off / bsz, &io_err);

            if (io_err) {
                return FS_EIO;
            }

            if (!blk) {
                break;
            }

            node = blk + 24;
            node_max = bsz - 24;
        }
    }

    /* Fallback to linear scan only for non-ASCII names (where volume $UpCase
       collation may differ from fs_upcase_u16) or non-standard collation. */
    int need_fallback = (s_dir_cache.collation != 1);
    for (u32 i = 0; !need_fallback && i < want_len; i++) {
        if ((u8)want_name[i] >= 128u) {
            need_fallback = 1;
        }
    }

    if (!need_fallback) {
        return 0;
    }

    if (scan_node_linear(s_dir_cache.root_buf + 16, s_dir_cache.root_sz - 16, want_name, want_len,
                         found_rec) == 1) {
        return 1;
    }

    if (!s_dir_cache.has_alloc) {
        return 0;
    }

    u32 bsz = NV.indx_rec_size;
    u64 nblks = s_dir_cache.alloc_sz / bsz;
    for (u64 b = 0; b < nblks; b++) {
        if (s_dir_cache.has_bmp && (b >> 3) < s_dir_cache.bmp_sz &&
            !(s_bmp_buf[b >> 3] & (1u << (b & 7)))) {
            continue;
        }

        int io_err = 0;
        const u8 *blk = ntfs_read_indx(&s_dir_cache, b, &io_err);

        if (io_err) {
            return FS_EIO;
        }

        if (!blk) {
            continue;
        }

        if (scan_node_linear(blk + 24, bsz - 24, want_name, want_len, found_rec) == 1) {
            return 1;
        }
    }
    return 0;
}

/* Emit the next visible entry from `node` starting at byte offset `*pos_io`
   (0 = start of entries). Returns 1 if an entry was written to `*st` (with
   `*pos_io` advanced past it), 0 if the node is exhausted. */
static int enum_index_node(const u8 *node, u32 node_max, u32 *pos_io, FsStat *st)
{
    if (node_max < 16) {
        return 0;
    }

    u32 eoff = G32(node + 0);

    u32 esz = G32(node + 4);
    if (eoff < 16 || esz > node_max || eoff >= esz) {
        return 0;
    }

    u32 pos = *pos_io ? *pos_io : eoff;
    if (pos < eoff) {
        pos = eoff;
    }

    while (pos + 16 <= esz) {
        const u8 *ie = node + pos;
        u16 elen = G16(ie + 8);
        u16 klen = G16(ie + 10);
        u32 eflg = G32(ie + 12);

        if (elen < 16 || elen > esz - pos) {
            break;
        }

        if (eflg & 2u) {
            break; /* INDEX_ENTRY_END */
        }

        pos += elen;

        if (klen < 66 || 16u + klen > elen) {
            continue;
        }

        u64 mref = G64(ie + 0) & 0x0000FFFFFFFFFFFFull;
        const u8 *fn = ie + 16;
        u8 nlen = fn[64];
        u8 ns = fn[65];

        if (mref < 16) {
            continue; /* hide NTFS $MFT..$Extend metadata files */
        }

        if (ns == 2) {
            continue; /* skip DOS-only 8.3 short alias */
        }

        if (66u + (u32)nlen * 2u > klen) {
            continue;
        }

        const u16 *wname = (const u16 *)(fn + 66);
        u32 fflags = G32(fn + 56);
        u32 attr = FS_ATTR_READONLY;

        if (fflags & 0x10000000u) {
            attr |= FS_ATTR_DIR;
        } else {
            attr |= FS_ATTR_ARCHIVE;
        }

        st->attr = attr;
        st->size = (attr & FS_ATTR_DIR) ? 0 : G64(fn + 48);
        st->mtime = G64(fn + 16);
        fs_utf16_to_name(wname, nlen, st->name, (u32)sizeof st->name);
        *pos_io = pos;
        return 1;
    }
    return 0;
}

/* Walk a volume-relative path (e.g. "\Models\qwen.gguf") -> MFT record number. */
static int ntfs_walk(const char *path, u64 *rec_out, char *last_name_out)
{
    u64 cur = 5; /* MFT record 5 = root directory "." */

    if (last_name_out) {
        last_name_out[0] = 0;
    }

    if (!path) {
        *rec_out = cur;
        return FS_OK;
    }

    const char *p = path;
    while (*p == '\\' || *p == '/') {
        p++;
    }
    while (*p) {
        const char *q = p;
        while (*q && *q != '\\' && *q != '/') {
            q++;
        }

        u32 len = (u32)(q - p);
        if (len > FS_NAME_MAX) {
            return FS_EINVAL;
        }

        u64 next = 0;

        int r = ntfs_dir_lookup(cur, p, len, &next);
        if (r < 0) {
            return r;
        }

        if (r == 0) {
            return FS_ENOENT;
        }

        if (last_name_out) {
            memcpy(last_name_out, p, len);
            last_name_out[len] = 0;
        }

        cur = next;
        p = q;
        while (*p == '\\' || *p == '/') {
            p++;
        }
    }
    *rec_out = cur;
    return FS_OK;
}

/* ------------------------------------------- Partition Discovery & Mount */

typedef struct NtfsCand {
    int disk_idx;
    u32 disk_bs;
    u64 part_off;
    u64 part_bytes;
    u32 bps, spc, clus_size, mft_rec_size, indx_rec_size;
    u64 mft_lcn, total_bytes;
} NtfsCand;

static int ntfs_probe_boot(int disk_idx, u32 disk_bs, u64 part_off, u64 part_bytes, NtfsCand *out)
{
    u8 bs[512];

    if (part_bytes < 65536) {
        return 0;
    }

    if (!ntfs_dev_read(disk_idx, disk_bs, part_off, part_bytes, 0, 512, bs)) {
        return 0;
    }

    if (memcmp(bs + 3, "NTFS    ", 8) != 0) {
        return 0;
    }

    u32 bps = G16(bs + 11);
    u32 spc = bs[13];

    if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0) {
        return 0;
    }

    if (spc == 0 || (spc & (spc - 1)) != 0) {
        return 0;
    }

    u32 cs = bps * spc;
    if (cs > 65536) {
        return 0;
    }

    u64 tsec = G64(bs + 40);

    u64 mlcn = G64(bs + 48);
    if (tsec == 0 || mlcn == 0) {
        return 0;
    }

    i8 mrc = (i8)bs[64];
    i8 irc = (i8)bs[68];
    u32 msz = mrc < 0 ? (mrc >= -12 ? (1u << (u32)(-mrc)) : 0u) : ((u32)mrc * cs);

    u32 isz = irc < 0 ? (irc >= -14 ? (1u << (u32)(-irc)) : 0u) : ((u32)irc * cs);
    if (msz < 512 || msz > NTFS_MAX_REC_SZ || isz < 512 || isz > NTFS_MAX_INDX_SZ) {
        return 0;
    }

    if (tsec > (~0ull / bps)) {
        return 0;
    }

    u64 tbytes = tsec * bps;
    if (tbytes > part_bytes) {
        tbytes = part_bytes;
    }

    if (mlcn > tbytes / cs || (tbytes - mlcn * cs) < msz) {
        return 0;
    }

    out->disk_idx = disk_idx;
    out->disk_bs = disk_bs;
    out->part_off = part_off;
    out->part_bytes = tbytes;
    out->bps = bps;
    out->spc = spc;
    out->clus_size = cs;
    out->mft_rec_size = msz;
    out->indx_rec_size = isz;
    out->mft_lcn = mlcn;
    out->total_bytes = tbytes;
    return 1;
}

static void ntfs_scan_disk(int idx, NtfsCand *best, int *have_best)
{
    const DiskDev *d = disk_get(idx);
    if (!d || !d->dev.present || !d->dev.block_size || d->dev.block_size > PAGE_SIZE) {
        return;
    }

    u32 bs = d->dev.block_size;

    FsPart parts[16];
    int np = fs_scan_partitions(idx, parts, (int)ARRAY_LEN(parts), s_io_buf);
    s_io_disk = -1; /* s_io_buf was used as scratch */
    for (int k = 0; k < np; k++) {
        if (parts[k].lba > (~0ull / bs) || parts[k].len > (~0ull / bs)) {
            continue;
        }

        u64 poff = parts[k].lba * (u64)bs;

        u64 plen = parts[k].len * (u64)bs;
        if (plen > (~0ull - poff)) {
            continue;
        }

        NtfsCand c;

        if (ntfs_probe_boot(idx, bs, poff, plen, &c)) {
            if (!*have_best || c.total_bytes > best->total_bytes) {
                *best = c;
                *have_best = 1;
            }
        }
    }
}

static void ntfs_free_bufs(void)
{
    if (s_io_buf) {
        pages_free(s_io_buf, NTFS_IO_BYTES / PAGE_SIZE);
    }

    if (s_mft_buf) {
        pages_free(s_mft_buf, 1);
    }

    if (s_mft_ext) {
        pages_free(s_mft_ext, 1);
    }

    if (s_indx_buf) {
        pages_free(s_indx_buf, NTFS_MAX_INDX_SZ / PAGE_SIZE);
    }

    if (s_alist_buf) {
        pages_free(s_alist_buf, 65536 / PAGE_SIZE);
    }

    if (s_bmp_buf) {
        pages_free(s_bmp_buf, 65536 / PAGE_SIZE);
    }

    if (s_wof_comp_buf) {
        pages_free(s_wof_comp_buf, WOF_MAX_CHUNK_SZ / PAGE_SIZE);
    }

    if (s_open_runs) {
        pages_free(s_open_runs, (NTFS_FILE_MAX_RUNS * sizeof(NtfsRun) + PAGE_SIZE - 1) / PAGE_SIZE);
    }

    if (s_mft_cache_data) {
        pages_free(s_mft_cache_data, (NTFS_MFT_CACHE_N * NTFS_MAX_REC_SZ) / PAGE_SIZE);
    }

    if (s_indx_cache_data) {
        pages_free(s_indx_cache_data, s_indx_cache_pages);
    }

    s_io_buf = s_mft_buf = s_mft_ext = s_indx_buf = s_alist_buf = s_bmp_buf = s_wof_comp_buf =
        s_mft_cache_data = s_indx_cache_data = NULL;
    s_open_runs = NULL;
    s_indx_cache_pages = 0;
    for (u32 i = 0; i < NTFS_MFT_CACHE_N; i++) {
        s_mft_cache[i].valid = 0;
    }
    for (u32 i = 0; i < NTFS_INDX_CACHE_N; i++) {
        s_indx_cache[i].valid = 0;
    }
    s_dir_cache.valid = 0;
    s_io_disk = -1;
}

int ntfs_init(void)
{
    int nd = disk_count();
    if (!nd) {
        return 0;
    }

    kmutex_lock(&g_ntfs);

    if (NV.mounted) {
        kmutex_unlock(&g_ntfs);
        return 1;
    }

    s_io_buf = pages_alloc(NTFS_IO_BYTES / PAGE_SIZE, 0);
    s_mft_buf = pages_alloc(1, 0);
    s_mft_ext = pages_alloc(1, 0);
    s_indx_buf = pages_alloc(NTFS_MAX_INDX_SZ / PAGE_SIZE, 0);
    s_alist_buf = pages_alloc(65536 / PAGE_SIZE, 0);
    s_bmp_buf = pages_alloc(65536 / PAGE_SIZE, 0);
    s_wof_comp_buf = pages_alloc(WOF_MAX_CHUNK_SZ / PAGE_SIZE, 0);
    s_open_runs =
        pages_alloc((NTFS_FILE_MAX_RUNS * sizeof(NtfsRun) + PAGE_SIZE - 1) / PAGE_SIZE, 0);

    s_mft_cache_data = pages_alloc((NTFS_MFT_CACHE_N * NTFS_MAX_REC_SZ) / PAGE_SIZE, 0);
    if (!s_io_buf || !s_mft_buf || !s_mft_ext || !s_indx_buf || !s_alist_buf || !s_bmp_buf ||
        !s_wof_comp_buf || !s_open_runs || !s_mft_cache_data) {
        ntfs_free_bufs();
        kmutex_unlock(&g_ntfs);
        return 0;
    }

    NtfsCand best;
    memset(&best, 0, sizeof best);
    int have = 0;
    for (int i = 0; i < nd; i++) {
        if (install_disk_is_claimed(i)) {
            continue;
        }

        ntfs_scan_disk(i, &best, &have);
    }

    if (!have) {
        ntfs_free_bufs();
        kmutex_unlock(&g_ntfs);
        return 0;
    }

    memset(&NV, 0, sizeof NV);
    NV.disk_idx = best.disk_idx;
    NV.disk_bs = best.disk_bs;
    NV.part_off = best.part_off;
    NV.part_bytes = best.part_bytes;
    NV.bps = best.bps;
    NV.spc = best.spc;
    NV.clus_size = best.clus_size;
    NV.mft_rec_size = best.mft_rec_size;
    NV.indx_rec_size = best.indx_rec_size;
    NV.mft_lcn = best.mft_lcn;
    NV.total_bytes = best.total_bytes;
    s_indx_cache_pages = (NTFS_INDX_CACHE_N * NV.indx_rec_size + PAGE_SIZE - 1) / PAGE_SIZE;
    s_indx_cache_data = pages_alloc(s_indx_cache_pages, 0);
    for (u32 i = 0; i < NTFS_INDX_CACHE_N; i++) {
        s_indx_cache[i].valid = 0;
    }
    s_dir_cache.valid = 0;

    /* Bootstrap: read MFT record 0 ($MFT) and decode its $DATA run list */
    int ok = 0;

    if (ntfs_read_mft_raw(0, s_mft_buf)) {
        int is_res = 0;
        u64 dsz = 0, isz = 0;

        NtfsRunList mrl = {NV.mft_runs, 0, NTFS_MFT_MAX_RUNS};
        if (ntfs_load_stream(s_mft_buf, 0, AT_DATA, NULL, &is_res, &dsz, &isz, NULL, 0, &mrl) ==
                1 &&
            !is_res) {
            NV.mft_nruns = mrl.count;
            ok = 1;
        }
    }

    /* Read volume label from MFT record 3 ($Volume -> $VOLUME_NAME 0x60) */
    if (ok && ntfs_read_mft(3, s_mft_buf)) {
        const u8 *vn = mft_find_attr(s_mft_buf, AT_VOLUME_NAME, NULL, 0);
        if (vn && vn[8] == 0) {
            u32 alen = G32(vn + 4);
            if (alen >= 24) {
                u32 vbytes = G32(vn + 16);

                u16 voff = G16(vn + 20);
                if ((u64)voff + vbytes <= alen) {
                    fs_utf16_to_name((const u16 *)(vn + voff), vbytes / 2u, NV.label,
                                     (u32)sizeof NV.label);
                }
            }
        }
    }

    if (!NV.label[0]) {
        kstrlcpy(NV.label, "Windows", sizeof NV.label);
    }

    NV.mounted = ok;

    if (ok) {
        if (!++s_ntfs_gen) {
            ++s_ntfs_gen;
        }
    }

    s_io_disk = -1; /* may hold blocks of other disks from probing */

    if (!ok) {
        ntfs_free_bufs();
    }

    kmutex_unlock(&g_ntfs);

    if (ok) {
        const DiskDev *d = disk_get(NV.disk_idx);
        kprintf("ntfs: W: (%s, READ-ONLY): NTFS volume \"%s\" %llu MB (%uB clus, %u MFT runs)\n",
                d ? d->name : "?", NV.label, NV.total_bytes >> 20, NV.clus_size, NV.mft_nruns);
    }

    return ok;
}

int ntfs_unmount(void)
{
    kmutex_lock(&g_ntfs);

    if (!NV.mounted) {
        kmutex_unlock(&g_ntfs);
        return 1;
    }

    for (int i = 0; i < NTFS_MAX_OPEN; i++) {
        if (s_files[i].used && s_files[i].gen == s_ntfs_gen) {
            kmutex_unlock(&g_ntfs);
            return 0;
        }
    }
    NV.mounted = 0;
    ntfs_free_bufs();
    memset(&NV, 0, sizeof NV);
    kmutex_unlock(&g_ntfs);
    kprintf("ntfs: unmounted W:\n");
    return 1;
}

void ntfs_on_disk_detach(int disk_idx)
{
    kmutex_lock(&g_ntfs);

    if (NV.mounted && NV.disk_idx == disk_idx) {
        const DiskDev *d = disk_get(disk_idx);
        NV.mounted = 0;
        ntfs_free_bufs();
        memset(&NV, 0, sizeof NV);
        kprintf("ntfs: %s unplugged -- unmounted W:\n", d ? d->name : "?");
    }

    kmutex_unlock(&g_ntfs);
}

/* ------------------------------------------- Public Read-Only API */

int ntfs_mounted(void) { return NV.mounted; }
int ntfs_disk_idx(void) { return NV.mounted ? NV.disk_idx : -1; }
const char *ntfs_label(void) { return NV.mounted ? NV.label : ""; }
const char *ntfs_disk_name(void)
{
    if (!NV.mounted) {
        return "";
    }

    const DiskDev *d = disk_get(NV.disk_idx);
    return d ? d->name : "";
}
void ntfs_usage(u64 *total_bytes, u64 *free_bytes)
{
    if (total_bytes) {
        *total_bytes = NV.mounted ? NV.total_bytes : 0;
    }

    if (free_bytes) {
        *free_bytes = 0; /* strictly read-only volume */
    }
}

int ntfs_open(const char *path, NtfsFile **out)
{
    *out = NULL;
    kmutex_lock(&g_ntfs);

    if (!NV.mounted) {
        kmutex_unlock(&g_ntfs);
        return FS_ENODEV;
    }

    u64 rec_no = 0;

    int r = ntfs_walk(path, &rec_no, NULL);
    if (r != FS_OK) {
        kmutex_unlock(&g_ntfs);
        return r;
    }

    if (!ntfs_read_mft(rec_no, s_mft_buf)) {
        kmutex_unlock(&g_ntfs);
        return FS_EIO;
    }

    if (G16(s_mft_buf + 22) & 2u) {
        kmutex_unlock(&g_ntfs);
        return FS_EISDIR;
    }

    NtfsFile *f = NULL;
    for (int i = 0; i < NTFS_MAX_OPEN; i++) {
        if (!s_files[i].used) {
            f = &s_files[i];
            break;
        }
    }

    if (!f) {
        kmutex_unlock(&g_ntfs);
        return FS_ENOMEM;
    }

    memset(f, 0, sizeof *f);

    u8 *rbuf = pages_alloc(1, 0);
    if (!rbuf || !s_open_runs) {
        if (rbuf) {
            pages_free(rbuf, 1);
        }

        kmutex_unlock(&g_ntfs);
        return FS_ENOMEM;
    }

    int is_res = 0;
    u64 dsz = 0, isz = 0;
    NtfsRunList rl = {s_open_runs, 0, NTFS_FILE_MAX_RUNS};

    int lr = ntfs_load_stream(s_mft_buf, rec_no, AT_DATA, NULL, &is_res, &dsz, &isz, rbuf,
                              PAGE_SIZE, &rl);
    if (lr <= 0) {
        pages_free(rbuf, 1);
        kmutex_unlock(&g_ntfs);
        return lr == 0 ? FS_ENOENT : FS_EIO;
    }

    /* Check for WOF / CompactOS ($REPARSE_POINT 0xC0 tag 0x80000017 + WofCompressedData ADS). */
    int is_wof = 0;
    u32 wof_alg = 0, wof_csz = 0;
    u64 comp_sz = 0, comp_isz = 0;
    int rp_res = 0;
    u64 rp_sz = 0, rp_isz = 0;
    u8 rp_buf[128];

    if (ntfs_load_stream(s_mft_buf, rec_no, AT_REPARSE_POINT, NULL, &rp_res, &rp_sz, &rp_isz,
                         rp_buf, sizeof rp_buf, NULL) == 1 &&
        rp_res && ntfs_wof_parse_reparse(rp_buf, (u32)rp_sz, &wof_alg, &wof_csz)) {
        int comp_res = 0;
        rl.count = 0;

        int cr = ntfs_load_stream(s_mft_buf, rec_no, AT_DATA, "WofCompressedData", &comp_res,
                                  &comp_sz, &comp_isz, rbuf, PAGE_SIZE, &rl);
        if (cr <= 0) {
            pages_free(rbuf, 1);
            kmutex_unlock(&g_ntfs);
            return FS_EIO;
        }

        is_wof = 1;
        is_res = comp_res;
    }

    u8 *wof_cache = NULL;
    u32 wof_cpg = 0;

    if (is_wof) {
        wof_cpg = (wof_csz + PAGE_SIZE - 1) / PAGE_SIZE;

        wof_cache = pages_alloc(wof_cpg, 0);
        if (!wof_cache) {
            pages_free(rbuf, 1);
            kmutex_unlock(&g_ntfs);
            return FS_ENOMEM;
        }
    }

    NtfsRun *runs_out = NULL;
    u32 run_pages = 0;

    if (!is_res) {
        if (rl.count <= 4) {
            if (rl.count) {
                memcpy(f->inline_runs, s_open_runs, (usize)rl.count * sizeof(NtfsRun));
            }

            runs_out = f->inline_runs;
        } else {
            run_pages = (rl.count * sizeof(NtfsRun) + PAGE_SIZE - 1) / PAGE_SIZE;

            runs_out = pages_alloc(run_pages, 0);
            if (!runs_out) {
                if (wof_cache) {
                    pages_free(wof_cache, wof_cpg);
                }

                pages_free(rbuf, 1);
                kmutex_unlock(&g_ntfs);
                return FS_ENOMEM;
            }

            memcpy(runs_out, s_open_runs, (usize)rl.count * sizeof(NtfsRun));
        }
    }

    f->used = 1;
    f->gen = s_ntfs_gen;
    f->mft_rec = rec_no;
    f->data_size = dsz;
    f->init_size = isz;
    f->resident = is_res;
    f->wof = is_wof;
    f->wof_alg = wof_alg;
    f->wof_chunk_sz = wof_csz;
    f->wof_comp_sz = comp_sz;
    f->wof_comp_isz = comp_isz;
    f->wof_cached_chunk = ~0u;
    f->wof_cache = wof_cache;
    f->wof_cache_pages = wof_cpg;

    if (is_res) {
        f->res_buf = rbuf;
    } else {
        pages_free(rbuf, 1);
        f->runs = runs_out;
        f->nruns = rl.count;
        f->run_pages = run_pages;
    }

    *out = f;
    kmutex_unlock(&g_ntfs);
    return FS_OK;
}

void ntfs_close(NtfsFile *f)
{
    kmutex_lock(&g_ntfs);

    if (f && f >= s_files && f < s_files + NTFS_MAX_OPEN && f->used) {
        if (f->res_buf) {
            pages_free(f->res_buf, 1);
        }

        if (f->runs && f->run_pages) {
            pages_free(f->runs, f->run_pages);
        }

        if (f->wof_cache) {
            pages_free(f->wof_cache, f->wof_cache_pages);
        }

        memset(f, 0, sizeof *f);
    }

    kmutex_unlock(&g_ntfs);
}

u64 ntfs_size(NtfsFile *f) { return (f && f->used) ? f->data_size : 0; }

static int ntfs_wof_read_raw(NtfsFile *f, u64 off, void *dst, u64 n)
{
    if (off > f->wof_comp_sz || n > f->wof_comp_sz - off) {
        return 0;
    }

    if (!n) {
        return 1;
    }

    if (f->resident) {
        memcpy(dst, f->res_buf + off, (usize)n);
        return 1;
    }

    return ntfs_runs_read(f->runs, f->nruns, f->wof_comp_sz, f->wof_comp_isz, off, dst, n);
}

static int ntfs_wof_load_chunk(NtfsFile *f, u32 cidx)
{
    if (f->wof_cached_chunk == cidx) {
        return 1;
    }

    u64 csz = f->wof_chunk_sz;

    u64 nchunks = (f->data_size + csz - 1) / csz;
    if ((u64)cidx >= nchunks) {
        return 0;
    }

    u32 uncomp_len = ((u64)cidx + 1 == nchunks) ? (u32)(f->data_size - (u64)cidx * csz) : (u32)csz;
    u64 c_start = 0, c_end = f->wof_comp_sz;

    if (nchunks > 1) {
        u32 ew = (f->data_size >= (1ull << 32)) ? 8u : 4u;

        u64 tbl_bytes = (nchunks - 1) * (u64)ew;
        if (tbl_bytes > f->wof_comp_sz) {
            return 0;
        }

        u8 obuf[16];
        u64 prev_off = 0, cur_off = f->wof_comp_sz - tbl_bytes;

        if (cidx > 0 && (u64)cidx + 1 < nchunks) {
            if (!ntfs_wof_read_raw(f, (u64)(cidx - 1) * ew, obuf, (u64)ew * 2u)) {
                return 0;
            }

            prev_off = ew == 8u ? G64(obuf) : (u64)G32(obuf);
            cur_off = ew == 8u ? G64(obuf + 8) : (u64)G32(obuf + 4);
        } else if (cidx > 0) {
            if (!ntfs_wof_read_raw(f, (u64)(cidx - 1) * ew, obuf, ew)) {
                return 0;
            }

            prev_off = ew == 8u ? G64(obuf) : (u64)G32(obuf);
        } else {
            if (!ntfs_wof_read_raw(f, 0, obuf, ew)) {
                return 0;
            }

            cur_off = ew == 8u ? G64(obuf) : (u64)G32(obuf);
        }

        c_start = tbl_bytes + prev_off;
        c_end = tbl_bytes + cur_off;
    }

    if (c_end < c_start || c_end > f->wof_comp_sz) {
        return 0;
    }

    u64 clen64 = c_end - c_start;
    if (clen64 == 0 || clen64 > WOF_MAX_CHUNK_SZ || clen64 > (u64)uncomp_len) {
        return 0;
    }

    u32 clen = (u32)clen64;

    if (clen == uncomp_len) {
        if (!ntfs_wof_read_raw(f, c_start, f->wof_cache, clen)) {
            return 0;
        }
    } else {
        if (!ntfs_wof_read_raw(f, c_start, s_wof_comp_buf, clen)) {
            return 0;
        }

        if (!ntfs_wof_decompress(f->wof_alg, s_wof_comp_buf, clen, f->wof_cache, uncomp_len)) {
            return 0;
        }
    }

    f->wof_cached_chunk = cidx;
    return 1;
}

i64 ntfs_read(NtfsFile *f, u64 off, void *buf, u64 n)
{
    kmutex_lock(&g_ntfs);

    if (!NV.mounted) {
        kmutex_unlock(&g_ntfs);
        return FS_ENODEV;
    }

    if (!f || !f->used) {
        kmutex_unlock(&g_ntfs);
        return FS_EINVAL;
    }

    if (f->gen != s_ntfs_gen) {
        kmutex_unlock(&g_ntfs);
        return FS_ENODEV;
    }

    if (off >= f->data_size) {
        kmutex_unlock(&g_ntfs);
        return 0;
    }

    if (n > f->data_size - off) {
        n = f->data_size - off;
    }

    if (f->wof) {
        u8 *dst = (u8 *)buf;
        u64 rem = n;
        u32 chunks = 0;
        while (rem > 0) {
            u32 cidx = (u32)(off / f->wof_chunk_sz);
            u32 coff = (u32)(off % f->wof_chunk_sz);

            u32 take = f->wof_chunk_sz - coff;
            if ((u64)take > rem) {
                take = (u32)rem;
            }

            if (!ntfs_wof_load_chunk(f, cidx)) {
                kmutex_unlock(&g_ntfs);
                return FS_EIO;
            }

            if (!disk_copy_out(dst, f->wof_cache + coff, take)) {
                kmutex_unlock(&g_ntfs);
                return FS_EIO;
            }

            dst += take;
            off += take;
            rem -= take;

            if ((++chunks & 15u) == 0 && this_cpu()->need_resched) {
                sched_yield();
            }
        }
        kmutex_unlock(&g_ntfs);
        return (i64)n;
    }

    if (f->resident) {
        int okr = disk_copy_out(buf, f->res_buf + off, n);
        kmutex_unlock(&g_ntfs);
        return okr ? (i64)n : FS_EIO;
    }

    int ok = ntfs_runs_read(f->runs, f->nruns, f->data_size, f->init_size, off, buf, n);
    kmutex_unlock(&g_ntfs);
    return ok ? (i64)n : FS_EIO;
}

int ntfs_stat(const char *path, FsStat *st)
{
    kmutex_lock(&g_ntfs);

    if (!NV.mounted) {
        kmutex_unlock(&g_ntfs);
        return FS_ENODEV;
    }

    u64 rec_no = 0;
    char nm[FS_NAME_MAX + 1];

    int r = ntfs_walk(path, &rec_no, nm);
    if (r != FS_OK) {
        kmutex_unlock(&g_ntfs);
        return r;
    }

    if (!ntfs_read_mft(rec_no, s_mft_buf)) {
        kmutex_unlock(&g_ntfs);
        return FS_EIO;
    }

    memset(st, 0, sizeof *st);
    kstrlcpy(st->name, nm, sizeof st->name);
    int is_dir = (G16(s_mft_buf + 22) & 2u) != 0;
    st->attr = FS_ATTR_READONLY | (is_dir ? FS_ATTR_DIR : FS_ATTR_ARCHIVE);

    const u8 *si = mft_find_attr(s_mft_buf, AT_STD_INFO, NULL, 0);
    if (si && si[8] == 0) {
        u32 alen = G32(si + 4);
        if (alen >= 24) {
            u32 vlen = G32(si + 16);

            u16 voff = G16(si + 20);
            if (vlen >= 16 && (u64)voff + vlen <= alen) {
                st->mtime = G64(si + voff + 8); /* $STANDARD_INFORMATION mtime */
            }
        }
    }

    if (!is_dir) {
        int is_res = 0;

        u64 dsz = 0, isz = 0;
        if (ntfs_load_stream(s_mft_buf, rec_no, AT_DATA, NULL, &is_res, &dsz, &isz, NULL, 0,
                             NULL) == 1) {
            st->size = dsz;
        }
    }

    kmutex_unlock(&g_ntfs);
    return FS_OK;
}

int ntfs_readdir(const char *dir, u64 *cookie, FsStat *st)
{
    kmutex_lock(&g_ntfs);

    if (!NV.mounted) {
        kmutex_unlock(&g_ntfs);
        return FS_ENODEV;
    }

    const char *dkey = dir ? dir : "";
    if (!s_dir_cache.valid || !s_dir_cache.path[0] || kstricmp(s_dir_cache.path, dkey) != 0) {
        u64 rec_no = 0;

        int r = ntfs_walk(dir, &rec_no, NULL);
        if (r != FS_OK) {
            kmutex_unlock(&g_ntfs);
            return r;
        }

        r = ntfs_dir_load(rec_no);
        if (r != FS_OK) {
            kmutex_unlock(&g_ntfs);
            return r;
        }

        kstrlcpy(s_dir_cache.path, dkey, sizeof s_dir_cache.path);
    }

    /* Cookie layout: upper 32 bits = block index (0 = $INDEX_ROOT, 1..nblks =
       INDX block blk-1); lower 32 bits = byte offset within that node. */
    u64 blk = *cookie >> 32;
    u32 pos = (u32)(*cookie & 0xFFFFFFFFu);

    if (blk == 0) {
        if (s_dir_cache.has_root &&
            enum_index_node(s_dir_cache.root_buf + 16, s_dir_cache.root_sz - 16, &pos, st) == 1) {
            *cookie = (u64)pos;
            kmutex_unlock(&g_ntfs);
            return 1;
        }

        blk = 1;
        pos = 0;
    }

    if (s_dir_cache.has_alloc) {
        u32 bsz = NV.indx_rec_size;
        u64 nblks = bsz ? (s_dir_cache.alloc_sz / bsz) : 0;
        while (blk - 1 < nblks && blk <= 0xFFFFFFFFull) {
            u64 b = blk - 1;
            if (s_dir_cache.has_bmp && (b >> 3) < s_dir_cache.bmp_sz &&
                !(s_bmp_buf[b >> 3] & (1u << (b & 7)))) {
                blk++;
                pos = 0;
                continue;
            }

            int io_err = 0;
            const u8 *ib = ntfs_read_indx(&s_dir_cache, b, &io_err);

            if (io_err) {
                kmutex_unlock(&g_ntfs);
                return FS_EIO;
            }

            if (ib && enum_index_node(ib + 24, bsz - 24, &pos, st) == 1) {
                *cookie = (blk << 32) | (u64)pos;
                kmutex_unlock(&g_ntfs);
                return 1;
            }

            blk++;
            pos = 0;
        }
    }

    kmutex_unlock(&g_ntfs);
    return 0;
}
