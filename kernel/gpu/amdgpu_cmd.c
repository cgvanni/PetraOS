/* amdgpu_cmd.c -- the shell command gpu.
 */
#include "amdgpu_int.h"

/* ------------------------------------------- shell commands & selftest */

static void print_bar_size(u64 sz)
{
    if (sz >= (1ull << 30)) {
        kprintf("%llu GB", sz >> 30);
    } else if (sz >= (1ull << 20)) {
        kprintf("%llu MB", sz >> 20);
    } else {
        kprintf("%llu KB", sz >> 10);
    }
}

void amdgpu_info_cmd(void)
{
    AmdGpuInfo g;

    if (!amdgpu_probe(&g)) {
        kprintf("  No AMD GPU found on PCIe.\n");
        kprintf("  (Supported bare-metal GPUs: AMD RX 6900 XT Navi 21, Radeon 780M/760M/740M "
                "Phoenix/Hawk Point)\n");
        check_sc_firmware();
        return;
    }

    kprintf("  AMD GPU: %s\n", g.name);
    kprintf("  PCIe:    %04x:%02x:%02x.%u  ID %04x:%04x  class %02x/%02x/%02x  Gen%u x%u  %s%s\n",
            g.pci.seg, g.pci.bus, g.pci.dev, g.pci.fn, g.pci.vendor, g.pci.device, g.pci.class_code,
            g.pci.subclass, g.pci.prog_if, g.pcie_gen, g.pcie_width, g.has_msix ? "MSI-X " : "",
            g.has_msi ? "MSI" : "");
    kprintf("  BAR0 (VRAM):     0x%llx (", g.vram_bar);
    print_bar_size(g.vram_size);
    kprintf(")");

    if (g.has_rebar) {
        u32 max_mb = 0;
        for (int b = 0; b < 28; b++) {
            if (g.rebar_sup_mask & (1u << b)) {
                max_mb = 1u << b;
            }
        }
        kprintf("  [ReBAR: active=%u MB, max=%u MB]", g.rebar_cur_mb, max_mb);
    }

    kprintf("\n");
    kprintf("  BAR2 (Doorbell): 0x%llx (", g.doorbell_bar);
    print_bar_size(g.doorbell_size);
    kprintf(")\n");
    kprintf("  BAR5 (MMIO):     0x%llx (", g.mmio_bar);
    print_bar_size(g.mmio_size);
    kprintf(")\n");

    if (amdgpu_hw_probe()) {
        kprintf("  VRAM total:      %llu MB (via BAR5 RCC_CONFIG_MEMSIZE)\n",
                s_vram_total_bytes >> 20);
        amdgpu_print_ip_table();
        amdgpu_probe(&g);
    }

    if (g.is_supported) {
        check_sc_firmware();
    }
}

