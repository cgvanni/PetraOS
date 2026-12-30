/* fs_util.h -- shared READ-ONLY filesystem helpers for exfat.c and ntfs.c:
 *   - Whole-disk / GPT / MBR partition table scanning (64-bit overflow-safe)
 *   - UTF-16LE <-> Latin-1 name conversion & consistent case folding
 *
 * SAFETY INVARIANT: This header ONLY calls disk_get() and disk_read_dev().
 * It has ZERO write paths, preserving ntfs.c's strictly read-only guarantee.
 */
#pragma once
#include "disk.h"
#include "efi.h"

/* Shared exFAT on-disk format constants (exfat.c and exfat_ro.c). */
#define EOC      0xFFFFFFFFu  /* FAT: end of chain                 */
#define MAX_SET  19           /* File + Stream + 17 secondaries    */
#define MAX_DIR  (256u << 20) /* largest directory the spec allows */
#define E_STREAM 0xC0

static __inline u16 fs_rd16(const u8 *p) { return *(const u16 *)p; }
static __inline u32 fs_rd32(const u8 *p) { return *(const u32 *)p; }
static __inline u64 fs_rd64(const u8 *p) { return *(const u64 *)p; }

/* Consistent case folding (ASCII + Latin-1, matching exFAT default upcase table). */
static __inline u16 fs_upcase_u16(u16 c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 0xE0u && c <= 0xFEu && c != 0xF7u)) {
        return (u16)(c - 0x20u);
    }

    return c;
}

static __inline char fs_u16_to_char(u16 c) { return (char)(c < 256u ? c : '?'); }

/* Convert `srclen` UTF-16 code units into NUL-terminated Latin-1 `dst[cap]`.
   Returns number of characters written (excluding NUL). */
static __inline u32 fs_utf16_to_name(const u16 *src, u32 srclen, char *dst, u32 cap)
{
    if (!cap) {
        return 0;
    }

    u32 n = srclen < cap - 1u ? srclen : cap - 1u;
    for (u32 i = 0; i < n; i++) {
        dst[i] = fs_u16_to_char(src[i]);
    }
    dst[n] = 0;
    return n;
}

/* Case-insensitive comparison of UTF-16 `w[0..wlen-1]` against Latin-1 `s[0..slen-1]`.
   If `upcase_tbl` is non-NULL (65536 entries), uses it; otherwise uses fs_upcase_u16(). */
