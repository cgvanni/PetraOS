/* nvgpu_cmd.c -- Shell diagnostics ('nvgpu') and comprehensive QEMU/bare-metal
 * self-test ('nvtest') for the NVIDIA RTX 3080 / Ampere (GA102) driver.
 */
#include "nvgpu_int.h"

/* ------------------------------------------- Shell diagnostics ('nvgpu') */

static int nv_streq(const char *a, const char *b) { return kstricmp(a, b) == 0; }

static void nv_print_info(void)
{
    NvGpuInfo gi;

    if (!nvgpu_probe(&gi) || !gi.present) {
        kprintf("nvgpu: no NVIDIA GPU detected on PCIe bus\n");
        return;
    }

    kprintf("nvgpu: %s\n", gi.name);
    kprintf("  PCIe: %02x:%02x.%u ven=0x%04x dev=0x%04x rev=0x%02x Gen%u x%u\n", gi.bus, gi.dev,
            gi.func, gi.vendor, gi.device, gi.rev, gi.pcie_gen, gi.pcie_width);
    kprintf("  Chipset: 0x%x (GA102=%d Ampere=%d supported=%d)\n", gi.chipset, gi.is_ga102,
            gi.is_ampere, gi.is_supported);
    kprintf("  BAR0: 0x%llx (%llu MB)  BAR1: 0x%llx (%llu MB, ReBAR=%d %u MB)  BAR3: 0x%llx (%llu "
            "MB)\n",
            gi.bar0_pa, gi.bar0_size >> 20, gi.bar1_pa, gi.bar1_size >> 20, gi.has_rebar,
            gi.rebar_cur_mb, gi.bar3_pa, gi.bar3_size >> 20);
    kprintf("  VRAM: %llu MB  Live: %d  Temp: %u C  PTIMER: %llu ns\n", gi.vram_size >> 20,
            nvgpu_is_live(), nvgpu_read_temp_c(), nvgpu_read_ptimer_ns());
}

static void nv_print_gsp(void)
{
    kprintf("nvgpu gsp: attempted=%d running=%d fw_loaded=%d app_ver=0x%x\n", g_nv_gsp.attempted,
            g_nv_gsp.running, g_nv_gsp.fw_loaded, g_nv_gsp.app_version);
    kprintf("  status: %s\n", g_nv_gsp.status_msg[0] ? g_nv_gsp.status_msg : "(not initialized)");
    kprintf("  SM=%u GPC=%u TPC=%u L2=%u KB warps/SM=%u bus=%u-bit\n", g_nv_gsp.sm_count,
            g_nv_gsp.gpc_count, g_nv_gsp.tpc_count, g_nv_gsp.l2_cache_size >> 10,
            g_nv_gsp.max_warps_per_sm, g_nv_gsp.fb_bus_width);
    kprintf("  WPR2: start=0x%llx end=0x%llx heap=0x%llx (%llu MB) elf=0x%llx frts=0x%llx\n",
            g_nv_gsp.wpr2_start, g_nv_gsp.wpr2_end, g_nv_gsp.wpr2_heap_off,
            g_nv_gsp.wpr2_heap_size >> 20, g_nv_gsp.wpr2_elf_off, g_nv_gsp.wpr2_frts_off);
}

static void nv_print_mem(void)
{
    if (g_nv_vram_vis) {
        kprintf("nvgpu mem: visible base=0x%llx total=%llu MB used=%llu KB\n", g_nv_vram_vis->base,
                g_nv_vram_vis->total >> 20, g_nv_vram_vis->used_bytes >> 10);
    } else {
        kprintf("nvgpu mem: visible allocator not active\n");
    }

    if (g_nv_vram_hi) {
        kprintf("nvgpu mem: high    base=0x%llx total=%llu MB used=%llu KB\n", g_nv_vram_hi->base,
                g_nv_vram_hi->total >> 20, g_nv_vram_hi->used_bytes >> 10);
    }

    int nctx = 0;
    for (int i = 0; i < NV_MAX_CTXS; i++) {
        if (g_nv_ctxs[i] && g_nv_ctxs[i]->used) {
            nctx++;
        }
    }
    kprintf("nvgpu mem: active contexts=%d\n", nctx);
}

