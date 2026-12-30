/* update_io.inl -- narrow kernel A/B updater drive service.
 * Included once by kernel/fs/exfat.c so all block writes stay static inside
 * exfat.c (RULES.md 3.1).
 *
 * Security invariants:
 *   - Active ONLY when booted from an installed A/B drive (s_bs_present != 0)
 *     and NOT in installer mode (!g_installer_mode).
 *   - Raw spare-partition writes require TRUST_CAP_UPDATER (authentic ramdisk
 *     updater.exe, untainted, not sandboxed).
 *   - Writes are hard-fenced strictly to:
 *       1. The unused system partition (spare_slot = running_slot ^ 1) on the
 *          boot disk, verified by GPT UniquePartitionGUID and non-overlap with
 *          the running slot, Boot ESP, State partition, and C: exFAT partition.
 *       2. The dual-copy State partition on the boot disk via
 *          bootstate_write_copy_locked().
 *   - Before the first write to the spare partition, State marks the spare slot
 *     EMPTY and active_slot = running_slot (flushed to both copies), so a power
 *     cut at any point during writing leaves the running system intact and active.
 */

static u64 s_upd_spare_lba;
static u64 s_upd_spare_len;
static u64 s_upd_spare_bytes;
static int s_upd_spare_disk = -1;
static u64 s_upd_spare_gen;
static u32 s_upd_owner_pid;
static int s_upd_dirty_marked;

static int upd_ranges_overlap(u64 a0, u64 alen, u64 b0, u64 blen)
{
    if (!alen || !blen) {
        return 0;
    }

    u64 a1 = a0 + alen;
    u64 b1 = b0 + blen;
    return (a0 < b1) && (b0 < a1);
}

static void update_reset_session_locked(void)
{
    s_upd_owner_pid = 0;
    s_upd_dirty_marked = 0;
}

static void update_on_disk_detach_locked(int idx)
{
    if (s_upd_spare_disk == idx) {
        s_upd_spare_disk = -1;
        s_upd_spare_lba = s_upd_spare_len = s_upd_spare_bytes = 0;
        s_upd_spare_gen = 0;
        update_reset_session_locked();
    }
}

void update_on_proc_exit(u32 pid)
{
    if (!pid) {
        return;
    }

    kmutex_lock(&g_fs);

    if (s_upd_owner_pid == pid) {
        update_reset_session_locked();
    }

    kmutex_unlock(&g_fs);
}

/* Resolve and fence the unused system partition on the boot disk. Caller holds g_fs. */
static int update_probe_spare_locked(void)
{
    if (!s_bs_present || g_installer_mode || s_bs_disk < 0 || s_bs_disk >= s_nall_disks) {
        return 0;
    }

    if (s_bs_slot != 0 && s_bs_slot != 1) {
        return 0;
    }

    const DiskDev *d = &s_all_disks[s_bs_disk];
    if (!d->dev.present || d->dev.block_size != PETRA_SYSTEM_SECTOR_SIZE) {
        return 0;
    }

    if (s_upd_spare_disk == s_bs_disk && s_upd_spare_gen == s_disk_gen[s_bs_disk] &&
        s_upd_spare_len > 0) {
        return 1;
    }

    int spare = s_bs_slot ^ 1;
    const u8 *spare_guid = s_bs_state.slot[spare].part_guid;

    const u8 *run_guid = s_bs_state.slot[s_bs_slot].part_guid;
    if (!petra_guid_nonzero(spare_guid) || memcmp(spare_guid, run_guid, 16) == 0) {
        return 0;
    }

    u8 *page = (u8 *)pages_alloc(1, 1);
    if (!page) {
        return 0;
    }

    FsPart parts[16];
    FsDiskTable tbl;
    int np = fs_scan_partitions_ex(s_bs_disk, parts, (int)ARRAY_LEN(parts), page, &tbl);
    pages_free(page, 1);

    if (tbl.kind != 2u || np <= 0) {
        return 0;
    }

    int spare_idx = -1;
    for (int k = 0; k < np; k++) {
        if (memcmp(parts[k].guid, spare_guid, 16) == 0) {
            if (spare_idx >= 0) {
                return 0; /* duplicate GUID: refuse */
            }

            spare_idx = k;
        }
    }

    if (spare_idx < 0) {
        return 0;
    }

    u64 slba = parts[spare_idx].lba;

    u64 slen = parts[spare_idx].len;
    if (slba < 34 || slen == 0 || slba > d->dev.nblocks || slen > d->dev.nblocks - slba) {
        return 0;
    }

    u64 sbytes = slen * (u64)PETRA_SYSTEM_SECTOR_SIZE;
    if (sbytes < (64ull << 20)) {
        return 0;
    }

    /* Hard non-overlap check against State, Boot ESP, running slot, and C:. */
    if (upd_ranges_overlap(slba, slen, s_bs_lba, s_bs_len)) {
        return 0;
    }

    if (g_mounted && s_active_disk == s_bs_disk &&
        upd_ranges_overlap(slba, slen, V.part_lba, V.part_sectors)) {
        return 0;
    }

    for (int k = 0; k < np; k++) {
        if (k == spare_idx) {
            continue;
        }

        if (upd_ranges_overlap(slba, slen, parts[k].lba, parts[k].len)) {
            return 0;
        }
    }

    s_upd_spare_lba = slba;
    s_upd_spare_len = slen;
    s_upd_spare_bytes = sbytes;
    s_upd_spare_disk = s_bs_disk;
    s_upd_spare_gen = s_disk_gen[s_bs_disk];
    return 1;
}

