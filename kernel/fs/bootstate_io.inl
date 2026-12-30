/* bootstate_io.inl -- kernel boot-state reader and fenced "mark good" writer.
 * Included once by kernel/fs/exfat.c so all block writes remain static in exfat.c
 * (RULES.md 3.1). Writes are hard-fenced strictly to the boot disk's raw State
 * partition (verified by PETRA_STATE_TYPE_GUID, valid dual-copy CRC-32, and
 * g_boot.boot_part_sig matching slot A or slot B).
 */
#include "bootstate.h"

static const u8 s_bs_type_guid[16] = PETRA_STATE_TYPE_GUID_BYTES;

static int s_bs_present;
static int s_bs_disk = -1;
static u64 s_bs_lba;
static u64 s_bs_len;
static int s_bs_slot = -1; /* 0 = System A, 1 = System B */
static int s_bs_copy = -1; /* last authoritative copy (0 or 1) */
static PetraBootState s_bs_state;

static const char *bs_slot_state_name(u8 st)
{
    switch (st) {
    case PETRA_SLOT_EMPTY: return "empty";
    case PETRA_SLOT_TRIAL: return "trial";
    case PETRA_SLOT_GOOD: return "good";
    case PETRA_SLOT_FAILED: return "failed";
    }
    return "unknown";
}

/* Probe the boot disk's GPT for a valid PetraOS State partition matching
   g_boot.boot_part_sig (System A or System B). Strictly read-only. */
static void bootstate_init_locked(void)
{
    s_bs_present = 0;
    s_bs_disk = -1;
    s_bs_lba = s_bs_len = 0;
    s_bs_slot = s_bs_copy = -1;
    memset(&s_bs_state, 0, sizeof s_bs_state);

    if (g_boot.boot_part_type != EFI_HD_SIG_GUID || !petra_guid_nonzero(g_boot.boot_part_sig)) {
        return;
    }

    u8 *page = (u8 *)pages_alloc(1, 1);
    if (!page) {
        return;
    }

    int boot_disk = -1, matches = 0;
    FsPart boot_parts[16];
    int boot_np = 0;

    for (int i = 0; i < s_nall_disks; i++) {
        if (!s_all_disks[i].dev.present) {
            continue;
        }

        FsPart parts[16];
        FsDiskTable tbl;

        int np = fs_scan_partitions_ex(i, parts, (int)ARRAY_LEN(parts), page, &tbl);
        if (fs_table_matches_boot_part(&tbl, parts, np, g_boot.boot_part_type, g_boot.boot_part_sig,
                                       g_boot.boot_part_lba, g_boot.boot_part_len)) {
            boot_disk = i;
            boot_np = np;
            memcpy(boot_parts, parts, (usize)np * sizeof(FsPart));
            matches++;
        }
    }

    if (matches != 1 || boot_disk < 0) {
        pages_free(page, 1);
        return;
    }

    const DiskDev *d = &s_all_disks[boot_disk];

    u32 bs = d->dev.block_size;
    if (!bs || bs > PAGE_SIZE || (PETRA_STATE_COPY_STRIDE % bs) != 0) {
        pages_free(page, 1);
        return;
    }

    int st_idx = -1;
    for (int k = 0; k < boot_np; k++) {
        if (memcmp(boot_parts[k].type_guid, s_bs_type_guid, 16) == 0 &&
            boot_parts[k].len * (u64)bs >= PETRA_STATE_MIN_BYTES) {
            st_idx = k;
            break;
        }
    }

    if (st_idx < 0) {
        pages_free(page, 1);
        return;
    }

    u64 blks = PETRA_STATE_COPY_STRIDE / bs;
    u64 slba = boot_parts[st_idx].lba;
    PetraBootState c0, c1;
    memset(&c0, 0, sizeof c0);
    memset(&c1, 0, sizeof c1);

    if (disk_read_dev(boot_disk, slba, blks, page)) {
        memcpy(&c0, page, sizeof c0);
    }

    if (disk_read_dev(boot_disk, slba + blks, blks, page)) {
        memcpy(&c1, page, sizeof c1);
    }

    pages_free(page, 1);

    int win = petra_bootstate_pick(&c0, &c1);
    if (win < 0) {
        kprintf("bootstate: State partition on %s has no valid copy\n", d->name);
        return;
    }

    const PetraBootState *st = (win == 0) ? &c0 : &c1;
    int slot = -1;

    if (memcmp(st->slot[0].part_guid, g_boot.boot_part_sig, 16) == 0) {
        slot = 0;
    } else if (memcmp(st->slot[1].part_guid, g_boot.boot_part_sig, 16) == 0) {
        slot = 1;
    }

    if (slot < 0) {
        kprintf("bootstate: boot partition GUID does not match State slot A or B\n");
        return;
    }

    s_bs_present = 1;
    s_bs_disk = boot_disk;
    s_bs_lba = slba;
    s_bs_len = boot_parts[st_idx].len;
    s_bs_slot = slot;
    s_bs_copy = win;
    s_bs_state = *st;

    kprintf("bootstate: installed on %s slot %c (%s, %s, tries=%u, seq=%llu)\n", d->name,
            slot == 0 ? 'A' : 'B',
            s_bs_state.slot[slot].version[0] ? s_bs_state.slot[slot].version : "?",
            bs_slot_state_name(s_bs_state.slot[slot].state), (u32)s_bs_state.slot[slot].tries_left,
            s_bs_state.seq);

    if (s_bs_state.last_failed_slot == PETRA_SLOT_A ||
        s_bs_state.last_failed_slot == PETRA_SLOT_B) {
        kprintf("bootstate: previous update on slot %c (%s) failed (reason=%u)\n",
                s_bs_state.last_failed_slot == 0 ? 'A' : 'B',
                s_bs_state.last_failed_ver[0] ? s_bs_state.last_failed_ver : "?",
                s_bs_state.last_failed_reason);
    }
}

