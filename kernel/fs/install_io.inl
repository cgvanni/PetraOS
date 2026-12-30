/* install_io.inl -- narrow kernel raw-drive service for the installer.
 * Included once by kernel/fs/exfat.c so all block writes stay static inside
 * exfat.c (RULES.md 3.1).
 *
 * Security invariants:
 *   - Only active when g_installer_mode != 0 (PETRA_INSTALL marker on boot ESP).
 *   - Syscall entry points additionally require TRUST_CAP_INSTALLER (authentic
 *     ramdisk installer.exe, untainted).
 *   - Refuses the boot disk, any disk holding a mounted volume (C: or W:),
 *     any drive smaller than PETRA_MIN_INSTALL_MB, any non-512B logical sector
 *     drive, any LBA outside the claimed drive, and any drive whose attach
 *     generation, size, or LBA 0/1 fingerprint changed since listing.
 *   - Claim is automatically released on process exit or disk detach.
 */

static int s_install_claimed_disk = -1;
static u64 s_install_claimed_gen;
static u32 s_install_claim_owner;

static const u8 s_guid_efi_sys[16] = {0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
                                      0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B};
static const u8 s_guid_msr[16] = {0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D,
                                  0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE};
static const u8 s_guid_win_re[16] = {0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D,
                                     0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC};

int install_disk_is_claimed(int idx)
{
    return (s_install_claimed_disk >= 0 && idx == s_install_claimed_disk) ? 1 : 0;
}

static void install_on_disk_detach_locked(int idx)
{
    if (s_install_claimed_disk == idx) {
        s_install_claimed_disk = -1;
        s_install_claimed_gen = 0;
        s_install_claim_owner = 0;
    }
}

void install_on_proc_exit(u32 pid)
{
    if (!pid) {
        return;
    }

    kmutex_lock(&g_fs);

    if (s_install_claimed_disk >= 0 && s_install_claim_owner == pid) {
        s_install_claimed_disk = -1;
        s_install_claimed_gen = 0;
        s_install_claim_owner = 0;
    }

    kmutex_unlock(&g_fs);
}

static int install_is_mounted_disk_locked(int idx)
{
    if (idx < 0 || idx >= s_nall_disks) {
        return 0;
    }

    if (g_mounted && idx == s_active_disk) {
        return 1;
    }

    if (ntfs_disk_idx() == idx) {
        return 1;
    }

    return 0;
}

static int install_is_boot_disk_locked(int idx, u8 *page)
{
    if (idx < 0 || idx >= s_nall_disks) {
        return 0;
    }

    if (idx == s_active_disk && g_mounted) {
        return 1;
    }

    if (g_boot.boot_part_type != EFI_HD_SIG_MBR && g_boot.boot_part_type != EFI_HD_SIG_GUID) {
        return 0;
    }

    FsPart parts[16];
    FsDiskTable tbl;
    int np = fs_scan_partitions_ex(idx, parts, (int)ARRAY_LEN(parts), page, &tbl);
    return fs_table_matches_boot_part(&tbl, parts, np, g_boot.boot_part_type, g_boot.boot_part_sig,
                                      g_boot.boot_part_lba, g_boot.boot_part_len)
               ? 1
               : 0;
}

static u32 install_bus_kind(const char *name)
{
    if (!name) {
        return PETRA_BUS_UNKNOWN;
    }

    if (kstrnicmp(name, "nvme", 4) == 0) {
        return PETRA_BUS_NVME;
    }

    if (kstrnicmp(name, "sata", 4) == 0) {
        return PETRA_BUS_SATA;
    }

    if (kstrnicmp(name, "usb", 3) == 0) {
        return PETRA_BUS_USB;
    }

    return PETRA_BUS_UNKNOWN;
}

/* Compute CRC-32 over LBA 0 and LBA 1 of disk `idx` to detect drive changes. */
static int install_disk_sig_crc_locked(int idx, u8 *page, u32 *out_crc)
{
    const DiskDev *d = &s_all_disks[idx];

    u32 bs = d->dev.block_size;
    if (!d->dev.present || !bs || bs > PAGE_SIZE || d->dev.nblocks < 2) {
        return 0;
    }

    u32 crc = 0xFFFFFFFFu;
    for (u64 lba = 0; lba < 2; lba++) {
        if (!disk_read_dev(idx, lba, 1, page)) {
            return 0;
        }

        for (u32 i = 0; i < bs; i++) {
            crc ^= (u32)page[i];
            for (int b = 0; b < 8; b++) {
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
            }
        }
    }
    *out_crc = ~crc;
    return 1;
}