static int update_commit_bootstate_locked(const PetraBootState *next_in)
{
    PetraBootState next = *next_in;
    next.seq++;
    petra_bootstate_finalize(&next);

    int write_copy = (s_bs_copy == 0) ? 1 : 0;
    if (!bootstate_write_copy_locked(write_copy, &next)) {
        return 0;
    }

    (void)bootstate_write_copy_locked(write_copy ^ 1, &next);
    s_bs_state = next;
    s_bs_copy = write_copy;
    return 1;
}

int update_get_info(PetraUpdateInfoAbi *out)
{
    if (!out) {
        return 0;
    }

    memset(out, 0, sizeof *out);

    kmutex_lock(&g_fs);

    if (!s_bs_present || g_installer_mode || s_bs_slot < 0 || s_bs_slot > 1) {
        out->installed = 0;
        out->running_slot = PETRA_SLOT_NONE;
        out->spare_slot = PETRA_SLOT_NONE;
        out->active_slot = PETRA_SLOT_NONE;
        out->last_failed_slot = PETRA_SLOT_NONE;
        kmutex_unlock(&g_fs);
        return 1;
    }

    int spare_ok = update_probe_spare_locked();
    out->installed = 1;
    out->running_slot = (u8)s_bs_slot;
    out->spare_slot = (u8)(s_bs_slot ^ 1);
    out->active_slot = s_bs_state.active_slot;
    out->last_failed_slot = s_bs_state.last_failed_slot;
    out->last_failed_reason = s_bs_state.last_failed_reason;
    out->seq = s_bs_state.seq;
    out->spare_bytes = spare_ok ? s_upd_spare_bytes : 0;
    out->block_size = PETRA_SYSTEM_SECTOR_SIZE;
    const DiskDev *d = disk_get(s_bs_disk);
    kstrlcpy(out->disk_name, d ? d->name : "?", sizeof out->disk_name);
    kstrlcpy(out->last_failed_ver, s_bs_state.last_failed_ver, sizeof out->last_failed_ver);
    out->slot[0] = s_bs_state.slot[0];
    out->slot[1] = s_bs_state.slot[1];
    kmutex_unlock(&g_fs);
    return 1;
}

