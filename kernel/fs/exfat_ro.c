/* exfat_ro.c -- strictly read-only driver for external exFAT volumes (D: .. K:).
 *
 * Mounts any non-C: exFAT partition on attached NVMe, SATA, or USB drives
 * (including non-PETRAOS labels and plugged-in USB sticks when booted from an
 * internal drive). Contains NO write path; calls only disk_read_dev() and
 * fs_scan_partitions_ex() (RULES.md 3.1).
 */
#include "disk.h"
#include "fs_util.h"

#define EXRO_MAX_VOLS  8 /* drive letters D: .. K: */
#define EXRO_MAX_FILES 128
#define EXRO_IO_BYTES  (64u * 1024u) /* 64 KB staged buffer for metadata & unaligned I/O */

typedef struct ExRoVol {
    int mounted;
    int disk_idx;
    u32 disk_bs;
    u64 part_lba;
    u64 part_len;
    u64 part_off;
    u64 part_bytes;
    u32 bps;
    u32 spc;
    u32 bpc;
    u32 fat_off; /* in exFAT sectors */
    u32 fat_len;
    u32 heap_off; /* in exFAT sectors */
    u32 cc;       /* cluster count */
    u32 root_clus;
    u64 total_bytes;
    u64 free_bytes;
    u32 serial;
    u32 gen;
    char label[32];
} ExRoVol;

struct ExRoFile {
    int used;
    int vol_idx;
    u32 vol_gen;
    u32 first_clus;
    u64 size;
    u64 valid_size;
    u8 no_fat;
    u32 cache_idx;
    u32 cache_clus;
};

static ExRoVol s_vols[EXRO_MAX_VOLS];
static ExRoFile s_files[EXRO_MAX_FILES];
static KMutex g_exro;
static u8 *s_io_buf; /* EXRO_IO_BYTES */
static int s_io_disk = -1;
static u64 s_io_lba, s_io_n;

/* Single-entry readdir path cache (under g_exro) to avoid re-walking deep dirs per entry. */
static int s_rd_vol = -1;
static u32 s_rd_gen;
static char s_rd_path[260];
static u32 s_rd_clus;
static u8 s_rd_nf;
static u64 s_rd_size;

static u16 rd16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u64 rd64(const u8 *p) { return (u64)rd32(p) | ((u64)rd32(p + 4) << 32); }

static u16 exro_up(u16 c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 0xE0u && c <= 0xFEu && c != 0xF7u)) {
        return (u16)(c - 0x20u);
    }

    return c;
}

static int exro_vol_index(char letter)
{
    if (letter >= 'a' && letter <= 'z') {
        letter = (char)(letter - 32);
    }

    if (letter < 'D' || letter >= 'D' + EXRO_MAX_VOLS) {
        return -1;
    }

    return letter - 'D';
}

/* ------------------------------------------- Low-Level Read-Only Disk I/O */

static int exro_ensure_buf(void)
{
    if (!s_io_buf) {
        s_io_buf = (u8 *)pages_alloc(EXRO_IO_BYTES / PAGE_SIZE, 1);
    }

    return s_io_buf != NULL;
}

static int exro_dev_read(const ExRoVol *v, u64 vol_off, u64 len, void *dst)
{
    if (!len) {
        return 1;
    }

    if (vol_off > v->part_bytes || len > v->part_bytes - vol_off) {
        return 0;
    }

    const DiskDev *d = disk_get(v->disk_idx);
    if (!d || !d->dev.present) {
        return 0;
    }

    u32 bs = v->disk_bs;
    if (!bs || (bs & (bs - 1u)) != 0 || bs > EXRO_IO_BYTES) {
        return 0;
    }

    if (!exro_ensure_buf()) {
        return 0;
    }

    u64 abs_off = v->part_off + vol_off;
    u8 *out = (u8 *)dst;
    while (len > 0) {
        u64 lba = abs_off / bs;

        u64 in = abs_off % bs;
        if (in == 0 && len >= bs) {
            /* Fast path: read whole blocks directly (disk_read_dev supports user & kernel buffers).
             */
            u64 nblks = len / bs;

            u64 max_blks = (1u << 20) / bs;
            if (nblks > max_blks) {
                nblks = max_blks;
            }

            if (!disk_read_dev(v->disk_idx, lba, nblks, out)) {
                return 0;
            }

            u64 got = nblks * bs;
            abs_off += got;
            out += got;
            len -= got;
            continue;
        }

        /* Staged read through s_io_buf for partial blocks / metadata. */
        if (s_io_disk != v->disk_idx || lba < s_io_lba || lba >= s_io_lba + s_io_n) {
            u64 want = EXRO_IO_BYTES / bs;

            u64 avail = (d->dev.nblocks > lba) ? (d->dev.nblocks - lba) : 0;
            if (avail == 0) {
                return 0;
            }

            if (want > avail) {
                want = avail;
            }

            if (!disk_read_dev(v->disk_idx, lba, want, s_io_buf)) {
                s_io_disk = -1;
                return 0;
            }

            s_io_disk = v->disk_idx;
            s_io_lba = lba;
            s_io_n = want;
        }

        u64 avail_in_buf = (s_io_lba + s_io_n - lba) * bs - in;

        u64 chunk = len < avail_in_buf ? len : avail_in_buf;
        if (!disk_copy_out(out, s_io_buf + (lba - s_io_lba) * bs + in, chunk)) {
            return 0;
        }

        abs_off += chunk;
        out += chunk;
        len -= chunk;
    }
    return 1;
}

