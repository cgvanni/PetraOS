/* amdgpu.c -- AMD RX 6900 XT (Navi 21): discovery, firmware files, video memory, registers.
 */
#include "amdgpu_int.h"

/* ------------------------------------------- PCIe / Navi 21 discovery */

static const char *amd_device_name(u16 dev)
{
    switch (dev) {
    case PCI_DEV_NAVI21_XTX: return "Radeon RX 6900 XT / 6800 XT (Navi 21 / Sienna Cichlid)";
    case PCI_DEV_NAVI21_XTXH: return "Radeon RX 6900 XT XTXH (Navi 21 / Sienna Cichlid)";
    case PCI_DEV_NAVI21_KXTX: return "Radeon RX 6950 XT (Navi 21 / Sienna Cichlid)";
    case PCI_DEV_NAVI21_PRO_W68: return "Radeon PRO W6800 (Navi 21 / Sienna Cichlid)";
    case PCI_DEV_NAVI21_PRO_V620: return "Radeon PRO V620 (Navi 21 / Sienna Cichlid)";
    case PCI_DEV_NAVI21_PRO_W69: return "Radeon PRO W6900X (Navi 21 / Sienna Cichlid)";
    case PCI_DEV_PHOENIX_1: return "Radeon 780M / 760M (Phoenix / RDNA 3 GFX11.0.1)";
    case PCI_DEV_PHOENIX_2: return "Radeon 740M (Phoenix 2 / RDNA 3 GFX11.0.4)";
    case PCI_DEV_HAWK_POINT: return "Radeon 780M / 760M (Hawk Point / RDNA 3 GFX11.0.1)";
    }
    return "AMD Radeon GPU";
}

static int is_navi21_id(u16 dev)
{
    return dev == PCI_DEV_NAVI21_XTX || dev == PCI_DEV_NAVI21_XTXH || dev == PCI_DEV_NAVI21_KXTX ||
           dev == PCI_DEV_NAVI21_PRO_W68 || dev == PCI_DEV_NAVI21_PRO_V620 ||
           dev == PCI_DEV_NAVI21_PRO_W69;
}

int amdgpu_is_phoenix_id(u16 dev)
{
    return dev == PCI_DEV_PHOENIX_1 || dev == PCI_DEV_PHOENIX_2 || dev == PCI_DEV_HAWK_POINT;
}

AmdRegMap s_regs;

void amdgpu_fill_regmap(AmdRegMap *m, int is_gfx11, u8 gc_rev)
{
    memset(m, 0, sizeof *m);

    if (!is_gfx11) {
        /* Navi 21 (Sienna Cichlid / GC 10.3.0 / GFXHUB 2.1 / PSP 11.0.7 / DCN 3.0) */
        m->is_gfx11 = 0;
        m->use_rs64 = 0;
        m->has_hdp_rdcache_inv = 1;
        m->has_vm_id_aper = 1;
        m->mp0_base_idx = 0;
        m->mp1_base_idx = 0;
        m->mmhub_base_idx = 0;
        m->dcn_num_pipes = 6;
        m->grbm_gfx_cntl_base = 0;
        m->grbm_gfx_cntl = GC_GRBM_GFX_CNTL;
        m->cp_mec_cntl_base = 0;
        m->cp_mec_cntl = GC_CP_MEC_CNTL;
        m->cp_me_cntl_base = 0;
        m->cp_me_cntl = GC_CP_ME_CNTL;
        m->sh_mem_bases_base = 0;
        m->sh_mem_bases = GC_SH_MEM_BASES;
        m->sh_mem_config_base = 0;
        m->sh_mem_config = GC_SH_MEM_CONFIG;
        m->user_sa_cfg_base = 0;
        m->user_sa_cfg = GC_USER_SHADER_ARRAY_CFG;
        m->user_rb_dis_base = 0;
        m->user_rb_dis = GC_USER_RB_BACKEND_DISABLE;
        m->sdma0_f32_cntl_base = 0;
        m->sdma0_f32_cntl = SDMA0_F32_CNTL;
        m->sdma0_utcl1_page = SDMA0_UTCL1_PAGE;
        m->sdma0_utcl1_rd_stat = SDMA0_UTCL1_RD_STATUS;
        m->sdma0_utcl1_wr_stat = SDMA0_UTCL1_WR_STATUS;
        m->rlc_bootload_status = GC_RLC_BOOTLOAD_STATUS;
        m->rlc_cp_schedulers = GC_RLC_CP_SCHEDULERS;
        m->rlc_csib_lo = GC_RLC_CSIB_ADDR_LO;
        m->rlc_csib_hi = GC_RLC_CSIB_ADDR_HI;
        m->rlc_csib_len = GC_RLC_CSIB_LENGTH;
        m->rlc_spm_mc_cntl = GC_RLC_SPM_MC_CNTL;
        m->vm_l2_cntl5 = GC_VM_L2_CNTL5;
        m->vm_ctx0_cntl = GC_VM_CONTEXT0_CNTL;
        m->vm_inv_eng0_req = GC_VM_INV_ENG0_REQ;
        m->vm_inv_eng0_ack = GC_VM_INV_ENG0_ACK;
        m->vm_inv_eng0_range_lo = GC_VM_INV_ENG0_RANGE_LO32;
        m->vm_inv_eng0_range_hi = GC_VM_INV_ENG0_RANGE_HI32;
        m->vm_ctx0_ptb_lo = GC_VM_CTX0_PTB_LO32;
        m->vm_ctx0_ptb_hi = GC_VM_CTX0_PTB_HI32;
        m->vm_ctx0_start_lo = GC_VM_CTX0_START_LO32;
        m->vm_ctx0_start_hi = GC_VM_CTX0_START_HI32;
        m->vm_ctx0_end_lo = GC_VM_CTX0_END_LO32;
        m->vm_ctx0_end_hi = GC_VM_CTX0_END_HI32;
        m->mc_vm_fb_offset = GC_MC_VM_FB_OFFSET;
        m->mc_vm_sys_aper_def_lsb = GC_MC_VM_SYS_APER_DEF_LSB;
        m->mc_vm_sys_aper_def_msb = GC_MC_VM_SYS_APER_DEF_MSB;
        m->mc_vm_fb_loc_base = GC_MC_VM_FB_LOC_BASE;
        m->mc_vm_fb_loc_top = GC_MC_VM_FB_LOC_TOP;
        m->mc_vm_agp_top = GC_MC_VM_AGP_TOP;
        m->mc_vm_agp_bot = GC_MC_VM_AGP_BOT;
        m->mc_vm_agp_base = GC_MC_VM_AGP_BASE;
        m->mc_vm_sys_aper_lo = GC_MC_VM_SYS_APER_LO;
        m->mc_vm_sys_aper_hi = GC_MC_VM_SYS_APER_HI;
        m->mc_vm_l1_tlb_cntl = GC_MC_VM_L1_TLB_CNTL;
        m->mmhub_fb_loc_base = MMHUB_MC_VM_FB_LOC_BASE;
        m->mmhub_fb_loc_top = MMHUB_MC_VM_FB_LOC_TOP;
        m->mmhub_fb_offset = MMHUB_MC_VM_FB_OFFSET;
        m->mmhub_vm_l2_cntl = MMHUB_VM_L2_CNTL;
        m->mmhub_vm_ctx0_cntl = MMHUB_VM_CONTEXT0_CNTL;
        m->nbio_bif_fb_en = NBIO_BIF_FB_EN;
    } else {
        /* Phoenix / Hawk Point (GC 11.0.1 & 11.0.4 / GFXHUB 3.0.3 / MMHUB 3.0.1 / PSP 13.0.4/11 /
         * DCN 3.1.4) */
        m->is_gfx11 = 1;
        m->use_rs64 = 0; /* enabled dynamically when PFP fw is v2.0 RS64 */
        m->has_hdp_rdcache_inv = 0;
        m->has_vm_id_aper = 1;
        m->mp0_base_idx = 1;
        m->mp1_base_idx = 1;
        m->mmhub_base_idx = 1;
        m->dcn_num_pipes = 4;
        m->grbm_gfx_cntl_base = 1;
        m->grbm_gfx_cntl = GC11_GRBM_GFX_CNTL;
        m->cp_mec_cntl_base = 1;
        m->cp_mec_cntl = GC11_CP_MEC_CNTL;
        m->cp_me_cntl_base = 1;
        m->cp_me_cntl = GC11_CP_ME_CNTL;
        m->sh_mem_bases_base = 1;
        m->sh_mem_bases = GC11_SH_MEM_BASES;
        m->sh_mem_config_base = 1;
        m->sh_mem_config = GC11_SH_MEM_CONFIG;
        m->user_sa_cfg_base = 1;
        m->user_sa_cfg = GC11_USER_SHADER_ARRAY_CFG;
        m->user_rb_dis_base = 1;
        m->user_rb_dis = GC11_USER_RB_BACKEND_DIS;
        m->sdma0_f32_cntl_base = 1;
        m->sdma0_f32_cntl = GC11_SDMA0_F32_CNTL;
        m->sdma0_utcl1_page = GC11_SDMA0_UTCL1_PAGE;
        m->sdma0_utcl1_rd_stat = GC11_SDMA0_UTCL1_RD_STAT;
        m->sdma0_utcl1_wr_stat = GC11_SDMA0_UTCL1_WR_STAT;
        m->rlc_bootload_status =
            (gc_rev == 1u || gc_rev == 4u) ? GC11_RLC_BOOTLOAD_11_0_1 : GC11_RLC_BOOTLOAD_11_0_0;
        m->rlc_cp_schedulers = GC11_RLC_CP_SCHEDULERS;
        m->rlc_csib_lo = GC11_RLC_CSIB_ADDR_LO;
        m->rlc_csib_hi = GC11_RLC_CSIB_ADDR_HI;
        m->rlc_csib_len = GC11_RLC_CSIB_LENGTH;
        m->rlc_spm_mc_cntl = GC11_RLC_SPM_MC_CNTL;
        m->vm_l2_cntl5 = GC11_VM_L2_CNTL5;
        m->vm_ctx0_cntl = GC11_VM_CONTEXT0_CNTL;
        m->vm_inv_eng0_req = GC11_VM_INV_ENG0_REQ;
        m->vm_inv_eng0_ack = GC11_VM_INV_ENG0_ACK;
        m->vm_inv_eng0_range_lo = GC11_VM_INV_ENG0_RANGE_LO32;
        m->vm_inv_eng0_range_hi = GC11_VM_INV_ENG0_RANGE_HI32;
        m->vm_ctx0_ptb_lo = GC11_VM_CTX0_PTB_LO32;
        m->vm_ctx0_ptb_hi = GC11_VM_CTX0_PTB_HI32;
        m->vm_ctx0_start_lo = GC11_VM_CTX0_START_LO32;
        m->vm_ctx0_start_hi = GC11_VM_CTX0_START_HI32;
        m->vm_ctx0_end_lo = GC11_VM_CTX0_END_LO32;
        m->vm_ctx0_end_hi = GC11_VM_CTX0_END_HI32;
        m->mc_vm_fb_offset = GC11_MC_VM_FB_OFFSET;
        m->mc_vm_sys_aper_def_lsb = GC11_MC_VM_SYS_APER_DEF_LSB;
        m->mc_vm_sys_aper_def_msb = GC11_MC_VM_SYS_APER_DEF_MSB;
        m->mc_vm_fb_loc_base = GC11_MC_VM_FB_LOC_BASE;
        m->mc_vm_fb_loc_top = GC11_MC_VM_FB_LOC_TOP;
        m->mc_vm_agp_top = GC11_MC_VM_AGP_TOP;
        m->mc_vm_agp_bot = GC11_MC_VM_AGP_BOT;
        m->mc_vm_agp_base = GC11_MC_VM_AGP_BASE;
        m->mc_vm_sys_aper_lo = GC11_MC_VM_SYS_APER_LO;
        m->mc_vm_sys_aper_hi = GC11_MC_VM_SYS_APER_HI;
        m->mc_vm_l1_tlb_cntl = GC11_MC_VM_L1_TLB_CNTL;
        m->mmhub_fb_loc_base = MMHUB3_MC_VM_FB_LOC_BASE;
        m->mmhub_fb_loc_top = MMHUB3_MC_VM_FB_LOC_TOP;
        m->mmhub_fb_offset = MMHUB3_MC_VM_FB_OFFSET;
        m->mmhub_vm_l2_cntl = MMHUB3_VM_L2_CNTL;
        m->mmhub_vm_ctx0_cntl = MMHUB3_VM_CONTEXT0_CNTL;
        m->nbio_bif_fb_en = NBIO77_BIF_FB_EN;
    }
}

