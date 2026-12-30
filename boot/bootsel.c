/* bootsel.c -- minimal UEFI A/B boot selector for installed PetraOS drives.
 *
 * Installed as \EFI\BOOT\BOOTX64.EFI on the small FAT32 Boot EFI System Partition.
 * Finds the dual-copy checksummed State partition on its own physical disk,
 * picks System A or System B, decrements trial boot attempts before starting a
 * new system, and launches \EFI\BOOT\BOOTX64.EFI from that system partition via
 * LoadImage + StartImage so the kernel's li->DeviceHandle points at System A/B.
 *
 * Zero CRT, compiled with MSVC /O2 /GS- /Gs1048576 /Zl /subsystem:efi_application.
 */
#include "efi.h"
#include "bootstate.h"
#include <intrin.h>

#ifndef NULL
#define NULL ((void *)0)
#endif

static EFI_SYSTEM_TABLE *g_st;
static EFI_BOOT_SERVICES *g_bs;

static const EFI_GUID g_loaded_image_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static const EFI_GUID g_devpath_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static const EFI_GUID g_blockio_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
static const EFI_GUID g_sfs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;

static const bs_u8 g_state_type_guid[16] = PETRA_STATE_TYPE_GUID_BYTES;

/* ----------------------------------------------------------- tiny helpers */

static void bs_memcpy(void *dst, const void *src, UINTN n)
{
    __movsb((unsigned char *)dst, (const unsigned char *)src, n);
}

static void bs_memset(void *dst, bs_u8 v, UINTN n) { __stosb((unsigned char *)dst, v, n); }

/* Satisfy any compiler-generated struct-copy / zero-init calls under /O2. */
#pragma function(memcpy, memset)
void *memcpy(void *dst, const void *src, UINTN n)
{
    __movsb((unsigned char *)dst, (const unsigned char *)src, n);
    return dst;
}

void *memset(void *dst, int v, UINTN n)
{
    __stosb((unsigned char *)dst, (unsigned char)v, n);
    return dst;
}

static int bs_memcmp(const void *a, const void *b, UINTN n)
{
    const bs_u8 *pa = (const bs_u8 *)a;
    const bs_u8 *pb = (const bs_u8 *)b;
    for (UINTN i = 0; i < n; i++) {
        if (pa[i] != pb[i]) {
            return (int)pa[i] - (int)pb[i];
        }
    }
    return 0;
}

static bs_u16 rd16(const bs_u8 *p) { return (bs_u16)p[0] | ((bs_u16)p[1] << 8); }

static bs_u32 rd32(const bs_u8 *p)
{
    return (bs_u32)p[0] | ((bs_u32)p[1] << 8) | ((bs_u32)p[2] << 16) | ((bs_u32)p[3] << 24);
}

static bs_u64 rd64(const bs_u8 *p) { return (bs_u64)rd32(p) | ((bs_u64)rd32(p + 4) << 32); }

static void print(const CHAR16 *s)
{
    if (g_st && g_st->ConOut) {
        g_st->ConOut->OutputString(g_st->ConOut, s);
    }
}

static void print_hex(bs_u64 v)
{
    CHAR16 buf[20];
    int i = 19;
    buf[i] = 0;
    do {
        buf[--i] = L"0123456789ABCDEF"[v & 0xFu];
        v >>= 4;
    } while (v && i > 0);
    print(buf + i);
}

/* ----------------------------------------------------- device path helpers */

/* Inspect a device path:
   - *total_len: bytes before the End-Entire node (0x7F/0xFF).
   - *hd_off: byte offset of the last Hard Drive node (0x04/0x01), or 0xFFFFFFFF if none.
   - *hd_out: filled with the last Hard Drive node if found and non-NULL.
   Returns 1 if a valid End-Entire node was reached within 64 nodes. */
