/* installer_disk.inl -- GPT, 260 MiB FAT32 Boot ESP, and exFAT PETRAOS
 * volume builders + byte-for-byte read-back verifiers for installer.exe.
 *
 * All raw disk I/O goes through the narrow kernel installer syscalls
 * (PetraInstallRead / PetraInstallWrite / PetraInstallFlush).
 */

#define INST_SECTOR     512u
#define INST_ALIGN_LBAS 2048ull        /* 1 MiB */
#define INST_IO_CHUNK   (512u * 1024u) /* 512 KB chunk (<= 1 MiB kernel cap) */

/* Local installer-app status codes (distinct from kernel PETRA_INST_ERR_*). */
#define INST_RC_SRC_READ           100u
#define INST_RC_VERIFY_MISMATCH    101u
#define INST_RC_GPT_CLEANUP_FAILED 102u

typedef struct InstallLayout {
    u64 total_lbas;
    u64 boot_start, boot_lbas;
    u64 state_start, state_lbas;
    u64 sys_a_start, sys_a_lbas;
    u64 sys_b_start, sys_b_lbas;
    u64 data_start, data_lbas;
    u8 disk_guid[16];
    u8 guid_boot[16];
    u8 guid_state[16];
    u8 guid_sys_a[16];
    u8 guid_sys_b[16];
    u8 guid_data[16];
} InstallLayout;

static const u8 k_guid_efi_sys[16] = {0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
                                      0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B};
static const u8 k_guid_basic_data[16] = {0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                         0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};
static const u8 k_guid_petra_state[16] = PETRA_STATE_TYPE_GUID_BYTES;

static void wr16le(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}
static void wr32le(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}
static void wr64le(u8 *p, u64 v)
{
    wr32le(p, (u32)v);
    wr32le(p + 4, (u32)(v >> 32));
}

typedef BOOLEAN(WINAPI *FnRtlGenRandom)(PVOID, ULONG);

static int gen_random_bytes(u8 *out, u32 len)
{
    static FnRtlGenRandom s_rng = NULL;

    static int s_tried = 0;
    if (!s_tried) {
        s_tried = 1;

        HMODULE hm = LoadLibraryA("advapi32.dll");
        if (hm) {
            s_rng = (FnRtlGenRandom)GetProcAddress(hm, "SystemFunction036");
        }
    }

    if (s_rng && s_rng(out, len)) {
        return 1;
    }

    /* Fallback only if SystemFunction036 is unavailable (should never happen on PetraOS). */
    u64 seed = GetTickCount64() ^ ((u64)GetCurrentProcessId() << 32) ^ (u64)(uintptr_t)out;
    for (u32 i = 0; i < len; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        out[i] = (u8)(seed >> 56);
    }
    return 1;
}

static void gen_random_guid(u8 out[16])
{
    for (int tries = 0; tries < 4; tries++) {
        gen_random_bytes(out, 16);
        /* RFC 4122 v4 in GPT mixed-endian layout. */
        out[7] = (u8)((out[7] & 0x0Fu) | 0x40u);
        out[8] = (u8)((out[8] & 0x3Fu) | 0x80u);

        if (petra_guid_nonzero(out)) {
            return;
        }
    }
    out[0] = 1;
}

static int compute_install_layout(u64 total_lbas, InstallLayout *ly)
{
    memset(ly, 0, sizeof *ly);
    ly->total_lbas = total_lbas;
    ly->boot_lbas = (PETRA_BOOT_PART_MB << 20) / INST_SECTOR;
    ly->state_lbas = (PETRA_STATE_PART_MB << 20) / INST_SECTOR;
    ly->sys_a_lbas = (PETRA_SYS_PART_MB << 20) / INST_SECTOR;
    ly->sys_b_lbas = (PETRA_SYS_PART_MB << 20) / INST_SECTOR;

    ly->boot_start = INST_ALIGN_LBAS;
    ly->state_start = ly->boot_start + ly->boot_lbas;
    ly->sys_a_start = ly->state_start + ly->state_lbas;
    ly->sys_b_start = ly->sys_a_start + ly->sys_a_lbas;
    ly->data_start = ly->sys_b_start + ly->sys_b_lbas;

    if (total_lbas <= ly->data_start + INST_ALIGN_LBAS) {
        return 0;
    }

    u64 end_aligned = ((total_lbas - INST_ALIGN_LBAS) / INST_ALIGN_LBAS) * INST_ALIGN_LBAS;
    if (end_aligned <= ly->data_start) {
        return 0;
    }

    ly->data_lbas = end_aligned - ly->data_start;
    if (ly->data_lbas < ((PETRA_MIN_DATA_MB << 20) / INST_SECTOR)) {
        return 0;
    }

    gen_random_guid(ly->disk_guid);
    gen_random_guid(ly->guid_boot);
    gen_random_guid(ly->guid_state);
    gen_random_guid(ly->guid_sys_a);
    gen_random_guid(ly->guid_sys_b);
    gen_random_guid(ly->guid_data);
    return 1;
}

/* Chunked raw disk write/read/zero/compare helpers over the claimed drive. */
static u32 raw_write_all(u64 lba, const u8 *buf, u64 nsectors)
{
    u64 max_s = INST_IO_CHUNK / INST_SECTOR;
    while (nsectors > 0) {
        u64 chunk = nsectors > max_s ? max_s : nsectors;

        u32 rc = g_fn_write(lba, chunk, buf);
        if (rc != PETRA_INST_OK) {
            return rc;
        }

        lba += chunk;
        buf += chunk * INST_SECTOR;
        nsectors -= chunk;
    }
    return PETRA_INST_OK;
}

static u32 raw_zero_range(u64 lba, u64 nsectors, u8 *zbuf, u64 zbuf_sectors)
{
    memset(zbuf, 0, (size_t)(zbuf_sectors * INST_SECTOR));
    while (nsectors > 0) {
        u64 chunk = nsectors > zbuf_sectors ? zbuf_sectors : nsectors;

        u32 rc = g_fn_write(lba, chunk, zbuf);
        if (rc != PETRA_INST_OK) {
            return rc;
        }

        lba += chunk;
        nsectors -= chunk;
    }
    return PETRA_INST_OK;
}

static u32 raw_verify_buf(u64 lba, const u8 *expect, u64 nsectors, u8 *rbuf, u64 rbuf_sectors)
{
    while (nsectors > 0) {
        u64 chunk = nsectors > rbuf_sectors ? rbuf_sectors : nsectors;

        u32 rc = g_fn_read(lba, chunk, rbuf);
        if (rc != PETRA_INST_OK) {
            return rc;
        }

        if (memcmp(rbuf, expect, (size_t)(chunk * INST_SECTOR)) != 0) {
            return INST_RC_VERIFY_MISMATCH;
        }

        lba += chunk;
        expect += chunk * INST_SECTOR;
        nsectors -= chunk;
    }
    return PETRA_INST_OK;
}

static u32 raw_verify_zero(u64 lba, u64 nsectors, u8 *rbuf, u64 rbuf_sectors)
{
    while (nsectors > 0) {
        u64 chunk = nsectors > rbuf_sectors ? rbuf_sectors : nsectors;

        u32 rc = g_fn_read(lba, chunk, rbuf);
        if (rc != PETRA_INST_OK) {
            return rc;
        }

        size_t bytes = (size_t)(chunk * INST_SECTOR);
        for (size_t i = 0; i < bytes; i++) {
            if (rbuf[i] != 0) {
                return INST_RC_VERIFY_MISMATCH;
            }
        }
        lba += chunk;
        nsectors -= chunk;
    }
    return PETRA_INST_OK;
}