int install_list_drives(PetraInstallDriveAbi *out, int max_out)
{
    if (!out || max_out <= 0) {
        return 0;
    }

    u8 *page = (u8 *)pages_alloc(1, 1);
    if (!page) {
        return 0;
    }

    int n = 0;
    kmutex_lock(&g_fs);
    for (int i = 0; i < s_nall_disks && n < max_out; i++) {
        const DiskDev *d = &s_all_disks[i];
        if (!d->dev.present) {
            continue;
        }

        PetraInstallDriveAbi *e = &out[n];
        memset(e, 0, sizeof *e);
        e->disk_idx = (u32)i;
        e->bus_kind = install_bus_kind(d->name);
        e->block_size = d->dev.block_size;
        e->gen = s_disk_gen[i];
        e->nblocks = d->dev.nblocks;
        kstrlcpy(e->name, d->name, sizeof e->name);
        kstrlcpy(e->loc, d->loc, sizeof e->loc);
        kstrlcpy(e->model, d->dev.model, sizeof e->model);

        u32 flags = 0;

        if (install_is_boot_disk_locked(i, page)) {
            flags |= PETRA_DRV_BOOT_DISK;
        }

        if (install_is_mounted_disk_locked(i)) {
            flags |= PETRA_DRV_MOUNTED;
        }

        if (d->dev.block_size != PETRA_SYSTEM_SECTOR_SIZE) {
            flags |= PETRA_DRV_BAD_SECTOR;
        }

        u64 total_bytes = (d->dev.block_size && d->dev.nblocks <= (~0ull / d->dev.block_size))
                              ? d->dev.nblocks * (u64)d->dev.block_size
                              : 0;
        if (total_bytes < (PETRA_MIN_INSTALL_MB << 20)) {
            flags |= PETRA_DRV_TOO_SMALL;
        }

        if (s_install_claimed_disk == i) {
            flags |= PETRA_DRV_CLAIMED;
        }

        u32 sig_crc = 0;
        int sig_ok = install_disk_sig_crc_locked(i, page, &sig_crc);
        e->sig_crc = sig_crc;

        if (!sig_ok) {
            flags |= PETRA_DRV_UNREADABLE;
        }

        FsPart parts[16];
        FsDiskTable tbl;
        int np = fs_scan_partitions_ex(i, parts, (int)ARRAY_LEN(parts), page, &tbl);

        if (tbl.read_err) {
            flags |= PETRA_DRV_UNREADABLE;
        }

        /* Count only real partitions (not the whole-disk fallback when superfloppy). */
        int real_parts = 0;
        for (int k = 0; k < np; k++) {
            if (parts[k].lba == 0 && tbl.kind == 0) {
                continue;
            }

            real_parts++;
            u32 pkind = PETRA_PART_OTHER;
            const char *plabel = "Partition";

            if (tbl.kind == 2) {
                if (memcmp(parts[k].type_guid, s_guid_efi_sys, 16) == 0) {
                    pkind = PETRA_PART_EFI;
                    plabel = "EFI";
                } else if (memcmp(parts[k].type_guid, s_guid_msr, 16) == 0) {
                    pkind = PETRA_PART_MSR;
                    plabel = "MSR";
                } else if (memcmp(parts[k].type_guid, s_guid_win_re, 16) == 0) {
                    pkind = PETRA_PART_RECOVERY;
                    plabel = "Recovery";
                } else if (memcmp(parts[k].type_guid, s_bs_type_guid, 16) == 0) {
                    pkind = PETRA_PART_PETRA;
                    plabel = "PetraOS State";
                }
            }

            if (pkind == PETRA_PART_OTHER && d->dev.block_size && d->dev.block_size <= PAGE_SIZE &&
                parts[k].lba < d->dev.nblocks && disk_read_dev(i, parts[k].lba, 1, page)) {
                if (memcmp(page + 3, "NTFS    ", 8) == 0) {
                    pkind = PETRA_PART_WINDOWS;
                    plabel = "Windows";
                    flags |= PETRA_DRV_HAS_WINDOWS;
                } else if (memcmp(page + 3, "-FVE-FS-", 8) == 0) {
                    pkind = PETRA_PART_WINDOWS;
                    plabel = "Windows (BitLocker)";
                    flags |= PETRA_DRV_HAS_WINDOWS;
                } else if (memcmp(page + 3, "EXFAT   ", 8) == 0) {
                    pkind = PETRA_PART_PETRA;
                    plabel = "exFAT";
                }
            }

            if (e->shown_parts < PETRA_INSTALL_MAX_PARTS && pkind != PETRA_PART_MSR) {
                PetraInstallPartAbi *pe = &e->parts[e->shown_parts++];
                pe->start_lba = parts[k].lba;
                pe->len_lba = parts[k].len;
                pe->kind = pkind;
                kstrlcpy(pe->label, plabel, sizeof pe->label);
            }
        }

        /* If no partition table was parsed, check LBA 0..2 (covers MBR, GPT, LUKS,
           FAT, ext4 superblock at byte 1024) so non-empty drives aren't called "Empty". */
        if (real_parts == 0 && !(flags & PETRA_DRV_UNREADABLE) && d->dev.block_size &&
            d->dev.block_size <= PAGE_SIZE) {
            int any_nz = 0;
            u64 check_lbas = d->dev.nblocks < 3 ? d->dev.nblocks : 3;
            for (u64 lba = 0; lba < check_lbas && !any_nz; lba++) {
                if (!disk_read_dev(i, lba, 1, page)) {
                    flags |= PETRA_DRV_UNREADABLE;
                    break;
                }

                for (u32 b = 0; b < d->dev.block_size; b++) {
                    if (page[b] != 0) {
                        any_nz = 1;
                        break;
                    }
                }
            }

            if (any_nz && !(flags & PETRA_DRV_UNREADABLE)) {
                flags |= PETRA_DRV_UNKNOWN_DATA;
            }
        }

        e->part_count = (u32)real_parts;
        e->flags = flags;
        n++;
    }
    kmutex_unlock(&g_fs);
    pages_free(page, 1);
    return n;
}