static int dp_inspect(const EFI_DEVICE_PATH_PROTOCOL *dp, UINTN *total_len, UINTN *hd_off,
                      EFI_HARDDRIVE_DEVICE_PATH *hd_out)
{
    if (!dp) {
        return 0;
    }

    const bs_u8 *base = (const bs_u8 *)dp;
    const bs_u8 *p = base;
    UINTN last_hd = 0xFFFFFFFFu;
    for (int step = 0; step < 64; step++) {
        bs_u8 type = p[0], sub = p[1];

        bs_u16 len = rd16(p + EFI_OFFSETOF(EFI_DEVICE_PATH_PROTOCOL, Length));
        if (len < (bs_u16)sizeof(EFI_DEVICE_PATH_PROTOCOL)) {
            return 0;
        }

        if (type == EFI_DP_TYPE_END && sub == EFI_DP_SUBTYPE_END_ENTIRE) {
            if (total_len) {
                *total_len = (UINTN)(p - base);
            }

            if (hd_off) {
                *hd_off = last_hd;
            }

            return 1;
        }

        if (type == EFI_DP_TYPE_MEDIA && sub == EFI_DP_SUBTYPE_HARDDRIVE &&
            len >= sizeof(EFI_HARDDRIVE_DEVICE_PATH)) {
            last_hd = (UINTN)(p - base);

            if (hd_out) {
                bs_memcpy(hd_out, p, sizeof(*hd_out));
            }
        }

        p += len;
    }
    return 0;
}

/* ---------------------------------------------------- state partition I/O */

typedef struct StateTarget {
    EFI_BLOCK_IO_PROTOCOL *bio;
    bs_u64 base_lba; /* 0 for logical partition handle; part_lba for whole-disk fallback */
    bs_u64 max_lbas; /* fence length in blocks */
    bs_u32 block_size;
} StateTarget;

static int state_read_copy(const StateTarget *st, int copy_idx, void *page4k)
{
    if (!st->bio || !st->block_size || (PETRA_STATE_COPY_STRIDE % st->block_size) != 0) {
        return 0;
    }

    bs_u64 blks = PETRA_STATE_COPY_STRIDE / st->block_size;

    bs_u64 off_lba = (bs_u64)(copy_idx ? 1u : 0u) * blks;
    if (off_lba + blks > st->max_lbas) {
        return 0;
    }

    EFI_STATUS s = st->bio->ReadBlocks(st->bio, st->bio->Media->MediaId, st->base_lba + off_lba,
                                       PETRA_STATE_COPY_STRIDE, page4k);
    return !EFI_ERROR(s);
}

static int state_write_copy(const StateTarget *st, int copy_idx, const PetraBootState *bs,
                            void *page4k)
{
    if (!st->bio || st->bio->Media->ReadOnly || !st->block_size ||
        (PETRA_STATE_COPY_STRIDE % st->block_size) != 0) {
        return 0;
    }

    bs_u64 blks = PETRA_STATE_COPY_STRIDE / st->block_size;

    bs_u64 off_lba = (bs_u64)(copy_idx ? 1u : 0u) * blks;
    if (off_lba + blks > st->max_lbas) {
        return 0;
    }

    bs_memset(page4k, 0, PETRA_STATE_COPY_STRIDE);
    bs_memcpy(page4k, bs, sizeof(*bs));

    EFI_STATUS s = st->bio->WriteBlocks(st->bio, st->bio->Media->MediaId, st->base_lba + off_lba,
                                        PETRA_STATE_COPY_STRIDE, page4k);
    if (EFI_ERROR(s)) {
        return 0;
    }

    EFI_STATUS fs = st->bio->FlushBlocks(st->bio);
    if (EFI_ERROR(fs) && fs != EFI_UNSUPPORTED) {
        return 0;
    }

    return 1;
}

/* Scan GPT on the whole-disk BlockIo handle to find the State partition's
   UniquePartitionGUID and LBA range. */