static int s_pci_probed;
static int s_pci_found;
static AmdGpuInfo s_pci_info;

int amdgpu_probe(AmdGpuInfo *out)
{
    /* Cache the first PCI walk so pci_bar() never toggles memory decode on a live GPU. */
    if (!s_pci_probed) {
        s_pci_probed = 1;
        memset(&s_pci_info, 0, sizeof s_pci_info);
        amdgpu_fill_regmap(&s_regs, 0, 0);
        PciDev d;
        for (int idx = 0; pci_find_vendor(PCI_VENDOR_AMD, idx, &d); idx++) {
            if (d.class_code != AMD_PCI_CLASS_DISPLAY) {
                continue; /* Display controller (VGA / 3D) */
            }

            s_pci_info.present = 1;
            s_pci_info.is_navi21 = is_navi21_id(d.device);
            s_pci_info.is_phoenix = amdgpu_is_phoenix_id(d.device);
            s_pci_info.is_supported = s_pci_info.is_navi21 || s_pci_info.is_phoenix;

            if (s_pci_info.is_navi21) {
                s_pci_info.gc_major = 10;
                s_pci_info.gc_minor = 3;
                s_pci_info.gc_rev = 0;
            } else if (s_pci_info.is_phoenix) {
                s_pci_info.gc_major = 11;
                s_pci_info.gc_minor = 0;
                s_pci_info.gc_rev = (d.device == PCI_DEV_PHOENIX_2) ? 4 : 1;
            }

            s_pci_info.pci = d;
            s_pci_info.name = amd_device_name(d.device);
            s_pci_info.vram_bar = pci_bar(&d, 0, &s_pci_info.vram_size);
            s_pci_info.doorbell_bar = pci_bar(&d, 2, &s_pci_info.doorbell_size);
            s_pci_info.mmio_bar = pci_bar(&d, 5, &s_pci_info.mmio_size);
            pci_link_info(&d, &s_pci_info.pcie_gen, &s_pci_info.pcie_width);
            s_pci_info.has_rebar =
                pci_rebar_info(&d, 0, &s_pci_info.rebar_sup_mask, &s_pci_info.rebar_cur_mb);
            s_pci_info.has_msix = pci_find_cap(&d, AMD_PCI_CAP_MSIX) != 0;
            s_pci_info.has_msi = pci_find_cap(&d, AMD_PCI_CAP_MSI) != 0;
            amdgpu_fill_regmap(&s_regs, s_pci_info.is_phoenix, s_pci_info.gc_rev);
            s_pci_found = 1;
            break;
        }
    }

    if (out) {
        *out = s_pci_info;
    }

    return s_pci_found;
}

int gpu_has_radv_icd(void)
{
    AmdGpuInfo gi;

    if (!amdgpu_probe(&gi) || !gi.is_supported) {
        return 0;
    }

    FsStat st;
    return vfs_stat("C:\\PetraOS\\system\\vulkan_radeon.dll", &st) == FS_OK &&
           !(st.attr & FS_ATTR_DIR);
}

/* ------------------------------------------- firmware header validation */

u32 amdgpu_crc32(const void *data, usize len)
{
    const u8 *p = (const u8 *)data;
    u32 crc = 0xFFFFFFFFu;
    for (usize i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (u32) - (i32)(crc & 1u));
        }
    }
    return ~crc;
}

int amdgpu_fw_parse(const void *buf, usize len, AmdCommonFwHdr *out, const u8 **payload_out)
{
    if (!buf || len < sizeof(AmdCommonFwHdr)) {
        return 0;
    }

    AmdCommonFwHdr h;
    memcpy(&h, buf, sizeof h);

    /* Structural validation matching Linux amdgpu_ucode_validate(). */
    if (h.size_bytes != (u32)len) {
        return 0;
    }

    if (h.header_size_bytes < sizeof(AmdCommonFwHdr) || h.header_size_bytes > h.size_bytes) {
        return 0;
    }

    if (h.ucode_array_offset_bytes < h.header_size_bytes ||
        h.ucode_array_offset_bytes > h.size_bytes ||
        h.ucode_size_bytes > h.size_bytes - h.ucode_array_offset_bytes) {
        return 0;
    }

    if (out) {
        *out = h;
    }

    if (payload_out) {
        *payload_out = (const u8 *)buf + h.ucode_array_offset_bytes;
    }

    return 1;
}

static const char *const k_sc_fw_files[] = {
    "sienna_cichlid_sos.bin",  "sienna_cichlid_ta.bin",   "sienna_cichlid_smc.bin",
    "sienna_cichlid_rlc.bin",  "sienna_cichlid_sdma.bin", "sienna_cichlid_mec.bin",
    "sienna_cichlid_mec2.bin", "sienna_cichlid_pfp.bin",  "sienna_cichlid_me.bin",
    "sienna_cichlid_ce.bin",
};

static const char *const k_phx_11_0_1_fw_files[] = {
    "psp_13_0_4_toc.bin", "psp_13_0_4_ta.bin", "gc_11_0_1_imu.bin",
    "gc_11_0_1_rlc.bin",  "gc_11_0_1_pfp.bin", "gc_11_0_1_me.bin",
    "gc_11_0_1_mec.bin",  "sdma_6_0_1.bin",    AMDGPU_DMCUB_FW_FILE,
};

static const char *const k_phx_11_0_4_fw_files[] = {
    "psp_13_0_11_toc.bin", "psp_13_0_11_ta.bin", "gc_11_0_4_imu.bin",
    "gc_11_0_4_rlc.bin",   "gc_11_0_4_pfp.bin",  "gc_11_0_4_me.bin",
    "gc_11_0_4_mec.bin",   "sdma_6_0_1.bin",     AMDGPU_DMCUB_FW_FILE,
};

static const char *const *amdgpu_active_fw_list(u32 *count_out, const char **label_out)
{
    AmdGpuInfo gi;

    if (amdgpu_probe(&gi) && gi.is_phoenix) {
        u8 rev = gi.gc_rev;
        if (rev == 4u) {
            if (count_out) {
                *count_out = (u32)ARRAY_LEN(k_phx_11_0_4_fw_files);
            }

            if (label_out) {
                *label_out = "Phoenix 2 (GC 11.0.4 / PSP 13.0.11)";
            }

            return k_phx_11_0_4_fw_files;
        }

        if (count_out) {
            *count_out = (u32)ARRAY_LEN(k_phx_11_0_1_fw_files);
        }

        if (label_out) {
            *label_out = "Phoenix / 780M (GC 11.0.1 / PSP 13.0.4)";
        }

        return k_phx_11_0_1_fw_files;
    }

    if (count_out) {
        *count_out = (u32)ARRAY_LEN(k_sc_fw_files);
    }

    if (label_out) {
        *label_out = "Sienna Cichlid";
    }

    return k_sc_fw_files;
}

static int amdgpu_open_fw(const char *fname, FsFile **out)
{
    char path[128];
    ksnprintf(path, sizeof path, "\\PetraOS\\firmware\\amdgpu\\%s", fname);
    return fs_open(path, 0, out) == FS_OK;
}

void check_sc_firmware(void)
{
    u32 nfiles = 0;
    const char *label = "AMD";
    const char *const *files = amdgpu_active_fw_list(&nfiles, &label);

    if (!fs_mounted()) {
        kprintf("  Firmware: C: not mounted (place linux-firmware/amdgpu blobs on "
                "C:\\PetraOS\\firmware\\amdgpu\\)\n");
        return;
    }

    int found = 0, valid = 0;
    kprintf("  %s firmware (C:\\PetraOS\\firmware\\amdgpu\\):\n", label);
    for (u32 i = 0; i < nfiles; i++) {
        FsFile *f = NULL;
        if (!amdgpu_open_fw(files[i], &f)) {
            continue;
        }

        found++;
        u64 sz = fs_size(f);
        AmdCommonFwHdr hdr;
        i64 got = fs_read(f, 0, &hdr, sizeof hdr);
        fs_close(f);

        int ok = (got == (i64)sizeof hdr && hdr.size_bytes == sz &&
                  hdr.header_size_bytes >= sizeof hdr &&
                  hdr.ucode_array_offset_bytes >= hdr.header_size_bytes &&
                  hdr.ucode_array_offset_bytes + hdr.ucode_size_bytes <= hdr.size_bytes);
        if (ok) {
            valid++;
        }

        kprintf("    %-26s %7llu B  hdr v%u.%u  ip v%u.%u  ucode 0x%x  %s\n", files[i], sz,
                hdr.header_version_major, hdr.header_version_minor, hdr.ip_version_major,
                hdr.ip_version_minor, hdr.ucode_version, ok ? "OK" : "BAD HDR");
    }
    kprintf("  Firmware summary: %d/%u present, %d valid\n", found, nfiles, valid);
}

