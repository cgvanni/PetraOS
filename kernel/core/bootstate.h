/* bootstate.h -- shared installed-drive GPT layout and A/B boot-state contract.
 *
 * Single source of truth shared by:
 *   - boot/bootsel.c          (UEFI A/B boot selector on the Boot ESP)
 *   - kernel/fs/bootstate_io.inl (kernel boot-state reader and "mark good" writer)
 *   - apps/programs/installer.c and the Settings updater
 *
 * Installed drive GPT layout (1 MiB aligned, fresh random GUIDs per install):
 *   1. Boot     (260 MiB)  EFI System Partition, FAT32, holds only bootsel.efi as \EFI\BOOT\BOOTX64.EFI
 *   2. State    (1 MiB)    Raw partition (PETRA_STATE_TYPE_GUID), two 4 KB-spaced checksummed copies
 *   3. System A (512 MiB)  Microsoft Basic Data, ready-made 512B-sector FAT32 system image
 *   4. System B (512 MiB)  Microsoft Basic Data, ready-made 512B-sector FAT32 system image
 *   5. C:       (rest)     Microsoft Basic Data, exFAT volume labeled "PETRAOS"
 */
#pragma once

/* Standard fixed-width types when included outside kernel.h (e.g. boot/bootsel.c). */
#ifndef PETRA_BOOTSTATE_NO_TYPES
typedef unsigned char      bs_u8;
typedef unsigned short     bs_u16;
typedef unsigned int       bs_u32;
typedef unsigned long long bs_u64;
#endif

/* Installed drive layout constants (1 MiB aligned).
   260 MiB Boot ESP satisfies FAT32's 65,525-cluster minimum even on 4Kn drives.
   The ready-made system image uses 512-byte FAT32 sectors; the installer must
   refuse drives whose logical block size != PETRA_SYSTEM_SECTOR_SIZE until a
   4Kn system image is added. */
#define PETRA_PART_ALIGN_BYTES   (1ull << 20)
#define PETRA_BOOT_PART_MB       260ull
#define PETRA_STATE_PART_MB      1ull
#define PETRA_SYS_PART_MB        512ull
#define PETRA_MIN_DATA_MB        512ull
#define PETRA_MIN_INSTALL_MB     2048ull
#define PETRA_SYSTEM_SECTOR_SIZE 512u

/* PetraOS State partition GPT Type GUID: 50455452-414F-5353-5441-544500000001
   (stored in standard GPT mixed-endian 16-byte layout). */
#define PETRA_STATE_TYPE_GUID_BYTES \
    { 0x52, 0x54, 0x45, 0x50, 0x4F, 0x41, 0x53, 0x53, \
      0x54, 0x41, 0x54, 0x45, 0x00, 0x00, 0x00, 0x01 }

#define PETRA_BOOTSTATE_MAGIC    0x544F4F4241525450ull /* "PTRABOOT" */
#define PETRA_BOOTSTATE_VERSION  1u
#define PETRA_STATE_COPY_STRIDE  4096u                 /* Copy 0 at +0, Copy 1 at +4096 */
#define PETRA_STATE_MIN_BYTES    8192u

#define PETRA_SLOT_A             0u
#define PETRA_SLOT_B             1u
#define PETRA_SLOT_NONE          0xFFu

#define PETRA_SLOT_EMPTY         0u    /* no system image installed in this slot */
#define PETRA_SLOT_TRIAL         1u    /* newly installed/updated: decrement tries_left before boot */
#define PETRA_SLOT_GOOD          2u    /* confirmed running normally */
#define PETRA_SLOT_FAILED        3u    /* attempts ran out or UEFI LoadImage/StartImage failed */

#define PETRA_DEFAULT_TRIES      3u

#define PETRA_FAIL_NONE          0u
#define PETRA_FAIL_TRIES         1u    /* boot attempts ran out before desktop confirmed good */
#define PETRA_FAIL_LOAD          2u    /* UEFI LoadImage/StartImage failed or partition missing */