static int find_state_in_gpt(EFI_BLOCK_IO_PROTOCOL *disk_bio, void *page4k, bs_u8 guid_out[16],
                             bs_u64 *lba_out, bs_u64 *len_out)
{
    bs_u32 bs = disk_bio->Media->BlockSize;

    bs_u64 nblocks = disk_bio->Media->LastBlock + 1ull;
    if (bs < 512 || bs > 4096 || (bs & (bs - 1u)) != 0 || nblocks < 34) {
        return 0;
    }

    if (EFI_ERROR(disk_bio->ReadBlocks(disk_bio, disk_bio->Media->MediaId, 1, bs, page4k))) {
        return 0;
    }

    const bs_u8 *hdr = (const bs_u8 *)page4k;
    if (bs_memcmp(hdr, "EFI PART", 8) != 0) {
        return 0;
    }

    bs_u64 ent_lba = rd64(hdr + 72);
    bs_u32 ent_cnt = rd32(hdr + 80);
    bs_u32 ent_sz = rd32(hdr + 84);

    if (ent_cnt > 256u) {
        ent_cnt = 256u;
    }

    if (ent_sz < 128u || ent_sz > 4096u || (ent_sz & 7u) != 0 || ent_lba >= nblocks) {
        return 0;
    }

    bs_u64 cur_lba = 0xFFFFFFFFFFFFFFFFull;
    for (bs_u32 k = 0; k < ent_cnt; k++) {
        bs_u64 delta = (bs_u64)k * (bs_u64)ent_sz;
        bs_u64 lba = ent_lba + delta / bs;

        bs_u32 in = (bs_u32)(delta % bs);
        if (lba >= nblocks || in + 48u > bs) {
            continue;
        }

        if (lba != cur_lba) {
            if (EFI_ERROR(
                    disk_bio->ReadBlocks(disk_bio, disk_bio->Media->MediaId, lba, bs, page4k))) {
                return 0;
            }

            cur_lba = lba;
        }

        const bs_u8 *pt = (const bs_u8 *)page4k + in;
        if (bs_memcmp(pt, g_state_type_guid, 16) != 0) {
            continue;
        }

        bs_u64 first = rd64(pt + 32);

        bs_u64 last = rd64(pt + 40);
        if (!first || last < first || last >= nblocks) {
            continue;
        }

        bs_u64 plen = last - first + 1ull;
        if (plen * (bs_u64)bs < PETRA_STATE_MIN_BYTES) {
            continue;
        }

        bs_memcpy(guid_out, pt + 16, 16);
        *lba_out = first;
        *len_out = plen;
        return 1;
    }
    return 0;
}

/* Locate the State partition on the same physical disk (`parent_dp`, `parent_len`). */
static int locate_state_target(const bs_u8 *parent_dp, UINTN parent_len, void *page4k,
                               StateTarget *out)
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    bs_memset(out, 0, sizeof(*out));

    if (EFI_ERROR(g_bs->LocateHandleBuffer(ByProtocol, &g_blockio_guid, NULL, &count, &handles)) ||
        !handles || !count) {
        return 0;
    }

    EFI_BLOCK_IO_PROTOCOL *disk_bio = NULL;
    for (UINTN i = 0; i < count; i++) {
        EFI_BLOCK_IO_PROTOCOL *bio = NULL;
        EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
        UINTN dplen = 0, hdoff = 0;

        if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_blockio_guid, (void **)&bio)) || !bio ||
            !bio->Media) {
            continue;
        }

        if (bio->Media->LogicalPartition || !bio->Media->MediaPresent) {
            continue;
        }

        if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_devpath_guid, (void **)&dp)) || !dp) {
            continue;
        }

        if (!dp_inspect(dp, &dplen, &hdoff, NULL)) {
            continue;
        }

        if (dplen == parent_len && hdoff == 0xFFFFFFFFu &&
            bs_memcmp(dp, parent_dp, parent_len) == 0) {
            disk_bio = bio;
            break;
        }
    }

    int ok = 0;
    bs_u8 state_guid[16];

    bs_u64 state_lba = 0, state_len = 0;
    if (disk_bio && find_state_in_gpt(disk_bio, page4k, state_guid, &state_lba, &state_len)) {
        /* Prefer the logical partition BlockIo handle so UEFI itself fences I/O to State. */
        for (UINTN i = 0; i < count; i++) {
            EFI_BLOCK_IO_PROTOCOL *bio = NULL;
            EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
            EFI_HARDDRIVE_DEVICE_PATH hd;
            UINTN dplen = 0, hdoff = 0;

            if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_blockio_guid, (void **)&bio)) ||
                !bio || !bio->Media) {
                continue;
            }

            if (!bio->Media->LogicalPartition || !bio->Media->MediaPresent) {
                continue;
            }

            if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_devpath_guid, (void **)&dp)) || !dp) {
                continue;
            }

            if (!dp_inspect(dp, &dplen, &hdoff, &hd)) {
                continue;
            }

            if (hdoff == parent_len && bs_memcmp(dp, parent_dp, parent_len) == 0 &&
                hd.SignatureType == EFI_HD_SIG_GUID &&
                bs_memcmp(hd.Signature, state_guid, 16) == 0) {
                out->bio = bio;
                out->base_lba = 0;
                out->max_lbas = bio->Media->LastBlock + 1ull;
                out->block_size = bio->Media->BlockSize;
                ok = 1;
                break;
            }
        }

        /* Fallback if firmware did not instantiate a logical handle for a raw partition. */
        if (!ok) {
            out->bio = disk_bio;
            out->base_lba = state_lba;
            out->max_lbas = state_len;
            out->block_size = disk_bio->Media->BlockSize;
            ok = 1;
        }
    }

    g_bs->FreePool(handles);
    return ok;
}