/* ------------------------------------------- IP Discovery table parser */

const char *amdgpu_hwid_name(u16 hw_id)
{
    switch (hw_id) {
    case HWID_MP1: return "MP1(SMU)";
    case HWID_THM: return "THM";
    case HWID_GC: return "GC(GFX)";
    case HWID_VCN: return "VCN";
    case HWID_DMU: return "DCN(DMU)";
    case HWID_DF: return "DF";
    case HWID_UMC: return "UMC";
    case HWID_MMHUB: return "MMHUB";
    case HWID_ATHUB: return "ATHUB";
    case HWID_OSSSYS: return "OSSSYS(IH)";
    case HWID_HDP: return "HDP";
    case HWID_SDMA0: return "SDMA0";
    case HWID_SDMA1: return "SDMA1";
    case HWID_SMUIO: return "SMUIO";
    case HWID_CLK: return "CLK";
    case HWID_FUSE: return "FUSE";
    case HWID_SDMA2: return "SDMA2";
    case HWID_SDMA3: return "SDMA3";
    case HWID_NBIF: return "NBIF(NBIO)";
    case HWID_MP0: return "MP0(PSP)";
    }
    return "IP";
}

int amdgpu_parse_ip_discovery(const void *buf, usize len, AmdIpTable *out)
{
    if (!buf || !out || len < sizeof(AmdDiscBinHdr)) {
        return 0;
    }

    memset(out, 0, sizeof *out);
    const u8 *b = (const u8 *)buf;
    AmdDiscBinHdr bh;
    memcpy(&bh, b, sizeof bh);

    if (bh.binary_signature != AMD_DISC_BIN_SIG) {
        return 0;
    }

    if (bh.binary_size < sizeof(AmdDiscBinHdr) || bh.binary_size > len) {
        return 0;
    }

    /* Verify binary checksum (bytes after binary_checksum field = offset 10..binary_size). */
    u16 calc = disc_checksum(b + 10, bh.binary_size - 10);
    if (bh.binary_checksum != 0 && calc != bh.binary_checksum) {
        return 0;
    }

    u16 ip_off = bh.table_list[0].offset;
    u16 ip_sz = bh.table_list[0].size;
    u16 ip_sum = bh.table_list[0].checksum;

    if (ip_off < sizeof(AmdDiscBinHdr) || ip_sz < sizeof(AmdIpDiscHdr) ||
        (usize)ip_off + ip_sz > bh.binary_size) {
        return 0;
    }

    if (ip_sum != 0 && disc_checksum(b + ip_off, ip_sz) != ip_sum) {
        return 0;
    }

    AmdIpDiscHdr ih;
    memcpy(&ih, b + ip_off, sizeof ih);

    if (ih.signature != AMD_DISC_IP_SIG || ih.num_dies == 0 || ih.num_dies > 16) {
        return 0;
    }

    for (u16 d = 0; d < ih.num_dies; d++) {
        u16 doff = ih.die_info[d].die_offset;
        if ((usize)doff + sizeof(AmdDieHdr) > bh.binary_size) {
            return 0;
        }

        AmdDieHdr dh;
        memcpy(&dh, b + doff, sizeof dh);
        usize cur = (usize)doff + sizeof(AmdDieHdr);
        for (u16 i = 0; i < dh.num_ips; i++) {
            if (cur + sizeof(AmdIpHdr) > bh.binary_size) {
                return 0;
            }

            AmdIpHdr iph;
            memcpy(&iph, b + cur, sizeof iph);
            cur += sizeof(AmdIpHdr);

            if (cur + (usize)iph.num_bases * 4 > bh.binary_size) {
                return 0;
            }

            if (out->count < AMD_DISC_MAX_IPS) {
                AmdDiscIp *dst = &out->ips[out->count++];
                dst->hw_id = iph.hw_id;
                dst->die_id = (u8)dh.die_id;
                dst->instance = iph.instance;
                dst->major = iph.major;
                dst->minor = iph.minor;
                dst->revision = iph.revision;
                dst->num_bases = iph.num_bases < 5 ? iph.num_bases : 5;
                for (u8 k = 0; k < dst->num_bases; k++) {
                    memcpy(&dst->base[k], b + cur + (usize)k * 4, 4);
                }
            }

            cur += (usize)iph.num_bases * 4;
        }
    }
    return out->count > 0;
}

/* ------------------------------------------- VRAM Coalescing Allocator */

void vram_init(AmdVramAlloc *a, u64 base, u64 size)
{
    memset(a, 0, sizeof *a);
    a->base = base;
    a->total = size;
    a->free_bytes = size;

    if (size) {
        a->nfree = 1;
        a->free_list[0].addr = base;
        a->free_list[0].size = size;
    }
}

int vram_alloc(AmdVramAlloc *a, u64 size, u64 align, u64 *addr_out)
{
    if (!a || !size || !addr_out) {
        return 0;
    }

    if (align < GPU_PAGE_SIZE) {
        align = GPU_PAGE_SIZE;
    }

    if (align & (align - 1)) {
        return 0;
    }

    size = (size + GPU_PAGE_SIZE - 1) & ~(GPU_PAGE_SIZE - 1);

    for (u32 i = 0; i < a->nfree; i++) {
        u64 s = a->free_list[i].addr;
        u64 e = s + a->free_list[i].size;

        u64 aligned = (s + align - 1) & ~(align - 1);
        if (aligned < s || aligned + size < aligned || aligned + size > e) {
            continue;
        }

        u64 pre = aligned - s;

        u64 post = e - (aligned + size);
        if (pre && post) {
            if (a->nfree >= VRAM_MAX_SPANS) {
                return 0;
            }

            a->free_list[i].size = pre;
            for (u32 j = a->nfree; j > i + 1; j--) {
                a->free_list[j] = a->free_list[j - 1];
            }
            a->free_list[i + 1].addr = aligned + size;
            a->free_list[i + 1].size = post;
            a->nfree++;
        } else if (pre) {
            a->free_list[i].size = pre;
        } else if (post) {
            a->free_list[i].addr = aligned + size;
            a->free_list[i].size = post;
        } else {
            for (u32 j = i; j + 1 < a->nfree; j++) {
                a->free_list[j] = a->free_list[j + 1];
            }
            a->nfree--;
        }

        a->free_bytes -= size;
        *addr_out = aligned;
        return 1;
    }
    return 0;
}

int vram_free(AmdVramAlloc *a, u64 addr, u64 size)
{
    if (!a || !size || (addr & (GPU_PAGE_SIZE - 1))) {
        return 0;
    }

    size = (size + GPU_PAGE_SIZE - 1) & ~(GPU_PAGE_SIZE - 1);
    if (addr < a->base || addr + size < addr || addr + size > a->base + a->total) {
        return 0;
    }

    /* Find sorted insertion position and check for double-free / overlap. */
    u32 pos = 0;
    while (pos < a->nfree && a->free_list[pos].addr < addr) {
        pos++;
    }

    if (pos > 0 && a->free_list[pos - 1].addr + a->free_list[pos - 1].size > addr) {
        return 0;
    }

    if (pos < a->nfree && addr + size > a->free_list[pos].addr) {
        return 0;
    }

    int merge_prev = pos > 0 && (a->free_list[pos - 1].addr + a->free_list[pos - 1].size == addr);
    int merge_next = pos < a->nfree && (addr + size == a->free_list[pos].addr);

    if (merge_prev && merge_next) {
        a->free_list[pos - 1].size += size + a->free_list[pos].size;
        for (u32 j = pos; j + 1 < a->nfree; j++) {
            a->free_list[j] = a->free_list[j + 1];
        }
        a->nfree--;
    } else if (merge_prev) {
        a->free_list[pos - 1].size += size;
    } else if (merge_next) {
        a->free_list[pos].addr = addr;
        a->free_list[pos].size += size;
    } else {
        if (a->nfree >= VRAM_MAX_SPANS) {
            return 0;
        }

        for (u32 j = a->nfree; j > pos; j--) {
            a->free_list[j] = a->free_list[j - 1];
        }
        a->free_list[pos].addr = addr;
        a->free_list[pos].size = size;
        a->nfree++;
    }

    a->free_bytes += size;
    return 1;
}

/* ------------------------------------------- 4-level GFX10.3 GPUVM */

/* Flush CPU WB cache lines for host-RAM GPU page tables on Phoenix APUs, where
 * GFXHUB 3.0 UTCL2 page-table walks do not snoop dirty WB CPU cache lines. */
void amdgpu_clflush_pt_range(const void *va, usize bytes)
{
    if (!s_hw_info.is_phoenix || !va || !bytes) {
        return;
    }

    const u8 *p = (const u8 *)((u64)va & ~63ull);
    const u8 *end = (const u8 *)va + bytes;
    while (p < end) {
        _mm_clflush(p);
        p += 64;
    }
    _mm_mfence();
}

/* Allocate one zeroed 4 KB page-table page (preferring RAM >= 4 GB). */
static u64 *gpuvm_alloc_pt(AmdGpuVm *vm, u64 *pa_out)
{
    u64 *va = (u64 *)dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, pa_out);
    if (va) {
        amdgpu_clflush_pt_range(va, GPU_PAGE_SIZE);
        vm->tables_alloc++;
    }

    return va;
}

int gpuvm_create(AmdGpuVm *vm)
{
    memset(vm, 0, sizeof *vm);
    vm->pdb2_va = gpuvm_alloc_pt(vm, &vm->pdb2_pa);
    return vm->pdb2_va != NULL;
}