static void nv_print_regs(void)
{
    if (!g_nv_bar0) {
        kprintf("nvgpu regs: BAR0 not mapped (run 'nvgpu init' on NVIDIA hardware)\n");
        return;
    }

    kprintf("nvgpu regs:\n");
    kprintf("  PMC_BOOT_0    (0x000000) = 0x%08x\n", nv_rd32(NV_PMC_BOOT_0));
    kprintf("  PMC_BOOT_42   (0x000A00) = 0x%08x\n", nv_rd32(NV_PMC_BOOT_42));
    kprintf("  LOCAL_MEM_RNG (0x100CE0) = 0x%08x\n", nv_rd32(NV_PFB_PRI_MMU_LOCAL_MEM_RANGE));
    kprintf("  WPR2_ADDR_LO  (0x1FA824) = 0x%08x\n", nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_LO));
    kprintf("  WPR2_ADDR_HI  (0x1FA828) = 0x%08x\n", nv_rd32(NV_PFB_PRI_MMU_WPR2_ADDR_HI));
    kprintf("  GSP_HWCFG2    (0x1100F4) = 0x%08x\n", nv_rd32(NV_PGSP_BASE + NV_FLCN_HWCFG2));
    kprintf("  GSP_RISCV_CTL (0x111388) = 0x%08x\n",
            nv_rd32(NV_PGSP_BASE + NV_FLCN_ADDR2_OFF + NV_FLCN2_RISCV_CPUCTL));
    kprintf("  GSP_MAILBOX0  (0x110040) = 0x%08x\n", nv_rd32(NV_PGSP_BASE + NV_FLCN_MAILBOX0));
    kprintf("  SEC2_MAILBOX0 (0x840040) = 0x%08x\n", nv_rd32(NV_PSEC_BASE + NV_FLCN_MAILBOX0));
    kprintf("  THERM_TEMP    (0x020400) = 0x%08x\n", nv_rd32(NV_THERM_TEMP));
    kprintf("  THERM_GP100   (0x020460) = 0x%08x (%u C)\n", nv_rd32(NV_THERM_I2CS_SENSOR_00),
            nvgpu_read_temp_c());
}

int nvgpu_cmd_reads_only(const char *arg)
{
    while (arg && (*arg == ' ' || *arg == '\t')) {
        arg++;
    }

    if (!arg || !*arg) {
        return 1;
    }

    return kstricmp(arg, "info") == 0 || kstricmp(arg, "gsp") == 0 || kstricmp(arg, "mem") == 0 ||
           kstricmp(arg, "disp") == 0 || kstricmp(arg, "regs") == 0;
}

static void nv_run_hwtest(void);

void nvgpu_cmd(const char *arg)
{
    while (*arg == ' ' || *arg == '\t') {
        arg++;
    }

    if (!*arg || nv_streq(arg, "info")) {
        nv_print_info();
    } else if (nv_streq(arg, "gsp")) {
        nv_print_gsp();
    } else if (nv_streq(arg, "mem")) {
        nv_print_mem();
    } else if (nv_streq(arg, "disp")) {
        char buf[160];
        nvgpu_disp_status(buf, sizeof buf);
        kprintf("%s\n", buf);
    } else if (nv_streq(arg, "regs")) {
        nv_print_regs();
    } else if (nv_streq(arg, "init")) {
        kmutex_lock(&g_nv_mtx);
        int ok = nvgpu_init();
        kmutex_unlock(&g_nv_mtx);
        kprintf("nvgpu init: %s\n", ok ? "OK (GSP-RM live)" : "failed/no hardware");
        nv_print_gsp();
    } else if (nv_streq(arg, "hwtest")) {
        nv_run_hwtest();
    } else {
        kprintf("usage: nvgpu [info|gsp|mem|disp|regs|init|hwtest]\n");
    }
}

/* ------------------------------------------- Self-test ('nvtest') */

static int s_nvtest_fail;
static int s_nvtest_pass;

static void nv_check(int cond, const char *what)
{
    if (cond) {
        s_nvtest_pass++;
    } else {
        s_nvtest_fail++;
        kprintf("nvtest: FAIL: %s\n", what);
    }
}