/* ----------------------------------------------------------- GPT + MBR */

static void gpt_put_entry(u8 *ent128, const u8 type_guid[16], const u8 part_guid[16], u64 first_lba,
                          u64 last_lba, const char *ascii_name)
{
    memset(ent128, 0, 128);
    memcpy(ent128 + 0, type_guid, 16);
    memcpy(ent128 + 16, part_guid, 16);
    wr64le(ent128 + 32, first_lba);
    wr64le(ent128 + 40, last_lba);
    wr64le(ent128 + 48, 0);
    for (int i = 0; i < 35 && ascii_name[i]; i++) {
        ent128[56 + i * 2] = (u8)ascii_name[i];
        ent128[56 + i * 2 + 1] = 0;
    }
}

static void gpt_build_header(u8 hdr512[512], u64 my_lba, u64 alt_lba, u64 first_usable,
                             u64 last_usable, const u8 disk_guid[16], u64 ent_lba, u32 ent_crc)
{
    memset(hdr512, 0, 512);
    memcpy(hdr512 + 0, "EFI PART", 8);
    wr32le(hdr512 + 8, 0x00010000u);
    wr32le(hdr512 + 12, 92u);
    wr32le(hdr512 + 16, 0u);
    wr32le(hdr512 + 20, 0u);
    wr64le(hdr512 + 24, my_lba);
    wr64le(hdr512 + 32, alt_lba);
    wr64le(hdr512 + 40, first_usable);
    wr64le(hdr512 + 48, last_usable);
    memcpy(hdr512 + 56, disk_guid, 16);
    wr64le(hdr512 + 72, ent_lba);
    wr32le(hdr512 + 80, 128u);
    wr32le(hdr512 + 84, 128u);
    wr32le(hdr512 + 88, ent_crc);
    u32 hcrc = petra_bootstate_crc32(hdr512, 92u);
    wr32le(hdr512 + 16, hcrc);
}