static __inline int fs_utf16_eq_name_ci(const u16 *w, u32 wlen, const char *s, u32 slen,
                                        const u16 *upcase_tbl)
{
    if (wlen != slen) {
        return 0;
    }

    for (u32 i = 0; i < wlen; i++) {
        u16 a = upcase_tbl ? upcase_tbl[w[i]] : fs_upcase_u16(w[i]);

        u16 b = upcase_tbl ? upcase_tbl[(u8)s[i]] : fs_upcase_u16((u8)s[i]);
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

/* Extract the next path component of `*p` (Latin-1) into UTF-16 `dst[0..max_units-1]`.
   Returns component length, 0 at end of path, or -1 if longer than `max_units`. */
static __inline int fs_next_path_comp(const char **p, u16 *dst, u32 max_units)
{
    const char *s = *p;
    u32 n = 0;
    while (*s == '\\' || *s == '/') {
        s++;
    }
    for (; *s && *s != '\\' && *s != '/'; s++) {
        if (n >= max_units) {
            return -1;
        }

        dst[n++] = (u8)*s;
    }
    *p = s;
    return (int)n;
}

/* Read `len` bytes starting at byte offset `off` on disk `disk_idx` via `scratch` (>= bs bytes).
   Strictly read-only (uses disk_read_dev). */
static __inline int fs_dev_read_bytes(int disk_idx, u32 bs, u64 nblocks, u64 off, void *dst,
                                      u32 len, u8 *scratch)
{
    if (!bs || bs > PAGE_SIZE) {
        return 0;
    }

    u8 *d = (u8 *)dst;
    while (len) {
        u64 lba = off / bs;
        u32 in = (u32)(off % bs);

        u32 k = bs - in;
        if (k > len) {
            k = len;
        }

        if (lba >= nblocks || !disk_read_dev(disk_idx, lba, 1, scratch)) {
            return 0;
        }

        memcpy(d, scratch + in, k);
        off += k;
        d += k;
        len -= k;
    }
    return 1;
}

typedef struct FsPart {
    u64 lba;          /* starting logical block on disk */
    u64 len;          /* length in logical blocks */
    u8 type_guid[16]; /* GPT PartitionTypeGUID (zero for MBR / whole-disk) */
    u8 guid[16];      /* GPT UniquePartitionGUID (zero for MBR / whole-disk) */
} FsPart;

typedef struct FsDiskTable {
    u8 kind;     /* 0 = none/error, 1 = whole-disk, 2 = GPT, 3 = MBR */
    u8 read_err; /* 1 if a disk read failed while scanning the table */
    u32 mbr_sig; /* MBR 4-byte disk signature at LBA 0 offset 440 (kind == 3) */
} FsDiskTable;

/* Enumerate candidate partition ranges on `disk_idx` (strictly read-only):
 *   1. Whole-disk volume ("EXFAT   " or "NTFS    " at LBA 0) -> single entry (0, nblocks).
 *   2. GPT partition table ("EFI PART" at LBA 1) -> all non-empty entries within disk bounds.
 *   3. MBR partition table (0x55AA at offset 510) -> all non-zero, non-0xEE entries within bounds.
 * `scratch` must point to at least PAGE_SIZE bytes of DMA-safe kernel memory.
 * If `tbl_out` is non-NULL, fills table kind, MBR signature, and read_err status.
 * Returns number of entries written to `out[0..max-1]`. */
static __inline int fs_scan_partitions_ex(int disk_idx, FsPart *out, int max, u8 *scratch,
                                          FsDiskTable *tbl_out)
{
    if (tbl_out) {
        memset(tbl_out, 0, sizeof *tbl_out);
    }

    const DiskDev *d = disk_get(disk_idx);
    if (!d || !d->dev.present || !d->dev.block_size || d->dev.block_size > PAGE_SIZE ||
        !d->dev.nblocks || max <= 0) {
        return 0;
    }

    u32 bs = d->dev.block_size;
    u64 nb = d->dev.nblocks;
    u8 sec0[512];

    if (!fs_dev_read_bytes(disk_idx, bs, nb, 0, sec0, 512, scratch)) {
        if (tbl_out) {
            tbl_out->read_err = 1;
        }

        return 0;
    }

    /* 1. Whole-disk (superfloppy / unpartitioned image) */
    if (memcmp(sec0 + 3, "EXFAT   ", 8) == 0 || memcmp(sec0 + 3, "NTFS    ", 8) == 0) {
        memset(&out[0], 0, sizeof out[0]);
        out[0].lba = 0;
        out[0].len = nb;

        if (tbl_out) {
            tbl_out->kind = 1;
        }

        return 1;
    }

    int nc = 0;

    /* 2. GPT partition table (LBA 1 = "EFI PART") */
    u8 hdr[92];

    int has_lba1 = nb >= 34 && fs_dev_read_bytes(disk_idx, bs, nb, (u64)bs, hdr, 92, scratch);
    if (nb >= 34 && !has_lba1) {
        if (tbl_out) {
            tbl_out->read_err = 1;
        }

        return 0;
    }

    if (has_lba1 && memcmp(hdr, "EFI PART", 8) == 0) {
        if (tbl_out) {
            tbl_out->kind = 2;
        }

        u64 ent_lba = fs_rd64(hdr + 72);
        u32 ent_cnt = fs_rd32(hdr + 80);
        u32 ent_sz = fs_rd32(hdr + 84);

        if (ent_cnt > 256u) {
            ent_cnt = 256u;
        }

        if (ent_sz >= 128u && ent_sz <= 4096u && (ent_sz & 7u) == 0 && ent_lba < nb &&
            ent_lba <= (~0ull / bs)) {
            /* The entry array (at most 256 * 4096 bytes) is read a page at a
               time into scratch: blocks [cur, cur + cur_n). */
            u64 per = PAGE_SIZE / bs, cur = 0, cur_n = 0;
            for (u32 k = 0; k < ent_cnt && nc < max; k++) {
                u64 delta = (u64)k * (u64)ent_sz;
                u64 blk = ent_lba + delta / bs;
                u32 in = (u32)(delta % bs);

                if (blk >= nb) {
                    break;
                }

                if (blk < cur || blk >= cur + cur_n) {
                    cur_n = nb - blk < per ? nb - blk : per;
                    cur = blk;

                    if (!disk_read_dev(disk_idx, blk, cur_n, scratch)) {
                        if (tbl_out) {
                            tbl_out->read_err = 1;
                        }

                        break;
                    }
                }

                u8 pt[48];

                u64 at = (blk - cur) * bs + in;
                if (at + 48 <= cur_n * bs) {
                    memcpy(pt, scratch + at, 48);
                } else { /* the entry crosses the end of the page */
                    cur_n = 0;

                    if (!fs_dev_read_bytes(disk_idx, bs, nb, blk * (u64)bs + in, pt, 48, scratch)) {
                        if (tbl_out) {
                            tbl_out->read_err = 1;
                        }

                        break;
                    }
                }

                if (fs_rd64(pt) == 0 && fs_rd64(pt + 8) == 0) {
                    continue;
                }

                u64 first = fs_rd64(pt + 32);

                u64 last = fs_rd64(pt + 40);
                if (!first || last < first || last >= nb) {
                    continue;
                }

                out[nc].lba = first;
                out[nc].len = last - first + 1ull;
                memcpy(out[nc].type_guid, pt, 16);
                memcpy(out[nc].guid, pt + 16, 16);
                nc++;
            }
        }

        return nc;
    }

    /* 3. MBR partition table fallback */
    if (sec0[510] == 0x55u && sec0[511] == 0xAAu) {
        int has_ee = 0;
        for (int i = 0; i < 4; i++) {
            if (sec0[446 + i * 16 + 4] == 0xEEu) {
                has_ee = 1;
            }
        }

        if (!has_ee && tbl_out) {
            tbl_out->kind = 3;
            tbl_out->mbr_sig = fs_rd32(sec0 + 440);
        }

        for (int i = 0; i < 4 && nc < max; i++) {
            const u8 *pe = sec0 + 446 + i * 16;

            u8 ptype = pe[4];
            if (!ptype || ptype == 0xEEu) {
                continue;
            }

            u64 first = (u64)fs_rd32(pe + 8);
            u64 nsec = (u64)fs_rd32(pe + 12);

            /* 64-bit overflow-safe partition bounds check */
            if (!first || !nsec || first >= nb || nsec > nb - first) {
                continue;
            }

            memset(&out[nc], 0, sizeof out[nc]);
            out[nc].lba = first;
            out[nc].len = nsec;
            nc++;
        }
    }

    return nc;
}

static __inline int fs_scan_partitions(int disk_idx, FsPart *out, int max, u8 *scratch)
{
    return fs_scan_partitions_ex(disk_idx, out, max, scratch, NULL);
}

/* Return 1 if an already-scanned partition table matches the UEFI Hard Drive
   device path (part_type: 1 = MBR 4-byte disk sig + range, 2 = GPT 16-byte GUID). */
static __inline int fs_table_matches_boot_part(const FsDiskTable *tbl, const FsPart *parts, int np,
                                               u8 part_type, const u8 sig[16], u64 part_lba,
                                               u64 part_len)
{
    if (!tbl || tbl->read_err) {
        return 0;
    }

    if (part_type == EFI_HD_SIG_GUID) {
        if (tbl->kind != 2u) {
            return 0;
        }

        u8 any = 0;
        for (int i = 0; i < 16; i++) {
            any |= sig[i];
        }

        if (!any) {
            return 0;
        }

        for (int i = 0; i < np; i++) {
            if (memcmp(parts[i].guid, sig, 16) == 0) {
                return 1;
            }
        }
        return 0;
    }

    if (part_type == EFI_HD_SIG_MBR) {
        u32 want_sig = fs_rd32(sig);
        if (tbl->kind != 3u || !want_sig || tbl->mbr_sig != want_sig) {
            return 0;
        }

        for (int i = 0; i < np; i++) {
            if (part_len == 0 || (parts[i].lba == part_lba && parts[i].len == part_len)) {
                return 1;
            }
        }
        return 0;
    }

    return 0;
}