static void nvtest_fw_parsers(void)
{
    /* 1. Valid nvfw_bin_hdr with 256-byte padded bin_size > actual size (matches GA102 booter_load)
     */
    u8 blob[128];
    memset(blob, 0, sizeof blob);
    NvFwBinHdr *h = (NvFwBinHdr *)blob;
    h->bin_magic = NVFW_BIN_MAGIC;
    h->bin_ver = 1u;
    h->bin_size = 256u; /* intentionally padded beyond 128 B */
    h->header_offset = 24u;
    h->data_offset = 64u;
    h->data_size = 64u;

    NvFwBinHdr out;
    nv_check(nv_fw_parse_bin(blob, sizeof blob, &out), "nvfw_bin_hdr valid padded");
    nv_check(out.data_offset == 64u && out.data_size == 64u, "nvfw_bin_hdr fields");

    /* Bad magic and out-of-bounds data_size must fail cleanly */
    h->bin_magic = 0xDEADBEEFu;
    nv_check(!nv_fw_parse_bin(blob, sizeof blob, &out), "nvfw_bin_hdr rejects bad magic");
    h->bin_magic = NVFW_BIN_MAGIC;
    h->data_size = 128u;
    nv_check(!nv_fw_parse_bin(blob, sizeof blob, &out), "nvfw_bin_hdr rejects overflow");

    /* 2. Synthetic minimal ELF64 with .shstrtab and .fwimage section */
    u8 elf[512];
    memset(elf, 0, sizeof elf);
    elf[0] = ELFMAG0;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[EI_CLASS] = ELFCLASS64;
    elf[EI_DATA] = ELFDATA2LSB;
    elf[EI_VERSION] = EV_CURRENT;
    *(u64 *)(elf + 40) = 128ull; /* e_shoff */
    *(u16 *)(elf + 58) = 64u;    /* e_shentsize */
    *(u16 *)(elf + 60) = 3u;     /* e_shnum: null, .shstrtab, .fwimage */
    *(u16 *)(elf + 62) = 1u;     /* e_shstrndx */

    /* Section 1: .shstrtab at offset 320, size 32 */
    u8 *sh1 = elf + 128 + 64;
    *(u32 *)(sh1 + 0) = 1u;
    *(u64 *)(sh1 + 24) = 320ull;
    *(u64 *)(sh1 + 32) = 32ull;
    memcpy(elf + 320, "\0.shstrtab\0.fwimage\0", 20);

    /* Section 2: .fwimage at offset 384, size 48 */
    u8 *sh2 = elf + 128 + 128;
    *(u32 *)(sh2 + 0) = 11u; /* offset of ".fwimage" in .shstrtab */
    *(u64 *)(sh2 + 24) = 384ull;
    *(u64 *)(sh2 + 32) = 48ull;
    elf[384] = 0xA5u;

    const u8 *sec_ptr = NULL;
    u64 sec_sz = 0;
    nv_check(nv_fw_find_elf64_section(elf, sizeof elf, ".fwimage", &sec_ptr, &sec_sz),
             "elf64 finds .fwimage");
    nv_check(sec_ptr == elf + 384 && sec_sz == 48ull && sec_ptr[0] == 0xA5u,
             "elf64 .fwimage ptr & size");
    nv_check(!nv_fw_find_elf64_section(elf, sizeof elf, ".missing", &sec_ptr, &sec_sz),
             "elf64 rejects missing section");
}