/* Connect drivers recursively on the parent whole-disk handle (and any logical
   partition handles on that disk) so UEFI firmwares with Fast Boot instantiate
   SimpleFileSystem handles on System A and System B partitions. */
static void connect_parent_disk(const bs_u8 *parent_dp, UINTN parent_len)
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;

    if (!g_bs->ConnectController) {
        return;
    }

    if (EFI_ERROR(g_bs->LocateHandleBuffer(ByProtocol, &g_blockio_guid, NULL, &count, &handles)) ||
        !handles || !count) {
        return;
    }

    /* Connect the parent whole-disk controller first, then its logical partitions. */
    for (int pass = 0; pass < 2; pass++) {
        for (UINTN i = 0; i < count; i++) {
            EFI_BLOCK_IO_PROTOCOL *bio = NULL;
            EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
            UINTN dplen = 0, hdoff = 0;

            if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_blockio_guid, (void **)&bio)) ||
                !bio || !bio->Media) {
                continue;
            }

            if (!bio->Media->MediaPresent) {
                continue;
            }

            if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_devpath_guid, (void **)&dp)) || !dp) {
                continue;
            }

            if (!dp_inspect(dp, &dplen, &hdoff, NULL)) {
                continue;
            }

            if (pass == 0) {
                if (!bio->Media->LogicalPartition && dplen == parent_len && hdoff == 0xFFFFFFFFu &&
                    bs_memcmp(dp, parent_dp, parent_len) == 0) {
                    g_bs->ConnectController(handles[i], NULL, NULL, 1);
                }
            } else {
                if (bio->Media->LogicalPartition && hdoff == parent_len &&
                    bs_memcmp(dp, parent_dp, parent_len) == 0) {
                    g_bs->ConnectController(handles[i], NULL, NULL, 1);
                }
            }
        }
    }
    g_bs->FreePool(handles);
}

/* ----------------------------------------------------- child image launch */

/* Build <part_dp> + FilePath(\EFI\BOOT\BOOTX64.EFI) + End in `dp_buf` (4 KB),
   then LoadImage + StartImage. Returns EFI_SUCCESS only if child returned cleanly
   (in practice PetraOS never returns once ExitBootServices runs). */
static EFI_STATUS try_boot_handle(EFI_HANDLE self_image, EFI_HANDLE part_handle, bs_u8 *dp_buf)
{
    static const CHAR16 k_loader[] = L"\\EFI\\BOOT\\BOOTX64.EFI";
    EFI_DEVICE_PATH_PROTOCOL *part_dp = NULL;
    UINTN part_len = 0;

    EFI_STATUS s = g_bs->HandleProtocol(part_handle, &g_devpath_guid, (void **)&part_dp);
    if (EFI_ERROR(s) || !part_dp || !dp_inspect(part_dp, &part_len, NULL, NULL)) {
        return EFI_LOAD_ERROR;
    }

    UINTN path_bytes = sizeof(k_loader);

    UINTN fp_node_len = sizeof(EFI_DEVICE_PATH_PROTOCOL) + path_bytes;
    if (part_len + fp_node_len + sizeof(EFI_DEVICE_PATH_PROTOCOL) > 4096u) {
        return EFI_LOAD_ERROR;
    }

    bs_u8 *p = dp_buf;
    bs_memcpy(p, part_dp, part_len);
    p += part_len;

    p[0] = EFI_DP_TYPE_MEDIA;
    p[1] = EFI_DP_SUBTYPE_FILEPATH;
    p[2] = (bs_u8)(fp_node_len & 0xFFu);
    p[3] = (bs_u8)((fp_node_len >> 8) & 0xFFu);
    bs_memcpy(p + sizeof(EFI_DEVICE_PATH_PROTOCOL), k_loader, path_bytes);
    p += fp_node_len;

    p[0] = EFI_DP_TYPE_END;
    p[1] = EFI_DP_SUBTYPE_END_ENTIRE;
    p[2] = (bs_u8)sizeof(EFI_DEVICE_PATH_PROTOCOL);
    p[3] = 0u;

    EFI_HANDLE child = NULL;

    s = g_bs->LoadImage(0, self_image, (EFI_DEVICE_PATH_PROTOCOL *)dp_buf, NULL, 0, &child);
    if (EFI_ERROR(s) || !child) {
        /* LoadImage can return EFI_SECURITY_VIOLATION with a valid handle; unload it. */
        if (child && g_bs->UnloadImage) {
            g_bs->UnloadImage(child);
        }

        return EFI_ERROR(s) ? s : EFI_LOAD_ERROR;
    }

    /* Application images are unloaded by firmware when StartImage returns, so do
       not call UnloadImage(child) on a potentially freed handle afterward. */
    s = g_bs->StartImage(child, NULL, NULL);
    return EFI_ERROR(s) ? s : EFI_LOAD_ERROR;
}