void amdgpu_cmd(const char *arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) {
        arg++;
    }
    smu_enter(); /* the temperature guard waits while a command talks to the SMU */

    if (!arg || !*arg || kstrcmp(arg, "info") == 0) {
        amdgpu_info_cmd();
    } else if (kstrcmp(arg, "disp") == 0) {
        amdgpu_disp_cmd_info();
    } else if (kstrcmp(arg, "edid") == 0) {
        amdgpu_disp_cmd_edid();
    } else if (kstrnicmp(arg, "hz", 2) == 0 && (arg[2] == 0 || arg[2] == ' ')) {
        const char *p = arg + 2;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        amdgpu_disp_cmd_hz(p);
#if AMDGPU_DIAG
    } else if (kstrcmp(arg, "vramtest") == 0) {
        amdgpu_cmd_vramtest();
    } else if (kstrcmp(arg, "regdump") == 0) {
        amdgpu_cmd_regdump();
#endif
    } else if (kstrcmp(arg, "fwload") == 0) {
        amdgpu_cmd_fwload();
    } else if (kstrcmp(arg, "fwfree") == 0) {
        amdgpu_fw_unload_all();
#if AMDGPU_DIAG
    } else if (kstrcmp(arg, "pspboot") == 0) {
        if (s_sdma_ready || s_mec_ready || s_gfx_ready || amdgpu_disp_is_active()) {
            kprintf(
                "  pspboot: refused while GPU rings or display compositor are already active\n");
        } else {
            amdgpu_cmd_pspboot();
        }
    } else if (kstrcmp(arg, "dmatest") == 0) {
        amdgpu_cmd_dmatest();
    } else if (kstrcmp(arg, "compute") == 0) {
        amdgpu_cmd_compute();
    } else if (kstrcmp(arg, "gfxtest") == 0) {
        amdgpu_cmd_gfxtest();
#else
    } else if (kstrcmp(arg, "vramtest") == 0 || kstrcmp(arg, "regdump") == 0 ||
               kstrcmp(arg, "pspboot") == 0 || kstrcmp(arg, "dmatest") == 0 ||
               kstrcmp(arg, "compute") == 0 || kstrcmp(arg, "gfxtest") == 0) {
        kprintf("  gpu %s: disabled (built with AMDGPU_DIAG=0)\n", arg);
#endif
    } else if (kstrcmp(arg, "clocks") == 0) {
        amdgpu_cmd_clocks_ex(0);

        if (s_smu_boost_active) {
            gpu_guard_print();
        }
    } else if (kstrcmp(arg, "clocks raw") == 0) {
        amdgpu_cmd_clocks_ex(1);
    } else if (kstrcmp(arg, "vbios") == 0) {
        amdgpu_cmd_vbios(0);
    } else if (kstrcmp(arg, "vbios save") == 0) {
        amdgpu_cmd_vbios(1);
    } else if (kstrnicmp(arg, "boost", 5) == 0 && (arg[5] == 0 || arg[5] == ' ')) {
        const char *p = arg + 5;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        int mode = 0;

        if (kstrnicmp(p, "gfxonly", 7) == 0 && (p[7] == 0 || p[7] == ' ')) {
            mode = 1;
            p += 7;
        } else if (kstrnicmp(p, "fclk", 4) == 0 && (p[4] == 0 || p[4] == ' ')) {
            mode = 0;
            p += 4;
        } else if (kstrnicmp(p, "btc", 3) == 0 && (p[3] == 0 || p[3] == ' ')) {
            mode = 3;
            p += 3;
        }

        while (*p == ' ' || *p == '\t') {
            p++;
        }
        u32 mhz = 0;
        while (*p >= '0' && *p <= '9') {
            mhz = mhz * 10u + (u32)(*p - '0');
            p++;
        }
        amdgpu_cmd_boost(mode, mhz);
    } else if (kstrnicmp(arg, "freq ", 5) == 0) {
        const char *p = arg + 5;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        u32 mhz = 0;
        while (*p >= '0' && *p <= '9') {
            mhz = mhz * 10u + (u32)(*p - '0');
            p++;
        }

        if (mhz >= 500u) {
            amdgpu_cmd_freq(mhz);
        } else {
            kprintf("  usage: gpu freq <MHz> (e.g. gpu freq 2400)\n");
        }
    } else if (kstrnicmp(arg, "guard", 5) == 0 && (arg[5] == 0 || arg[5] == ' ')) {
        const char *p = arg + 5;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        u32 deg = 0;
        while (*p >= '0' && *p <= '9') {
            deg = deg * 10u + (u32)(*p - '0');
            p++;
        }

        if (*p || (deg && (deg < 70u || deg > 100u))) {
            kprintf("  usage: gpu guard [hotspot limit in C, 70 to 100]; the edge limit is 10 C "
                    "lower\n");
        } else {
            if (deg) {
                s_guard_hot_c = deg;
                s_guard_edge_c = deg - 10u;
            }

            gpu_guard_print();
        }
    } else if (kstrnicmp(arg, "vmid0", 5) == 0 &&
               (arg[5] == 0 || arg[5] == ' ' || arg[5] == '\t')) {
        const char *p = arg + 5;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (!*p || kstricmp(p, "status") == 0) {
            kprintf("  gpu vmid0: %s\n", s_vmid0_allow_all
                                             ? "allow (all processes; local override active)"
                                             : "deny (restricted to boot-volume X: executables)");
        } else if (kstricmp(p, "allow") == 0) {
            s_vmid0_allow_all = 1;
            kprintf("  gpu vmid0: VMID 0 contexts allowed for all processes (local override)\n");
        } else if (kstricmp(p, "deny") == 0) {
            s_vmid0_allow_all = 0;
            kprintf("  gpu vmid0: VMID 0 contexts restricted to boot-volume X: executables\n");
        } else {
            kprintf("  usage: gpu vmid0 [allow | deny | status]\n");
        }
    } else {
#if AMDGPU_DIAG
        kprintf("  usage: gpu [info | vramtest | regdump | fwload | fwfree | pspboot | dmatest | "
                "compute | gfxtest | clocks [raw] | vbios [save] | boost [gfxonly|fclk] [MHz] | "
                "freq <MHz> | guard [C] | vmid0 [allow|deny|status]]\n");
#else
        kprintf("  usage: gpu [info | fwload | fwfree | clocks [raw] | vbios [save] | boost "
                "[gfxonly|fclk] [MHz] | freq <MHz> | guard [C] | vmid0 [allow|deny|status]]\n");
#endif
    }

    smu_leave();
}

