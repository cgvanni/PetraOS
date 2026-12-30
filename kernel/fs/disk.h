/* disk.h -- storage: PCI, block drivers (NVMe, AHCI SATA, USB MSC), the exFAT
 * volume (C:), and read-only NTFS (W:). Implemented by pci.c, nvme.c, ahci.c,
 * xhci.c, exfat.c and ntfs.c.
 *
 * Rules for this code (see the machine model in kernel.h):
 *   - Kernel code is never preempted and never runs on two CPUs at once, so
 *     state needs no lock as long as the code does not block. Whatever
 *     blocks in the middle of an update (waiting for the disk) is guarded
 *     by a KMutex.
 *   - Wait with sched_sleep(), never sched_block(): a thread whose process
 *     has been killed must still finish its I/O and release its locks.
 *   - Buffers given to fs_read/fs_write must be kernel buffers (not raw user
 *     pointers; callers such as Win32 file I/O bounce user data through
 *     kernel buffers).
 *   - Buffers given to disk_read_dev and low-level block drivers may be user
 *     memory of the calling thread (any virtual address, any size, pages
 *     anywhere in physical memory). They are valid only in the calling
 *     thread: touch them from that thread, never from an interrupt handler.
 *     Memory from pages_alloc() is below 4 GB, physically contiguous and
 *     identity mapped (virtual == physical), so it can be handed to a device.
 *     A driver hands a user buffer to the device page by page
 *     (disk_dma_addr), pinned with vm_pin() while the device uses it, and
 *     stores into a user buffer only with disk_copy_out().
 */
#pragma once
#include "kernel.h"

/* Physical address for DMA of the byte at va in the current address space;
   0 if its page is not mapped. Kernel memory below 4 GB is identity mapped. */
static __inline u64 disk_dma_addr(const void *va)
{
    return (u64)va < USER_MIN ? (u64)va : vm_virt_to_phys(NULL, (u64)va);
}

/* Copy n bytes from src (zeros if src is NULL) to dst. A user page is
   written through the kernel mapping of its physical page, so a page that
   another thread of the process made read-only meanwhile does not fault.
   0 if a user page of dst is not mapped. */