static void gpuvm_free_level(AmdGpuVm *vm, u64 *tbl, int level)
{
    if (level < 3) {
        for (int i = 0; i < 512; i++) {
            u64 e = tbl[i];
            if (e & GPU_PTE_VALID) {
                u64 child_pa = e & GPU_PTE_ADDR_MASK;
                gpuvm_free_level(vm, (u64 *)mm_phys_to_va(child_pa), level + 1);
            }
        }
    }

    dma_free(tbl, 1);
    vm->tables_alloc--;
}

void gpuvm_destroy(AmdGpuVm *vm)
{
    if (!vm || !vm->pdb2_va) {
        return;
    }

    gpuvm_free_level(vm, vm->pdb2_va, 0);
    vm->pdb2_va = NULL;
    vm->pdb2_pa = 0;
}

/* Walk PDB2 (0) -> PDB1 (1) -> PDB0 (2) -> PTB (3) for 48-bit gpu_va. */
static u64 *gpuvm_walk(AmdGpuVm *vm, u64 gpu_va, int create)
{
    u64 *t = vm->pdb2_va;
    if (!t) {
        return NULL;
    }

    for (int lvl = 0; lvl < 3; lvl++) {
        u32 idx = (u32)((gpu_va >> (39 - 9 * lvl)) & 511u);
        if (!(t[idx] & GPU_PTE_VALID)) {
            if (!create) {
                return NULL;
            }

            u64 cpa = 0;

            u64 *cva = gpuvm_alloc_pt(vm, &cpa);
            if (!cva) {
                return NULL;
            }

            /* PDE lives in host system RAM (SYSTEM | SNOOPED | VALID). */
            t[idx] = (cpa & GPU_PTE_ADDR_MASK) | GPU_PTE_VALID | GPU_PTE_SYSTEM | GPU_PTE_SNOOPED;
            amdgpu_clflush_pt_range(&t[idx], sizeof(u64));
        }

        t = (u64 *)mm_phys_to_va(t[idx] & GPU_PTE_ADDR_MASK);
    }
    return &t[(gpu_va >> AMDGPU_GPU_PAGE_SHIFT) & 511u];
}

int gpuvm_map_vram(AmdGpuVm *vm, u64 gpu_va, u64 vram_pa, u64 npages, u64 flags)
{
    if ((gpu_va & 0xFFF) || (vram_pa & 0xFFF) || !npages) {
        return 0;
    }

    u64 pte_base = (flags & ~GPU_PTE_ADDR_MASK) | GPU_PTE_VALID;
    pte_base &= ~(GPU_PTE_SYSTEM | GPU_PTE_SNOOPED |
                  GPU_PTE_FRAG(0x1Full)); /* VRAM: not host system memory */

    u64 i = 0;
    while (i < npages) {
        u64 va = gpu_va + i * GPU_PAGE_SIZE;
        u64 pa = vram_pa + i * GPU_PAGE_SIZE;
        u64 rem = npages - i;

        /* Stamp GFX10.3 UTCL2 fragment size (2 MB / 256 KB / 64 KB) on aligned
           contiguous VRAM runs so large render targets & heaps avoid 4 KB TLB thrashing. */
        u32 frag = 0;
        u64 blk = 1ull;

        if (rem >= 512ull && (((va | pa) & ((512ull * GPU_PAGE_SIZE) - 1ull)) == 0ull)) {
            frag = 9u;
            blk = 512ull;
        } else if (rem >= 64ull && (((va | pa) & ((64ull * GPU_PAGE_SIZE) - 1ull)) == 0ull)) {
            frag = 6u;
            blk = 64ull;
        } else if (rem >= 16ull && (((va | pa) & ((16ull * GPU_PAGE_SIZE) - 1ull)) == 0ull)) {
            frag = 4u;
            blk = 16ull;
        }

        /* Every block <= 512 pages aligned to its own size stays inside a single PTB. */
        u64 *ptb_slot = gpuvm_walk(vm, va, 1);
        if (!ptb_slot) {
            gpuvm_unmap(vm, gpu_va, i);
            return 0;
        }

        u64 pte_bits = pte_base | GPU_PTE_FRAG(frag);
        for (u64 j = 0; j < blk; j++) {
            ptb_slot[j] = ((pa + j * GPU_PAGE_SIZE) & GPU_PTE_ADDR_MASK) | pte_bits;
        }
        amdgpu_clflush_pt_range(ptb_slot, (usize)(blk * sizeof(u64)));
        i += blk;
    }
    _mm_sfence();
    return 1;
}

int gpuvm_map_host(AmdGpuVm *vm, u64 gpu_va, u64 host_pa, u64 npages, u64 flags)
{
    if ((gpu_va & 0xFFF) || (host_pa & 0xFFF) || !npages) {
        return 0;
    }

    u64 pte_bits = (flags & ~GPU_PTE_ADDR_MASK) | GPU_PTE_VALID | GPU_PTE_SYSTEM | GPU_PTE_SNOOPED;
    u64 i = 0;
    while (i < npages) {
        u64 va = gpu_va + i * GPU_PAGE_SIZE;
        u64 slot = (va >> AMDGPU_GPU_PAGE_SHIFT) & 511ull;

        u64 chunk = 512ull - slot;
        if (chunk > npages - i) {
            chunk = npages - i;
        }

        u64 *e = gpuvm_walk(vm, va, 1);
        if (!e) {
            gpuvm_unmap(vm, gpu_va, i);
            return 0;
        }

        for (u64 j = 0; j < chunk; j++) {
            e[j] = ((host_pa + (i + j) * GPU_PAGE_SIZE) & GPU_PTE_ADDR_MASK) | pte_bits;
        }
        amdgpu_clflush_pt_range(e, (usize)(chunk * sizeof(u64)));
        i += chunk;
    }
    _mm_sfence();
    return 1;
}

int gpuvm_map_user(AmdGpuVm *vm, u64 gpu_va, u64 *as, u64 user_va, u64 npages, u64 flags)
{
    if ((gpu_va & 0xFFF) || (user_va & 0xFFF) || !npages) {
        return 0;
    }

    u64 pte_bits = (flags & ~GPU_PTE_ADDR_MASK) | GPU_PTE_VALID | GPU_PTE_SYSTEM | GPU_PTE_SNOOPED;
    u64 i = 0;
    while (i < npages) {
        u64 va = gpu_va + i * GPU_PAGE_SIZE;
        u64 slot = (va >> AMDGPU_GPU_PAGE_SHIFT) & 511ull;

        u64 chunk = 512ull - slot;
        if (chunk > npages - i) {
            chunk = npages - i;
        }

        u64 *e = gpuvm_walk(vm, va, 1);
        if (!e) {
            gpuvm_unmap(vm, gpu_va, i);
            return 0;
        }

        for (u64 j = 0; j < chunk; j++) {
            u64 hpa = vm_virt_to_phys(as, user_va + (i + j) * GPU_PAGE_SIZE);
            if (!hpa) {
                if (j) {
                    amdgpu_clflush_pt_range(e, (usize)(j * sizeof(u64)));
                }

                gpuvm_unmap(vm, gpu_va, i + j);
                return 0;
            }

            e[j] = (hpa & GPU_PTE_ADDR_MASK) | pte_bits;
        }
        amdgpu_clflush_pt_range(e, (usize)(chunk * sizeof(u64)));
        i += chunk;
    }
    _mm_sfence();
    return 1;
}

void gpuvm_unmap(AmdGpuVm *vm, u64 gpu_va, u64 npages)
{
    if (!vm || !vm->pdb2_va || (gpu_va & 0xFFF)) {
        return;
    }

    u64 i = 0;
    while (i < npages) {
        u64 va = gpu_va + i * GPU_PAGE_SIZE;
        u64 slot = (va >> AMDGPU_GPU_PAGE_SHIFT) & 511ull;

        u64 chunk = 512ull - slot;
        if (chunk > npages - i) {
            chunk = npages - i;
        }

        u64 *e = gpuvm_walk(vm, va, 0);
        if (e) {
            for (u64 j = 0; j < chunk; j++) {
                e[j] = 0;
            }
            amdgpu_clflush_pt_range(e, (usize)(chunk * sizeof(u64)));
        }

        i += chunk;
    }
    _mm_sfence();
}

u64 gpuvm_lookup(const AmdGpuVm *vm, u64 gpu_va)
{
    if (!vm || !vm->pdb2_va) {
        return 0;
    }

    u64 *t = vm->pdb2_va;
    for (int lvl = 0; lvl < 3; lvl++) {
        u64 e = t[(gpu_va >> (39 - 9 * lvl)) & 511u];
        if (!(e & GPU_PTE_VALID)) {
            return 0;
        }

        t = (u64 *)mm_phys_to_va(e & GPU_PTE_ADDR_MASK);
    }
    return t[(gpu_va >> AMDGPU_GPU_PAGE_SHIFT) & 511u];
}

#if AMDGPU_DIAG
/* ------------------------------------------- DMA Ring + SDMA 5.2 + PM4 */

int amdring_alloc(AmdRing *r, u32 dw_count)
{
    memset(r, 0, sizeof *r);

    if (!dw_count || (dw_count & (dw_count - 1)) || dw_count < 1024) {
        return 0;
    }

    u64 npages = ((u64)dw_count * 4 + PAGE_SIZE - 1) / PAGE_SIZE;

    r->cpu = (u32 *)dma_alloc(npages, 1, DMA_HIGH | DMA_ZERO, &r->phys);
    if (!r->cpu) {
        return 0;
    }

    r->dw_count = dw_count;
    r->dw_mask = dw_count - 1;
    return 1;
}