void diag_cmd(void)
{
    kprintf("=== PetraOS Bare-Metal Pre-Flight Diagnostics ===\n");
    kprintf("  CPUs:   %d online, XCR0=0x%llx, 1GB pages=%s\n", cpu_count(), cpu_xcr0(),
            mm_has_1g_pages() ? "yes" : "no");
    kprintf("  RAM:    %llu MB free / %llu MB total\n", mm_free_pages() * 4 / 1024,
            mm_total_pages() * 4 / 1024);
    kprintf("  GOP FB: %ux%u (pitch %u) at phys 0x%llx\n", g_boot.fb_width, g_boot.fb_height,
            g_boot.fb_pitch, g_boot.fb_base);

    if (g_boot.ngop_modes > 0) {
        kprintf("  GOP modes (%u):", g_boot.ngop_modes);
        for (u32 i = 0; i < g_boot.ngop_modes && i < ARRAY_LEN(g_boot.gop_modes); i++) {
            kprintf(" %ux%u(f%u)", g_boot.gop_modes[i].w, g_boot.gop_modes[i].h,
                    g_boot.gop_modes[i].fmt);
        }
        kprintf("\n");
    }

    const u8 *mcfg = acpi_find("MCFG");
    const u8 *apic = acpi_find("APIC");
    const u8 *facp = acpi_find("FACP");
    const u8 *ivrs = acpi_find("IVRS");
    const u8 *dmar = acpi_find("DMAR");
    kprintf("  ACPI:   MCFG=%s  APIC=%s  FACP=%s  IVRS(AMD-Vi)=%s  DMAR(VT-d)=%s\n",
            mcfg ? "ok" : "none", apic ? "ok" : "none", facp ? "ok" : "none",
            ivrs ? "PRESENT (disable IOMMU in BIOS for bring-up!)" : "off",
            dmar ? "PRESENT (disable VT-d in BIOS for bring-up!)" : "off");
    kprintf("  USB:\n");
    xhci_list();
    kprintf("  Storage:\n");
    disk_list();
    kprintf("  GPU:\n");
    amdgpu_info_cmd();
}

#if AMDGPU_DIAG