#define PETRA_MARK_GOOD_SEC      20u   /* seconds desktop must run normally before confirming trial */

typedef struct PetraSlotInfo {
    bs_u8  state;                      /* PETRA_SLOT_* */
    bs_u8  tries_left;                 /* remaining attempts when state == PETRA_SLOT_TRIAL */
    bs_u8  pad[6];
    bs_u8  part_guid[16];              /* GPT UniquePartitionGUID of System A or System B */
    char   version[32];                /* NUL-terminated version string (e.g. "0.6.0") */
} PetraSlotInfo;

typedef struct PetraBootState {
    bs_u64        magic;               /* PETRA_BOOTSTATE_MAGIC */
    bs_u32        version;             /* PETRA_BOOTSTATE_VERSION */
    bs_u32        reserved0;
    bs_u64        seq;                 /* monotonic generation counter (>= 1; higher valid copy wins) */
    bs_u8         active_slot;         /* PETRA_SLOT_A or PETRA_SLOT_B */
    bs_u8         last_failed_slot;    /* PETRA_SLOT_A, PETRA_SLOT_B, or PETRA_SLOT_NONE */
    bs_u8         pad1[2];
    bs_u32        last_failed_reason;  /* PETRA_FAIL_* */
    char          last_failed_ver[32]; /* NUL-terminated version string of last failed update */
    PetraSlotInfo slot[2];             /* [0] = System A, [1] = System B */
    bs_u8         reserved[332];
    bs_u32        crc32;               /* IEEE 802.3 CRC-32 over bytes [0 .. 507] */
} PetraBootState;

typedef char petra_chk_slotinfo_sz[sizeof(PetraSlotInfo) == 56 ? 1 : -1];
typedef char petra_chk_bootstate_sz[sizeof(PetraBootState) == 512 ? 1 : -1];