void amdring_free(AmdRing *r)
{
    if (!r || !r->cpu) {
        return;
    }

    u64 npages = ((u64)r->dw_count * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
    dma_free(r->cpu, npages);
    memset(r, 0, sizeof *r);
}

void amdring_push(AmdRing *r, u32 dw)
{
    r->cpu[r->wptr & r->dw_mask] = dw;
    r->wptr++;
}

void sdma52_emit_nop(AmdRing *r, u32 count)
{
    for (u32 i = 0; i < count; i++) {
        amdring_push(r, SDMA_OP_NOP);
    }
}

void sdma52_emit_write_linear(AmdRing *r, u64 dst_va, u32 val)
{
    amdring_push(r, SDMA_OP_WRITE | (SDMA_SUBOP_WRITE_LINEAR << 8));
    amdring_push(r, (u32)dst_va);
    amdring_push(r, (u32)(dst_va >> 32));
    amdring_push(r, 0u); /* count - 1 = 0 (1 dword) */
    amdring_push(r, val);
}

void sdma52_emit_copy_linear(AmdRing *r, u64 src_va, u64 dst_va, u32 bytes)
{
    if (!bytes) {
        return;
    }

    amdring_push(r, SDMA_OP_COPY | (SDMA_SUBOP_COPY_LINEAR << 8));
    amdring_push(r, bytes - 1u);
    amdring_push(r, 0u);
    amdring_push(r, (u32)src_va);
    amdring_push(r, (u32)(src_va >> 32));
    amdring_push(r, (u32)dst_va);
    amdring_push(r, (u32)(dst_va >> 32));
}

void sdma52_emit_fence(AmdRing *r, u64 fence_va, u32 seq)
{
    amdring_push(r, SDMA_OP_FENCE | SDMA_FENCE_MTYPE_UC);
    amdring_push(r, (u32)(fence_va & ~3ull));
    amdring_push(r, (u32)(fence_va >> 32));
    amdring_push(r, seq);
}

void sdma52_emit_trap(AmdRing *r, u32 ctx)
{
    amdring_push(r, SDMA_OP_TRAP);
    amdring_push(r, ctx);
}

void pm4_emit_nop(AmdRing *r, u32 count)
{
    if (!count) {
        return;
    }

    if (count == 1) {
        amdring_push(r, PM4_NOP_SINGLE_DW); /* 1-dword Type-3 NOP header */
        return;
    }

    amdring_push(r, PM4_TYPE3(PM4_OP_NOP, count - 1));
    for (u32 i = 1; i < count; i++) {
        amdring_push(r, 0u);
    }
}

void pm4_emit_set_sh_reg(AmdRing *r, u32 reg, const u32 *vals, u32 count)
{
    if (!count || reg < PM4_SH_REG_BASE || reg >= PM4_SH_REG_END) {
        return;
    }

    amdring_push(r, PM4_TYPE3(PM4_OP_SET_SH_REG, count + 1));
    amdring_push(r, reg - PM4_SH_REG_BASE);
    for (u32 i = 0; i < count; i++) {
        amdring_push(r, vals[i]);
    }
}

void pm4_emit_acquire_mem(AmdRing *r, u32 gcr_cntl)
{
    /* GFX10 7-arg ACQUIRE_MEM: full-range cache coherency sync via GCR_CNTL. */
    amdring_push(r, PM4_TYPE3(PM4_OP_ACQUIRE_MEM, 7));
    amdring_push(r, 0u);          /* CP_COHER_CNTL (unused in GFX10 GCR mode) */
    amdring_push(r, 0xFFFFFFFFu); /* COHER_SIZE (all memory)                  */
    amdring_push(r, 0x00FFFFFFu); /* COHER_SIZE_HI                            */
    amdring_push(r, 0u);          /* COHER_BASE                               */
    amdring_push(r, 0u);          /* COHER_BASE_HI                            */
    amdring_push(r, 10u);         /* POLL_INTERVAL                            */
    amdring_push(r, gcr_cntl);    /* GCR_CNTL (GLI/GL1/GL2 inv/wb)            */
}

void pm4_emit_dispatch_direct(AmdRing *r, u32 gx, u32 gy, u32 gz, u32 init_val)
{
    amdring_push(r, PM4_TYPE3(PM4_OP_DISPATCH_DIRECT, 4));
    amdring_push(r, gx);
    amdring_push(r, gy);
    amdring_push(r, gz);
    amdring_push(r, init_val); /* COMPUTE_DISPATCH_INITIATOR */
}

void pm4_emit_release_mem(AmdRing *r, u32 event_type, u64 dst_va, u64 data, int send_int)
{
    /* GFX10 RELEASE_MEM (7 args): EOP event + 64-bit immediate fence write. */
    u32 dw1 =
        (event_type & 0x3Fu) | PACKET3_RELEASE_MEM_EVENT_INDEX(5u); /* EVENT_INDEX = 5 (EOP) */
    u32 dw2 =
        PACKET3_RELEASE_MEM_DATA_SEL(2u) |
        PACKET3_RELEASE_MEM_INT_SEL(send_int ? 2u : 0u); /* DATA_SEL=2 (64-bit imm), INT_SEL */
    amdring_push(r, PM4_TYPE3(PM4_OP_RELEASE_MEM, 7));
    amdring_push(r, dw1);
    amdring_push(r, dw2);
    amdring_push(r, (u32)(dst_va & ~7ull));
    amdring_push(r, (u32)(dst_va >> 32));
    amdring_push(r, (u32)data);
    amdring_push(r, (u32)(data >> 32));
    amdring_push(r, 0u);
}

void pm4_emit_compute_dispatch(AmdRing *r, u64 shader_va, u64 arg_va, u32 rsrc1, u32 rsrc2,
                               u32 local_x, u32 local_y, u32 local_z, u32 grid_x, u32 grid_y,
                               u32 grid_z, u64 fence_va, u64 fence_seq)
{
    /* GFX10.3 (RDNA 2 / gfx1030) PM4 compute dispatch sequence:
       1. Invalidate L0/L1/L2 caches before reading shader & arguments
       2. Program COMPUTE_PGM_LO/HI (256-byte aligned shader GPU VA >> 8)
       3. Program COMPUTE_PGM_RSRC1/2 + COMPUTE_RESOURCE_LIMITS
       4. Program workgroup dimensions COMPUTE_NUM_THREAD_X/Y/Z
       5. Load 64-bit kernel argument pointer into COMPUTE_USER_DATA_0..1 (s[0:1])
       6. Emit DISPATCH_DIRECT (COMPUTE_SHADER_EN | PARTIAL_TG_EN)
       7. Emit RELEASE_MEM (CS_DONE EOP event + 64-bit fence writeback) */
    u32 pgm[2] = {(u32)(shader_va >> 8), (u32)(shader_va >> 40)};
    u32 rsrc[2] = {rsrc1, rsrc2};
    u32 rlim[1] = {0u};
    u32 nt[3] = {local_x ? local_x : 1u, local_y ? local_y : 1u, local_z ? local_z : 1u};
    u32 ud[2] = {(u32)arg_va, (u32)(arg_va >> 32)};

    pm4_emit_acquire_mem(r, 0x00018000u); /* GL2 + GLI inv */
    pm4_emit_set_sh_reg(r, AMD_COMPUTE_PGM_LO, pgm, 2);
    pm4_emit_set_sh_reg(r, AMD_COMPUTE_PGM_RSRC1, rsrc, 2);
    pm4_emit_set_sh_reg(r, AMD_COMPUTE_RESOURCE_LIMITS, rlim, 1);
    pm4_emit_set_sh_reg(r, AMD_COMPUTE_NUM_THREAD_X, nt, 3);
    pm4_emit_set_sh_reg(r, AMD_COMPUTE_USER_DATA_0, ud, 2);
    pm4_emit_dispatch_direct(
        r, grid_x ? grid_x : 1u, grid_y ? grid_y : 1u, grid_z ? grid_z : 1u,
        COMPUTE_DISPATCH_INITIATOR__COMPUTE_SHADER_EN_MASK); /* COMPUTE_SHADER_EN */

    if (fence_va) {
        pm4_emit_release_mem(r, 0x28u, fence_va, fence_seq, 1);
    }
}

/* Pure-integer IEEE-754 float bit encoders for exact integers |n| < 2^24 (no FP in kernel). */
u32 u32_to_f32_bits(u32 n)
{
    if (!n) {
        return 0u;
    }

    unsigned long msb = 0;
    _BitScanReverse(&msb, n);
    u32 exp = (u32)(127u + msb);
    u32 mant = (msb <= 23u) ? ((n << (23u - msb)) & 0x7FFFFFu) : ((n >> (msb - 23u)) & 0x7FFFFFu);
    return (exp << 23) | mant;
}

/* ------------------------------------------- Live BAR5 MMIO & IP Discovery */
#endif

static int s_hw_probed;
static int s_hw_ok;
AmdGpuInfo s_hw_info;
volatile u32 *s_mmio;
u32 s_mmio_dwords;
volatile u32 *s_doorbell;
u64 s_vram_total_bytes;
static int s_ip_valid;
static u64 s_ip_vram_off;
static u32 s_ip_raw[4];
static const char *s_ip_fail;
static AmdIpTable s_ip_table;
AmdFwImage s_fw_imgs[AMD_FW_FILES];
#define VRAM_STAGE_SIZE (32ull << 20)

volatile u8 *s_stage_cpu;
u64 s_fb_start; /* live GCMC_VM_FB_LOCATION_BASE<<24 */
u64 s_fb_end;
u64 s_vram_base_off; /* live GCMC_VM_FB_OFFSET<<24        */
int s_psp_booted;
int s_psp_failed;
int s_psp_ring_ready;
u32 s_psp_fence;
u64 s_gart_start;
u64 s_gart_size;
int s_gart_ready;
volatile u32 *s_host_fence_va; /* 4 KB Host RAM SDMA fence (PCIe ordered) */
u64 s_host_fence_pa;
u64 s_host_fence_gva;
int s_sdma_ready;
u64 s_sdma_wptr;        /* monotonic SDMA0 wptr in dwords    */
u64 s_sdma_committed;   /* last committed SDMA0 wptr (dw)    */
u32 s_sdma_rptr_cached; /* cached hardware SDMA0 rptr (mod)  */
u32 s_sdma_fence_seq;
int s_sdma_failed; /* 1 after a timeout: no more SDMA0 submits */
int s_mec_ready;
int s_mec_failed;      /* 1 after a timeout: no more MEC0 submits  */
u64 s_mec_wptr;        /* monotonic MEC0 wptr in dwords     */
u64 s_mec_committed;   /* last committed MEC0 wptr          */
u32 s_mec_rptr_cached; /* cached hardware MEC0 rptr (mod)   */
int s_mec_static_init; /* 1 once SE0..3/RSRC3/RLIM emitted  */
u64 s_mec_last_pgm;
u32 s_mec_last_rsrc1;
u32 s_mec_last_rsrc2;
u32 s_mec_last_rsrc3;
u32 s_mec_last_nt[3];
u64 s_mec_fence_seq;
int s_gfx_ready;
int s_gfx_failed;      /* 1 after a timeout: no more GFX0 submits  */
u64 s_gfx_wptr;        /* monotonic GFX0 wptr in dwords     */
u64 s_gfx_committed;   /* last committed GFX0 wptr          */
u32 s_gfx_rptr_cached; /* cached hardware GFX0 rptr (mod)   */
u64 s_gfx_fence_seq;
u64 s_vmid_pdb2_pa[8]; /* active VMID 1..7 root PDB2 PA (0=off) */
int s_vmid_dirty[8];   /* 1 if VMID 1..7 PTEs changed since IB  */

Process *s_gpu_owner_proc;   /* single Ring-3 process owning VMID0 */
int s_gpu_quiesced;          /* 1 once kexec quiesce stops rings   */
AmdPspCmdResp s_psp_cmd_tmp; /* static to keep kernel stack <4 KB  */
u8 s_ppt_tmp[2048];          /* assembled Sienna Cichlid PPTable  */

int amdgpu_stage_init(void)
{
    if (s_stage_cpu) {
        return 1;
    }

    if (!amdgpu_hw_probe() || !s_ip_valid || !s_hw_info.vram_bar ||
        s_hw_info.vram_size < VRAM_STAGE_OFF + VRAM_STAGE_SIZE) {
        return 0;
    }

    u32 fb_lo = 0, fb_hi = 0, fb_off = 0;

    if (s_regs.is_gfx11) {
        /* On Phoenix APUs, GFX/GFXHUB is powered off until PSP + SMU EnableGfxImu
         * brings it up; read VRAM MC base/top/offset from always-on MMHUB 3.0.1
         * (matching Linux gmc_v11_0_mc_init / mmhub_v3_0_1_get_fb_location). */
        u32 r_lo = ip_r32(HWID_MMHUB, s_regs.mmhub_base_idx, s_regs.mmhub_fb_loc_base);
        u32 r_hi = ip_r32(HWID_MMHUB, s_regs.mmhub_base_idx, s_regs.mmhub_fb_loc_top);

        u32 r_off = ip_r32(HWID_MMHUB, s_regs.mmhub_base_idx, s_regs.mmhub_fb_offset);
        if (r_lo != 0xFFFFFFFFu && r_hi != 0xFFFFFFFFu && r_off != 0xFFFFFFFFu) {
            fb_lo = r_lo & GCMC_VM_FB_LOCATION_BASE__FB_BASE_MASK;
            fb_hi = r_hi & GCMC_VM_FB_LOCATION_TOP__FB_TOP_MASK;
            fb_off = r_off & GCMC_VM_FB_OFFSET__FB_OFFSET_MASK;
        }
    }

    if (fb_hi <= fb_lo) {
        u32 r_lo = ip_r32(HWID_GC, 0, s_regs.mc_vm_fb_loc_base);
        u32 r_hi = ip_r32(HWID_GC, 0, s_regs.mc_vm_fb_loc_top);

        u32 r_off = ip_r32(HWID_GC, 0, s_regs.mc_vm_fb_offset);
        if (r_lo != 0xFFFFFFFFu && r_hi != 0xFFFFFFFFu && r_off != 0xFFFFFFFFu) {
            fb_lo = r_lo & GCMC_VM_FB_LOCATION_BASE__FB_BASE_MASK;
            fb_hi = r_hi & GCMC_VM_FB_LOCATION_TOP__FB_TOP_MASK;
            fb_off = r_off & GCMC_VM_FB_OFFSET__FB_OFFSET_MASK;
        }
    }

    if (fb_hi <= fb_lo) {
        kprintf("amdgpu: stage_init failed: invalid FB_LOCATION (lo=0x%x hi=0x%x off=0x%x)\n",
                fb_lo, fb_hi, fb_off);
        return 0;
    }

    s_fb_start = (u64)fb_lo << 24;
    s_fb_end = (((u64)fb_hi + 1ull) << 24) - 1ull;
    s_vram_base_off = (u64)fb_off << 24;
    /* Ensure PCIe Bus Master + Memory Space are enabled for Host<->VRAM DMA. */
    pci_enable(&s_hw_info.pci);
    s_stage_cpu = (volatile u8 *)mmio_map_wc(s_hw_info.vram_bar + VRAM_STAGE_OFF, VRAM_STAGE_SIZE);
    return s_stage_cpu != NULL;
}

int amdgpu_doorbell_init(void)
{
    if (s_doorbell) {
        return 1;
    }

    if (!amdgpu_hw_probe() || !s_hw_info.doorbell_bar || s_hw_info.doorbell_size < 0x1000) {
        return 0;
    }

    s_doorbell = (volatile u32 *)mmio_map_wc(s_hw_info.doorbell_bar, s_hw_info.doorbell_size);
    if (!s_doorbell) {
        return 0;
    }

    /* Ensure BAR2 doorbell aperture is enabled in NBIO. */
    u32 en = ip_r32(HWID_NBIF, 2, NBIO_RCC_DOORBELL_APER_EN);
    ip_w32(HWID_NBIF, 2, NBIO_RCC_DOORBELL_APER_EN,
           en | RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN_MASK);
    return 1;
}

void stage_memcpy_to_vram(u64 stage_off, const void *src, usize bytes)
{
    volatile u32 *dst32 = (volatile u32 *)(s_stage_cpu + stage_off);
    const u8 *s = (const u8 *)src;
    usize dw = bytes / 4;
    for (usize i = 0; i < dw; i++) {
        u32 v;
        memcpy(&v, s + i * 4, 4);
        dst32[i] = v;
    }
    for (usize i = dw * 4; i < bytes; i++) {
        s_stage_cpu[stage_off + i] = s[i];
    }
}

int amdgpu_vram_read(u64 vram_off, void *dst, u32 bytes)
{
    if (!s_mmio || !dst || (vram_off & 3u) || (bytes & 3u)) {
        return 0;
    }

    if (s_vram_total_bytes && vram_off + bytes > s_vram_total_bytes) {
        return 0;
    }

    u32 *out = (u32 *)dst;
    u32 hi = 0xFFFFFFFFu;
    for (u32 off = 0; off < bytes; off += 4) {
        u64 pos = vram_off + off;
        u32 cur_hi = (u32)(pos >> 31);
        mmio_w32(AMD_MM_INDEX, ((u32)pos) | MM_INDEX__MM_APER_MASK);

        if (cur_hi != hi) {
            mmio_w32(AMD_MM_INDEX_HI, cur_hi);
            hi = cur_hi;
        }

        *out++ = mmio_r32(AMD_MM_DATA);
    }
    return 1;
}

int amdgpu_vram_write(u64 vram_off, const void *src, u32 bytes)
{
    if (!s_mmio || !src || (vram_off & 3u) || (bytes & 3u)) {
        return 0;
    }

    if (s_vram_total_bytes && vram_off + bytes > s_vram_total_bytes) {
        return 0;
    }

    const u32 *in = (const u32 *)src;
    u32 hi = 0xFFFFFFFFu;
    for (u32 off = 0; off < bytes; off += 4) {
        u64 pos = vram_off + off;
        u32 cur_hi = (u32)(pos >> 31);
        mmio_w32(AMD_MM_INDEX, ((u32)pos) | MM_INDEX__MM_APER_MASK);

        if (cur_hi != hi) {
            mmio_w32(AMD_MM_INDEX_HI, cur_hi);
            hi = cur_hi;
        }

        mmio_w32(AMD_MM_DATA, *in++);
    }
    return 1;
}

int amdgpu_hw_probe(void)
{
    if (s_hw_probed) {
        return s_hw_ok;
    }

    s_hw_probed = 1;

    if (!amdgpu_probe(&s_hw_info) || !s_hw_info.mmio_bar || s_hw_info.mmio_size < 0x10000) {
        return 0;
    }

    s_mmio = (volatile u32 *)mmio_map(s_hw_info.mmio_bar, s_hw_info.mmio_size);
    if (!s_mmio) {
        return 0;
    }

    s_mmio_dwords = (u32)(s_hw_info.mmio_size / 4);

    /* Read total physical VRAM size (MB) from NBIO mmRCC_CONFIG_MEMSIZE (0x0de3). */
    u32 mem_mb = mmio_r32(AMD_RCC_CONFIG_MEMSIZE);
    if (mem_mb >= 256u && mem_mb <= 65536u) {
        s_vram_total_bytes = (u64)mem_mb << 20;
    } else {
        s_vram_total_bytes = s_hw_info.vram_size;
    }

    /* Read live IP Discovery binary at (vram_total - 64 KB) via indirect MMIO. */
    s_ip_fail = "no vram";

    if (s_vram_total_bytes >= (128ull << 20)) {
        u64 disc_pos = s_vram_total_bytes - AMD_DISCOVERY_TMR_OFFSET;
        s_ip_vram_off = disc_pos;
        memset(s_ip_raw, 0, sizeof s_ip_raw);

        if (!amdgpu_vram_read(disc_pos, s_ip_raw, sizeof s_ip_raw)) {
            s_ip_fail = "vram_read failed";
        } else if (s_ip_raw[0] != AMD_DISC_BIN_SIG) {
            s_ip_fail = "bad binary_signature";
        } else {
            u16 bin_sz = (u16)(s_ip_raw[2] >> 16);
            if (bin_sz < sizeof(AmdDiscBinHdr) || bin_sz > AMD_DISCOVERY_MAX_BYTES) {
                s_ip_fail = "bad binary_size";
            } else {
                u32 read_sz = (u32)((bin_sz + 3u) & ~3u);
                u64 np = (read_sz + PAGE_SIZE - 1) / PAGE_SIZE;

                u8 *tmp = (u8 *)pages_alloc(np, 1);
                if (!tmp) {
                    s_ip_fail = "oom";
                } else {
                    if (amdgpu_vram_read(disc_pos, tmp, read_sz)) {
                        s_ip_valid = amdgpu_parse_ip_discovery(tmp, read_sz, &s_ip_table);
                        s_ip_fail = s_ip_valid ? NULL : "parse/checksum failed";
                    } else {
                        s_ip_fail = "full read failed";
                    }

                    pages_free(tmp, np);
                }
            }
        }
    }

    if (s_ip_valid) {
        const AmdDiscIp *gc = amdgpu_find_ip(HWID_GC, 0);
        if (gc) {
            int disc_phoenix =
                (gc->major == 11u && gc->minor == 0u && (gc->revision == 1u || gc->revision == 4u));
            s_hw_info.gc_major = gc->major;
            s_hw_info.gc_minor = gc->minor;
            s_hw_info.gc_rev = gc->revision;
            s_hw_info.is_phoenix = disc_phoenix;
            s_hw_info.is_supported = s_hw_info.is_navi21 || disc_phoenix;

            if (disc_phoenix && kstrcmp(s_hw_info.name, "AMD Radeon GPU") == 0) {
                s_hw_info.name = (gc->revision == 4u)
                                     ? "Radeon 740M (Phoenix 2 / RDNA 3 GFX11.0.4)"
                                     : "Radeon 780M / 760M (Phoenix / RDNA 3 GFX11.0.1)";
            }

            s_pci_info.gc_major = s_hw_info.gc_major;
            s_pci_info.gc_minor = s_hw_info.gc_minor;
            s_pci_info.gc_rev = s_hw_info.gc_rev;
            s_pci_info.is_phoenix = s_hw_info.is_phoenix;
            s_pci_info.is_supported = s_hw_info.is_supported;
            s_pci_info.name = s_hw_info.name;
            amdgpu_fill_regmap(&s_regs, s_hw_info.is_phoenix, gc->revision);
        }

        const AmdDiscIp *mp0 = amdgpu_find_ip(HWID_MP0, 0);
        if (mp0) {
            s_regs.mp0_base_idx = (mp0->major >= 13u && mp0->num_bases > 1u) ? 1 : 0;
        }

        const AmdDiscIp *mp1 = amdgpu_find_ip(HWID_MP1, 0);
        if (mp1) {
            s_regs.mp1_base_idx = (mp1->major >= 13u && mp1->num_bases > 1u) ? 1 : 0;
        }

        const AmdDiscIp *mmhub = amdgpu_find_ip(HWID_MMHUB, 0);
        if (mmhub) {
            s_regs.mmhub_base_idx = (mmhub->major >= 3u && mmhub->num_bases > 1u) ? 1 : 0;
        }
    }

    s_hw_ok = 1;
    return 1;
}

const AmdDiscIp *amdgpu_find_ip(u16 hw_id, u8 instance)
{
    if (!s_ip_valid) {
        return NULL;
    }

    for (u32 i = 0; i < s_ip_table.count; i++) {
        if (s_ip_table.ips[i].hw_id == hw_id && s_ip_table.ips[i].instance == instance) {
            return &s_ip_table.ips[i];
        }
    }
    return NULL;
}

void amdgpu_print_ip_table(void)
{
    if (!s_ip_valid) {
        kprintf("  IP Discovery: not found @ VRAM 0x%llx (%s; raw=[%08x %08x %08x %08x])\n",
                s_ip_vram_off, s_ip_fail ? s_ip_fail : "err", s_ip_raw[0], s_ip_raw[1], s_ip_raw[2],
                s_ip_raw[3]);
        return;
    }

    kprintf("  IP Discovery: %u IP blocks @ VRAM 0x%llx:\n", s_ip_table.count,
            s_vram_total_bytes - AMD_DISCOVERY_TMR_OFFSET);
    for (u32 i = 0; i < s_ip_table.count; i++) {
        const AmdDiscIp *ip = &s_ip_table.ips[i];

        /* Print key compute/system blocks cleanly; skip empty entries */
        if (ip->hw_id == HWID_GC || ip->hw_id == HWID_SDMA0 || ip->hw_id == HWID_SDMA1 ||
            ip->hw_id == HWID_SDMA2 || ip->hw_id == HWID_SDMA3 || ip->hw_id == HWID_MMHUB ||
            ip->hw_id == HWID_MP0 || ip->hw_id == HWID_MP1 || ip->hw_id == HWID_NBIF ||
            ip->hw_id == HWID_HDP || ip->hw_id == HWID_OSSSYS || ip->hw_id == HWID_THM ||
            ip->hw_id == HWID_DMU || ip->hw_id == HWID_VCN) {
            kprintf("    %-10s inst=%u v%u.%u.%u  bases(%u):", amdgpu_hwid_name(ip->hw_id),
                    ip->instance, ip->major, ip->minor, ip->revision, ip->num_bases);
            for (u8 k = 0; k < ip->num_bases; k++) {
                kprintf(" 0x%x", ip->base[k]);
            }
            kprintf("\n");
        }
    }
}

#if AMDGPU_DIAG
void amdgpu_cmd_vramtest(void)
{
    if (!amdgpu_hw_probe() || !s_mmio || s_vram_total_bytes < (128ull << 20)) {
        kprintf("  vramtest: no live AMD GPU BAR5 MMIO available\n");
        return;
    }

    u32 *orig = (u32 *)page_alloc();
    u32 *pat = (u32 *)page_alloc();

    u32 *rdbk = (u32 *)page_alloc();
    if (!orig || !pat || !rdbk) {
        if (orig) {
            page_free(orig);
        }

        if (pat) {
            page_free(pat);
        }

        if (rdbk) {
            page_free(rdbk);
        }

        kprintf("  vramtest: out of memory\n");
        return;
    }

    for (u32 i = 0; i < PAGE_SIZE / 4; i++) {
        pat[i] = 0x50454F53u ^ (i * 0x01010101u);
    }

    /* 1. Compare VRAM offset 0 via indirect MM_INDEX vs live GOP FB pixel 0. */
    u32 v0[2] = {0, 0};
    amdgpu_vram_read(0, v0, sizeof v0);
    kprintf("  vram peek @ 0x0: MM_INDEX=[%08x %08x]  g_fb=[%08x %08x]\n", v0[0], v0[1],
            g_fb ? g_fb[0] : 0u, g_fb ? g_fb[1] : 0u);

    /* 2. Test direct BAR0 WC @ 64 MB + cross-check with MM_INDEX @ 64 MB. */
    if (s_hw_info.vram_bar && s_hw_info.vram_size >= (128ull << 20)) {
        u64 off64 = VRAM_STAGE_OFF;

        volatile u32 *bar0 = (volatile u32 *)mmio_map_wc(s_hw_info.vram_bar + off64, PAGE_SIZE);
        if (bar0) {
            for (u32 i = 0; i < PAGE_SIZE / 4; i++) {
                orig[i] = bar0[i];
            }
            for (u32 i = 0; i < PAGE_SIZE / 4; i++) {
                bar0[i] = pat[i];
            }
            _mm_sfence();
            u32 bar_bad = 0, mm_bad = 0;
            for (u32 i = 0; i < PAGE_SIZE / 4; i++) {
                if (bar0[i] != pat[i]) {
                    bar_bad++;
                }
            }
            memset(rdbk, 0, PAGE_SIZE);
            amdgpu_vram_read(off64, rdbk, PAGE_SIZE);
            for (u32 i = 0; i < PAGE_SIZE / 4; i++) {
                if (rdbk[i] != pat[i]) {
                    mm_bad++;
                }
            }
            for (u32 i = 0; i < PAGE_SIZE / 4; i++) {
                bar0[i] = orig[i];
            }
            _mm_sfence();
            mmio_unmap((void *)bar0, PAGE_SIZE);
            kprintf("  vramtest BAR0 WC @ 64 MB: %s (bad=%u) | MM_INDEX cross-read: %s (bad=%u, "
                    "got0=%08x exp=%08x)\n",
                    bar_bad == 0 ? "PASS" : "FAIL", bar_bad, mm_bad == 0 ? "PASS" : "FAIL", mm_bad,
                    rdbk[0], pat[0]);
        }
    }

    /* 3. Test high VRAM @ 8 GB (middle of 16 GB VRAM, away from GOP FB & top TMR). */
    u64 hi_off = s_vram_total_bytes >= (8ull << 30) ? (8ull << 30) : (s_vram_total_bytes / 2);
    hi_off &= ~(u64)(PAGE_SIZE - 1);
    amdgpu_vram_read(hi_off, orig, PAGE_SIZE);
    amdgpu_vram_write(hi_off, pat, PAGE_SIZE);
    memset(rdbk, 0, PAGE_SIZE);
    amdgpu_vram_read(hi_off, rdbk, PAGE_SIZE);
    u32 hi_bad = 0;
    for (u32 i = 0; i < PAGE_SIZE / 4; i++) {
        if (rdbk[i] != pat[i]) {
            hi_bad++;
        }
    }
    amdgpu_vram_write(hi_off, orig, PAGE_SIZE);
    kprintf("  vramtest MM_INDEX @ 0x%llx: %s (bad=%u, orig0=%08x exp0=%08x got0=%08x)\n", hi_off,
            hi_bad == 0 ? "PASS" : "FAIL", hi_bad, orig[0], pat[0], rdbk[0]);

    page_free(orig);
    page_free(pat);
    page_free(rdbk);
}

void amdgpu_cmd_regdump(void)
{
    if (!amdgpu_hw_probe() || !s_mmio) {
        kprintf("  regdump: no live AMD GPU BAR5 MMIO available\n");
        return;
    }

    kprintf("  Live BAR5 MMIO registers (read-only):\n");
    kprintf("    mmRCC_CONFIG_MEMSIZE (0x%04x) = 0x%08x (%u MB)\n", AMD_RCC_CONFIG_MEMSIZE,
            mmio_r32(AMD_RCC_CONFIG_MEMSIZE), mmio_r32(AMD_RCC_CONFIG_MEMSIZE));

    if (!s_ip_valid) {
        kprintf("    (IP Discovery table not parsed; skipping IP-indexed register dump)\n");
        return;
    }

    /* NBIO (base[2]) */
    kprintf(
        "    NBIO(b2): DB_APER_EN=0x%08x  FB_EN=0x%08x  HDP_FLUSH=0x%08x  SDMA0_DB_RANGE=0x%08x\n",
        ip_r32(HWID_NBIF, 2, NBIO_RCC_DOORBELL_APER_EN),
        ip_r32(HWID_NBIF, 2, s_regs.nbio_bif_fb_en), ip_r32(HWID_NBIF, 2, NBIO_HDP_FLUSH_CNTL),
        ip_r32(HWID_NBIF, 2, NBIO_SDMA0_DOORBELL_RANGE));

    /* MP0 (PSP) & MP1 (SMU) */
    kprintf("    MP0(PSP): C2P33=0x%08x  C2P35(BL)=0x%08x  C2P64(SOS)=0x%08x  C2P81(SOL)=0x%08x\n",
            ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_33),
            ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_35),
            ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_64),
            ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_81));
    kprintf(
        "    MP0(KM):  WPTR(67)=0x%08x  RPTR(68)=0x%08x  MP1(SMU): MSG66=0x%08x  RESP90=0x%08x\n",
        ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_67),
        ip_r32(HWID_MP0, s_regs.mp0_base_idx, MP0_C2PMSG_68),
        ip_r32(HWID_MP1, s_regs.mp1_base_idx, MP1_C2PMSG_66),
        ip_r32(HWID_MP1, s_regs.mp1_base_idx, MP1_C2PMSG_90));

    /* GFXHUB / GCVM */
    u32 fb_lo = ip_r32(HWID_GC, 0, s_regs.mc_vm_fb_loc_base);
    u32 fb_hi = ip_r32(HWID_GC, 0, s_regs.mc_vm_fb_loc_top);
    u32 fb_off = ip_r32(HWID_GC, 0, s_regs.mc_vm_fb_offset);
    kprintf("    GFXHUB:   FB_BASE=0x%08x (0x%llx)  FB_TOP=0x%08x  FB_OFF=0x%08x\n", fb_lo,
            (u64)(fb_lo & GCMC_VM_FB_LOCATION_BASE__FB_BASE_MASK) << 24, fb_hi, fb_off);
    kprintf("    GFXHUB:   AGP_BOT=0x%08x  AGP_TOP=0x%08x  SYS_APER=[0x%08x..0x%08x]\n",
            ip_r32(HWID_GC, 0, s_regs.mc_vm_agp_bot), ip_r32(HWID_GC, 0, s_regs.mc_vm_agp_top),
            ip_r32(HWID_GC, 0, s_regs.mc_vm_sys_aper_lo),
            ip_r32(HWID_GC, 0, s_regs.mc_vm_sys_aper_hi));
    AmdVmFault vf;
    amdgpu_read_vm_fault_raw(&vf);
    kprintf("    GCVM:     L1_TLB=0x%08x  L2_CNTL=0x%08x  CTX0_CNTL=0x%08x  FAULT=0x%08x (vmid=%u "
            "addr=0x%llx)\n",
            ip_r32(HWID_GC, 0, s_regs.mc_vm_l1_tlb_cntl), ip_r32(HWID_GC, 0, GC_VM_L2_CNTL),
            ip_r32(HWID_GC, 0, s_regs.vm_ctx0_cntl), vf.status, vf.vmid, vf.fault_addr);
    kprintf("    GCVM2:    L2_C3=0x%08x  L2_C4=0x%08x  L2_C5=0x%08x  CTX1_CNTL=0x%08x  "
            "CTX1_PTB=0x%08x_%08x\n",
            ip_r32(HWID_GC, 0, GC_VM_L2_CNTL3), ip_r32(HWID_GC, 0, GC_VM_L2_CNTL4),
            ip_r32(HWID_GC, 0, s_regs.vm_l2_cntl5), ip_r32(HWID_GC, 0, s_regs.vm_ctx0_cntl + 1u),
            ip_r32(HWID_GC, 0, s_regs.vm_ctx0_ptb_hi + 2u),
            ip_r32(HWID_GC, 0, s_regs.vm_ctx0_ptb_lo + 2u));

    /* MMHUB */
    u32 mm_lo = ip_r32(HWID_MMHUB, s_regs.mmhub_base_idx, s_regs.mmhub_fb_loc_base);
    u32 mm_hi = ip_r32(HWID_MMHUB, s_regs.mmhub_base_idx, s_regs.mmhub_fb_loc_top);
    u32 mm_off = ip_r32(HWID_MMHUB, s_regs.mmhub_base_idx, s_regs.mmhub_fb_offset);
    kprintf("    MMHUB:    FB_BASE=0x%08x (0x%llx)  FB_TOP=0x%08x  FB_OFF=0x%08x  L2=0x%08x  "
            "CTX0=0x%08x\n",
            mm_lo, (u64)(mm_lo & GCMC_VM_FB_LOCATION_BASE__FB_BASE_MASK) << 24, mm_hi, mm_off,
            ip_r32(HWID_MMHUB, s_regs.mmhub_base_idx, s_regs.mmhub_vm_l2_cntl),
            ip_r32(HWID_MMHUB, s_regs.mmhub_base_idx, s_regs.mmhub_vm_ctx0_cntl));

    /* GC / RLC / SDMA0 */
    kprintf("    GC/RLC:   GRBM_STAT=0x%08x  GRBM_STAT2=0x%08x  RLC_CNTL=0x%08x  RLC_STAT=0x%08x\n",
            ip_r32(HWID_GC, 0, GC_GRBM_STATUS), ip_r32(HWID_GC, 0, GC_GRBM_STATUS2),
            ip_r32(HWID_GC, 1, GC_RLC_CNTL), ip_r32(HWID_GC, 1, GC_RLC_STAT));
    kprintf("    SDMA0:    F32_CNTL=0x%08x  CNTL=0x%08x  STAT=0x%08x  UCODE_CRC=0x%08x\n",
            ip_r32(HWID_GC, s_regs.sdma0_f32_cntl_base, s_regs.sdma0_f32_cntl),
            ip_r32(HWID_GC, 0, SDMA0_CNTL), ip_r32(HWID_GC, 0, SDMA0_STATUS_REG),
            ip_r32(HWID_GC, 0, SDMA0_UCODE_CHECKSUM));
    kprintf("    SDMA0_RB: RB_CNTL=0x%08x  RPTR=0x%08x  WPTR=0x%08x  DB=0x%08x  DB_OFF=0x%08x\n",
            ip_r32(HWID_GC, 0, SDMA0_GFX_RB_CNTL), ip_r32(HWID_GC, 0, SDMA0_GFX_RB_RPTR),
            ip_r32(HWID_GC, 0, SDMA0_GFX_RB_WPTR), ip_r32(HWID_GC, 0, SDMA0_GFX_DOORBELL),
            ip_r32(HWID_GC, 0, SDMA0_GFX_DOORBELL_OFFSET));
}
#endif