int amdgpu_selftest(void)
{
    u64 free0 = mm_free_pages();
    int fail = 0;

    /* 1. Firmware header validation + CRC32 */
    static u8 fw_buf[256];
    memset(fw_buf, 0, sizeof fw_buf);
    AmdGfxFwHdrV1 *fh = (AmdGfxFwHdrV1 *)fw_buf;
    fh->hdr.size_bytes = sizeof fw_buf;
    fh->hdr.header_size_bytes = sizeof(AmdGfxFwHdrV1);
    fh->hdr.header_version_major = 1;
    fh->hdr.ip_version_major = 10;
    fh->hdr.ip_version_minor = 3;
    fh->hdr.ucode_version = 0x42;
    fh->hdr.ucode_array_offset_bytes = 64;
    fh->hdr.ucode_size_bytes = 192;
    for (int i = 0; i < 192; i++) {
        fw_buf[64 + i] = (u8)(i * 7 + 3);
    }
    fh->hdr.crc32 = amdgpu_crc32(fw_buf + 64, 192);

    AmdCommonFwHdr parsed;

    const u8 *payload = NULL;
    if (!amdgpu_fw_parse(fw_buf, sizeof fw_buf, &parsed, &payload) || payload != fw_buf + 64 ||
        parsed.ip_version_major != 10 ||
        amdgpu_crc32(payload, parsed.ucode_size_bytes) != parsed.crc32) {
        fail |= 1;
    }

    /* Reject truncated size */
    if (amdgpu_fw_parse(fw_buf, sizeof fw_buf - 4, &parsed, &payload)) {
        fail |= 2;
    }

    /* 2. 4-level GFX10.3 GPUVM: VRAM + Host DMA + Pinned User RAM */
    AmdGpuVm vm;

    if (!gpuvm_create(&vm)) {
        fail |= 4;
    }

    u64 vram_gva = 0x0000100000000000ull; /* 16 TB GPU VA */
    u64 host_gva = 0x0000200000100000ull;
    u64 user_gva = 0x0000300000200000ull;

    u64 vflags = GPU_PTE_READ | GPU_PTE_WRITE | GPU_PTE_EXE | GPU_PTE_MTYPE_NV10(GPU_MTYPE_NC);
    if (!gpuvm_map_vram(&vm, vram_gva, 0x0000000100000000ull, 4, vflags)) {
        fail |= 8;
    }

    u64 pte0 = gpuvm_lookup(&vm, vram_gva + 2 * GPU_PAGE_SIZE);
    if ((pte0 & GPU_PTE_ADDR_MASK) != 0x0000000100002000ull || !(pte0 & GPU_PTE_VALID) ||
        (pte0 & GPU_PTE_SYSTEM) || !(pte0 & GPU_PTE_WRITE) || !(pte0 & GPU_PTE_EXE)) {
        fail |= 16;
    }

    u64 hpa = 0;

    void *hva = dma_alloc(2, 1, DMA_HIGH | DMA_ZERO, &hpa);
    if (!hva || !gpuvm_map_host(&vm, host_gva, hpa, 2,
                                GPU_PTE_READ | GPU_PTE_WRITE | GPU_PTE_MTYPE_NV10(GPU_MTYPE_CC))) {
        fail |= 32;
    }

    u64 pte_h = gpuvm_lookup(&vm, host_gva + GPU_PAGE_SIZE);
    if ((pte_h & GPU_PTE_ADDR_MASK) != hpa + GPU_PAGE_SIZE || !(pte_h & GPU_PTE_SYSTEM) ||
        !(pte_h & GPU_PTE_SNOOPED) ||
        ((pte_h >> AMDGPU_PTE_MTYPE_NV10_SHIFT) & 7) != GPU_MTYPE_CC) {
        fail |= 64;
    }

    /* Map a real pinned user buffer into GPUVM */
    u64 *as = as_create();
    u64 *saved_as = this_cpu()->as;

    if (!as) {
        fail |= 128;
    } else {
        as_switch(as);
        u64 uva = USER_MIN + 0x400000ull;

        int pin = 0;
        if (!vm_map(uva, 3, PTE_W | PTE_NX) || !(pin = vm_pin(uva, 3, 1))) {
            fail |= 256;
        } else {
            if (!gpuvm_map_user(&vm, user_gva, as, uva, 3,
                                GPU_PTE_READ | GPU_PTE_WRITE | GPU_PTE_MTYPE_NV10(GPU_MTYPE_CC))) {
                fail |= 512;
            }

            for (u64 i = 0; i < 3; i++) {
                u64 expect_pa = vm_virt_to_phys(as, uva + i * PAGE_SIZE);

                u64 gpte = gpuvm_lookup(&vm, user_gva + i * PAGE_SIZE);
                if (!expect_pa || (gpte & GPU_PTE_ADDR_MASK) != expect_pa ||
                    !(gpte & GPU_PTE_SYSTEM)) {
                    fail |= 1024;
                }
            }
            gpuvm_unmap(&vm, user_gva, 3);

            if (gpuvm_lookup(&vm, user_gva) != 0) {
                fail |= 2048;
            }

            vm_unpin(pin);
        }

        as_switch(saved_as);
        as_destroy(as);
    }

    dma_free(hva, 2);
    gpuvm_destroy(&vm);

    if (vm.tables_alloc != 0) {
        fail |= 4096;
    }

    /* 3. SDMA 5.2 & GFX10.3 PM4 Ring Packet Builders + Wrap-Around + PSP/RLC ABI */
    if (sizeof(AmdPspRbFrame) != 64 || sizeof(AmdPspCmdResp) != 1024 ||
        sizeof(AmdPspFwHdrV13) != 116 || sizeof(AmdRlcFwHdrV24) != 244) {
        fail |= 8192;
    }

    AmdRing r;

    if (!amdring_alloc(&r, 1024)) {
        fail |= 8192;
    } else {
        r.wptr = 1020; /* force wrap across ring boundary */
        sdma52_emit_copy_linear(&r, 0x100000000ull, 0x200000000ull, 4096);
        sdma52_emit_fence(&r, 0x300000000ull, 0x12345678u);
        sdma52_emit_trap(&r, 0);
        sdma52_emit_write_linear(&r, 0x400000000ull, 0xDEADBEEFu);

        if (r.wptr != 1020 + 7 + 4 + 2 + 5) {
            fail |= 16384;
        }

        if (r.cpu[1020] != (SDMA_OP_COPY | (SDMA_SUBOP_COPY_LINEAR << 8)) || r.cpu[1021] != 4095u ||
            r.cpu[3] != (SDMA_OP_FENCE | SDMA_FENCE_MTYPE_UC) || r.cpu[6] != 0x12345678u ||
            r.cpu[7] != SDMA_OP_TRAP ||
            r.cpu[9] != (SDMA_OP_WRITE | (SDMA_SUBOP_WRITE_LINEAR << 8)) ||
            r.cpu[13] != 0xDEADBEEFu) {
            fail |= 32768;
        }

        u32 sh_vals[2] = {0xCAFE0000u, 0x00000001u};
        u64 p0 = r.wptr;
        pm4_emit_set_sh_reg(&r, AMD_COMPUTE_DISPATCH_INITIATOR, sh_vals, 2);
        pm4_emit_acquire_mem(&r, GCR_CNTL_GL2_WB | GCR_CNTL_SEQ);
        pm4_emit_dispatch_direct(&r, 64, 1, 1, 1);
        pm4_emit_release_mem(&r, BOTTOM_OF_PIPE_TS, 0x400000000ull, 0xABCD123400000001ull, 1);

        if (r.wptr != p0 + 4 + 8 + 5 + 8) {
            fail |= 65536;
        }

        if (r.cpu[p0 & r.dw_mask] != PM4_TYPE3(PM4_OP_SET_SH_REG, 3) ||
            r.cpu[(p0 + 1) & r.dw_mask] != (AMD_COMPUTE_DISPATCH_INITIATOR - PM4_SH_REG_BASE) ||
            r.cpu[(p0 + 12) & r.dw_mask] != PM4_TYPE3(PM4_OP_DISPATCH_DIRECT, 4) ||
            r.cpu[(p0 + 17) & r.dw_mask] != PM4_TYPE3(PM4_OP_RELEASE_MEM, 7)) {
            fail |= (1 << 17);
        }

        u64 p1 = r.wptr;
        pm4_emit_compute_dispatch(&r, 0x10000010000ull, 0x20000020000ull, 0x00000000u, 0x00000004u,
                                  32, 1, 1, 16, 1, 1, 0x30000030000ull, 7);

        if (r.wptr != p1 + 8 + 4 + 4 + 3 + 5 + 4 + 5 + 8 ||
            k_gfx1030_nop_shader[0] != 0xBF810000u) {
            fail |= (1 << 17);
        }

        amdring_free(&r);
    }

    if (mm_free_pages() != free0) {
        fail |= (1 << 18);
    }

    /* 4. IP Discovery parser + byte-sum checksum verification */
    static u8 disc_buf[512];
    memset(disc_buf, 0, sizeof disc_buf);
    AmdDiscBinHdr *bh = (AmdDiscBinHdr *)disc_buf;
    bh->binary_signature = AMD_DISC_BIN_SIG;
    bh->version_major = 0;
    bh->version_minor = 1;
    u16 ip_off = (u16)sizeof(AmdDiscBinHdr);
    u16 die_off = (u16)(ip_off + sizeof(AmdIpDiscHdr));
    AmdIpDiscHdr *ih = (AmdIpDiscHdr *)(disc_buf + ip_off);
    ih->signature = AMD_DISC_IP_SIG;
    ih->version = 2;
    ih->num_dies = 1;
    ih->die_info[0].die_id = 0;
    ih->die_info[0].die_offset = die_off;

    AmdDieHdr *dh = (AmdDieHdr *)(disc_buf + die_off);
    dh->die_id = 0;
    dh->num_ips = 2;
    u8 *p = disc_buf + die_off + sizeof(AmdDieHdr);
    AmdIpHdr ip0 = {HWID_GC, 0, 2, 10, 3, 0, 0};
    u32 b0[2] = {GC_BASE__INST0_SEG0, GC_BASE__INST0_SEG1};
    memcpy(p, &ip0, sizeof ip0);
    p += sizeof ip0;
    memcpy(p, b0, sizeof b0);
    p += sizeof b0;
    AmdIpHdr ip1 = {HWID_SDMA0, 0, 1, 5, 2, 0, 0};
    u32 b1[1] = {0x00004980u};
    memcpy(p, &ip1, sizeof ip1);
    p += sizeof ip1;
    memcpy(p, b1, sizeof b1);
    p += sizeof b1;

    u16 tot_sz = (u16)(p - disc_buf);
    bh->binary_size = tot_sz;
    ih->size = (u16)(tot_sz - ip_off);
    bh->table_list[0].offset = ip_off;
    bh->table_list[0].size = ih->size;
    bh->table_list[0].checksum = disc_checksum(disc_buf + ip_off, ih->size);
    bh->binary_checksum = disc_checksum(disc_buf + 10, tot_sz - 10);

    AmdIpTable *ipt =
        (AmdIpTable *)pages_alloc((sizeof(AmdIpTable) + PAGE_SIZE - 1) / PAGE_SIZE, 1);
    if (!ipt || !amdgpu_parse_ip_discovery(disc_buf, tot_sz, ipt) || ipt->count != 2 ||
        ipt->ips[0].hw_id != HWID_GC || ipt->ips[0].major != 10 ||
        ipt->ips[0].base[1] != GC_BASE__INST0_SEG1 || ipt->ips[1].hw_id != HWID_SDMA0 ||
        ipt->ips[1].base[0] != 0x00004980u) {
        fail |= (1 << 19);
    }

    /* Corrupt 1 byte and verify checksum rejection */
    disc_buf[die_off + sizeof(AmdDieHdr)] ^= 0xFF;

    if (ipt && amdgpu_parse_ip_discovery(disc_buf, tot_sz, ipt)) {
        fail |= (1 << 20);
    }

    if (ipt) {
        pages_free(ipt, (sizeof(AmdIpTable) + PAGE_SIZE - 1) / PAGE_SIZE);
    }

    /* 5. 16 GB VRAM coalescing allocator */
    AmdVramAlloc *va =
        (AmdVramAlloc *)pages_alloc((sizeof(AmdVramAlloc) + PAGE_SIZE - 1) / PAGE_SIZE, 1);
    if (!va) {
        fail |= (1 << 21);
    } else {
        const u64 sz16g = 16ull << 30;
        vram_init(va, 0x0000000000000000ull, sz16g);

        u64 a1 = 0, a2 = 0, a3 = 0;
        if (!vram_alloc(va, 64 << 20, 2 << 20, &a1) || (a1 & ((2 << 20) - 1))) {
            fail |= (1 << 22);
        }

        if (!vram_alloc(va, 4096, 4096, &a2)) {
            fail |= (1 << 22);
        }

        if (!vram_alloc(va, 128 << 20, 2 << 20, &a3) || (a3 & ((2 << 20) - 1))) {
            fail |= (1 << 22);
        }

        if (!vram_free(va, a2, 4096) || !vram_free(va, a1, 64 << 20) ||
            !vram_free(va, a3, 128 << 20)) {
            fail |= (1 << 23);
        }

        if (va->nfree != 1 || va->free_bytes != sz16g) {
            fail |= (1 << 24);
        }

        pages_free(va, (sizeof(AmdVramAlloc) + PAGE_SIZE - 1) / PAGE_SIZE);
    }

    /* 6. GFX10.3 GCR_CNTL bits, counted NOPs, and IB compiler */
    if (GCR_CNTL_GLI_INV_ALL != 1u || GCR_CNTL_GLK_INV != (1u << 7) ||
        GCR_CNTL_GLV_INV != (1u << 8) || GCR_CNTL_GL1_INV != (1u << 9) ||
        GCR_CNTL_GL2_INV != (1u << 14) || GCR_CNTL_GL2_WB != (1u << 15)) {
        fail |= (1 << 26);
    }

    {
        AmdRing nr;

        if (!amdring_alloc(&nr, 1024)) {
            fail |= (1 << 26);
        } else {
            pm4_emit_nop(&nr, 1);
            pm4_emit_nop(&nr, 17);

            if (nr.wptr != 18 || nr.cpu[0] != PM4_NOP_SINGLE_DW ||
                nr.cpu[1] != PM4_TYPE3(PM4_OP_NOP, 16u) || nr.cpu[17] != 0u) {
                fail |= (1 << 26);
            }

            amdring_free(&nr);
        }
    }
    {
        PetraGpuDispatchAbi ibd[2];
        memset(ibd, 0, sizeof ibd);
        ibd[0].shader_va = 0x100000000ull;
        ibd[0].rsrc1 = COMPUTE_PGM_RSRC1_WGP_ORDERED;
        ibd[0].local_x = 32u;
        ibd[0].grid_x = 4u;
        ibd[1] = ibd[0];
        ibd[1].num_user_sgprs = PETRAGPU_DISPATCH_BARRIER | 2u;
        ibd[1].user_sgprs[0] = 0x11112222u;
        ibd[1].user_sgprs[1] = 0x33334444u;
        u32 ndw = mec0_compile_ib(ibd, 2u, NULL, 0);
        static u32 ib_buf[256];
        u32 wrote = (ndw && ndw <= 256u) ? mec0_compile_ib(ibd, 2u, ib_buf, 256u) : 0u;
        /* Verify 8-dw alignment, start ACQUIRE_MEM has GLI_INV, intra-batch barrier omits GLI_INV.
         */
        u32 exp_start_gcr =
            GCR_CNTL_GL1_INV | GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV | GCR_CNTL_GLI_INV_ALL;
        u32 exp_bar_gcr = GCR_CNTL_GL1_INV | GCR_CNTL_GLV_INV | GCR_CNTL_GLK_INV;
        int found_bar = 0;
        for (u32 k = 8u; k + 9u < wrote; k++) {
            if (ib_buf[k] == PM4_TYPE3(PM4_OP_EVENT_WRITE, 1u) &&
                ib_buf[k + 1] == (PM4_EVENT_CS_PARTIAL_FLUSH | PM4_EVENT_INDEX_PARTIAL_FLUSH) &&
                ib_buf[k + 2] == PM4_TYPE3(PM4_OP_ACQUIRE_MEM, 7u) &&
                ib_buf[k + 9] == exp_bar_gcr) {
                found_bar = 1;
                break;
            }
        }

        if (!wrote || (wrote & 7u) != 0 || mec0_compile_ib(ibd, 2u, ib_buf, ndw - 1u) != 0u ||
            ib_buf[0] != PM4_TYPE3(PM4_OP_ACQUIRE_MEM, 7u) || ib_buf[7] != exp_start_gcr ||
            !found_bar) {
            fail |= (1 << 27);
        }
    }

    /* 7. Phoenix / Radeon 780M (GFX11.0.1 / 11.0.4) regmap, PCI IDs, and v2 firmware headers */
    {
        AmdRegMap rm10, rm11_1, rm11_4;
        amdgpu_fill_regmap(&rm10, 0, 0);
        amdgpu_fill_regmap(&rm11_1, 1, 1);
        amdgpu_fill_regmap(&rm11_4, 1, 4);

        if (rm10.is_gfx11 != 0 || rm10.mp0_base_idx != 0 || rm10.mp1_base_idx != 0 ||
            rm10.mmhub_base_idx != 0 || rm10.dcn_num_pipes != 6 ||
            rm10.vm_ctx0_cntl != GC_VM_CONTEXT0_CNTL ||
            rm10.rlc_bootload_status != GC_RLC_BOOTLOAD_STATUS ||
            rm10.mmhub_fb_loc_base != MMHUB_MC_VM_FB_LOC_BASE ||
            rm10.nbio_bif_fb_en != NBIO_BIF_FB_EN || rm11_1.is_gfx11 != 1 || rm11_1.use_rs64 != 0 ||
            rm11_1.mp0_base_idx != 1 || rm11_1.mp1_base_idx != 1 || rm11_1.mmhub_base_idx != 1 ||
            rm11_1.dcn_num_pipes != 4 || rm11_1.has_hdp_rdcache_inv != 0 ||
            rm11_1.has_vm_id_aper != 1 || rm11_1.grbm_gfx_cntl_base != 1 ||
            rm11_1.grbm_gfx_cntl != GC11_GRBM_GFX_CNTL || rm11_1.cp_me_cntl_base != 1 ||
            rm11_1.cp_me_cntl != GC11_CP_ME_CNTL || rm11_1.sdma0_f32_cntl_base != 1 ||
            rm11_1.sdma0_f32_cntl != GC11_SDMA0_F32_CNTL ||
            rm11_1.sdma0_utcl1_page != GC11_SDMA0_UTCL1_PAGE ||
            rm11_1.vm_ctx0_cntl != GC11_VM_CONTEXT0_CNTL ||
            rm11_1.vm_inv_eng0_req != GC11_VM_INV_ENG0_REQ ||
            rm11_1.mc_vm_fb_loc_base != GC11_MC_VM_FB_LOC_BASE ||
            rm11_1.mmhub_fb_loc_base != MMHUB3_MC_VM_FB_LOC_BASE ||
            rm11_1.nbio_bif_fb_en != NBIO77_BIF_FB_EN ||
            rm11_1.rlc_bootload_status != GC11_RLC_BOOTLOAD_11_0_1 ||
            rm11_4.rlc_bootload_status != GC11_RLC_BOOTLOAD_11_0_1 ||
            !amdgpu_is_phoenix_id(PCI_DEV_PHOENIX_1) || !amdgpu_is_phoenix_id(PCI_DEV_PHOENIX_2) ||
            !amdgpu_is_phoenix_id(PCI_DEV_HAWK_POINT) || amdgpu_is_phoenix_id(0x1586u) ||
            amdgpu_is_phoenix_id(PCI_DEV_NAVI21_XTX) || sizeof(AmdGfxFwHdrV2) != 60 ||
            sizeof(AmdImuFwHdrV1) != 48 || sizeof(AmdSdmaFwHdrV2) != 64) {
            fail |= (1 << 28);
        }
    }

    if (mm_free_pages() != free0) {
        fail |= (1 << 25);
    }

    kprintf("gputest: fw+disc+vram16g+gpuvm+sdma52+pm4+gfx11 leaked=%lld -> %s (mask 0x%x)\n",
            (i64)(free0 - mm_free_pages()), fail ? "FAIL" : "PASS", fail);
    return fail == 0;
}
#else
int amdgpu_selftest(void)
{
    kprintf("gputest: disabled (built with AMDGPU_DIAG=0)\n");
    return 0;
}
#endif /* AMDGPU_DIAG */