static EFI_HANDLE find_sfs_by_guid(const bs_u8 *parent_dp, UINTN parent_len,
                                   const bs_u8 want_guid[16])
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;

    EFI_STATUS s = g_bs->LocateHandleBuffer(ByProtocol, &g_sfs_guid, NULL, &count, &handles);
    if (EFI_ERROR(s) || !handles || !count) {
        return NULL;
    }

    EFI_HANDLE match = NULL;
    for (UINTN i = 0; i < count; i++) {
        EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
        EFI_HARDDRIVE_DEVICE_PATH hd;
        UINTN dplen = 0, hdoff = 0;

        if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_devpath_guid, (void **)&dp)) || !dp) {
            continue;
        }

        if (!dp_inspect(dp, &dplen, &hdoff, &hd)) {
            continue;
        }

        if (hdoff == parent_len && bs_memcmp(dp, parent_dp, parent_len) == 0 &&
            hd.SignatureType == EFI_HD_SIG_GUID && bs_memcmp(hd.Signature, want_guid, 16) == 0) {
            match = handles[i];
            break;
        }
    }
    g_bs->FreePool(handles);
    return match;
}

/* Locate the SimpleFileSystem handle on the same physical disk matching `want_guid`
   and launch \EFI\BOOT\BOOTX64.EFI from it. If not connected yet (Fast Boot),
   connect controllers on the parent disk and retry once. */
static EFI_STATUS try_boot_guid(EFI_HANDLE self_image, const bs_u8 *parent_dp, UINTN parent_len,
                                const bs_u8 self_guid[16], const bs_u8 want_guid[16], bs_u8 *dp_buf,
                                int *did_connect)
{
    if (!petra_guid_nonzero(want_guid) || bs_memcmp(want_guid, self_guid, 16) == 0) {
        return EFI_LOAD_ERROR;
    }

    EFI_HANDLE match = find_sfs_by_guid(parent_dp, parent_len, want_guid);
    if (!match && !*did_connect) {
        *did_connect = 1;
        connect_parent_disk(parent_dp, parent_len);
        match = find_sfs_by_guid(parent_dp, parent_len, want_guid);
    }

    if (!match) {
        return EFI_LOAD_ERROR;
    }

    return try_boot_handle(self_image, match, dp_buf);
}

/* Emergency fallback if both State copies are unreadable (or all known slots failed):
   try any other FAT partition on the same physical disk. */
static EFI_STATUS emergency_boot_same_disk(EFI_HANDLE self_image, const bs_u8 *parent_dp,
                                           UINTN parent_len, const bs_u8 self_guid[16],
                                           bs_u8 *dp_buf, int *did_connect)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        EFI_HANDLE *handles = NULL;

        UINTN count = 0;
        if (!EFI_ERROR(g_bs->LocateHandleBuffer(ByProtocol, &g_sfs_guid, NULL, &count, &handles)) &&
            handles && count) {
            for (UINTN i = 0; i < count; i++) {
                EFI_DEVICE_PATH_PROTOCOL *dp = NULL;
                EFI_HARDDRIVE_DEVICE_PATH hd;
                UINTN dplen = 0, hdoff = 0;

                if (EFI_ERROR(g_bs->HandleProtocol(handles[i], &g_devpath_guid, (void **)&dp)) ||
                    !dp) {
                    continue;
                }

                if (!dp_inspect(dp, &dplen, &hdoff, &hd)) {
                    continue;
                }

                if (hdoff == parent_len && bs_memcmp(dp, parent_dp, parent_len) == 0 &&
                    hd.SignatureType == EFI_HD_SIG_GUID &&
                    bs_memcmp(hd.Signature, self_guid, 16) != 0) {
                    EFI_STATUS s = try_boot_handle(self_image, handles[i], dp_buf);
                    if (!EFI_ERROR(s)) {
                        g_bs->FreePool(handles);
                        return EFI_SUCCESS;
                    }
                }
            }
            g_bs->FreePool(handles);
        }

        if (*did_connect) {
            break;
        }

        *did_connect = 1;
        connect_parent_disk(parent_dp, parent_len);
    }
    return EFI_LOAD_ERROR;
}