static u64 exro_clus_off(const ExRoVol *v, u32 clus)
{
    return (u64)v->heap_off * v->bps + (u64)(clus - 2u) * v->bpc;
}

static u32 exro_fat_next(const ExRoVol *v, u32 clus)
{
    if (clus < 2u || clus >= v->cc + 2u) {
        return EOC;
    }

    u64 off = (u64)v->fat_off * v->bps + (u64)clus * 4ull;
    u8 b[4];

    if (!exro_dev_read(v, off, 4, b)) {
        return EOC;
    }

    u32 nx = rd32(b);
    if (nx < 2u || nx >= v->cc + 2u) {
        return EOC;
    }

    return nx;
}

/* ------------------------------------------- Directory Parsing */

typedef struct ExRoDirEnt {
    char name[FS_NAME_MAX + 1];
    u64 size;
    u64 valid_size;
    u32 first_clus;
    u32 attr;
    u64 mtime;
    u8 no_fat;
} ExRoDirEnt;

static u64 exro_dos_to_filetime(u32 ts)
{
    static const u16 mdays[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    u32 sec = (ts & 31u) * 2u;
    u32 min = (ts >> 5) & 63u;
    u32 hr = (ts >> 11) & 31u;
    u32 day = (ts >> 16) & 31u;
    u32 mon = (ts >> 21) & 15u;
    u32 yr = ((ts >> 25) & 127u) + 1980u;

    if (mon < 1u || mon > 12u || day < 1u || day > 31u) {
        return 0;
    }

    u64 y = yr - 1601u;
    u64 leaps = y / 4u - y / 100u + y / 400u;
    u64 days = y * 365u + leaps + mdays[mon - 1u] + (day - 1u);

    if (mon > 2u && ((yr % 4u == 0 && yr % 100u != 0) || yr % 400u == 0)) {
        days++;
    }

    u64 secs = days * 86400ull + hr * 3600ull + min * 60ull + sec;
    return secs * 10000000ull;
}

/* Read 32-byte directory entry at logical byte offset `pos` inside a directory
   starting at `dir_clus` (`dir_no_fat`, `dir_size` = 0 for root/FAT-chained). */
static int exro_dir_read32(const ExRoVol *v, u32 dir_clus, u8 dir_no_fat, u64 dir_size, u64 pos,
                           u8 out32[32], u32 *cur_cidx, u32 *cur_clus)
{
    if (pos >= MAX_DIR) {
        return 0; /* spec max directory size */
    }

    if (dir_size && pos + 32 > dir_size) {
        return 0;
    }

    u32 cidx = (u32)(pos / v->bpc);
    u32 in = (u32)(pos % v->bpc);

    if (cidx >= v->cc) {
        return 0; /* guard against cyclic FAT */
    }

    u32 cl;

    if (dir_no_fat) {
        if (dir_clus < 2u || dir_clus + cidx >= v->cc + 2u) {
            return 0;
        }

        cl = dir_clus + cidx;
    } else {
        if (*cur_clus >= 2u && cidx >= *cur_cidx) {
            cl = *cur_clus;
            for (u32 i = *cur_cidx; i < cidx; i++) {
                cl = exro_fat_next(v, cl);
                if (cl == EOC) {
                    return 0;
                }
            }
        } else {
            cl = dir_clus;
            for (u32 i = 0; i < cidx; i++) {
                cl = exro_fat_next(v, cl);
                if (cl == EOC) {
                    return 0;
                }
            }
        }

        *cur_cidx = cidx;
        *cur_clus = cl;
    }

    return exro_dev_read(v, exro_clus_off(v, cl) + in, 32, out32);
}

/* Read the next file/dir entry set at or after `*pos_io`. Returns 1 if found,
   0 at end of directory, <0 on error. */
static int exro_dir_next(const ExRoVol *v, u32 dir_clus, u8 dir_no_fat, u64 dir_size, u64 *pos_io,
                         ExRoDirEnt *out, u32 *cur_cidx, u32 *cur_clus)
{
    u64 pos = *pos_io;
    u8 e[32];
    for (;;) {
        if (!exro_dir_read32(v, dir_clus, dir_no_fat, dir_size, pos, e, cur_cidx, cur_clus)) {
            return 0;
        }

        pos += 32;

        if (e[0] == 0x00u) {
            return 0; /* end of directory */
        }

        if (e[0] != 0x85u) {
            continue; /* skip non-file/deleted/meta entries */
        }

        u8 sec_cnt = e[1];
        if (sec_cnt < 2u || sec_cnt > (u32)(MAX_SET - 1)) {
            continue;
        }

        u16 attr16 = rd16(e + 4);
        u32 mtime_dos = rd32(e + 12);

        u8 se[32];

        if (!exro_dir_read32(v, dir_clus, dir_no_fat, dir_size, pos, se, cur_cidx, cur_clus)) {
            return 0;
        }

        pos += 32;

        if (se[0] != (u32)E_STREAM) {
            continue;
        }

        u8 flags = se[1];
        u8 nlen = se[3];
        u32 fclus = rd32(se + 20);
        u64 dlen = rd64(se + 24);

        u64 vlen = rd64(se + 8);
        if (vlen > dlen) {
            vlen = dlen;
        }

        char name[FS_NAME_MAX + 1];
        usize ni = 0;
        int valid = 1;
        for (u8 k = 1; k < sec_cnt; k++) {
            u8 fn[32];

            if (!exro_dir_read32(v, dir_clus, dir_no_fat, dir_size, pos, fn, cur_cidx, cur_clus)) {
                return 0;
            }

            pos += 32;

            if (fn[0] != 0xC1u) {
                valid = 0;
                continue;
            }

            for (int j = 0; j < 15 && ni < nlen && ni < FS_NAME_MAX; j++) {
                u16 ch = rd16(fn + 2 + j * 2);
                if (!ch) {
                    break;
                }

                name[ni++] = (ch < 128u) ? (char)ch : '?';
            }
        }
        name[ni] = 0;

        if (!valid || !ni) {
            continue;
        }

        memset(out, 0, sizeof *out);
        kstrlcpy(out->name, name, sizeof out->name);
        out->size = dlen;
        out->valid_size = (attr16 & (u32)FS_ATTR_DIR) ? 0 : vlen;
        out->first_clus = fclus;
        out->attr =
            ((attr16 & (u32)FS_ATTR_DIR) ? FS_ATTR_DIR : FS_ATTR_ARCHIVE) | FS_ATTR_READONLY;
        out->mtime = exro_dos_to_filetime(mtime_dos);
        out->no_fat = (flags & 0x02u) ? 1 : 0;
        *pos_io = pos;
        return 1;
    }
}

static int exro_name_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (exro_up((u8)*a) != exro_up((u8)*b)) {
            return 0;
        }

        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* Walk a volume-relative path ("\\dir\\file") and fill `out`.
   For root ("\\" or ""), sets is_dir with root_clus. Returns FS_OK or negative error. */
static int exro_walk(const ExRoVol *v, const char *rel, ExRoDirEnt *out)
{
    memset(out, 0, sizeof *out);
    out->first_clus = v->root_clus;
    out->attr = FS_ATTR_DIR | FS_ATTR_READONLY;
    out->no_fat = 0;
    out->size = 0;

    const char *p = rel ? rel : "";
    while (*p == '\\' || *p == '/') {
        p++;
    }

    if (!*p) {
        return FS_OK;
    }

    u32 dir_clus = v->root_clus;
    u8 dir_nf = 0;
    u64 dir_sz = 0;

    while (*p) {
        char comp[FS_NAME_MAX + 1];
        usize n = 0;
        while (*p && *p != '\\' && *p != '/') {
            if (n < FS_NAME_MAX) {
                comp[n++] = *p;
            }

            p++;
        }
        comp[n] = 0;
        while (*p == '\\' || *p == '/') {
            p++;
        }

        u64 pos = 0;
        u32 ci = 0, cl = dir_clus;
        ExRoDirEnt ent;
        int found = 0;
        while (exro_dir_next(v, dir_clus, dir_nf, dir_sz, &pos, &ent, &ci, &cl) > 0) {
            if (exro_name_eq(ent.name, comp)) {
                found = 1;
                break;
            }
        }

        if (!found) {
            return FS_ENOENT;
        }

        if (*p) {
            if (!(ent.attr & FS_ATTR_DIR)) {
                return FS_ENOTDIR;
            }

            dir_clus = ent.first_clus;
            dir_nf = ent.no_fat;
            dir_sz = ent.no_fat ? ent.size : 0;
        } else {
            *out = ent;
            return FS_OK;
        }
    }
    return FS_OK;
}

/* ------------------------------------------- Mounting & Hotplug */

static int exro_popcount8(u8 b)
{
    int c = 0;
    while (b) {
        b &= (u8)(b - 1u);
        c++;
    }
    return c;
}

static int exro_try_mount_part_locked(int disk_idx, u64 part_lba, u64 part_len, u8 *page)
{
    const DiskDev *d = disk_get(disk_idx);
    if (!d || !d->dev.present || !d->dev.block_size || d->dev.block_size > PAGE_SIZE) {
        return 0;
    }

    /* Skip active C: partition and any already-mounted external volume. */
    if (fs_is_active_part(disk_idx, part_lba)) {
        return 0;
    }

    for (int s = 0; s < EXRO_MAX_VOLS; s++) {
        if (s_vols[s].mounted && s_vols[s].disk_idx == disk_idx && s_vols[s].part_lba == part_lba) {
            return 0;
        }
    }

    int slot = -1;
    for (int s = 0; s < EXRO_MAX_VOLS; s++) {
        if (!s_vols[s].mounted) {
            slot = s;
            break;
        }
    }

    if (slot < 0) {
        return 0;
    }

    u32 bs = d->dev.block_size;

    if (part_lba >= d->dev.nblocks || part_len < 32 || part_len > d->dev.nblocks - part_lba) {
        return 0;
    }

    if (!disk_read_dev(disk_idx, part_lba, 1, page)) {
        return 0;
    }

    if (memcmp(page + 3, "EXFAT   ", 8) != 0 || page[510] != 0x55 || page[511] != 0xAA) {
        return 0;
    }

    u8 bps_sh = page[108], spc_sh = page[109], nfats = page[110];
    if (bps_sh < 9u || bps_sh > 12u || spc_sh > 25u || (u32)bps_sh + spc_sh > 25u) {
        return 0;
    }

    if (nfats != 1u && nfats != 2u) {
        return 0;
    }

    u32 bps = 1u << bps_sh;

    u32 boot_bytes = 12u * bps;
    if (boot_bytes % bs != 0 || (u64)boot_bytes > part_len * (u64)bs) {
        return 0;
    }

    u64 boot_pages = (boot_bytes + PAGE_SIZE - 1u) / PAGE_SIZE;

    u8 *boot_buf = (u8 *)pages_alloc(boot_pages, 1);
    if (!boot_buf) {
        return 0;
    }

    if (!disk_read_dev(disk_idx, part_lba, boot_bytes / bs, boot_buf)) {
        pages_free(boot_buf, boot_pages);
        return 0;
    }

    u32 sum = 0;
    for (u32 i = 0; i < 11u * bps; i++) {
        if (i != 106u && i != 107u && i != 112u) {
            sum = ((sum & 1u) ? 0x80000000u : 0u) + (sum >> 1) + boot_buf[i];
        }
    }
    u32 stored_sum = rd32(boot_buf + 11u * bps);
    pages_free(boot_buf, boot_pages);

    if (stored_sum != sum) {
        return 0;
    }

    u16 vflags = rd16(page + 106);
    u8 active_fat = (nfats == 2u && (vflags & 1u)) ? 1u : 0u;

    ExRoVol v;
    memset(&v, 0, sizeof v);
    v.disk_idx = disk_idx;
    v.disk_bs = bs;
    v.part_lba = part_lba;
    v.part_len = part_len;
    v.part_off = part_lba * (u64)bs;
    v.part_bytes = part_len * (u64)bs;
    v.bps = bps;
    v.spc = 1u << spc_sh;
    v.bpc = v.bps * v.spc;
    v.fat_len = rd32(page + 84);
    v.fat_off = rd32(page + 80) + (active_fat ? v.fat_len : 0u);
    v.heap_off = rd32(page + 88);
    v.cc = rd32(page + 92);
    v.root_clus = rd32(page + 96);
    v.serial = rd32(page + 100);

    if (v.cc < 2u || v.root_clus < 2u || v.root_clus >= v.cc + 2u) {
        return 0;
    }

    if (v.fat_len == 0 || (u64)v.fat_off * v.bps + (u64)v.fat_len * v.bps > v.part_bytes) {
        return 0;
    }

    if ((u64)v.fat_len * v.bps < ((u64)v.cc + 2ull) * 4ull) {
        return 0;
    }

    if ((u64)v.heap_off * v.bps + (u64)v.cc * v.bpc > v.part_bytes) {
        return 0;
    }

    v.total_bytes = (u64)v.cc * v.bpc;
    kstrlcpy(v.label, "EXFAT", sizeof v.label);

    /* Scan root dir metadata entries (0x83 Volume Label, 0x81 Allocation Bitmap). */
    u32 bm_clus = 0;
    u64 bm_len = 0;
    u64 pos = 0;
    u32 ci = 0, cl = v.root_clus;
    u8 e[32];
    for (int k = 0; k < 256; k++) {
        if (!exro_dir_read32(&v, v.root_clus, 0, 0, pos, e, &ci, &cl)) {
            break;
        }

        pos += 32;

        if (e[0] == 0x00u) {
            break;
        }

        if (e[0] == 0x83u && e[1] > 0) {
            u8 n = e[1] > 11 ? 11 : e[1];
            usize li = 0;
            for (u8 j = 0; j < n && li < sizeof(v.label) - 1; j++) {
                u16 ch = rd16(e + 2 + j * 2);
                v.label[li++] = (ch >= 32 && ch < 127) ? (char)ch : '_';
            }
            v.label[li] = 0;
        } else if (e[0] == 0x81u && (e[1] & 1u) == active_fat) {
            bm_clus = rd32(e + 20);
            bm_len = rd64(e + 24);
        }
    }

    /* If C: was refused due to ambiguous PETRAOS volumes, do not mount any PETRAOS volume here
     * either. */
    if (!fs_mounted() && kstricmp(v.label, "PETRAOS") == 0) {
        return 0;
    }

    /* Count free clusters from allocation bitmap using 64 KB reads so 1 TB+ USB drives mount fast.
     */
    u64 used_clus = 0;

    u64 want_bm = ((u64)v.cc + 7ull) / 8ull;
    if (bm_clus >= 2u && bm_clus < v.cc + 2u && bm_len >= want_bm) {
        u8 *bmbuf = (u8 *)pages_alloc(16, 1);
        if (bmbuf) {
            u64 rem = want_bm;
            u32 cur_cl = bm_clus;
            u64 cl_in = 0;
            while (rem > 0 && cur_cl >= 2u && cur_cl < v.cc + 2u) {
                u64 take = v.bpc - cl_in;
                if (take > 65536ull) {
                    take = 65536ull;
                }

                if (take > rem) {
                    take = rem;
                }

                if (!exro_dev_read(&v, exro_clus_off(&v, cur_cl) + cl_in, take, bmbuf)) {
                    break;
                }

                for (u64 b = 0; b < take; b++) {
                    u8 byte = bmbuf[b];

                    if (rem - b == 1 && (v.cc & 7u) != 0) {
                        byte &= (u8)((1u << (v.cc & 7u)) - 1u);
                    }

                    used_clus += (u64)exro_popcount8(byte);
                }
                rem -= take;
                cl_in += take;

                if (cl_in >= v.bpc) {
                    cl_in = 0;
                    cur_cl = exro_fat_next(&v, cur_cl);
                }
            }
            pages_free(bmbuf, 16);
        }
    }

    if (used_clus > v.cc) {
        used_clus = v.cc;
    }

    v.free_bytes = (u64)(v.cc - used_clus) * v.bpc;

    u32 next_gen = s_vols[slot].gen + 1u;
    if (!next_gen) {
        next_gen = 1u;
    }

    v.gen = next_gen;
    v.mounted = 1;
    s_vols[slot] = v;

    kprintf("exfat-ro: mounted %c: \"%s\" on %s (%llu MB, %llu MB free, read-only)\n", 'D' + slot,
            v.label, d->name, v.total_bytes >> 20, v.free_bytes >> 20);
    return 1;
}

void exfat_ro_probe(void)
{
    if (g_installer_mode) {
        return;
    }

    int nd = disk_count();
    if (!nd) {
        return;
    }

    u8 *page = (u8 *)pages_alloc(1, 1);
    if (!page) {
        return;
    }

    kmutex_lock(&g_exro);
    for (int i = 0; i < nd; i++) {
        const DiskDev *d = disk_get(i);
        if (!d || !d->dev.present || install_disk_is_claimed(i)) {
            continue;
        }

        FsPart parts[16];
        FsDiskTable tbl;
        int np = fs_scan_partitions_ex(i, parts, (int)ARRAY_LEN(parts), page, &tbl);
        for (int k = 0; k < np; k++) {
            exro_try_mount_part_locked(i, parts[k].lba, parts[k].len, page);
        }
    }
    kmutex_unlock(&g_exro);
    pages_free(page, 1);
}

void exfat_ro_on_disk_detach(int disk_idx)
{
    kmutex_lock(&g_exro);

    if (s_io_disk == disk_idx) {
        s_io_disk = -1;
    }

    for (int s = 0; s < EXRO_MAX_VOLS; s++) {
        if (s_vols[s].mounted && s_vols[s].disk_idx == disk_idx) {
            char lab[32];
            kstrlcpy(lab, s_vols[s].label, sizeof lab);
            s_vols[s].mounted = 0;

            if (!++s_vols[s].gen) {
                s_vols[s].gen = 1u;
            }

            kprintf("exfat-ro: unmounted %c: \"%s\" (disk unplugged)\n", 'D' + s, lab);
        }
    }
    kmutex_unlock(&g_exro);
}

/* ------------------------------------------- Public Read-Only VFS API */

u32 exfat_ro_drive_mask(void)
{
    u32 mask = 0;
    for (int s = 0; s < EXRO_MAX_VOLS; s++) {
        if (s_vols[s].mounted) {
            mask |= (1u << (('D' + s) - 'A'));
        }
    }
    return mask;
}

int exfat_ro_is_mounted(char letter)
{
    int idx = exro_vol_index(letter);
    return (idx >= 0 && s_vols[idx].mounted) ? 1 : 0;
}

int exfat_ro_label(char letter, char *out, usize cap)
{
    if (!out || !cap) {
        return 0;
    }

    out[0] = 0;

    int idx = exro_vol_index(letter);
    if (idx < 0) {
        return 0;
    }

    kmutex_lock(&g_exro);

    int ok = s_vols[idx].mounted;
    if (ok) {
        kstrlcpy(out, s_vols[idx].label, cap);
    }

    kmutex_unlock(&g_exro);
    return ok;
}

u32 exfat_ro_serial(char letter)
{
    int idx = exro_vol_index(letter);
    return (idx >= 0 && s_vols[idx].mounted) ? s_vols[idx].serial : 0;
}

int exfat_ro_is_removable(char letter)
{
    int idx = exro_vol_index(letter);
    if (idx < 0 || !s_vols[idx].mounted) {
        return 0;
    }

    const DiskDev *d = disk_get(s_vols[idx].disk_idx);
    return (d && kstrnicmp(d->name, "usb", 3) == 0) ? 1 : 0;
}

void exfat_ro_usage(char letter, u64 *total_bytes, u64 *free_bytes)
{
    int idx = exro_vol_index(letter);
    if (idx < 0 || !s_vols[idx].mounted) {
        if (total_bytes) {
            *total_bytes = 0;
        }

        if (free_bytes) {
            *free_bytes = 0;
        }

        return;
    }

    if (total_bytes) {
        *total_bytes = s_vols[idx].total_bytes;
    }

    if (free_bytes) {
        *free_bytes = s_vols[idx].free_bytes;
    }
}

void exfat_ro_list(void)
{
    struct {
        char letter;
        char label[32];
        char dname[16];
        u64 total_mb, free_mb;
    } snap[EXRO_MAX_VOLS];
    int n = 0;

    kmutex_lock(&g_exro);
    for (int s = 0; s < EXRO_MAX_VOLS; s++) {
        if (!s_vols[s].mounted) {
            continue;
        }

        const DiskDev *d = disk_get(s_vols[s].disk_idx);
        snap[n].letter = (char)('D' + s);
        kstrlcpy(snap[n].label, s_vols[s].label, sizeof snap[n].label);
        kstrlcpy(snap[n].dname, d ? d->name : "?", sizeof snap[n].dname);
        snap[n].total_mb = s_vols[s].total_bytes >> 20;
        snap[n].free_mb = s_vols[s].free_bytes >> 20;
        n++;
    }
    kmutex_unlock(&g_exro);

    for (int i = 0; i < n; i++) {
        kprintf("  %c: exFAT volume \"%s\" (%s, read-only), %llu MB, %llu MB free\n",
                snap[i].letter, snap[i].label, snap[i].dname, snap[i].total_mb, snap[i].free_mb);
    }
}

int exfat_ro_stat(char letter, const char *rel, FsStat *st)
{
    int idx = exro_vol_index(letter);
    if (idx < 0) {
        return FS_ENODEV;
    }

    kmutex_lock(&g_exro);

    if (!s_vols[idx].mounted) {
        kmutex_unlock(&g_exro);
        return FS_ENODEV;
    }

    ExRoDirEnt ent;
    int e = exro_walk(&s_vols[idx], rel, &ent);
    kmutex_unlock(&g_exro);

    if (e != FS_OK) {
        return e;
    }

    memset(st, 0, sizeof *st);
    st->size = (ent.attr & FS_ATTR_DIR) ? 0 : ent.size;
    st->attr = ent.attr;
    st->mtime = ent.mtime;
    kstrlcpy(st->name, ent.name, sizeof st->name);
    return FS_OK;
}

int exfat_ro_readdir(char letter, const char *dir, u64 *cookie, FsStat *st)
{
    int idx = exro_vol_index(letter);
    if (idx < 0 || !cookie || !st) {
        return FS_EINVAL;
    }

    const char *dpath = dir ? dir : "";
    kmutex_lock(&g_exro);

    if (!s_vols[idx].mounted) {
        kmutex_unlock(&g_exro);
        return FS_ENODEV;
    }

    u32 dclus;
    u8 dnf;
    u64 dsz;

    if (s_rd_vol == idx && s_rd_gen == s_vols[idx].gen && kstricmp(s_rd_path, dpath) == 0) {
        dclus = s_rd_clus;
        dnf = s_rd_nf;
        dsz = s_rd_size;
    } else {
        ExRoDirEnt dent;

        int e = exro_walk(&s_vols[idx], dpath, &dent);
        if (e != FS_OK) {
            kmutex_unlock(&g_exro);
            return e;
        }

        if (!(dent.attr & FS_ATTR_DIR)) {
            kmutex_unlock(&g_exro);
            return FS_ENOTDIR;
        }

        dclus = dent.first_clus;
        dnf = dent.no_fat;
        dsz = dent.no_fat ? dent.size : 0;

        if (kstrlen(dpath) < sizeof s_rd_path) {
            s_rd_vol = idx;
            s_rd_gen = s_vols[idx].gen;
            kstrlcpy(s_rd_path, dpath, sizeof s_rd_path);
            s_rd_clus = dclus;
            s_rd_nf = dnf;
            s_rd_size = dsz;
        }
    }

    u64 pos = *cookie;
    u32 ci = 0, cl = dclus;
    ExRoDirEnt ent;
    int r = exro_dir_next(&s_vols[idx], dclus, dnf, dsz, &pos, &ent, &ci, &cl);
    kmutex_unlock(&g_exro);

    if (r <= 0) {
        return r;
    }

    *cookie = pos;
    memset(st, 0, sizeof *st);
    st->size = (ent.attr & FS_ATTR_DIR) ? 0 : ent.size;
    st->attr = ent.attr;
    st->mtime = ent.mtime;
    kstrlcpy(st->name, ent.name, sizeof st->name);
    return 1;
}

int exfat_ro_open(char letter, const char *rel, ExRoFile **out)
{
    int idx = exro_vol_index(letter);
    if (idx < 0 || !out) {
        return FS_EINVAL;
    }

    *out = NULL;
    kmutex_lock(&g_exro);

    if (!s_vols[idx].mounted) {
        kmutex_unlock(&g_exro);
        return FS_ENODEV;
    }

    ExRoDirEnt ent;

    int e = exro_walk(&s_vols[idx], rel, &ent);
    if (e != FS_OK) {
        kmutex_unlock(&g_exro);
        return e;
    }

    if (ent.attr & FS_ATTR_DIR) {
        kmutex_unlock(&g_exro);
        return FS_EISDIR;
    }

    int fi = -1;
    for (int i = 0; i < EXRO_MAX_FILES; i++) {
        if (!s_files[i].used) {
            fi = i;
            break;
        }
    }

    if (fi < 0) {
        kmutex_unlock(&g_exro);
        return FS_ENOMEM;
    }

    ExRoFile *f = &s_files[fi];
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->vol_idx = idx;
    f->vol_gen = s_vols[idx].gen;
    f->first_clus = ent.first_clus;
    f->size = ent.size;
    f->valid_size = ent.valid_size;
    f->no_fat = ent.no_fat;
    f->cache_idx = 0;
    f->cache_clus = ent.first_clus;
    *out = f;
    kmutex_unlock(&g_exro);
    return FS_OK;
}

void exfat_ro_close(ExRoFile *f)
{
    if (!f) {
        return;
    }

    kmutex_lock(&g_exro);
    f->used = 0;
    kmutex_unlock(&g_exro);
}

u64 exfat_ro_size(ExRoFile *f) { return f ? f->size : 0; }

i64 exfat_ro_read(ExRoFile *f, u64 off, void *buf, u64 n)
{
    if (!f || !buf) {
        return FS_EINVAL;
    }

    if (off >= f->size || !n) {
        return 0;
    }

    if (n > f->size - off) {
        n = f->size - off;
    }

    kmutex_lock(&g_exro);

    if (!f->used || f->vol_idx < 0 || f->vol_idx >= EXRO_MAX_VOLS) {
        kmutex_unlock(&g_exro);
        return FS_ENODEV;
    }

    const ExRoVol *v = &s_vols[f->vol_idx];
    if (!v->mounted || v->gen != f->vol_gen) {
        kmutex_unlock(&g_exro);
        return FS_ENODEV;
    }

    u8 *dst = (u8 *)buf;
    u64 disk_n = off < f->valid_size ? (f->valid_size - off < n ? f->valid_size - off : n) : 0;
    u64 done = 0;
    while (done < disk_n) {
        u64 cur = off + done;
        u32 cidx = (u32)(cur / v->bpc);
        u32 in = (u32)(cur % v->bpc);

        if (cidx >= v->cc) {
            kmutex_unlock(&g_exro);
            return done ? (i64)done : FS_EIO;
        }

        u32 cl;
        u64 run_bytes;

        if (f->no_fat) {
            if (f->first_clus < 2u || f->first_clus + cidx >= v->cc + 2u) {
                kmutex_unlock(&g_exro);
                return done ? (i64)done : FS_EIO;
            }

            cl = f->first_clus + cidx;
            run_bytes = disk_n - done;

            u64 max_vol = (u64)(v->cc + 2u - cl) * v->bpc - in;
            if (run_bytes > max_vol) {
                run_bytes = max_vol;
            }
        } else {
            if (f->cache_clus >= 2u && cidx >= f->cache_idx) {
                cl = f->cache_clus;
                for (u32 i = f->cache_idx; i < cidx; i++) {
                    cl = exro_fat_next(v, cl);
                    if (cl == EOC) {
                        kmutex_unlock(&g_exro);
                        return done ? (i64)done : FS_EIO;
                    }
                }
            } else {
                cl = f->first_clus;
                for (u32 i = 0; i < cidx; i++) {
                    cl = exro_fat_next(v, cl);
                    if (cl == EOC) {
                        kmutex_unlock(&g_exro);
                        return done ? (i64)done : FS_EIO;
                    }
                }
            }

            f->cache_idx = cidx;
            f->cache_clus = cl;

            /* Coalesce consecutive FAT clusters into one read. */
            u32 run_clus = 1;
            u32 tail = cl;
            while ((u64)run_clus * v->bpc - in < disk_n - done && run_clus < 64u) {
                u32 nx = exro_fat_next(v, tail);
                if (nx != tail + 1u) {
                    break;
                }

                tail = nx;
                run_clus++;
            }

            run_bytes = (u64)run_clus * v->bpc - in;
            if (run_bytes > disk_n - done) {
                run_bytes = disk_n - done;
            }
        }

        if (!exro_dev_read(v, exro_clus_off(v, cl) + in, run_bytes, dst + done)) {
            kmutex_unlock(&g_exro);
            return done ? (i64)done : FS_EIO;
        }

        done += run_bytes;
    }

    if (done == disk_n && n > disk_n) {
        if (!disk_copy_out(dst + done, NULL, n - disk_n)) {
            kmutex_unlock(&g_exro);
            return done ? (i64)done : FS_EIO;
        }

        done = n;
    }

    kmutex_unlock(&g_exro);
    return (i64)done;
}