static u32 write_and_verify_gpt(const InstallLayout *ly, u8 *rbuf, u64 rbuf_sectors)
{
    u8 mbr[512];
    memset(mbr, 0, sizeof mbr);
    mbr[446 + 0] = 0x00;
    mbr[446 + 1] = 0x00;
    mbr[446 + 2] = 0x02;
    mbr[446 + 3] = 0x00;
    mbr[446 + 4] = 0xEE;
    mbr[446 + 5] = 0xFF;
    mbr[446 + 6] = 0xFF;
    mbr[446 + 7] = 0xFF;
    wr32le(mbr + 446 + 8, 1u);
    u64 plen = ly->total_lbas - 1ull;
    wr32le(mbr + 446 + 12, plen > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)plen);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;

    u8 *ent = (u8 *)calloc(128, 128);
    if (!ent) {
        return PETRA_INST_ERR_IO;
    }

    gpt_put_entry(ent + 0 * 128, k_guid_efi_sys, ly->guid_boot, ly->boot_start,
                  ly->boot_start + ly->boot_lbas - 1, "PetraOS Boot");
    gpt_put_entry(ent + 1 * 128, k_guid_petra_state, ly->guid_state, ly->state_start,
                  ly->state_start + ly->state_lbas - 1, "PetraOS State");
    gpt_put_entry(ent + 2 * 128, k_guid_basic_data, ly->guid_sys_a, ly->sys_a_start,
                  ly->sys_a_start + ly->sys_a_lbas - 1, "PetraOS System A");
    gpt_put_entry(ent + 3 * 128, k_guid_basic_data, ly->guid_sys_b, ly->sys_b_start,
                  ly->sys_b_start + ly->sys_b_lbas - 1, "PetraOS System B");
    gpt_put_entry(ent + 4 * 128, k_guid_basic_data, ly->guid_data, ly->data_start,
                  ly->data_start + ly->data_lbas - 1, "PETRAOS");

    u32 ent_crc = petra_bootstate_crc32(ent, 128u * 128u);
    u64 ent_lbas = 32ull;
    u64 first_usable = 2ull + ent_lbas;
    u64 last_usable = ly->total_lbas - 2ull - ent_lbas;
    u64 bak_ent_lba = ly->total_lbas - 1ull - ent_lbas;
    u64 bak_hdr_lba = ly->total_lbas - 1ull;

    u8 hdr_pri[512], hdr_bak[512];
    gpt_build_header(hdr_pri, 1ull, bak_hdr_lba, first_usable, last_usable, ly->disk_guid, 2ull,
                     ent_crc);
    gpt_build_header(hdr_bak, bak_hdr_lba, 1ull, first_usable, last_usable, ly->disk_guid,
                     bak_ent_lba, ent_crc);

    /* Write backup GPT first, then primary GPT table, then primary GPT header + protective MBR
     * last. */
    int wrote_gpt = 0;

    u32 rc = raw_write_all(bak_ent_lba, ent, ent_lbas);
    if (rc == PETRA_INST_OK) {
        wrote_gpt = 1;
        rc = raw_write_all(bak_hdr_lba, hdr_bak, 1);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_write_all(2ull, ent, ent_lbas);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_write_all(1ull, hdr_pri, 1);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_write_all(0ull, mbr, 1);
    }

    if (rc == PETRA_INST_OK) {
        rc = g_fn_flush();
    }

    /* Read back and compare every GPT and MBR sector. */
    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(0ull, mbr, 1, rbuf, rbuf_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(1ull, hdr_pri, 1, rbuf, rbuf_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(2ull, ent, ent_lbas, rbuf, rbuf_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(bak_ent_lba, ent, ent_lbas, rbuf, rbuf_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(bak_hdr_lba, hdr_bak, 1, rbuf, rbuf_sectors);
    }

    /* If final flush or read-back failed after writing GPT/MBR, attempt to
       invalidate both GPT headers and MBR so the drive is not left half-bootable. */
    if (rc != PETRA_INST_OK && wrote_gpt) {
        u32 z1 = raw_zero_range(0ull, 2ull + ent_lbas, rbuf, rbuf_sectors);
        u32 z2 = raw_zero_range(bak_ent_lba, ent_lbas + 1ull, rbuf, rbuf_sectors);

        u32 zf = g_fn_flush();
        if (z1 != PETRA_INST_OK || z2 != PETRA_INST_OK || zf != PETRA_INST_OK) {
            rc = INST_RC_GPT_CLEANUP_FAILED;
        }
    }

    free(ent);
    return rc;
}

/* ------------------------------------------- Dual-copy State Partition */

static u32 write_and_verify_state(const InstallLayout *ly, const char *version, u8 *rbuf,
                                  u64 rbuf_sectors)
{
    PetraBootState st;
    memset(&st, 0, sizeof st);
    st.seq = 1;
    st.active_slot = PETRA_SLOT_A;
    st.last_failed_slot = PETRA_SLOT_NONE;
    st.last_failed_reason = PETRA_FAIL_NONE;

    /* Fresh single-slot install starts GOOD (no previous slot to roll back to). */
    st.slot[0].state = PETRA_SLOT_GOOD;
    st.slot[0].tries_left = 0;
    memcpy(st.slot[0].part_guid, ly->guid_sys_a, 16);
    snprintf(st.slot[0].version, sizeof st.slot[0].version, "%s",
             version && version[0] ? version : "0.6.0");

    st.slot[1].state = PETRA_SLOT_EMPTY;
    st.slot[1].tries_left = 0;
    memcpy(st.slot[1].part_guid, ly->guid_sys_b, 16);
    petra_bootstate_finalize(&st);

    u8 copy[PETRA_STATE_COPY_STRIDE];
    memset(copy, 0, sizeof copy);
    memcpy(copy, &st, sizeof st);
    u64 copy_secs = PETRA_STATE_COPY_STRIDE / INST_SECTOR;

    u32 rc = raw_write_all(ly->state_start, copy, copy_secs);
    if (rc == PETRA_INST_OK) {
        rc = g_fn_flush();
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_write_all(ly->state_start + copy_secs, copy, copy_secs);
    }

    if (rc == PETRA_INST_OK) {
        rc = g_fn_flush();
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(ly->state_start, copy, copy_secs, rbuf, rbuf_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(ly->state_start + copy_secs, copy, copy_secs, rbuf, rbuf_sectors);
    }

    return rc;
}

/* ------------------------------------ Minimal 260 MiB FAT32 Boot ESP */

/* FAT32 BPB, FSInfo, directory entry, and cluster constants (FAT32 spec) */
#define FAT_DIR_ATTR           11
#define FAT_DIR_STARTHI        20
#define FAT_DIR_START          26
#define FAT_DIR_SIZE           28
#define FAT32_MIN_CLUSTERS     65525u
#define FAT_BPB_SECTOR_SIZE    11
#define FAT_BPB_SEC_PER_CLUS   13
#define FAT_BPB_RESERVED       14
#define FAT_BPB_FATS           16
#define FAT_BPB_DIR_ENTRIES    17
#define FAT_BPB_SECTORS        19
#define FAT_BPB_MEDIA          21
#define FAT_BPB_FAT_LENGTH     22
#define FAT_BPB_SECS_TRACK     24
#define FAT_BPB_HEADS          26
#define FAT_BPB_HIDDEN         28
#define FAT_BPB_TOTAL_SECT     32
#define FAT32_BPB_LENGTH       36
#define FAT32_BPB_FLAGS        40
#define FAT32_BPB_VERSION      42
#define FAT32_BPB_ROOT_CLUSTER 44
#define FAT32_BPB_INFO_SECTOR  48
#define FAT32_BPB_BACKUP_BOOT  50
#define FAT32_BPB_DRIVE_NUMBER 64
#define FAT32_BPB_SIGNATURE    66
#define FAT32_BPB_VOL_ID       67
#define FAT32_FSINFO_LEAD_SIG  0x41615252u
#define FAT32_FSINFO_STRUC_SIG 0x61417272u
#define FAT_FSINFO_SIG2_OFF    484
#define FAT_FSINFO_FREE_OFF    488
#define FAT_FSINFO_NEXT_OFF    492
#define FAT32_EOC              0x0FFFFFFFu
#define FAT_ATTR_VOLUME_ID     0x08
#define FAT_ATTR_DIR           0x10
#define FAT_ATTR_ARCHIVE       0x20

static void fat32_put_dir_entry(u8 *e32, const char name11[11], u8 attr, u32 cluster, u32 size)
{
    memset(e32, 0, 32);
    memcpy(e32, name11, 11);
    e32[FAT_DIR_ATTR] = attr;
    wr16le(e32 + FAT_DIR_STARTHI, (u16)(cluster >> 16));
    wr16le(e32 + FAT_DIR_START, (u16)(cluster & 0xFFFFu));
    wr32le(e32 + FAT_DIR_SIZE, size);
}

static u32 write_and_verify_boot_esp(const InstallLayout *ly, const u8 *bootsel, u32 bootsel_len,
                                     u8 *work, u64 work_sectors)
{
    const u32 rsvd = 32u;
    const u32 nfats = 2u;
    const u32 spc = 4u; /* 2 KB clusters -> ~132,000 clusters on 260 MiB (>= 65,525 FAT32 min) */
    const u32 clus_bytes = spc * INST_SECTOR;
    u32 fsz = 1u;
    u32 nclus = 0;
    for (int it = 0; it < 64; it++) {
        u64 data_secs = ly->boot_lbas - rsvd - (u64)nfats * fsz;
        nclus = (u32)(data_secs / spc);

        u32 need = (u32)(((u64)(nclus + 2u) * 4ull + INST_SECTOR - 1ull) / INST_SECTOR);
        if (need <= fsz) {
            break;
        }

        fsz = need;
    }

    if (nclus < FAT32_MIN_CLUSTERS || bootsel_len == 0) {
        return PETRA_INST_ERR_INVAL;
    }

    u32 file_clus = (bootsel_len + clus_bytes - 1u) / clus_bytes;

    u32 total_used_clus = 3u + file_clus; /* 2=root, 3=EFI, 4=BOOT, 5..=BOOTX64.EFI */
    if (total_used_clus >= nclus) {
        return PETRA_INST_ERR_INVAL;
    }

    /* 1. Reserved region (32 sectors: BPB at 0 & 6, FSInfo at 1 & 7). */
    u8 *rsvd_buf = (u8 *)calloc(rsvd, INST_SECTOR);
    if (!rsvd_buf) {
        return PETRA_INST_ERR_IO;
    }

    u32 vol_serial = 0;
    gen_random_bytes((u8 *)&vol_serial, 4);

    u8 *bpb = rsvd_buf;
    bpb[0] = 0xEB;
    bpb[1] = 0x58;
    bpb[2] = 0x90;
    memcpy(bpb + 3, "MSWIN4.1", 8);
    wr16le(bpb + FAT_BPB_SECTOR_SIZE, (u16)INST_SECTOR);
    bpb[FAT_BPB_SEC_PER_CLUS] = (u8)spc;
    wr16le(bpb + FAT_BPB_RESERVED, (u16)rsvd);
    bpb[FAT_BPB_FATS] = (u8)nfats;
    wr16le(bpb + FAT_BPB_DIR_ENTRIES, 0);
    wr16le(bpb + FAT_BPB_SECTORS, 0);
    bpb[FAT_BPB_MEDIA] = 0xF8;
    wr16le(bpb + FAT_BPB_FAT_LENGTH, 0);
    wr16le(bpb + FAT_BPB_SECS_TRACK, 63);
    wr16le(bpb + FAT_BPB_HEADS, 255);
    wr32le(bpb + FAT_BPB_HIDDEN, (u32)ly->boot_start);
    wr32le(bpb + FAT_BPB_TOTAL_SECT, (u32)ly->boot_lbas);
    wr32le(bpb + FAT32_BPB_LENGTH, fsz);
    wr16le(bpb + FAT32_BPB_FLAGS, 0);
    wr16le(bpb + FAT32_BPB_VERSION, 0);
    wr32le(bpb + FAT32_BPB_ROOT_CLUSTER, 2u); /* root cluster */
    wr16le(bpb + FAT32_BPB_INFO_SECTOR, 1u);  /* FSInfo */
    wr16le(bpb + FAT32_BPB_BACKUP_BOOT, 6u);  /* backup boot */
    bpb[FAT32_BPB_DRIVE_NUMBER] = 0x80;
    bpb[FAT32_BPB_SIGNATURE] = 0x29;
    wr32le(bpb + FAT32_BPB_VOL_ID, vol_serial);
    memcpy(bpb + 71, "PETRABOOT  ", 11);
    memcpy(bpb + 82, "FAT32   ", 8);
    bpb[510] = 0x55;
    bpb[511] = 0xAA;

    u8 *fsi = rsvd_buf + INST_SECTOR;
    wr32le(fsi + 0, FAT32_FSINFO_LEAD_SIG);
    wr32le(fsi + FAT_FSINFO_SIG2_OFF, FAT32_FSINFO_STRUC_SIG);
    wr32le(fsi + FAT_FSINFO_FREE_OFF, nclus - total_used_clus);
    wr32le(fsi + FAT_FSINFO_NEXT_OFF, 2u + total_used_clus);
    fsi[510] = 0x55;
    fsi[511] = 0xAA;

    memcpy(rsvd_buf + 6 * INST_SECTOR, bpb, INST_SECTOR);
    memcpy(rsvd_buf + 7 * INST_SECTOR, fsi, INST_SECTOR);

    /* 2. FAT table (first sector holds entries 0..127; remaining FAT sectors are zero). */
    u32 fat_hdr_secs = ((2u + total_used_clus) * 4u + INST_SECTOR - 1u) / INST_SECTOR;

    u8 *fat_hdr = (u8 *)calloc(fat_hdr_secs, INST_SECTOR);
    if (!fat_hdr) {
        free(rsvd_buf);
        return PETRA_INST_ERR_IO;
    }

    wr32le(fat_hdr + 0 * 4, 0x0FFFFFF8u);
    wr32le(fat_hdr + 1 * 4, FAT32_EOC);
    wr32le(fat_hdr + 2 * 4, FAT32_EOC); /* root */
    wr32le(fat_hdr + 3 * 4, FAT32_EOC); /* EFI */
    wr32le(fat_hdr + 4 * 4, FAT32_EOC); /* BOOT */
    for (u32 i = 0; i < file_clus; i++) {
        u32 c = 5u + i;
        wr32le(fat_hdr + c * 4, (i + 1u < file_clus) ? (c + 1u) : FAT32_EOC);
    }

    /* 3. Data clusters: cluster 2 (root), 3 (EFI), 4 (BOOT), 5.. (BOOTX64.EFI). */
    u32 data_used_secs = total_used_clus * spc;

    u8 *data_buf = (u8 *)calloc(data_used_secs, INST_SECTOR);
    if (!data_buf) {
        free(fat_hdr);
        free(rsvd_buf);
        return PETRA_INST_ERR_IO;
    }

    /* Cluster 2: root */
    u8 *c_root = data_buf + 0 * clus_bytes;
    fat32_put_dir_entry(c_root + 0, "PETRABOOT  ", FAT_ATTR_VOLUME_ID, 0, 0);
    fat32_put_dir_entry(c_root + 32, "EFI        ", FAT_ATTR_DIR, 3, 0);

    /* Cluster 3: \EFI */
    u8 *c_efi = data_buf + 1 * clus_bytes;
    fat32_put_dir_entry(c_efi + 0, ".          ", FAT_ATTR_DIR, 3, 0);
    fat32_put_dir_entry(c_efi + 32, "..         ", FAT_ATTR_DIR, 0, 0);
    fat32_put_dir_entry(c_efi + 64, "BOOT       ", FAT_ATTR_DIR, 4, 0);

    /* Cluster 4: \EFI\BOOT */
    u8 *c_boot = data_buf + 2 * clus_bytes;
    fat32_put_dir_entry(c_boot + 0, ".          ", FAT_ATTR_DIR, 4, 0);
    fat32_put_dir_entry(c_boot + 32, "..         ", FAT_ATTR_DIR, 3, 0);
    fat32_put_dir_entry(c_boot + 64, "BOOTX64 EFI", FAT_ATTR_ARCHIVE, 5, bootsel_len);

    /* Clusters 5..: bootsel.efi */
    memcpy(data_buf + 3 * clus_bytes, bootsel, bootsel_len);

    u64 fat1_lba = ly->boot_start + rsvd;
    u64 fat2_lba = fat1_lba + fsz;
    u64 data_lba = fat2_lba + fsz;

    u32 rc = raw_write_all(ly->boot_start, rsvd_buf, rsvd);
    if (rc == PETRA_INST_OK) {
        rc = raw_write_all(fat1_lba, fat_hdr, fat_hdr_secs);
    }

    if (rc == PETRA_INST_OK && fsz > fat_hdr_secs) {
        rc = raw_zero_range(fat1_lba + fat_hdr_secs, fsz - fat_hdr_secs, work, work_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_write_all(fat2_lba, fat_hdr, fat_hdr_secs);
    }

    if (rc == PETRA_INST_OK && fsz > fat_hdr_secs) {
        rc = raw_zero_range(fat2_lba + fat_hdr_secs, fsz - fat_hdr_secs, work, work_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_write_all(data_lba, data_buf, data_used_secs);
    }

    if (rc == PETRA_INST_OK) {
        rc = g_fn_flush();
    }

    /* Byte-for-byte readback check of every Boot ESP sector written. */
    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(ly->boot_start, rsvd_buf, rsvd, work, work_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(fat1_lba, fat_hdr, fat_hdr_secs, work, work_sectors);
    }

    if (rc == PETRA_INST_OK && fsz > fat_hdr_secs) {
        rc = raw_verify_zero(fat1_lba + fat_hdr_secs, fsz - fat_hdr_secs, work, work_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(fat2_lba, fat_hdr, fat_hdr_secs, work, work_sectors);
    }

    if (rc == PETRA_INST_OK && fsz > fat_hdr_secs) {
        rc = raw_verify_zero(fat2_lba + fat_hdr_secs, fsz - fat_hdr_secs, work, work_sectors);
    }

    if (rc == PETRA_INST_OK) {
        rc = raw_verify_buf(data_lba, data_buf, data_used_secs, work, work_sectors);
    }

    free(data_buf);
    free(fat_hdr);
    free(rsvd_buf);
    return rc;
}

/* --------------------------------------- Pure-C exFAT Volume Builder */

static u16 exfat_upcase_ch(u16 c)
{
    if ((c >= 0x61 && c <= 0x7A) || (c >= 0xE0 && c <= 0xFE && c != 0xF7)) {
        return (u16)(c - 0x20);
    }

    return c;
}

static u32 exfat_checksum32(const u8 *data, u32 len, int skip_boot_fields)
{
    u32 cs = 0;
    for (u32 i = 0; i < len; i++) {
        if (skip_boot_fields && (i == 106 || i == 107 || i == 112)) {
            continue;
        }

        cs = ((cs >> 1) | ((cs & 1u) << 31)) + data[i];
    }
    return cs;
}

static u16 exfat_checksum16(const u8 *data, u32 len, int skip_set_cs)
{
    u16 cs = 0;
    for (u32 i = 0; i < len; i++) {
        if (skip_set_cs && (i == 2 || i == 3)) {
            continue;
        }

        cs = (u16)(((cs >> 1) | ((cs & 1u) << 15)) + data[i]);
    }
    return cs;
}

static u16 exfat_name_hash(const char *name)
{
    u16 cs = 0;
    for (const char *p = name; *p; p++) {
        u16 uc = exfat_upcase_ch((u8)*p);
        u8 b0 = (u8)(uc & 0xFFu);
        u8 b1 = (u8)(uc >> 8);
        cs = (u16)(((cs >> 1) | ((cs & 1u) << 15)) + b0);
        cs = (u16)(((cs >> 1) | ((cs & 1u) << 15)) + b1);
    }
    return cs;
}

/* Compressed up-case table matching tools/mkdisk.py exactly (63 u16s = 126 bytes). */
static u32 exfat_build_upcase(u8 *out, u32 cap)
{
    u16 tbl[128];
    u32 n = 0;
    tbl[n++] = 0xFFFF;
    tbl[n++] = 0x61;
    for (u16 c = 0x61; c < 0x7B; c++) {
        tbl[n++] = exfat_upcase_ch(c);
    }
    tbl[n++] = 0xFFFF;
    tbl[n++] = 0xE0 - 0x7B;
    for (u16 c = 0xE0; c < 0xFF; c++) {
        tbl[n++] = exfat_upcase_ch(c);
    }
    tbl[n++] = 0xFFFF;
    tbl[n++] = (u16)(0x10000u - 0xFFu);

    u32 bytes = n * 2u;
    if (bytes > cap) {
        return 0;
    }

    for (u32 i = 0; i < n; i++) {
        wr16le(out + i * 2u, tbl[i]);
    }
    return bytes;
}

static void exfat_dos_time(u32 *ts_out, u8 *ms10_out)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    u32 y = st.wYear < 1980 ? 1980 : (st.wYear > 2107 ? 2107 : st.wYear);
    *ts_out = ((y - 1980u) << 25) | ((u32)st.wMonth << 21) | ((u32)st.wDay << 16) |
              ((u32)st.wHour << 11) | ((u32)st.wMinute << 5) | ((u32)st.wSecond / 2u);
    *ms10_out = (u8)((st.wSecond % 2u) * 100u);
}

#define EXFAT_INIT_NODES 256
#define EXFAT_MAX_NODES  16384

/* exFAT directory entry types and end-of-chain marker (matching kernel/fs/exfat.c) */
#define E_BITMAP 0x81
#define E_UPCASE 0x82
#define E_LABEL  0x83
#define E_FILE   0x85
#define E_STREAM 0xC0
#define E_NAME   0xC1
#define EOC      0xFFFFFFFFu

typedef struct ExNode {
    char name[128];
    char src_path[MAX_PATH];
    int is_dir;
    int parent; /* -1 for root */
    u64 size;
    u32 first_clus;
    u32 nclus;
} ExNode;

typedef struct ExPlan {
    ExNode *nodes;
    int nnodes;
    int nodes_cap;
    u64 vol_start;
    u64 vol_len;
    u32 clus_bytes;
    u32 spc;
    u32 fat_off;
    u32 fat_len;
    u32 heap_off;
    u32 cc;
    u32 bm_first, bm_nclus, bm_bytes;
    u32 up_first, up_nclus, up_bytes, up_sum;
    u32 used_clus;
    u32 serial;
    u32 ts;
    u8 ms10;
    u64 total_file_bytes;
    u8 up_data[256];
} ExPlan;

static int ex_grow_nodes(ExPlan *p)
{
    if (p->nnodes < p->nodes_cap) {
        return 1;
    }

    if (p->nodes_cap >= EXFAT_MAX_NODES) {
        return 0;
    }

    int ncap = p->nodes_cap ? (p->nodes_cap * 2) : EXFAT_INIT_NODES;
    if (ncap > EXFAT_MAX_NODES) {
        ncap = EXFAT_MAX_NODES;
    }

    ExNode *nn = (ExNode *)realloc(p->nodes, (size_t)ncap * sizeof(ExNode));
    if (!nn) {
        return 0;
    }

    p->nodes = nn;
    p->nodes_cap = ncap;
    return 1;
}

static int ex_find_child(const ExPlan *p, int parent, const char *name)
{
    for (int i = 1; i < p->nnodes; i++) {
        if (p->nodes[i].parent == parent && _stricmp(p->nodes[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static int ex_ensure_dir(ExPlan *p, const char *rel_path)
{
    int cur = 0; /* root */
    const char *s = rel_path;
    while (*s) {
        while (*s == '\\' || *s == '/') {
            s++;
        }

        if (!*s) {
            break;
        }

        char comp[128];
        int n = 0;
        while (*s && *s != '\\' && *s != '/') {
            if (n >= 127) {
                return -1;
            }

            comp[n++] = *s++;
        }
        comp[n] = 0;

        int idx = ex_find_child(p, cur, comp);
        if (idx < 0) {
            if (!ex_grow_nodes(p)) {
                return -1;
            }

            idx = p->nnodes++;
            memset(&p->nodes[idx], 0, sizeof(ExNode));
            snprintf(p->nodes[idx].name, sizeof p->nodes[idx].name, "%s", comp);
            p->nodes[idx].is_dir = 1;
            p->nodes[idx].parent = cur;
        }

        if (!p->nodes[idx].is_dir) {
            return -1;
        }

        cur = idx;
    }
    return cur;
}

static int ex_add_file(ExPlan *p, const char *dest_dir, const char *fname, const char *src_path,
                       u64 size)
{
    if (!fname || !fname[0] || strlen(fname) >= 128 || strlen(src_path) >= MAX_PATH) {
        return 0;
    }

    int dir = ex_ensure_dir(p, dest_dir);
    if (dir < 0) {
        return 0;
    }

    int existing = ex_find_child(p, dir, fname);
    if (existing >= 0) {
        return 1; /* already added */
    }

    if (!ex_grow_nodes(p)) {
        return 0;
    }

    int idx = p->nnodes++;
    memset(&p->nodes[idx], 0, sizeof(ExNode));
    snprintf(p->nodes[idx].name, sizeof p->nodes[idx].name, "%s", fname);
    snprintf(p->nodes[idx].src_path, sizeof p->nodes[idx].src_path, "%s", src_path);
    p->nodes[idx].is_dir = 0;
    p->nodes[idx].parent = dir;
    p->nodes[idx].size = size;
    p->total_file_bytes += size;
    return 1;
}

static int ex_collect_dir_recursive(ExPlan *p, const char *src_dir, const char *dest_dir, int depth)
{
    if (depth > 8) {
        return 0;
    }

    char pat[300];

    if (snprintf(pat, sizeof pat, "%s\\*", src_dir) >= (int)sizeof pat) {
        return 0;
    }

    WIN32_FIND_DATAA fd;

    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD le = GetLastError();
        if (le == ERROR_FILE_NOT_FOUND || le == ERROR_PATH_NOT_FOUND) {
            return 1; /* absent optional directory is OK */
        }

        return 0;
    }

    int ok = 1;
    for (;;) {
        if (strcmp(fd.cFileName, ".") != 0 && strcmp(fd.cFileName, "..") != 0) {
            char child_src[300], child_dst[300];

            if (snprintf(child_src, sizeof child_src, "%s\\%s", src_dir, fd.cFileName) >=
                (int)sizeof child_src) {
                ok = 0;
                break;
            }

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (snprintf(child_dst, sizeof child_dst, "%s\\%s", dest_dir, fd.cFileName) >=
                        (int)sizeof child_dst ||
                    ex_ensure_dir(p, child_dst) < 0 ||
                    !ex_collect_dir_recursive(p, child_src, child_dst, depth + 1)) {
                    ok = 0;
                    break;
                }
            } else {
                u64 fsz = ((u64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                if (!ex_add_file(p, dest_dir, fd.cFileName, child_src, fsz)) {
                    ok = 0;
                    break;
                }
            }
        }

        if (!FindNextFileA(h, &fd)) {
            if (GetLastError() != ERROR_NO_MORE_FILES) {
                ok = 0;
            }

            break;
        }
    }
    FindClose(h);
    return ok;
}

static int ex_add_if_exists(ExPlan *p, const char *src_path, const char *dest_dir,
                            const char *fname)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;

    if (!GetFileAttributesExA(src_path, GetFileExInfoStandard, &fad)) {
        DWORD le = GetLastError();
        return (le == ERROR_FILE_NOT_FOUND || le == ERROR_PATH_NOT_FOUND) ? 1 : 0;
    }

    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        return 1;
    }

    u64 fsz = ((u64)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    return ex_add_file(p, dest_dir, fname, src_path, fsz);
}

static u32 ex_dir_byte_size(const ExPlan *p, int dir_idx)
{
    u32 entries = (dir_idx == 0) ? 3u : 0u; /* label + bitmap + upcase in root */
    for (int i = 1; i < p->nnodes; i++) {
        if (p->nodes[i].parent == dir_idx) {
            u32 nlen = (u32)strlen(p->nodes[i].name);
            entries += 2u + (nlen + 14u) / 15u;
        }
    }

    u32 bytes = entries * 32u;
    if (bytes < p->clus_bytes) {
        bytes = p->clus_bytes;
    }

    return ((bytes + p->clus_bytes - 1u) / p->clus_bytes) * p->clus_bytes;
}

static u64 ex_heap_lba(const ExPlan *p, u32 clus)
{
    return p->vol_start + (u64)p->heap_off + (u64)(clus - 2u) * p->spc;
}

static int exfat_prepare_plan(ExPlan *p, u64 vol_start, u64 vol_len, char *err_path, size_t err_cap)
{
    memset(p, 0, sizeof *p);

    if (err_path && err_cap) {
        err_path[0] = 0;
    }

    if (!ex_grow_nodes(p)) {
        return 0;
    }

    p->vol_start = vol_start;
    p->vol_len = vol_len;
    u64 vol_bytes = vol_len * INST_SECTOR;
    p->clus_bytes = (vol_bytes <= (256ull << 20))  ? 4096u
                    : (vol_bytes <= (32ull << 30)) ? 32768u
                                                   : 131072u;
    p->spc = p->clus_bytes / INST_SECTOR;

    u32 fo = p->spc > 24u ? p->spc : 24u;
    p->fat_off = ((fo + p->spc - 1u) / p->spc) * p->spc;
    u64 cc0 = (vol_len - p->fat_off) / p->spc;
    p->fat_len = (u32)(((cc0 + 2ull) * 4ull + INST_SECTOR - 1ull) / INST_SECTOR);
    p->heap_off = ((p->fat_off + p->fat_len + p->spc - 1u) / p->spc) * p->spc;

    u64 cc = (vol_len - p->heap_off) / p->spc;
    if (cc > 0xFFFFFFF5ull) {
        cc = 0xFFFFFFF5ull;
    }

    if (cc < 16ull) {
        return 0;
    }

    p->cc = (u32)cc;

    /* Root node */
    p->nnodes = 1;
    memset(&p->nodes[0], 0, sizeof(ExNode));
    p->nodes[0].is_dir = 1;
    p->nodes[0].parent = -1;

    /* Default folders matching mkusb_img.py */
    static const char *const k_dirs[] = {
        "\\PetraOS\\firmware\\amdgpu",
        "\\PetraOS\\firmware\\nvidia\\ga102\\gsp",
        "\\PetraOS\\firmware\\iwlwifi",
        "\\PetraOS\\firmware\\mediatek",
        "\\PetraOS\\config",
        "\\Apps",
        "\\Home",
        "\\licenses",
    };
    for (int i = 0; i < (int)(sizeof(k_dirs) / sizeof(k_dirs[0])); i++) {
        if (ex_ensure_dir(p, k_dirs[i]) < 0) {
            return 0;
        }
    }

    /* Copy licences and any firmware found on USB C: (never silently drop files). */
    if (!ex_add_if_exists(p, "C:\\LICENSE", "", "LICENSE") ||
        !ex_add_if_exists(p, "C:\\THIRD_PARTY_NOTICES.md", "", "THIRD_PARTY_NOTICES.md") ||
        !ex_collect_dir_recursive(p, "C:\\licenses", "\\licenses", 0) ||
        !ex_collect_dir_recursive(p, "C:\\PetraOS\\firmware", "\\PetraOS\\firmware", 0)) {
        return 0;
    }

    /* Verify every planned source file on USB can be opened before touching the target drive. */
    for (int i = 1; i < p->nnodes; i++) {
        if (p->nodes[i].is_dir) {
            continue;
        }

        HANDLE hf = CreateFileA(p->nodes[i].src_path, GENERIC_READ, FILE_SHARE_READ, NULL,
                                OPEN_EXISTING, 0, NULL);
        if (hf == INVALID_HANDLE_VALUE) {
            if (err_path && err_cap) {
                snprintf(err_path, err_cap, "%s", p->nodes[i].src_path);
            }

            return 0;
        }

        CloseHandle(hf);
    }

    /* Allocate bitmap, upcase, root dir, then all subdirs/files contiguously. */
    p->up_bytes = exfat_build_upcase(p->up_data, sizeof p->up_data);
    p->up_sum = exfat_checksum32(p->up_data, p->up_bytes, 0);
    p->bm_bytes = (p->cc + 7u) / 8u;

    u32 nxt = 2u;
    p->bm_first = nxt;
    p->bm_nclus = (p->bm_bytes + p->clus_bytes - 1u) / p->clus_bytes;
    nxt += p->bm_nclus;

    p->up_first = nxt;
    p->up_nclus = (p->up_bytes + p->clus_bytes - 1u) / p->clus_bytes;
    nxt += p->up_nclus;

    for (int i = 0; i < p->nnodes; i++) {
        if (p->nodes[i].is_dir) {
            p->nodes[i].size = ex_dir_byte_size(p, i);
        }

        u32 nc = (u32)((p->nodes[i].size + p->clus_bytes - 1ull) / p->clus_bytes);
        p->nodes[i].first_clus = nc ? nxt : 0u;
        p->nodes[i].nclus = nc;
        nxt += nc;

        if (nxt - 2u > p->cc) {
            return 0;
        }
    }
    p->used_clus = nxt - 2u;
    gen_random_bytes((u8 *)&p->serial, 4);
    exfat_dos_time(&p->ts, &p->ms10);
    return 1;
}

static void exfat_free_plan(ExPlan *p)
{
    if (p->nodes) {
        free(p->nodes);
        p->nodes = NULL;
    }
}

static void exfat_build_boot_region(const ExPlan *p, u8 reg12[12 * INST_SECTOR])
{
    memset(reg12, 0, 12 * INST_SECTOR);
    u8 *bs = reg12;
    bs[0] = 0xEB;
    bs[1] = 0x76;
    bs[2] = 0x90;
    memcpy(bs + 3, "EXFAT   ", 8);
    wr64le(bs + 64, p->vol_start);
    wr64le(bs + 72, p->vol_len);
    wr32le(bs + 80, p->fat_off);
    wr32le(bs + 84, p->fat_len);
    wr32le(bs + 88, p->heap_off);
    wr32le(bs + 92, p->cc);
    wr32le(bs + 96, p->nodes[0].first_clus);
    wr32le(bs + 100, p->serial);
    wr16le(bs + 104, 0x0100u);
    wr16le(bs + 106, 0u);
    bs[108] = 9u; /* 2^9 = 512 */
    u8 spc_shift = 0;
    for (u32 v = p->spc; v > 1u; v >>= 1) {
        spc_shift++;
    }
    bs[109] = spc_shift;
    bs[110] = 1u;
    bs[111] = 0x80u;
    bs[112] = (u8)((u64)p->used_clus * 100ull / p->cc);
    bs[510] = 0x55;
    bs[511] = 0xAA;

    for (int i = 1; i <= 8; i++) {
        reg12[i * INST_SECTOR + 510] = 0x55;
        reg12[i * INST_SECTOR + 511] = 0xAA;
    }
    u32 cs = exfat_checksum32(reg12, 11 * INST_SECTOR, 1);
    u8 *csec = reg12 + 11 * INST_SECTOR;
    for (u32 i = 0; i < INST_SECTOR; i += 4) {
        wr32le(csec + i, cs);
    }
}

static u8 *exfat_build_dir_buf(const ExPlan *p, int dir_idx, u32 *out_bytes)
{
    u32 bytes = (u32)p->nodes[dir_idx].size;

    u8 *buf = (u8 *)calloc(1, bytes);
    if (!buf) {
        return NULL;
    }

    u8 *w = buf;

    if (dir_idx == 0) {
        /* Volume Label "PETRAOS" */
        w[0] = E_LABEL;
        w[1] = 7;
        const char *lab = "PETRAOS";
        for (int i = 0; i < 7; i++) {
            w[2 + i * 2] = (u8)lab[i];
            w[3 + i * 2] = 0;
        }
        w += 32;

        /* Allocation Bitmap */
        w[0] = E_BITMAP;
        w[1] = 0;
        wr32le(w + 20, p->bm_first);
        wr64le(w + 24, p->bm_bytes);
        w += 32;

        /* Up-case Table */
        w[0] = E_UPCASE;
        wr32le(w + 4, p->up_sum);
        wr32le(w + 20, p->up_first);
        wr64le(w + 24, p->up_bytes);
        w += 32;
    }

    for (int i = 1; i < p->nnodes; i++) {
        if (p->nodes[i].parent != dir_idx) {
            continue;
        }

        const ExNode *ch = &p->nodes[i];
        u32 nlen = (u32)strlen(ch->name);
        u32 nparts = (nlen + 14u) / 15u;
        u32 set_bytes = (2u + nparts) * 32u;
        u8 *set = w;

        /* File entry */
        set[0] = E_FILE;
        set[1] = (u8)(1u + nparts);
        wr16le(set + 4, (u16)(ch->is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE));
        wr32le(set + 8, p->ts);
        wr32le(set + 12, p->ts);
        wr32le(set + 16, p->ts);
        set[20] = p->ms10;
        set[21] = p->ms10;

        /* Stream Extension */
        u8 *se = set + 32;
        se[0] = E_STREAM;
        se[1] = (u8)(0x01u | (ch->size ? 0x02u : 0u)); /* AllocationPossible | NoFatChain */
        se[3] = (u8)nlen;
        wr16le(se + 4, exfat_name_hash(ch->name));
        wr64le(se + 8, ch->size);
        wr32le(se + 20, ch->first_clus);
        wr64le(se + 24, ch->size);

        /* File Name entries */
        for (u32 k = 0; k < nparts; k++) {
            u8 *fn = set + (2u + k) * 32u;
            fn[0] = E_NAME;
            fn[1] = 0;
            for (u32 j = 0; j < 15u; j++) {
                u32 idx = k * 15u + j;
                if (idx < nlen) {
                    fn[2u + j * 2u] = (u8)ch->name[idx];
                    fn[3u + j * 2u] = 0;
                }
            }
        }
        u16 cs = exfat_checksum16(set, set_bytes, 1);
        wr16le(set + 2, cs);
        w += set_bytes;
    }
    *out_bytes = bytes;
    return buf;
}

typedef void (*ExProgressFn)(u64 done_bytes, u64 total_bytes, void *ctx);

/* Write all exFAT metadata (boot regions, FAT, bitmap, upcase, dirs) and stream
   all collected files from USB into the target drive. */
static u32 exfat_write_volume(const ExPlan *p, u8 *chunk_buf, u64 chunk_secs, ExProgressFn cb,
                              void *cb_ctx, char *fail_path, size_t fail_cap)
{
    if (fail_path && fail_cap) {
        fail_path[0] = 0;
    }

    u32 rc;
    /* 1. Main and backup boot regions */
    u8 reg12[12 * INST_SECTOR];
    exfat_build_boot_region(p, reg12);

    rc = raw_write_all(p->vol_start, reg12, 12);
    if (rc != PETRA_INST_OK) {
        return rc;
    }

    rc = raw_write_all(p->vol_start + 12, reg12, 12);
    if (rc != PETRA_INST_OK) {
        return rc;
    }

    /* 2. FAT (entries 0 .. used_clus + 1: chains for bitmap, upcase, root dir) */
    u32 fat_entries = p->used_clus + 2u;
    u32 fat_secs = (fat_entries * 4u + INST_SECTOR - 1u) / INST_SECTOR;

    u8 *fat = (u8 *)calloc(fat_secs, INST_SECTOR);
    if (!fat) {
        return PETRA_INST_ERR_IO;
    }

    wr32le(fat + 0 * 4, 0xFFFFFFF8u);
    wr32le(fat + 1 * 4, EOC);
    u32 chains[3][2] = {
        {p->bm_first, p->bm_nclus},
        {p->up_first, p->up_nclus},
        {p->nodes[0].first_clus, p->nodes[0].nclus},
    };
    for (int c = 0; c < 3; c++) {
        for (u32 i = 0; i < chains[c][1]; i++) {
            u32 cl = chains[c][0] + i;
            wr32le(fat + cl * 4, (i + 1u < chains[c][1]) ? (cl + 1u) : EOC);
        }
    }
    rc = raw_write_all(p->vol_start + p->fat_off, fat, fat_secs);
    free(fat);

    if (rc != PETRA_INST_OK) {
        return rc;
    }

    /* 3. Allocation bitmap (stream full bm_nclus * spc sectors so no stale garbage remains) */
    u64 bm_total_secs = (u64)p->bm_nclus * p->spc;
    u64 bm_lba = ex_heap_lba(p, p->bm_first);
    u64 written_bytes = 0;
    u32 used_full_bytes = p->used_clus / 8u;
    u8 used_rem_mask = (u8)((1u << (p->used_clus % 8u)) - 1u);
    while (bm_total_secs > 0) {
        u64 s = bm_total_secs > chunk_secs ? chunk_secs : bm_total_secs;
        u64 b = s * INST_SECTOR;
        memset(chunk_buf, 0, (size_t)b);

        if (written_bytes < used_full_bytes) {
            u64 fill = used_full_bytes - written_bytes;
            if (fill > b) {
                fill = b;
            }

            memset(chunk_buf, 0xFF, (size_t)fill);
        }

        if (used_rem_mask && used_full_bytes >= written_bytes &&
            used_full_bytes < written_bytes + b) {
            chunk_buf[used_full_bytes - written_bytes] = used_rem_mask;
        }

        rc = raw_write_all(bm_lba, chunk_buf, s);
        if (rc != PETRA_INST_OK) {
            return rc;
        }

        bm_lba += s;
        bm_total_secs -= s;
        written_bytes += b;
    }

    /* 4. Upcase table */
    u64 up_secs = (u64)p->up_nclus * p->spc;
    memset(chunk_buf, 0, (size_t)(up_secs * INST_SECTOR));
    memcpy(chunk_buf, p->up_data, p->up_bytes);

    rc = raw_write_all(ex_heap_lba(p, p->up_first), chunk_buf, up_secs);
    if (rc != PETRA_INST_OK) {
        return rc;
    }

    /* 5. Directories and files */
    u64 copied = 0;
    for (int i = 0; i < p->nnodes; i++) {
        const ExNode *n = &p->nodes[i];
        if (n->is_dir) {
            u32 dbytes = 0;

            u8 *dbuf = exfat_build_dir_buf(p, i, &dbytes);
            if (!dbuf) {
                return PETRA_INST_ERR_IO;
            }

            rc = raw_write_all(ex_heap_lba(p, n->first_clus), dbuf, dbytes / INST_SECTOR);
            free(dbuf);

            if (rc != PETRA_INST_OK) {
                return rc;
            }
        } else if (n->size > 0) {
            HANDLE hf = CreateFileA(n->src_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                    0, NULL);
            if (hf == INVALID_HANDLE_VALUE) {
                if (fail_path && fail_cap) {
                    snprintf(fail_path, fail_cap, "%s", n->src_path);
                }

                return INST_RC_SRC_READ;
            }

            u64 lba = ex_heap_lba(p, n->first_clus);
            u64 rem_secs = (u64)n->nclus * p->spc;
            u64 rem_file = n->size;
            while (rem_secs > 0) {
                u64 s = rem_secs > chunk_secs ? chunk_secs : rem_secs;
                u64 b = s * INST_SECTOR;
                memset(chunk_buf, 0, (size_t)b);

                if (rem_file > 0) {
                    DWORD want = (DWORD)(rem_file < b ? rem_file : b);

                    DWORD got = 0;
                    if (!ReadFile(hf, chunk_buf, want, &got, NULL) || got != want) {
                        CloseHandle(hf);

                        if (fail_path && fail_cap) {
                            snprintf(fail_path, fail_cap, "%s", n->src_path);
                        }

                        return INST_RC_SRC_READ;
                    }

                    rem_file -= got;
                    copied += got;
                }

                rc = raw_write_all(lba, chunk_buf, s);
                if (rc != PETRA_INST_OK) {
                    CloseHandle(hf);

                    if (fail_path && fail_cap) {
                        snprintf(fail_path, fail_cap, "%s", n->src_path);
                    }

                    return rc;
                }

                lba += s;
                rem_secs -= s;

                if (cb) {
                    cb(copied, p->total_file_bytes, cb_ctx);
                }
            }
            CloseHandle(hf);
        }
    }
    return g_fn_flush();
}

/* Byte-for-byte read-back verification of every exFAT metadata & file sector. */
static u32 exfat_verify_volume(const ExPlan *p, u8 *exp_buf, u8 *rd_buf, u64 chunk_secs,
                               ExProgressFn cb, void *cb_ctx, char *fail_path, size_t fail_cap)
{
    if (fail_path && fail_cap) {
        fail_path[0] = 0;
    }

    u32 rc;
    u8 reg12[12 * INST_SECTOR];
    exfat_build_boot_region(p, reg12);

    rc = raw_verify_buf(p->vol_start, reg12, 12, rd_buf, chunk_secs);
    if (rc != PETRA_INST_OK) {
        return rc;
    }

    rc = raw_verify_buf(p->vol_start + 12, reg12, 12, rd_buf, chunk_secs);
    if (rc != PETRA_INST_OK) {
        return rc;
    }

    /* Verify FAT */
    u32 fat_entries = p->used_clus + 2u;
    u32 fat_secs = (fat_entries * 4u + INST_SECTOR - 1u) / INST_SECTOR;

    u8 *fat = (u8 *)calloc(fat_secs, INST_SECTOR);
    if (!fat) {
        return PETRA_INST_ERR_IO;
    }

    wr32le(fat + 0 * 4, 0xFFFFFFF8u);
    wr32le(fat + 1 * 4, EOC);
    u32 chains[3][2] = {
        {p->bm_first, p->bm_nclus},
        {p->up_first, p->up_nclus},
        {p->nodes[0].first_clus, p->nodes[0].nclus},
    };
    for (int c = 0; c < 3; c++) {
        for (u32 i = 0; i < chains[c][1]; i++) {
            u32 cl = chains[c][0] + i;
            wr32le(fat + cl * 4, (i + 1u < chains[c][1]) ? (cl + 1u) : EOC);
        }
    }
    rc = raw_verify_buf(p->vol_start + p->fat_off, fat, fat_secs, rd_buf, chunk_secs);
    free(fat);

    if (rc != PETRA_INST_OK) {
        return rc;
    }

    /* Verify Allocation Bitmap */
    u64 bm_total_secs = (u64)p->bm_nclus * p->spc;
    u64 bm_lba = ex_heap_lba(p, p->bm_first);
    u64 checked_bytes = 0;
    u32 used_full_bytes = p->used_clus / 8u;
    u8 used_rem_mask = (u8)((1u << (p->used_clus % 8u)) - 1u);
    while (bm_total_secs > 0) {
        u64 s = bm_total_secs > chunk_secs ? chunk_secs : bm_total_secs;
        u64 b = s * INST_SECTOR;
        memset(exp_buf, 0, (size_t)b);

        if (checked_bytes < used_full_bytes) {
            u64 fill = used_full_bytes - checked_bytes;
            if (fill > b) {
                fill = b;
            }

            memset(exp_buf, 0xFF, (size_t)fill);
        }

        if (used_rem_mask && used_full_bytes >= checked_bytes &&
            used_full_bytes < checked_bytes + b) {
            exp_buf[used_full_bytes - checked_bytes] = used_rem_mask;
        }

        rc = raw_verify_buf(bm_lba, exp_buf, s, rd_buf, chunk_secs);
        if (rc != PETRA_INST_OK) {
            return rc;
        }

        bm_lba += s;
        bm_total_secs -= s;
        checked_bytes += b;
    }

    /* Verify Upcase */
    u64 up_secs = (u64)p->up_nclus * p->spc;
    memset(exp_buf, 0, (size_t)(up_secs * INST_SECTOR));
    memcpy(exp_buf, p->up_data, p->up_bytes);

    rc = raw_verify_buf(ex_heap_lba(p, p->up_first), exp_buf, up_secs, rd_buf, chunk_secs);
    if (rc != PETRA_INST_OK) {
        return rc;
    }

    /* Verify every directory and every file byte-for-byte against USB source */
    u64 verified = 0;
    for (int i = 0; i < p->nnodes; i++) {
        const ExNode *n = &p->nodes[i];
        if (n->is_dir) {
            u32 dbytes = 0;

            u8 *dbuf = exfat_build_dir_buf(p, i, &dbytes);
            if (!dbuf) {
                return PETRA_INST_ERR_IO;
            }

            rc = raw_verify_buf(ex_heap_lba(p, n->first_clus), dbuf, dbytes / INST_SECTOR, rd_buf,
                                chunk_secs);
            free(dbuf);

            if (rc != PETRA_INST_OK) {
                return rc;
            }
        } else if (n->size > 0) {
            HANDLE hf = CreateFileA(n->src_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                    0, NULL);
            if (hf == INVALID_HANDLE_VALUE) {
                if (fail_path && fail_cap) {
                    snprintf(fail_path, fail_cap, "%s", n->src_path);
                }

                return INST_RC_SRC_READ;
            }

            u64 lba = ex_heap_lba(p, n->first_clus);
            u64 rem_secs = (u64)n->nclus * p->spc;
            u64 rem_file = n->size;
            while (rem_secs > 0) {
                u64 s = rem_secs > chunk_secs ? chunk_secs : rem_secs;
                u64 b = s * INST_SECTOR;
                memset(exp_buf, 0, (size_t)b);

                if (rem_file > 0) {
                    DWORD want = (DWORD)(rem_file < b ? rem_file : b);

                    DWORD got = 0;
                    if (!ReadFile(hf, exp_buf, want, &got, NULL) || got != want) {
                        CloseHandle(hf);

                        if (fail_path && fail_cap) {
                            snprintf(fail_path, fail_cap, "%s", n->src_path);
                        }

                        return INST_RC_SRC_READ;
                    }

                    rem_file -= got;
                    verified += got;
                }

                rc = raw_verify_buf(lba, exp_buf, s, rd_buf, chunk_secs);
                if (rc != PETRA_INST_OK) {
                    CloseHandle(hf);

                    if (fail_path && fail_cap) {
                        snprintf(fail_path, fail_cap, "%s", n->src_path);
                    }

                    return rc;
                }

                lba += s;
                rem_secs -= s;

                if (cb) {
                    cb(verified, p->total_file_bytes, cb_ctx);
                }
            }
            CloseHandle(hf);
        }
    }
    return PETRA_INST_OK;
}