u32 update_write_spare(u32 owner_pid, u64 off_bytes, u64 len_bytes, const void *kbuf)
{
    if (!owner_pid || !kbuf || !len_bytes || len_bytes > PETRA_INSTALL_MAX_IO_BYTES) {
        return PETRA_UPD_ERR_INVAL;
    }

    if ((off_bytes % PETRA_SYSTEM_SECTOR_SIZE) != 0 ||
        (len_bytes % PETRA_SYSTEM_SECTOR_SIZE) != 0) {
        return PETRA_UPD_ERR_INVAL;
    }

    kmutex_lock(&g_fs);

    if (!s_bs_present || g_installer_mode || !update_probe_spare_locked()) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_NOT_INST;
    }

    if (s_upd_owner_pid && s_upd_owner_pid != owner_pid) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_BUSY;
    }

    if (off_bytes > s_upd_spare_bytes || len_bytes > s_upd_spare_bytes - off_bytes) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_RANGE;
    }

    s_upd_owner_pid = owner_pid;
    int spare = s_bs_slot ^ 1;

    /* Before the first spare write, mark the spare slot EMPTY and ensure the
       running slot is active so a mid-write power cut always boots cleanly. */
    if (!s_upd_dirty_marked) {
        if (s_bs_state.slot[spare].state != PETRA_SLOT_EMPTY ||
            s_bs_state.active_slot != (u8)s_bs_slot) {
            PetraBootState next = s_bs_state;
            next.active_slot = (u8)s_bs_slot;
            next.slot[spare].state = PETRA_SLOT_EMPTY;
            next.slot[spare].tries_left = 0;
            next.slot[spare].version[0] = 0;

            if (!update_commit_bootstate_locked(&next)) {
                update_reset_session_locked();
                kmutex_unlock(&g_fs);
                return PETRA_UPD_ERR_IO;
            }
        }

        s_upd_dirty_marked = 1;
    }

    const DiskDev *d = &s_all_disks[s_upd_spare_disk];
    if (!d->dev.present || !d->write || s_disk_gen[s_upd_spare_disk] != s_upd_spare_gen) {
        update_reset_session_locked();
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_IO;
    }

    u64 lba = s_upd_spare_lba + off_bytes / PETRA_SYSTEM_SECTOR_SIZE;

    u64 cnt = len_bytes / PETRA_SYSTEM_SECTOR_SIZE;
    if (lba < s_upd_spare_lba || lba > s_upd_spare_lba + s_upd_spare_len ||
        cnt > (s_upd_spare_lba + s_upd_spare_len) - lba) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_RANGE;
    }

    int ok = d->write(d->ctx, lba, cnt, kbuf);
    kmutex_unlock(&g_fs);
    return ok ? PETRA_UPD_OK : PETRA_UPD_ERR_IO;
}

u32 update_read_spare(u32 owner_pid, u64 off_bytes, u64 len_bytes, void *kbuf)
{
    if (!owner_pid || !kbuf || !len_bytes || len_bytes > PETRA_INSTALL_MAX_IO_BYTES) {
        return PETRA_UPD_ERR_INVAL;
    }

    if ((off_bytes % PETRA_SYSTEM_SECTOR_SIZE) != 0 ||
        (len_bytes % PETRA_SYSTEM_SECTOR_SIZE) != 0) {
        return PETRA_UPD_ERR_INVAL;
    }

    kmutex_lock(&g_fs);

    if (!s_bs_present || g_installer_mode || !update_probe_spare_locked()) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_NOT_INST;
    }

    if (s_upd_owner_pid && s_upd_owner_pid != owner_pid) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_BUSY;
    }

    if (off_bytes > s_upd_spare_bytes || len_bytes > s_upd_spare_bytes - off_bytes) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_RANGE;
    }

    u64 lba = s_upd_spare_lba + off_bytes / PETRA_SYSTEM_SECTOR_SIZE;
    u64 cnt = len_bytes / PETRA_SYSTEM_SECTOR_SIZE;
    int ok = disk_read_dev(s_upd_spare_disk, lba, cnt, kbuf);
    kmutex_unlock(&g_fs);
    return ok ? PETRA_UPD_OK : PETRA_UPD_ERR_IO;
}

u32 update_flush_spare(u32 owner_pid)
{
    if (!owner_pid) {
        return PETRA_UPD_ERR_INVAL;
    }

    kmutex_lock(&g_fs);

    if (!s_bs_present || g_installer_mode || !update_probe_spare_locked()) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_NOT_INST;
    }

    if (s_upd_owner_pid && s_upd_owner_pid != owner_pid) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_BUSY;
    }

    const DiskDev *d = &s_all_disks[s_upd_spare_disk];
    int ok = (d->dev.present && d->flush && s_disk_gen[s_upd_spare_disk] == s_upd_spare_gen)
                 ? d->flush(d->ctx)
                 : 0;
    kmutex_unlock(&g_fs);
    return ok ? PETRA_UPD_OK : PETRA_UPD_ERR_IO;
}

static int upd_version_valid(const char *v)
{
    if (!v || !v[0]) {
        return 0;
    }

    usize n = 0;
    while (v[n]) {
        unsigned char c = (unsigned char)v[n];
        if (c < 0x21u || c > 0x7Eu) {
            return 0;
        }

        if (++n >= 32) {
            return 0;
        }
    }
    return 1;
}