void amdgpu_fw_unload_all_locked(void)
{
    int freed = 0;
    for (u32 i = 0; i < ARRAY_LEN(s_fw_imgs); i++) {
        if (s_fw_imgs[i].loaded) {
            dma_free(s_fw_imgs[i].va, s_fw_imgs[i].npages);
            memset(&s_fw_imgs[i], 0, sizeof s_fw_imgs[i]);
            freed++;
        }
    }
    kprintf("  fwfree: released %d firmware DMA buffer(s)\n", freed);
}

void amdgpu_fw_unload_all(void)
{
    int already_held = (s_gpu_mtx.owner == g_thread);
    if (!already_held) {
        kmutex_lock(&s_gpu_mtx);
    }

    amdgpu_fw_unload_all_locked();

    if (!already_held) {
        kmutex_unlock(&s_gpu_mtx);
    }
}

void amdgpu_fwload_locked(void)
{
    u32 nfiles = 0;
    const char *label = "AMD";
    const char *const *files = amdgpu_active_fw_list(&nfiles, &label);

    if (!fs_mounted()) {
        kprintf("  fwload: C: is not mounted (label your exFAT drive \"PETRAOS\" and place "
                "firmware blobs in C:\\PetraOS\\firmware\\amdgpu\\)\n");
        return;
    }

    if (nfiles > ARRAY_LEN(s_fw_imgs)) {
        nfiles = (u32)ARRAY_LEN(s_fw_imgs);
    }

    for (u32 i = 0; i < ARRAY_LEN(s_fw_imgs); i++) {
        if (s_fw_imgs[i].loaded) {
            dma_free(s_fw_imgs[i].va, s_fw_imgs[i].npages);
            memset(&s_fw_imgs[i], 0, sizeof s_fw_imgs[i]);
        }
    }
    int loaded = 0, valid = 0;
    for (u32 i = 0; i < nfiles; i++) {
        FsFile *f = NULL;
        if (!amdgpu_open_fw(files[i], &f)) {
            continue;
        }

        u64 sz = fs_size(f);
        if (sz < sizeof(AmdCommonFwHdr) || sz > (8ull << 20)) {
            fs_close(f);
            continue;
        }

        u64 np = (sz + PAGE_SIZE - 1) / PAGE_SIZE;
        u64 pa = 0;

        void *va = dma_alloc(np, 1, DMA_HIGH | DMA_ZERO, &pa);
        if (!va) {
            fs_close(f);
            continue;
        }

        i64 got = fs_read(f, 0, va, sz);
        fs_close(f);

        if (got != (i64)sz) {
            dma_free(va, np);
            continue;
        }

        AmdCommonFwHdr hdr;
        const u8 *payload = NULL;

        int ok = amdgpu_fw_parse(va, (usize)sz, &hdr, &payload);
        if (!ok) {
            kprintf("    %-26s BAD HEADER (%llu B)\n", files[i], sz);
            dma_free(va, np);
            continue;
        }

        u32 crc = amdgpu_crc32(payload, hdr.ucode_size_bytes);
        s_fw_imgs[i].loaded = 1;
        s_fw_imgs[i].name = files[i];
        s_fw_imgs[i].va = va;
        s_fw_imgs[i].pa = pa;
        s_fw_imgs[i].npages = np;
        s_fw_imgs[i].file_size = sz;
        s_fw_imgs[i].hdr = hdr;
        s_fw_imgs[i].calc_crc = crc;
        loaded++;
        valid++;
        kprintf("    %-26s DMA 0x%llx (%llu KB)  ip v%u.%u  ucode 0x%x  %u B\n", files[i], pa,
                (sz + 1023) >> 10, hdr.ip_version_major, hdr.ip_version_minor, hdr.ucode_version,
                hdr.ucode_size_bytes);
    }
    kprintf("  fwload: %d/%u %s blobs loaded into DMA RAM (%d valid)\n", loaded, nfiles, label,
            valid);
}

void amdgpu_cmd_fwload(void)
{
    int already_held = (s_gpu_mtx.owner == g_thread);
    if (!already_held) {
        kmutex_lock(&s_gpu_mtx);
    }

    amdgpu_fwload_locked();

    if (!already_held) {
        kmutex_unlock(&s_gpu_mtx);
    }
}