u32 install_claim_drive(u32 owner_pid, const PetraInstallClaimAbi *req)
{
    if (!g_installer_mode || !owner_pid || !req) {
        return PETRA_INST_ERR_DENIED;
    }

    u8 *page = (u8 *)pages_alloc(1, 1);
    if (!page) {
        return PETRA_INST_ERR_IO;
    }

    u32 rc = PETRA_INST_OK;
    kmutex_lock(&g_fs);

    if (s_install_claimed_disk >= 0) {
        rc = PETRA_INST_ERR_BUSY;
    } else if (req->disk_idx >= (u32)s_nall_disks) {
        rc = PETRA_INST_ERR_CHANGED;
    } else {
        int idx = (int)req->disk_idx;

        const DiskDev *d = &s_all_disks[idx];
        if (!d->dev.present || s_disk_gen[idx] != req->gen || d->dev.nblocks != req->nblocks ||
            d->dev.block_size != req->block_size) {
            rc = PETRA_INST_ERR_CHANGED;
        } else if (install_is_boot_disk_locked(idx, page)) {
            rc = PETRA_INST_ERR_BOOT_DISK;
        } else if (install_is_mounted_disk_locked(idx)) {
            rc = PETRA_INST_ERR_MOUNTED;
        } else if (d->dev.block_size != PETRA_SYSTEM_SECTOR_SIZE) {
            rc = PETRA_INST_ERR_BAD_SECTOR;
        } else if (d->dev.nblocks < ((PETRA_MIN_INSTALL_MB << 20) / d->dev.block_size)) {
            rc = PETRA_INST_ERR_TOO_SMALL;
        } else if (!d->read || !d->write || !d->flush) {
            rc = PETRA_INST_ERR_IO;
        } else {
            u32 cur_crc = 0;
            if (!install_disk_sig_crc_locked(idx, page, &cur_crc) || cur_crc != req->sig_crc) {
                rc = PETRA_INST_ERR_CHANGED;
            } else {
                s_install_claimed_disk = idx;
                s_install_claimed_gen = req->gen;
                s_install_claim_owner = owner_pid;
                kprintf("install: claimed %s (%s, %llu MB) for pid %u\n", d->name, d->dev.model,
                        (d->dev.nblocks * (u64)d->dev.block_size) >> 20, owner_pid);
            }
        }
    }

    kmutex_unlock(&g_fs);
    pages_free(page, 1);
    return rc;
}