u32 update_commit(u32 owner_pid, const char *new_version)
{
    if (!owner_pid || !upd_version_valid(new_version)) {
        return PETRA_UPD_ERR_INVAL;
    }

    kmutex_lock(&g_fs);

    if (!s_bs_present || g_installer_mode || !update_probe_spare_locked()) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_NOT_INST;
    }

    if (s_upd_owner_pid != owner_pid || !s_upd_dirty_marked) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_STATE;
    }

    const DiskDev *d = &s_all_disks[s_upd_spare_disk];
    if (!d->dev.present || !d->flush || s_disk_gen[s_upd_spare_disk] != s_upd_spare_gen) {
        update_reset_session_locked();
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_IO;
    }

    if (!d->flush(d->ctx)) {
        update_reset_session_locked();
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_IO;
    }

    int spare = s_bs_slot ^ 1;
    PetraBootState next = s_bs_state;
    next.active_slot = (u8)spare;
    next.last_failed_slot = PETRA_SLOT_NONE;
    next.last_failed_reason = 0;
    next.last_failed_ver[0] = 0;
    next.slot[spare].state = PETRA_SLOT_TRIAL;
    next.slot[spare].tries_left = PETRA_DEFAULT_TRIES;
    kstrlcpy(next.slot[spare].version, new_version, sizeof next.slot[spare].version);

    int ok = update_commit_bootstate_locked(&next);
    if (ok) {
        kprintf("updater: staged slot %c (%s, TRIAL tries=%u, seq=%llu)\n", spare == 0 ? 'A' : 'B',
                next.slot[spare].version, (u32)next.slot[spare].tries_left, next.seq);
    }

    update_reset_session_locked();
    kmutex_unlock(&g_fs);
    return ok ? PETRA_UPD_OK : PETRA_UPD_ERR_IO;
}

u32 update_set_state(u32 action)
{
    kmutex_lock(&g_fs);

    if (!s_bs_present || g_installer_mode || s_bs_slot < 0 || s_bs_slot > 1) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_NOT_INST;
    }

    if (s_upd_owner_pid != 0) {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_BUSY;
    }

    int spare = s_bs_slot ^ 1;
    PetraBootState next = s_bs_state;

    if (action == PETRA_UPD_ACT_GO_BACK) {
        if (next.slot[spare].state != PETRA_SLOT_GOOD ||
            !petra_guid_nonzero(next.slot[spare].part_guid)) {
            kmutex_unlock(&g_fs);
            return PETRA_UPD_ERR_STATE;
        }

        next.active_slot = (u8)spare;
    } else if (action == PETRA_UPD_ACT_CANCEL) {
        if (next.active_slot != (u8)spare) {
            kmutex_unlock(&g_fs);
            return PETRA_UPD_ERR_STATE;
        }

        next.active_slot = (u8)s_bs_slot;

        if (next.slot[spare].state == PETRA_SLOT_TRIAL) {
            next.slot[spare].state = PETRA_SLOT_EMPTY;
            next.slot[spare].tries_left = 0;
            next.slot[spare].version[0] = 0;
        }
    } else if (action == PETRA_UPD_ACT_RETRY_FAILED) {
        if (next.last_failed_slot != (u8)spare || next.slot[spare].state != PETRA_SLOT_FAILED ||
            !petra_guid_nonzero(next.slot[spare].part_guid)) {
            kmutex_unlock(&g_fs);
            return PETRA_UPD_ERR_STATE;
        }

        next.slot[spare].state = PETRA_SLOT_TRIAL;
        next.slot[spare].tries_left = PETRA_DEFAULT_TRIES;
        next.active_slot = (u8)spare;
        next.last_failed_slot = PETRA_SLOT_NONE;
        next.last_failed_reason = 0;
        next.last_failed_ver[0] = 0;
    } else if (action == PETRA_UPD_ACT_CLEAR_FAILED) {
        if (next.last_failed_slot == PETRA_SLOT_NONE &&
            next.slot[spare].state != PETRA_SLOT_FAILED) {
            kmutex_unlock(&g_fs);
            return PETRA_UPD_ERR_STATE;
        }

        next.last_failed_slot = PETRA_SLOT_NONE;
        next.last_failed_reason = 0;
        next.last_failed_ver[0] = 0;

        if (next.slot[spare].state == PETRA_SLOT_FAILED) {
            next.slot[spare].state = PETRA_SLOT_EMPTY;
            next.slot[spare].tries_left = 0;
            next.slot[spare].version[0] = 0;
        }
    } else {
        kmutex_unlock(&g_fs);
        return PETRA_UPD_ERR_INVAL;
    }

    int ok = update_commit_bootstate_locked(&next);
    if (ok) {
        kprintf("updater: state action %u committed (active=%c, seq=%llu)\n", action,
                next.active_slot == 0 ? 'A' : 'B', next.seq);
    }

    kmutex_unlock(&g_fs);
    return ok ? PETRA_UPD_OK : PETRA_UPD_ERR_IO;
}