/* Mark a failing TRIAL slot FAILED and switch active_slot ONLY if the other slot
   is bootable. Never persist FAILED when there is no fallback slot to boot. */
static int record_slot_failure(PetraBootState *st, bs_u8 slot, bs_u32 reason)
{
    bs_u8 other = (bs_u8)(slot ^ 1u);
    if (!petra_slot_bootable(&st->slot[other])) {
        return 0;
    }

    st->slot[slot].state = PETRA_SLOT_FAILED;
    st->slot[slot].tries_left = 0;
    st->last_failed_slot = slot;
    st->last_failed_reason = reason;
    bs_memcpy(st->last_failed_ver, st->slot[slot].version, sizeof(st->last_failed_ver));
    st->active_slot = other;
    return 1;
}

static int commit_state(const StateTarget *target, PetraBootState *st, int *write_copy,
                        void *page4k)
{
    st->seq++;
    petra_bootstate_finalize(st);

    if (state_write_copy(target, *write_copy, st, page4k)) {
        *write_copy ^= 1;
        return 1;
    }

    return 0;
}

/* Write and flush the new record to the non-authoritative copy first, then mirror
   the identical flushed record to the other copy so both stay in sync. */
static int commit_state_both(const StateTarget *target, PetraBootState *st, int *write_copy,
                             void *page4k)
{
    if (!commit_state(target, st, write_copy, page4k)) {
        return 0;
    }

    /* First copy is already durable on disk; mirror to the other copy. */
    state_write_copy(target, *write_copy, st, page4k);
    return 1;
}