static u32 install_validate_claim_locked(u32 owner_pid, const DiskDev **out_d)
{
    if (!g_installer_mode || !owner_pid) {
        return PETRA_INST_ERR_DENIED;
    }

    if (s_install_claimed_disk < 0 || s_install_claimed_disk >= s_nall_disks ||
        s_install_claim_owner != owner_pid) {
        return PETRA_INST_ERR_DENIED;
    }

    int idx = s_install_claimed_disk;

    const DiskDev *d = &s_all_disks[idx];
    if (!d->dev.present || s_disk_gen[idx] != s_install_claimed_gen) {
        return PETRA_INST_ERR_CHANGED;
    }

    if (install_is_mounted_disk_locked(idx)) {
        return PETRA_INST_ERR_MOUNTED;
    }

    if (d->dev.block_size != PETRA_SYSTEM_SECTOR_SIZE) {
        return PETRA_INST_ERR_BAD_SECTOR;
    }

    if (out_d) {
        *out_d = d;
    }

    return PETRA_INST_OK;
}

u32 install_read_blocks(u32 owner_pid, u64 lba, u64 count, void *kbuf)
{
    if (!kbuf || count == 0) {
        return PETRA_INST_ERR_INVAL;
    }

    kmutex_lock(&g_fs);
    const DiskDev *d = NULL;

    u32 rc = install_validate_claim_locked(owner_pid, &d);
    if (rc == PETRA_INST_OK) {
        u64 max_cnt = PETRA_INSTALL_MAX_IO_BYTES / d->dev.block_size;
        if (count > max_cnt || lba >= d->dev.nblocks || count > d->dev.nblocks - lba) {
            rc = PETRA_INST_ERR_BOUNDS;
        } else if (!d->read || !d->read(d->ctx, lba, count, kbuf)) {
            rc = PETRA_INST_ERR_IO;
        }
    }

    kmutex_unlock(&g_fs);
    return rc;
}

u32 install_write_blocks(u32 owner_pid, u64 lba, u64 count, const void *kbuf)
{
    if (!kbuf || count == 0) {
        return PETRA_INST_ERR_INVAL;
    }

    kmutex_lock(&g_fs);
    const DiskDev *d = NULL;

    u32 rc = install_validate_claim_locked(owner_pid, &d);
    if (rc == PETRA_INST_OK) {
        u64 max_cnt = PETRA_INSTALL_MAX_IO_BYTES / d->dev.block_size;
        if (count > max_cnt || lba >= d->dev.nblocks || count > d->dev.nblocks - lba) {
            rc = PETRA_INST_ERR_BOUNDS;
        } else if (!d->write || !d->write(d->ctx, lba, count, kbuf)) {
            rc = PETRA_INST_ERR_IO;
        }
    }

    kmutex_unlock(&g_fs);
    return rc;
}

u32 install_flush_drive(u32 owner_pid)
{
    kmutex_lock(&g_fs);
    const DiskDev *d = NULL;

    u32 rc = install_validate_claim_locked(owner_pid, &d);
    if (rc == PETRA_INST_OK) {
        if (!d->flush || !d->flush(d->ctx)) {
            rc = PETRA_INST_ERR_IO;
        }
    }

    kmutex_unlock(&g_fs);
    return rc;
}

u32 install_release_drive(u32 owner_pid)
{
    if (!owner_pid) {
        return PETRA_INST_ERR_DENIED;
    }

    kmutex_lock(&g_fs);
    u32 rc = PETRA_INST_ERR_DENIED;

    if (s_install_claimed_disk >= 0 && s_install_claim_owner == owner_pid) {
        kprintf("install: released %s (pid %u)\n", s_all_disks[s_install_claimed_disk].name,
                owner_pid);
        s_install_claimed_disk = -1;
        s_install_claimed_gen = 0;
        s_install_claim_owner = 0;
        rc = PETRA_INST_OK;
    }

    kmutex_unlock(&g_fs);
    return rc;
}