/* IEEE 802.3 CRC-32 (bitwise; tiny and table-free for both UEFI selector and kernel). */
static __inline bs_u32 petra_bootstate_crc32(const void *data, bs_u32 len)
{
    const bs_u8 *p = (const bs_u8 *)data;
    bs_u32 crc = 0xFFFFFFFFu;
    for (bs_u32 i = 0; i < len; i++) {
        crc ^= (bs_u32)p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static __inline int petra_guid_nonzero(const bs_u8 g[16])
{
    bs_u8 any = 0;
    for (int i = 0; i < 16; i++) any |= g[i];
    return any != 0;
}

static __inline int petra_bootstate_valid(const PetraBootState *st)
{
    if (!st) return 0;
    if (st->magic != PETRA_BOOTSTATE_MAGIC) return 0;
    if (st->version != PETRA_BOOTSTATE_VERSION) return 0;
    if (st->seq == 0) return 0;
    if (st->active_slot != PETRA_SLOT_A && st->active_slot != PETRA_SLOT_B) return 0;
    if (st->last_failed_slot != PETRA_SLOT_A && st->last_failed_slot != PETRA_SLOT_B &&
        st->last_failed_slot != PETRA_SLOT_NONE)
        return 0;
    for (int s = 0; s < 2; s++) {
        if (st->slot[s].state > PETRA_SLOT_FAILED) return 0;
    }
    bs_u32 expect = petra_bootstate_crc32(st, (bs_u32)(sizeof(PetraBootState) - sizeof(bs_u32)));
    return st->crc32 == expect;
}

static __inline void petra_bootstate_finalize(PetraBootState *st)
{
    st->magic = PETRA_BOOTSTATE_MAGIC;
    st->version = PETRA_BOOTSTATE_VERSION;
    st->reserved0 = 0;
    st->last_failed_ver[sizeof(st->last_failed_ver) - 1] = 0;
    st->slot[0].version[sizeof(st->slot[0].version) - 1] = 0;
    st->slot[1].version[sizeof(st->slot[1].version) - 1] = 0;
    st->crc32 = petra_bootstate_crc32(st, (bs_u32)(sizeof(PetraBootState) - sizeof(bs_u32)));
}

/* Given copy 0 and copy 1 from the State partition, return which copy is
   authoritative (0 or 1), or -1 if neither copy is valid. */
static __inline int petra_bootstate_pick(const PetraBootState *c0, const PetraBootState *c1)
{
    int v0 = petra_bootstate_valid(c0);
    int v1 = petra_bootstate_valid(c1);
    if (v0 && v1) return (c1->seq > c0->seq) ? 1 : 0;
    if (v0) return 0;
    if (v1) return 1;
    return -1;
}

static __inline int petra_slot_bootable(const PetraSlotInfo *s)
{
    if (!s || !petra_guid_nonzero(s->part_guid)) return 0;
    if (s->state == PETRA_SLOT_GOOD) return 1;
    if (s->state == PETRA_SLOT_TRIAL && s->tries_left > 0) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Installer drive service ABI (installer.exe <-> kernel)             */
/* ------------------------------------------------------------------ */
#define PETRA_INSTALL_MAX_DRIVES    16u
#define PETRA_INSTALL_MAX_PARTS     8u
#define PETRA_INSTALL_MAX_FW        8u
#define PETRA_INSTALL_MAX_IO_BYTES  (1u << 20) /* max 1 MiB per read/write call */

#define PETRA_BUS_UNKNOWN           0u
#define PETRA_BUS_NVME              1u
#define PETRA_BUS_SATA              2u
#define PETRA_BUS_USB               3u

#define PETRA_DRV_BOOT_DISK         (1u << 0)
#define PETRA_DRV_MOUNTED           (1u << 1)
#define PETRA_DRV_HAS_WINDOWS       (1u << 2)
#define PETRA_DRV_TOO_SMALL         (1u << 3)
#define PETRA_DRV_BAD_SECTOR        (1u << 4)
#define PETRA_DRV_CLAIMED           (1u << 5)
#define PETRA_DRV_UNREADABLE        (1u << 6)
#define PETRA_DRV_UNKNOWN_DATA      (1u << 7)

#define PETRA_PART_OTHER            0u
#define PETRA_PART_EFI              1u
#define PETRA_PART_WINDOWS          2u
#define PETRA_PART_RECOVERY         3u
#define PETRA_PART_PETRA            4u
#define PETRA_PART_MSR              5u

#define PETRA_INST_OK               0u
#define PETRA_INST_ERR_DENIED       1u
#define PETRA_INST_ERR_BOOT_DISK    2u
#define PETRA_INST_ERR_MOUNTED      3u
#define PETRA_INST_ERR_CHANGED      4u
#define PETRA_INST_ERR_TOO_SMALL    5u
#define PETRA_INST_ERR_BAD_SECTOR   6u
#define PETRA_INST_ERR_BOUNDS       7u
#define PETRA_INST_ERR_IO           8u
#define PETRA_INST_ERR_BUSY         9u
#define PETRA_INST_ERR_INVAL        10u

#define PETRA_POWER_SHUTDOWN        1u
#define PETRA_POWER_REBOOT          2u

#define PETRA_FW_KIND_GPU           1u
#define PETRA_FW_KIND_WIFI          2u

#define PETRA_FW_DEV_AMD_NAVI21     1u
#define PETRA_FW_DEV_AMD_PHOENIX    2u
#define PETRA_FW_DEV_AMD_PHOENIX2   3u
#define PETRA_FW_DEV_NV_GA102       4u
#define PETRA_FW_DEV_MTK_MT7922     5u
#define PETRA_FW_DEV_IWL_AX200      6u
#define PETRA_FW_DEV_IWL_AX201      7u

typedef struct PetraInstallPartAbi {
    bs_u64 start_lba;
    bs_u64 len_lba;
    bs_u32 kind;                    /* PETRA_PART_* */
    bs_u32 pad;
    char   label[32];
} PetraInstallPartAbi;

typedef struct PetraInstallDriveAbi {
    bs_u32 disk_idx;
    bs_u32 bus_kind;                /* PETRA_BUS_* */
    bs_u32 block_size;
    bs_u32 flags;                   /* PETRA_DRV_* */
    bs_u64 gen;                     /* monotonic attach generation */
    bs_u64 nblocks;
    bs_u32 sig_crc;                 /* CRC-32 of LBA 0 + LBA 1 at list time */
    bs_u32 part_count;              /* total partitions found on drive */
    bs_u32 shown_parts;             /* entries filled in parts[] (<= PETRA_INSTALL_MAX_PARTS) */
    bs_u32 pad;
    char   name[16];                /* e.g. "nvme0", "sata0", "usb0" */
    char   loc[24];                 /* e.g. "03:00.0 ns1", "00:1f.2 p0" */
    char   model[48];
    PetraInstallPartAbi parts[PETRA_INSTALL_MAX_PARTS];
} PetraInstallDriveAbi;

typedef struct PetraInstallClaimAbi {
    bs_u32 disk_idx;
    bs_u32 block_size;
    bs_u32 sig_crc;
    bs_u32 pad;
    bs_u64 gen;
    bs_u64 nblocks;
} PetraInstallClaimAbi;

typedef struct PetraInstallFwAbi {
    bs_u32 dev_id;                  /* PETRA_FW_DEV_* */
    bs_u32 kind;                    /* PETRA_FW_KIND_* */
    char   name[48];
    char   purpose[64];
    char   exact_file[48];          /* optional single required file under C:\PetraOS\firmware\ */
} PetraInstallFwAbi;

/* ------------------------------------------------------------------ */
/* Updater drive service ABI (settings.exe / updater.exe <-> kernel)  */
/* ------------------------------------------------------------------ */
#define PETRA_UPD_OK                0u
#define PETRA_UPD_ERR_DENIED        1u
#define PETRA_UPD_ERR_NOT_INST      2u
#define PETRA_UPD_ERR_BUSY          3u
#define PETRA_UPD_ERR_RANGE         4u
#define PETRA_UPD_ERR_IO            5u
#define PETRA_UPD_ERR_INVAL         6u
#define PETRA_UPD_ERR_STATE         7u

#define PETRA_UPD_ACT_GO_BACK       1u /* switch active_slot to spare GOOD slot */
#define PETRA_UPD_ACT_CANCEL        2u /* revert active_slot back to running slot */
#define PETRA_UPD_ACT_RETRY_FAILED  3u /* re-arm failed spare slot as TRIAL */
#define PETRA_UPD_ACT_CLEAR_FAILED  4u /* clear failed banner & mark failed slot EMPTY */
#define PETRA_UPD_ACT_REBOOT        5u /* flush C: and reboot */

typedef struct PetraUpdateInfoAbi {
    bs_u32        installed;        /* 1 = installed A/B drive, 0 = USB / live */
    bs_u32        block_size;       /* 512 */
    bs_u8         running_slot;     /* PETRA_SLOT_A/B or PETRA_SLOT_NONE */
    bs_u8         spare_slot;       /* PETRA_SLOT_A/B or PETRA_SLOT_NONE */
    bs_u8         active_slot;      /* PETRA_SLOT_A/B or PETRA_SLOT_NONE */
    bs_u8         last_failed_slot; /* PETRA_SLOT_A/B or PETRA_SLOT_NONE */
    bs_u32        last_failed_reason;
    bs_u64        seq;
    bs_u64        spare_bytes;      /* exact byte size of spare system partition */
    char          disk_name[16];
    char          last_failed_ver[32];
    PetraSlotInfo slot[2];
} PetraUpdateInfoAbi;