/* ----------------------------------------------------------- entry point */

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    g_st = st;
    g_bs = st->BootServices;
    g_bs->SetWatchdogTimer(0, 0, 0, NULL);

    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    EFI_DEVICE_PATH_PROTOCOL *self_dp = NULL;
    EFI_HARDDRIVE_DEVICE_PATH self_hd;
    UINTN self_len = 0, parent_len = 0;

    if (EFI_ERROR(g_bs->HandleProtocol(image, &g_loaded_image_guid, (void **)&li)) || !li ||
        EFI_ERROR(g_bs->HandleProtocol(li->DeviceHandle, &g_devpath_guid, (void **)&self_dp)) ||
        !self_dp || !dp_inspect(self_dp, &self_len, &parent_len, &self_hd) ||
        parent_len == 0xFFFFFFFFu || self_hd.SignatureType != EFI_HD_SIG_GUID) {
        print(L"PetraOS boot selector: cannot identify boot drive\r\n");
        g_bs->Stall(3000000);
        return EFI_LOAD_ERROR;
    }

    /* Two 4 KB aligned pages: page0 for BlockIo I/O, page1 for child DevicePath. */
    EFI_PHYSICAL_ADDRESS io_pa = 0, dp_pa = 0;
    if (EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, 1, &io_pa)) ||
        EFI_ERROR(g_bs->AllocatePages(AllocateAnyPages, EfiLoaderData, 1, &dp_pa))) {
        print(L"PetraOS boot selector: out of memory\r\n");
        g_bs->Stall(3000000);
        return EFI_LOAD_ERROR;
    }

    bs_u8 *io_buf = (bs_u8 *)(UINTN)io_pa;
    bs_u8 *dp_buf = (bs_u8 *)(UINTN)dp_pa;
    int did_connect = 0;

    StateTarget target;
    int have_state = locate_state_target((const bs_u8 *)self_dp, parent_len, io_buf, &target);

    PetraBootState c0, c1, state;
    bs_memset(&c0, 0, sizeof(c0));
    bs_memset(&c1, 0, sizeof(c1));
    int win = -1;

    if (have_state) {
        if (state_read_copy(&target, 0, io_buf)) {
            bs_memcpy(&c0, io_buf, sizeof(c0));
        }

        if (state_read_copy(&target, 1, io_buf)) {
            bs_memcpy(&c1, io_buf, sizeof(c1));
        }

        win = petra_bootstate_pick(&c0, &c1);
    }

    if (win < 0) {
        print(L"PetraOS boot selector: boot state unreadable, trying emergency fallback\r\n");
        emergency_boot_same_disk(image, (const bs_u8 *)self_dp, parent_len, self_hd.Signature,
                                 dp_buf, &did_connect);
        print(L"PetraOS boot selector: no bootable system partition found\r\n");
        g_bs->Stall(5000000);
        return EFI_LOAD_ERROR;
    }

    state = (win == 0) ? c0 : c1;
    int write_copy = 1 - win;

    /* If the active slot was on trial and has exhausted its boot attempts,
       mark it failed and switch to the other slot ONLY if the other slot is
       bootable (never brick a single-slot install). */
    bs_u8 primary = state.active_slot & 1u;
    if (state.slot[primary].state == PETRA_SLOT_TRIAL && state.slot[primary].tries_left == 0) {
        if (record_slot_failure(&state, primary, PETRA_FAIL_TRIES)) {
            commit_state_both(&target, &state, &write_copy, io_buf);
        }
    }

    bs_u8 order[2];
    order[0] = state.active_slot & 1u;
    order[1] = (bs_u8)(order[0] ^ 1u);

    for (int i = 0; i < 2; i++) {
        bs_u8 cand = order[i];
        bs_u8 other = (bs_u8)(cand ^ 1u);

        if (!petra_slot_bootable(&state.slot[cand])) {
            continue;
        }

        bs_u8 was_state = state.slot[cand].state;

        /* Decrement remaining attempts on disk BEFORE starting a trial system so
           a crash or power cut during boot consumes an attempt. If the State write
           fails and the other slot is GOOD, prefer the GOOD slot instead of
           booting an uncounted trial. */
        if (was_state == PETRA_SLOT_TRIAL) {
            PetraBootState next = state;
            next.slot[cand].tries_left--;

            if (commit_state(&target, &next, &write_copy, io_buf)) {
                state = next;
            } else if (state.slot[other].state == PETRA_SLOT_GOOD &&
                       petra_guid_nonzero(state.slot[other].part_guid)) {
                print(L"PetraOS boot selector: cannot update boot state, preferring GOOD slot\r\n");
                continue;
            }
        }

        EFI_STATUS s = try_boot_guid(image, (const bs_u8 *)self_dp, parent_len, self_hd.Signature,
                                     state.slot[cand].part_guid, dp_buf, &did_connect);
        /* Reaching here means LoadImage or StartImage failed. Never demote a
           GOOD slot on disk (a transient error or Esc on fatal() must not brick
           it), and never persist FAILED for a TRIAL slot unless the other slot
           is bootable. */
        print(L"PetraOS boot selector: slot ");
        print(cand == PETRA_SLOT_A ? L"A" : L"B");
        print(L" failed to start (status 0x");
        print_hex(s);
        print(L")\r\n");

        if (was_state == PETRA_SLOT_TRIAL && record_slot_failure(&state, cand, PETRA_FAIL_LOAD)) {
            commit_state_both(&target, &state, &write_copy, io_buf);
        }
    }

    /* Last resort: try any non-EMPTY slot with a valid GUID (GOOD first, then
       TRIAL/FAILED), ignoring tries_left and without modifying State. This keeps
       single-slot installs and transient-error recoveries bootable. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < 2; i++) {
            bs_u8 cand = order[i];

            const PetraSlotInfo *si = &state.slot[cand];
            if (si->state == PETRA_SLOT_EMPTY || !petra_guid_nonzero(si->part_guid)) {
                continue;
            }

            if (pass == 0 && si->state != PETRA_SLOT_GOOD) {
                continue;
            }

            if (pass == 1 && si->state == PETRA_SLOT_GOOD) {
                continue;
            }

            try_boot_guid(image, (const bs_u8 *)self_dp, parent_len, self_hd.Signature,
                          si->part_guid, dp_buf, &did_connect);
        }
    }

    emergency_boot_same_disk(image, (const bs_u8 *)self_dp, parent_len, self_hd.Signature, dp_buf,
                             &did_connect);

    print(L"PetraOS boot selector: neither system slot could be started\r\n");
    g_bs->Stall(5000000);
    return EFI_LOAD_ERROR;
}