static void nvtest_gsp_math_and_radix3(void)
{
    /* 1. WPR2 FB layout for 10 GB RTX 3080 */
    NvGspState tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.fw_elf.size = 38043648ull;
    tmp.fw_bl.size = 20588ull;
    u64 fb_10g = 10ull << 30;
    nvgpu_gsp_calc_fb_layout(&tmp, fb_10g, fb_10g - (64ull << 10));

    nv_check(tmp.wpr2_end <= tmp.vga_ws_off, "wpr2 below vga workspace");
    nv_check(tmp.wpr2_frts_size == (1ull << 20), "frts is 1 MB");
    nv_check((tmp.wpr2_frts_off & (WPR_ALIGNMENT - 1ull)) == 0, "frts 128 KB aligned");
    nv_check(tmp.wpr2_start < tmp.wpr2_heap_off && tmp.wpr2_heap_off < tmp.wpr2_elf_off,
             "wpr2 monotonic heap < elf");
    nv_check(tmp.wpr2_elf_off < tmp.wpr2_boot_off && tmp.wpr2_boot_off < tmp.wpr2_frts_off,
             "wpr2 monotonic elf < boot < frts");
    nv_check(tmp.wpr2_heap_size >= NV_GSP_GA102_HEAP_MIN, "wpr2 heap >= 84 MB");
    nv_check(tmp.non_wpr_heap_off < tmp.wpr2_start, "non-wpr heap below wpr2");

    /* 2. Radix-3 page table builder + leak-free cleanup */
    NvDmaBuf src, l0, l1, l2;
    memset(&src, 0, sizeof src);
    memset(&l0, 0, sizeof l0);
    memset(&l1, 0, sizeof l1);
    memset(&l2, 0, sizeof l2);
    nv_check(nv_dma_alloc(&src, 16ull * PAGE_SIZE), "radix3 src dma_alloc");

    if (src.cpu) {
        nv_check(nvgpu_gsp_build_radix3(&src, &l0, &l1, &l2), "radix3 build");

        if (l0.cpu && l1.cpu && l2.cpu) {
            u64 *p0 = (u64 *)l0.cpu;
            u64 *p1 = (u64 *)l1.cpu;
            u64 *p2 = (u64 *)l2.cpu;
            nv_check(p0[0] == l1.pa, "radix3 lvl0[0] -> lvl1.pa");
            nv_check(p1[0] == l2.pa, "radix3 lvl1[0] -> lvl2.pa");
            nv_check(p2[0] == src.pa && p2[15] == src.pa + 15ull * PAGE_SIZE,
                     "radix3 lvl2 leaf PAs");
        }

        nv_dma_free(&l2);
        nv_dma_free(&l1);
        nv_dma_free(&l0);
        nv_dma_free(&src);
    }

    /* 3. GSP msgq 64-bit XOR checksum */
    u8 msg[64];
    for (int i = 0; i < 64; i++) {
        msg[i] = (u8)(i * 7 + 3);
    }
    u32 c0 = nvgpu_gsp_msg_checksum(msg, sizeof msg);
    u32 c1 = nvgpu_gsp_msg_checksum(msg, sizeof msg);
    msg[33] ^= 1u;
    u32 c2 = nvgpu_gsp_msg_checksum(msg, sizeof msg);
    nv_check(c0 == c1 && c0 != c2, "gsp msg checksum deterministic & sensitive");
}

static void nvtest_gmmu_and_pushbuilder(void)
{
    NvGmmuVm vm;
    memset(&vm, 0, sizeof vm);
    nv_check(nvgpu_vm_init(&vm, 0x1001u), "gmmu init");

    if (vm.active) {
        u64 va0 = 0x0000100020200000ull;
        u64 va1 = 0x0001000000001000ull; /* exercises upper PD3 slot (bit 48) */
        nv_check(nvgpu_vm_map_vram(&vm, va0, 0x00400000ull, 4, NV_MMU_PTE_KIND_GENERIC_MEMORY,
                                   PETRANV_VM_WRITE),
                 "gmmu map vram RW kind=0x06");
        u64 pte = 0;
        nv_check(nvgpu_vm_lookup(&vm, va0 + 2 * PAGE_SIZE, &pte), "gmmu lookup vram");
        nv_check((pte & NV_PTE_VALID) != 0 && (pte & NV_PTE_RO) == 0 &&
                     (((pte >> 8) << 12) & 0xFFFFFFFFFFFFull) == 0x00402000ull &&
                     (u8)(pte >> NV_PTE_KIND_SHIFT) == NV_MMU_PTE_KIND_GENERIC_MEMORY,
                 "gmmu vram PTE fields exact");

        /* Sparse/PRT PTE: VALID=0, VOL=1 */
        nv_check(nvgpu_vm_map_vram(&vm, va1, 0, 2, 0, PETRANV_VM_SPARSE),
                 "gmmu map sparse high VA");
        nv_check(nvgpu_vm_lookup(&vm, va1, &pte), "gmmu lookup sparse");
        nv_check((pte & NV_PTE_VALID) == 0 && (pte & NV_PTE_VOLATILE) != 0, "gmmu sparse PTE bits");

        /* Sysmem coherent RO mapping */
        u64 pa = 0x0000000012345000ull;
        u64 va2 = 0x0000000200000000ull;
        nv_check(
            nvgpu_vm_map_sysmem(&vm, va2, &pa, 1, 0, PETRANV_VM_COHERENT | PETRANV_VM_NO_ATOMICS),
            "gmmu map sysmem coherent RO");
        nv_check(nvgpu_vm_lookup(&vm, va2, &pte), "gmmu lookup sysmem");
        nv_check((pte & NV_PTE_VALID) && (pte & NV_PTE_RO) && (pte & NV_PTE_ATOMIC_DISABLE) &&
                     ((pte & 6ull) == NV_PTE_APER_SYS_COH),
                 "gmmu sysmem PTE bits");

        /* Unmap and verify cleared */
        nv_check(nvgpu_vm_unmap(&vm, va0, 4), "gmmu unmap vram");
        nv_check(!nvgpu_vm_lookup(&vm, va0, &pte), "gmmu unmapped slot clear");

        /* Reject out-of-range VA >= 1<<49 */
        nv_check(!nvgpu_vm_map_vram(&vm, NV_GMMU_VA_LIMIT, 0, 1, 0, 0),
                 "gmmu rejects VA >= 49-bit limit");

        nvgpu_vm_destroy(&vm);
    }

    /* Pushbuffer builders */
    u32 sem[6];
    nvgpu_build_sem_release_push(sem, 0x0000123456789000ull, 0x42ull);
    nv_check(sem[0] == NV_MTHD_INCR(0u, NVC56F_SEM_ADDR_LO, 5u) && sem[1] == 0x56789000u &&
                 sem[2] == 0x00001234u && sem[3] == 0x42u && sem[5] == NVC56F_SEM_EXEC_RELEASE_WFI,
             "semaphore release push encoding");

    u32 dma[16];
    u32 ndw = nvgpu_build_dma_copy_push(dma, 0x100000000ull, 0x200000000ull, 4096u);
    nv_check(ndw == 11u && dma[0] == NV_MTHD_INCR(NVC7B5_SUBCH, NVC7B5_OFFSET_IN_UPPER, 8u) &&
                 dma[7] == 4096u && dma[10] == NVC7B5_LAUNCH_DMA_LINEAR,
             "AMPERE_DMA_COPY_B push encoding");

    u32 fill[16];
    u32 fnw = nvgpu_build_dma_fill_push(fill, 0x1004000000ull, 16384u, 0u);
    nv_check(fnw == 15u && fill[1] == NV_CLS_DMA_COPY_B && fill[3] == 0u &&
                 fill[5] == NVC7B5_REMAP_CONST_A_4B && fill[11] == 1024u && fill[12] == 4u &&
                 fill[14] == (NVC7B5_LAUNCH_DMA_FILL_CONST | NVC7B5_LAUNCH_DMA_MULTI_LINE),
             "AMPERE_DMA_COPY_B constant-0 fill push encoding");
    nv_check(nvgpu_vram_zero_ce(0x10000000ull, 65536u), "sim VRAM CE scrub no-op");
}