static __inline int disk_copy_out(void *dst, const void *src, u64 n)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    if ((u64)d < USER_MIN || (u64)d >= USER_MAX) {
        if (s) memcpy(d, s, n);
        else memset(d, 0, n);
        return 1;
    }
    while (n) {
        u64 in = (u64)d & (PAGE_SIZE - 1), k = PAGE_SIZE - in, pa = vm_virt_to_phys(NULL, (u64)d);
        if (k > n) k = n;
        if (!pa) return 0;
        u8 *p = (u8 *)mm_phys_to_va(pa);
        if (s) {
            memcpy(p, s, k);
            s += k;
        } else {
            memset(p, 0, k);
        }
        d += k;
        n -= k;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* pci.c -- PCIe ECAM (ACPI MCFG) with legacy 0xCF8/0xCFC fallback      */
/* ------------------------------------------------------------------ */
#ifndef PCI_VENDOR_AMD
#define PCI_VENDOR_AMD          0x1002u
#endif
#ifndef PCI_VENDOR_NVIDIA
#define PCI_VENDOR_NVIDIA       0x10DEu
#endif
#ifndef PCI_VENDOR_INTEL
#define PCI_VENDOR_INTEL        0x8086u
#endif
#ifndef PCI_VENDOR_MEDIATEK
#define PCI_VENDOR_MEDIATEK     0x14C3u
#endif
#ifndef PCI_VENDOR_ITTIM
#define PCI_VENDOR_ITTIM        0x0E8Du
#endif

typedef struct PciDev {
    u16 seg;
    u8  bus, dev, fn;
    u16 vendor, device;
    u8  class_code, subclass, prog_if;
} PciDev;

void pci_init(void);                        /* parse ACPI MCFG and map ECAM; after mm_init */
u8   pci_read8(const PciDev *d, u32 off);
u16  pci_read16(const PciDev *d, u32 off);
u32  pci_read32(const PciDev *d, u32 off);
void pci_write16(const PciDev *d, u32 off, u16 v);
void pci_write32(const PciDev *d, u32 off, u32 v);
/* The index-th device (0 = first) with this class and subclass. 1 = found. */
int  pci_find_class(u8 class_code, u8 subclass, int index, PciDev *out);
/* The index-th device (0 = first) with this vendor ID. 1 = found. */
int  pci_find_vendor(u16 vendor, int index, PciDev *out);
/* Physical address of memory BAR `bar` (32 or 64 bit), 0 if it is absent or
   an I/O BAR. *size (may be NULL) gets its length in bytes. */
u64  pci_bar(const PciDev *d, int bar, u64 *size);
void pci_enable_mem(const PciDev *d);       /* memory decoding on, bus master off, INTx off */
void pci_enable(const PciDev *d);           /* memory decoding + bus master on, INTx off */
void pci_to_d0(const PciDev *d);            /* wake device from D1..D3hot to D0 (sleeps 10 ms if needed) */
int  pci_find_cap(const PciDev *d, u8 id);  /* legacy capability (0x40..0xFF), 0 = none */
int  pci_find_ext_cap(const PciDev *d, u16 id); /* PCIe extended capability (0x100..0xFFF), 0 = none */
/* PCIe Link Status (cap 0x10): *gen = 1..5, *width = 1..16. 1 = PCIe device. */
int  pci_link_info(const PciDev *d, u32 *gen, u32 *width);
/* PCIe Resizable BAR (ext cap 0x0015) for `bar`: *sup_mask = sizes (bit k = 2^k MB),
   *cur_mb = current BAR size in MB. 1 = resizable BAR entry found. */
int  pci_rebar_info(const PciDev *d, int bar, u32 *sup_mask, u32 *cur_mb);
int  pci_enable_msix(const PciDev *d, int entry, int vector);   /* 1 = ok, 0 = fail */
int  pci_enable_msi(const PciDev *d, int vector);               /* 1 = ok, 0 = fail */
/* Allocate a vector and attach MSI-X (entry 0) or MSI to `d`. Returns vector or -1. */
int  pci_setup_irq(const PciDev *d, void (*handler)(void *arg), void *arg);
void pci_list(void);                        /* shell command "lspci": one line per device */
void pci_list_verbose(void);                /* shell command "lspci -v": BARs, PCIe link, ReBAR */
void pci_list_irq(void);                    /* shell command "lspci -i": LAPIC, DMAR, MSI/MSI-X */
void pci_enum_all(void (*cb)(const PciDev *d, const char *cls_name, void *ctx), void *ctx);
void pci_quiesce_dma(void);                 /* kexec: stop bus-master DMA on storage/net/USB */

/* ------------------------------------------------------------------ */
/* Unified block devices: NVMe (nvme.c), AHCI SATA (ahci.c), USB MSC  */
/* ------------------------------------------------------------------ */
typedef struct BlockDev {
    int  present;
    u64  nblocks;                   /* logical blocks                    */
    u32  block_size;                /* bytes per logical block (512 or 4096) */
    char model[44];                 /* e.g. "QEMU NVMe Ctrl", NUL terminated */
} BlockDev;
extern BlockDev g_disk;             /* active disk; present = 0 if none  */

typedef struct DiskDev {
    char     name[16];              /* e.g. "nvme0", "sata0", "usb0"     */
    char     loc[24];               /* e.g. "00:02.0 ns1" or "port 0"    */
    BlockDev dev;
    void    *ctx;
    int (*read)(void *ctx, u64 lba, u64 count, void *buf);
    int (*write)(void *ctx, u64 lba, u64 count, const void *buf);
    int (*flush)(void *ctx);
} DiskDev;

/* Block device registry (exfat.c). Raw sector write routines are private to
 * exfat.c and hard-fenced to the mounted PETRAOS partition range. */
int  disk_register(const DiskDev *d);
int  disk_count(void);
const char *disk_active_name(void);
const DiskDev *disk_get(int index);
int  disk_read_dev(int index, u64 lba, u64 count, void *buf);
void disk_list(void);

/* Runtime hotplug hooks (called by xhci.c) */
void disk_mark_offline(int index);          /* non-blocking: mark disk dead immediately */
void disk_handle_detach(int index);         /* unmount C:/W: if backed by this disk & free slot */
int  disk_hotplug_ready(void);              /* 1 once disk_init() has finished */
void disk_probe_exfat(void);                /* re-probe for PETRAOS if C: is not mounted */

/* Storage drivers */
int  nvme_init_all(void);           /* probe all PCI NVMe controllers    */
int  ahci_init_all(void);           /* probe all PCI AHCI SATA controllers */
int  xhci_register_disks(void);     /* register newly attached USB MSC drives */

/* ------------------------------------------------------------------ */
/* exfat.c -- read/write exFAT volume labeled "PETRAOS" (C:)            */
/* (in a GPT or MBR partition, or directly on the whole disk)           */
/* ------------------------------------------------------------------ */
/* Paths are relative to the root of the volume: components separated by
   '\' or '/', an optional leading separator, "" or "\" = the root
   directory. Names are Latin-1 here and UTF-16 on disk, compared without
   regard to case, at most FS_NAME_MAX characters. "." and ".." are not
   supported. */
#define FS_NAME_MAX 255

enum {                              /* negative return values            */
    FS_OK = 0, FS_ENOENT = -1, FS_EEXIST = -2, FS_ENOSPC = -3, FS_EIO = -4, FS_EINVAL = -5,
    FS_ENOTDIR = -6, FS_EISDIR = -7, FS_ENOTEMPTY = -8, FS_EBUSY = -9, FS_ENOMEM = -10,
    FS_ENODEV = -11                 /* no volume mounted                 */
};

#define FS_ATTR_READONLY 0x01       /* the Win32 FILE_ATTRIBUTE_* values */
#define FS_ATTR_DIR      0x10
#define FS_ATTR_ARCHIVE  0x20

typedef struct FsStat {
    u64  size;
    u32  attr;                      /* FS_ATTR_*                         */
    u64  mtime;                     /* last write: Windows FILETIME (100 ns units since 1601-01-01), local time */
    char name[FS_NAME_MAX + 1];     /* the last component, as stored     */
} FsStat;

typedef struct FsFile FsFile;       /* an open file                      */

#define FS_O_WRITE  1               /* else read-only                    */
#define FS_O_CREATE 2               /* create it if it does not exist    */
#define FS_O_EXCL   4               /* with CREATE: fail (FS_EEXIST) if it exists */
#define FS_O_TRUNC  8               /* set its length to 0               */

/* Find the disk, read its partition table, mount the volume. Called once
   from a kernel thread during boot; may block. Prints one line about what
   it found (kprintf). Without a disk or volume every fs_* call returns
   FS_ENODEV. */
void disk_init(void);
int  disk_has_ntfs_candidate(void); /* 1 if an attached disk has an NTFS partition (no extra I/O) */
int  fs_mounted(void);
int  fs_is_active_part(int disk_idx, u64 part_lba); /* 1 if C: is mounted on (disk_idx, part_lba) */
const char *fs_label(void);         /* volume label, "" if none          */
void fs_usage(u64 *total_bytes, u64 *free_bytes);

/* All of the following return FS_OK (0) or a negative FS_E* code unless
   stated otherwise, and may block. The volume on disk is consistent
   whenever one of them has returned: no metadata is kept unwritten. */
int  fs_open(const char *path, u32 flags, FsFile **out);    /* not for directories (FS_EISDIR) */
FsFile *fs_dup(FsFile *f);                      /* duplicate open handle (same Node, no path lookup) */
void fs_mark_delete_on_close(FsFile *f, int on); /* set/clear delete-on-close on exact Node (FS-7) */
void fs_close(FsFile *f);
u64  fs_size(FsFile *f);
u64  fs_key(FsFile *f);                         /* unique volume key of an open file (0 if invalid) */
/* Read/write n bytes at byte offset off. `buf` must be a kernel buffer
   (not a raw user pointer). Return the number of bytes transferred
   (fs_read: less than n at the end of the file), or a negative error.
   fs_write extends the file as needed; a gap between the old end and off
   reads as zeros. Files may be larger than 4 GB. */
i64  fs_read(FsFile *f, u64 off, void *buf, u64 n);
i64  fs_write(FsFile *f, u64 off, const void *buf, u64 n);
int  fs_truncate(FsFile *f, u64 size);      /* shrink, or extend with zeros */
int  fs_truncate_checked(FsFile *f, u64 size, u64 (*min_size_cb)(u64 fkey));
int  fs_stat(const char *path, FsStat *st);
/* Enumerate a directory: start with *cookie = 0 and call until it returns
   0. Returns 1 and fills *st for each entry, 0 at the end, negative on error. */
int  fs_readdir(const char *dir, u64 *cookie, FsStat *st);
int  fs_mkdir(const char *path);
int  fs_remove(const char *path);           /* a file, or an empty directory; FS_EBUSY if open */
int  fs_rename(const char *from, const char *to);   /* also moves between directories; FS_EEXIST if `to` exists */
int  fs_sync(void);                         /* flush metadata cache and device write cache */
int  fs_sync_freeze(void);                  /* the same, and no thread can change C: afterwards (kexec) */
int  fs_sync_freeze_timeout(u32 timeout_ms);/* bounded-wait fs_sync_freeze (FS_EBUSY on lock timeout) */

/* ------------------------------------------------------------------ */
/* ntfs.c -- strictly read-only NTFS volume (mounted as W:)            */
/* ------------------------------------------------------------------ */
typedef struct NtfsFile NtfsFile;

int  ntfs_init(void);                       /* probe all disks read-only for NTFS; 1 if mounted */
int  ntfs_unmount(void);                    /* unmount W: and free NTFS buffers; 0 if files still open */
void ntfs_on_disk_detach(int disk_idx);     /* unmount W: if its backing disk is unplugged */
int  ntfs_mounted(void);
int  ntfs_disk_idx(void);                   /* disk index holding W:, or -1 if unmounted */
const char *ntfs_label(void);
const char *ntfs_disk_name(void);
void ntfs_usage(u64 *total_bytes, u64 *free_bytes);
int  ntfs_open(const char *path, NtfsFile **out);   /* strictly read-only; FS_EISDIR for dirs */
void ntfs_close(NtfsFile *f);
u64  ntfs_size(NtfsFile *f);
i64  ntfs_read(NtfsFile *f, u64 off, void *buf, u64 n);
int  ntfs_stat(const char *path, FsStat *st);
int  ntfs_readdir(const char *dir, u64 *cookie, FsStat *st);

/* ------------------------------------------------------------------ */
/* exfat_ro.c -- strictly read-only external exFAT volumes (D: .. K:) */
/* ------------------------------------------------------------------ */
typedef struct ExRoFile ExRoFile;

void exfat_ro_probe(void);                  /* probe non-C: exFAT partitions on all disks */
void exfat_ro_on_disk_detach(int disk_idx); /* unmount any D:..K: backed by unplugged disk */
u32  exfat_ro_drive_mask(void);             /* bitmask for GetLogicalDrives() */
int  exfat_ro_is_mounted(char letter);
int  exfat_ro_label(char letter, char *out, usize cap);
u32  exfat_ro_serial(char letter);
int  exfat_ro_is_removable(char letter);
void exfat_ro_usage(char letter, u64 *total_bytes, u64 *free_bytes);
void exfat_ro_list(void);
int  exfat_ro_stat(char letter, const char *rel, FsStat *st);
int  exfat_ro_readdir(char letter, const char *dir, u64 *cookie, FsStat *st);
int  exfat_ro_open(char letter, const char *rel, ExRoFile **out);
void exfat_ro_close(ExRoFile *f);
u64  exfat_ro_size(ExRoFile *f);
i64  exfat_ro_read(ExRoFile *f, u64 off, void *buf, u64 n);

/* ------------------------------------------------------------------ */
/* A/B boot-state tracking on installed drives (bootstate_io.inl)     */
/* ------------------------------------------------------------------ */
struct PetraBootState;
void disk_probe_bootstate(void);            /* re-probe boot disk State partition (late USB hotplug) */
int  bootstate_is_installed(void);          /* 1 if booted from installed A/B drive */
int  bootstate_needs_confirm(void);         /* 1 if current slot is TRIAL and needs mark-good */
int  bootstate_mark_good(void);             /* confirm current TRIAL slot GOOD in State partition */
int  bootstate_get(struct PetraBootState *out, int *slot_out, char disk_out[16]);

/* ------------------------------------------------------------------ */
/* Installer drive service (install_io.inl in exfat.c)                */
/* ------------------------------------------------------------------ */
struct PetraInstallDriveAbi;
struct PetraInstallClaimAbi;
int  install_disk_is_claimed(int idx);
void install_on_proc_exit(u32 pid);
int  install_list_drives(struct PetraInstallDriveAbi *out, int max_out);
u32  install_claim_drive(u32 owner_pid, const struct PetraInstallClaimAbi *req);
u32  install_read_blocks(u32 owner_pid, u64 lba, u64 count, void *kbuf);
u32  install_write_blocks(u32 owner_pid, u64 lba, u64 count, const void *kbuf);
u32  install_flush_drive(u32 owner_pid);
u32  install_release_drive(u32 owner_pid);

/* ------------------------------------------------------------------ */
/* A/B Updater drive service (update_io.inl in exfat.c)               */
/* ------------------------------------------------------------------ */
struct PetraUpdateInfoAbi;
void update_on_proc_exit(u32 pid);
int  update_get_info(struct PetraUpdateInfoAbi *out);
u32  update_write_spare(u32 owner_pid, u64 off_bytes, u64 len_bytes, const void *kbuf);
u32  update_read_spare(u32 owner_pid, u64 off_bytes, u64 len_bytes, void *kbuf);
u32  update_flush_spare(u32 owner_pid);
u32  update_commit(u32 owner_pid, const char *new_version);
u32  update_set_state(u32 action);