static void bootstate_on_disk_detach_locked(int index)
{
    if (s_bs_present && index == s_bs_disk) {
        s_bs_present = 0;
        s_bs_disk = -1;
        s_bs_lba = s_bs_len = 0;
    }
}

/* Fenced write of one 4 KB State copy strictly inside [s_bs_lba, s_bs_lba + s_bs_len)
   on the boot disk, followed by a device flush. Caller holds g_fs. */
static int bootstate_write_copy_locked(int copy_idx, const PetraBootState *st)
{
    if (!s_bs_present || s_bs_disk < 0 || s_bs_disk >= s_nall_disks) {
        return 0;
    }

    const DiskDev *d = &s_all_disks[s_bs_disk];
    if (!d->dev.present || !d->write || !d->flush) {
        return 0;
    }

    u32 bs = d->dev.block_size;
    if (!bs || bs > PAGE_SIZE || (PETRA_STATE_COPY_STRIDE % bs) != 0) {
        return 0;
    }

    u64 blks = PETRA_STATE_COPY_STRIDE / bs;

    u64 off_blks = (u64)(copy_idx ? 1u : 0u) * blks;
    if (blks == 0 || off_blks > s_bs_len || blks > s_bs_len - off_blks) {
        return 0;
    }

    u64 lba = s_bs_lba + off_blks;
    if (lba < s_bs_lba || lba > d->dev.nblocks || blks > d->dev.nblocks - lba) {
        return 0;
    }

    u8 *page = (u8 *)pages_alloc(1, 1);
    if (!page) {
        return 0;
    }

    memset(page, 0, PETRA_STATE_COPY_STRIDE);
    memcpy(page, st, sizeof(*st));

    int ok = d->write(d->ctx, lba, blks, page) && d->flush(d->ctx);
    pages_free(page, 1);
    return ok;
}

int bootstate_is_installed(void) { return s_bs_present; }

int bootstate_needs_confirm(void)
{
    if (!s_bs_present || s_bs_slot < 0 || s_bs_slot > 1) {
        return 0;
    }

    return s_bs_state.slot[s_bs_slot].state == PETRA_SLOT_TRIAL;
}

int bootstate_mark_good(void)
{
    kmutex_lock(&g_fs);

    if (!s_bs_present || s_bs_slot < 0 || s_bs_slot > 1) {
        kmutex_unlock(&g_fs);
        return 0;
    }

    if (s_bs_state.slot[s_bs_slot].state != PETRA_SLOT_TRIAL) {
        kmutex_unlock(&g_fs);
        return 1;
    }

    PetraBootState next = s_bs_state;
    next.slot[s_bs_slot].state = PETRA_SLOT_GOOD;
    next.slot[s_bs_slot].tries_left = 0;
    next.seq++;
    petra_bootstate_finalize(&next);

    int write_copy = (s_bs_copy == 0) ? 1 : 0;

    int ok = bootstate_write_copy_locked(write_copy, &next);
    if (ok) {
        /* Copy 1 is now flushed on disk; mirror the identical GOOD record to the
           other copy so both copies stay in sync if one later goes unreadable. */
        int mirror_ok = bootstate_write_copy_locked(write_copy ^ 1, &next);
        s_bs_state = next;
        s_bs_copy = write_copy;
        kprintf("bootstate: marked slot %c (%s) GOOD (seq=%llu, copies=%s)\n",
                s_bs_slot == 0 ? 'A' : 'B',
                s_bs_state.slot[s_bs_slot].version[0] ? s_bs_state.slot[s_bs_slot].version : "?",
                s_bs_state.seq, mirror_ok ? "both" : "primary-only");
    } else {
        kprintf("bootstate: failed to mark slot %c GOOD\n", s_bs_slot == 0 ? 'A' : 'B');
    }

    kmutex_unlock(&g_fs);
    return ok;
}

int bootstate_get(PetraBootState *out, int *slot_out, char disk_out[16])
{
    kmutex_lock(&g_fs);

    int present = s_bs_present;
    if (present) {
        if (out) {
            *out = s_bs_state;
        }

        if (slot_out) {
            *slot_out = s_bs_slot;
        }

        if (disk_out) {
            const DiskDev *d = disk_get(s_bs_disk);
            kstrlcpy(disk_out, d ? d->name : "?", 16);
        }
    }

    kmutex_unlock(&g_fs);
    return present;
}