static void nvtest_simulated_channel_lifecycle(void)
{
    /* Exercise full NvCtx + GMMU + NvChannel create/submit/wait/destroy in-kernel */
    NvCtx *c = (NvCtx *)pages_alloc((sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE, 1);
    nv_check(c != NULL, "sim ctx alloc");

    if (!c) {
        return;
    }

    nv_check(nvgpu_vm_init(&c->vm, 0), "sim ctx vm init");
    NvChannel *ch = &c->chans[0];
    nv_check(nvgpu_chan_create(c, ch, 0, PETRANV_ENGINE_3D | PETRANV_ENGINE_COPY),
             "sim chan create");

    /* Map a 4 KB pushbuffer page and submit a valid push */
    NvDmaBuf pb;
    memset(&pb, 0, sizeof pb);
    nv_check(nv_dma_alloc(&pb, PAGE_SIZE), "sim pushbuf alloc");

    if (pb.cpu) {
        u64 pb_gva = 0x0000001000000000ull;
        u32 ndw = nvgpu_build_dma_copy_push((u32 *)pb.cpu, 0x10000ull, 0x20000ull, 256u);
        nv_check(nvgpu_vm_map_sysmem(&c->vm, pb_gva, &pb.pa, 1, 0, PETRANV_VM_COHERENT),
                 "sim pushbuf vm map");

        PetraNvPushAbi p;
        p.gpu_va = pb_gva;
        p.dw_count = ndw;
        p.flags = PETRANV_PUSH_NO_PREFETCH;
        u64 fence = 0;
        nv_check(nvgpu_chan_submit(c, ch, &p, 1, &fence) && fence == 1ull,
                 "sim chan submit returns fence=1");
        nv_check(nvgpu_chan_wait(ch, fence, 100u), "sim chan wait succeeds");

        /* Unmapped pushbuffer must be rejected */
        p.gpu_va = 0x0000002000000000ull;
        nv_check(!nvgpu_chan_submit(c, ch, &p, 1, &fence), "sim chan rejects unmapped pushbuf");

        nvgpu_vm_unmap(&c->vm, pb_gva, 1);
        nv_dma_free(&pb);
    }

    nvgpu_chan_destroy(c, ch);
    nvgpu_vm_destroy(&c->vm);
    pages_free(c, (sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE);
}

static void nv_run_hwtest(void)
{
    if (!nvgpu_is_live() || !g_nv_vram_vis || !g_nv_bar1) {
        kprintf("nvgpu hwtest: GPU not live (live=%d vis=%p bar1=%p)\n", nvgpu_is_live(),
                g_nv_vram_vis, (void *)g_nv_bar1);
        return;
    }

    u64 free0 = mm_free_pages();
    kprintf("nvgpu hwtest: starting live GA102 GPFIFO + GMMU + DMA_COPY_B test...\n");

    kmutex_lock(&g_nv_mtx);
    u64 cpages = (sizeof(NvCtx) + PAGE_SIZE - 1ull) / PAGE_SIZE;

    NvCtx *c = (NvCtx *)pages_alloc(cpages, 1);
    if (!c) {
        kmutex_unlock(&g_nv_mtx);
        kprintf("nvgpu hwtest: FAIL OOM NvCtx\n");
        return;
    }

    memset(c, 0, cpages * PAGE_SIZE);
    c->live = 1;

    u64 src_off = ~0ull, dst_off = ~0ull;
    NvDmaBuf pb;
    memset(&pb, 0, sizeof pb);
    int ctx_ok = 0, ch_ok = 0, sub_ok = 0, wait_ok = 0;
    int ch2_ok = 0, sub2_ok = 0, wait2_ok = 0;
    int ch3_ok = 0, sub3_ok = 0, wait3_ok = 0;

    ctx_ok = nvgpu_rm_ctx_alloc(c);
    kprintf("  [1] RM ctx+VASpace+GMMU: ok=%d cli=0x%x va=0x%x pd3=0x%llx (vram=%d)\n", ctx_ok,
            c->rm_client, c->vm.rm_vaspace_handle, c->vm.pd3.pa, c->vm.pd3_in_vram);

    if (!ctx_ok) {
        goto cleanup;
    }

    src_off = nv_vram_alloc_blk(g_nv_vram_vis, PAGE_SIZE, PAGE_SIZE);
    dst_off = nv_vram_alloc_blk(g_nv_vram_vis, PAGE_SIZE, PAGE_SIZE);

    int pb_ok = nv_dma_alloc(&pb, PAGE_SIZE);
    if (src_off == ~0ull || dst_off == ~0ull || !pb_ok) {
        kprintf("  [3] alloc FAIL (src=0x%llx dst=0x%llx pb=%d)\n", src_off, dst_off, pb_ok);
        goto cleanup;
    }

    u32 *src_v = (u32 *)(g_nv_bar1 + src_off);
    u32 *dst_v = (u32 *)(g_nv_bar1 + dst_off);
    for (u32 i = 0; i < 1024; i++) {
        src_v[i] = 0xCAFE0000u | i;
        dst_v[i] = 0xDEAD0000u | i;
    }
    nv_fb_flush();

    u64 src_gva = 0x0000001000000000ull;
    u64 dst_gva = 0x0000001000010000ull;
    u64 pb_gva = 0x0000001000020000ull;
    int m1 = nvgpu_vm_map_vram(&c->vm, src_gva, src_off, 1, 0, PETRANV_VM_WRITE);
    int m2 = nvgpu_vm_map_vram(&c->vm, dst_gva, dst_off, 1, 0, PETRANV_VM_WRITE);
    int m3 = nvgpu_vm_map_sysmem(&c->vm, pb_gva, &pb.pa, 1, 0,
                                 PETRANV_VM_COHERENT | PETRANV_VM_VOLATILE);
    kprintf("  [3] VRAM+GMMU map: src=0x%llx dst=0x%llx pb_pa=0x%llx map=%d/%d/%d\n", src_off,
            dst_off, pb.pa, m1, m2, m3);

    if (!m1 || !m2 || !m3) {
        goto cleanup;
    }

    u32 engines = PETRANV_ENGINE_3D | PETRANV_ENGINE_COMPUTE | PETRANV_ENGINE_I2M |
                  PETRANV_ENGINE_2D | PETRANV_ENGINE_COPY;
    NvChannel *ch = &c->chans[0];
    ch_ok = nvgpu_chan_create(c, ch, 0, engines);
    kprintf("  [4] Channel create (3D+COMP+I2M+2D+COPY): ok=%d h=0x%x token=0x%x inst=0x%llx\n",
            ch_ok, ch->rm_chan_handle, ch->doorbell_token, ch->inst_pa);

    if (!ch_ok) {
        goto cleanup;
    }

    /* Bind subchannel 4 to AMPERE_DMA_COPY_B and copy 4096 bytes from src_gva to dst_gva. */
    u32 *dw = (u32 *)pb.cpu;
    dw[0] = NV_MTHD_INCR(NVC7B5_SUBCH, NVC56F_SET_OBJECT, 1u);
    dw[1] = NV_CLS_DMA_COPY_B;
    u32 ndw = 2u + nvgpu_build_dma_copy_push(dw + 2, src_gva, dst_gva, PAGE_SIZE);

    PetraNvPushAbi push;
    push.gpu_va = pb_gva;
    push.dw_count = ndw;
    push.flags = PETRANV_PUSH_NO_PREFETCH;

    u64 fence = 0;
    sub_ok = nvgpu_chan_submit(c, ch, &push, 1, &fence);
    kprintf("  [5] Submit DMA_COPY_B (%u dw): ok=%d fence=%llu\n", ndw, sub_ok, fence);

    if (sub_ok) {
        kmutex_unlock(&g_nv_mtx);
        wait_ok = nvgpu_chan_wait(ch, fence, 3000u);
        kmutex_lock(&g_nv_mtx);
        u32 gp_get = ch->userd_cpu[NV_USERD_GPGET_DW];
        u32 gp_put = ch->userd_cpu[NV_USERD_GPPUT_DW];
        u64 fval = *(volatile u64 *)((u8 *)ch->fence_cpu + PETRANV_FENCE_VALUE_OFF);
        nv_fb_flush();
        u32 d0 = dst_v[0], d511 = dst_v[511], d1023 = dst_v[1023];
        int match = (d0 == 0xCAFE0000u && d511 == 0xCAFE01FFu && d1023 == 0xCAFE03FFu);
        kprintf("  [6] Wait: ok=%d fence_val=%llu GPGet=%u GPPut=%u\n", wait_ok, fval, gp_get,
                gp_put);
        kprintf("  [7] Verify VRAM copy: dst[0]=0x%08x dst[511]=0x%08x dst[1023]=0x%08x -> %s\n",
                d0, d511, d1023, match ? "PASS" : "MISMATCH");
    }

    /* Also test a second channel (async COPY engine, non-zero chid) to verify multi-channel
       USERD and async CE doorbell token handling on live GA102 hardware. */
    if (wait_ok) {
        for (u32 i = 0; i < 1024; i++) {
            src_v[i] = 0xBEEF0000u | i;
            dst_v[i] = 0xDEAD0000u | i;
        }
        nv_fb_flush();
        NvChannel *ch2 = &c->chans[1];
        ch2_ok = nvgpu_chan_create(c, ch2, 1, PETRANV_ENGINE_COPY);
        kprintf("  [8] Async CE chan create: ok=%d h=0x%x chid=%u runl=%u token=0x%x\n", ch2_ok,
                ch2->rm_chan_handle, ch2->chid, ch2->runlist_id, ch2->doorbell_token);

        if (ch2_ok) {
            u64 fence2 = 0;
            sub2_ok = nvgpu_chan_submit(c, ch2, &push, 1, &fence2);
            kprintf("  [9] Async CE submit: ok=%d fence=%llu\n", sub2_ok, fence2);

            if (sub2_ok) {
                kmutex_unlock(&g_nv_mtx);
                wait2_ok = nvgpu_chan_wait(ch2, fence2, 3000u);
                kmutex_lock(&g_nv_mtx);
                u32 gp_get2 = ch2->userd_cpu[NV_USERD_GPGET_DW];
                u32 gp_put2 = ch2->userd_cpu[NV_USERD_GPPUT_DW];
                u64 fval2 = *(volatile u64 *)((u8 *)ch2->fence_cpu + PETRANV_FENCE_VALUE_OFF);
                nv_fb_flush();
                u32 d0 = dst_v[0], d511 = dst_v[511], d1023 = dst_v[1023];
                int m2_ok = (d0 == 0xBEEF0000u && d511 == 0xBEEF01FFu && d1023 == 0xBEEF03FFu);
                kprintf("  [10] Async CE wait: ok=%d fence_val=%llu GPGet=%u GPPut=%u -> %s\n",
                        wait2_ok, fval2, gp_get2, gp_put2, m2_ok ? "PASS" : "MISMATCH");
            }

            if (!sub2_ok || wait2_ok) {
                nvgpu_chan_destroy(c, ch2);
            } else {
                kprintf("  [!] skipping ch2 free because async CE did not finish fence\n");
            }
        }
    }

    /* Also verify a 2nd GR0 channel (non-zero chid=1 on GR0) works cleanly. */
    if (wait_ok) {
        for (u32 i = 0; i < 1024; i++) {
            src_v[i] = 0x12340000u | i;
            dst_v[i] = 0xDEAD0000u | i;
        }
        nv_fb_flush();
        NvChannel *ch3 = &c->chans[2];
        ch3_ok = nvgpu_chan_create(c, ch3, 2, engines);
        kprintf("  [11] 2nd GR0 chan create: ok=%d h=0x%x chid=%u token=0x%x\n", ch3_ok,
                ch3->rm_chan_handle, ch3->chid, ch3->doorbell_token);

        if (ch3_ok) {
            u64 fence3 = 0;

            sub3_ok = nvgpu_chan_submit(c, ch3, &push, 1, &fence3);
            if (sub3_ok) {
                kmutex_unlock(&g_nv_mtx);
                wait3_ok = nvgpu_chan_wait(ch3, fence3, 3000u);
                kmutex_lock(&g_nv_mtx);
                nv_fb_flush();
                int m3_ok = (dst_v[0] == 0x12340000u && dst_v[1023] == 0x123403FFu);
                kprintf("  [12] 2nd GR0 wait: ok=%d GPGet=%u GPPut=%u -> %s\n", wait3_ok,
                        ch3->userd_cpu[NV_USERD_GPGET_DW], ch3->userd_cpu[NV_USERD_GPPUT_DW],
                        m3_ok ? "PASS" : "MISMATCH");
            }

            if (!sub3_ok || wait3_ok) {
                nvgpu_chan_destroy(c, ch3);
            }
        }
    }

cleanup:
    if (ch_ok) {
        if (!sub_ok || wait_ok) {
            nvgpu_chan_destroy(c, &c->chans[0]);
        } else {
            kprintf("  [!] skipping chan/vm free because GPU did not finish fence\n");
        }
    }

    int all_done = (!sub_ok || wait_ok) && (!ch2_ok || !sub2_ok || wait2_ok) &&
                   (!ch3_ok || !sub3_ok || wait3_ok);
    if (ctx_ok && all_done) {
        nvgpu_vm_unmap(&c->vm, 0x0000001000000000ull, 1);
        nvgpu_vm_unmap(&c->vm, 0x0000001000010000ull, 1);
        nvgpu_vm_unmap(&c->vm, 0x0000001000020000ull, 1);

        if (!nvgpu_vm_flush_tlb(&c->vm)) {
            all_done = 0;
        }

        if (all_done) {
            nvgpu_rm_ctx_free(c);
            nvgpu_vm_destroy(&c->vm);
        }
    }

    if (pb.cpu && all_done) {
        nv_dma_free(&pb);
    }

    if (src_off != ~0ull && all_done) {
        nv_vram_free_blk(g_nv_vram_vis, src_off);
    }

    if (dst_off != ~0ull && all_done) {
        nv_vram_free_blk(g_nv_vram_vis, dst_off);
    }

    if (all_done) {
        pages_free(c, cpages);
    }

    kmutex_unlock(&g_nv_mtx);

    kprintf("nvgpu hwtest: done (pages before=%llu after=%llu)\n", free0, mm_free_pages());
}

int nvgpu_selftest(void)
{
    s_nvtest_pass = 0;
    s_nvtest_fail = 0;

    u64 free_before = mm_free_pages();
    kprintf("nvtest: starting GA102 / RTX 3080 driver self-test (free=%llu pages)...\n",
            free_before);

    nvtest_fw_parsers();
    nvtest_gsp_math_and_radix3();
    nvtest_gmmu_and_pushbuilder();
    nvtest_simulated_channel_lifecycle();

    u64 free_after = mm_free_pages();
    nv_check(free_before == free_after, "zero page leaks across nvtest");

    kprintf("nvtest: %d passed, %d failed (free before=%llu after=%llu)\n", s_nvtest_pass,
            s_nvtest_fail, free_before, free_after);
    return (s_nvtest_fail == 0) ? 1 : 0;
}
