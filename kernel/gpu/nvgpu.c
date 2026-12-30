/* nvgpu.c -- NVIDIA GeForce RTX 3080 / Ampere (GA102) PCIe discovery,
 * BAR0/BAR1/BAR3 mapping, VBIOS extraction, VRAM allocator, and firmware parsers.
 */
#include "nvgpu_int.h"

NvGpuInfo g_nv_info;
int g_nv_probed;
int g_nv_found;
int g_nv_quiesced;
volatile u32 *g_nv_bar0;
volatile u8 *g_nv_bar1;
u64 g_nv_bar1_map_size;
volatile u8 *g_nv_bar3;
NvVramAlloc *g_nv_vram_vis;
NvVramAlloc *g_nv_vram_hi;
KMutex g_nv_mtx;

static PciDev s_nv_pci;
static u32 s_nv_bar0_dwords;

/* ------------------------------------------- Device identification */

static const char *nv_device_name(u16 dev)
{
    switch (dev) {
    case PCI_DEV_NV_RTX3090_TI: return "GeForce RTX 3090 Ti (Ampere GA102)";
    case PCI_DEV_NV_RTX3090: return "GeForce RTX 3090 (Ampere GA102)";
    case PCI_DEV_NV_RTX3080_10G: return "GeForce RTX 3080 10GB (Ampere GA102)";
    case PCI_DEV_NV_RTX3080_TI: return "GeForce RTX 3080 Ti (Ampere GA102)";
    case PCI_DEV_NV_RTX3080_12G: return "GeForce RTX 3080 12GB (Ampere GA102)";
    case PCI_DEV_NV_RTX3080_LHR: return "GeForce RTX 3080 LHR (Ampere GA102)";
    case PCI_DEV_NV_RTX_A6000: return "RTX A6000 (Ampere GA102)";
    case PCI_DEV_NV_RTX_A5000: return "RTX A5000 (Ampere GA102)";
    case PCI_DEV_NV_RTX_A4500: return "RTX A4500 (Ampere GA102)";
    case PCI_DEV_NV_RTX3070_TI: return "GeForce RTX 3070 Ti (Ampere GA104)";
    case PCI_DEV_NV_RTX3070: return "GeForce RTX 3070 (Ampere GA104)";
    case PCI_DEV_NV_RTX3060_TI: return "GeForce RTX 3060 Ti (Ampere GA104)";
    case PCI_DEV_NV_RTX3070_LHR: return "GeForce RTX 3070 LHR (Ampere GA104)";
    case PCI_DEV_NV_RTX3060_TIL: return "GeForce RTX 3060 Ti LHR (Ampere GA104)";
    case PCI_DEV_NV_RTX_A4000: return "RTX A4000 (Ampere GA104)";
    case PCI_DEV_NV_RTX3060: return "GeForce RTX 3060 (Ampere GA106)";
    case PCI_DEV_NV_RTX3060_LHR: return "GeForce RTX 3060 LHR (Ampere GA106)";
    default: return "NVIDIA GeForce GPU";
    }
}

static int nv_is_ga102_id(u16 dev) { return (dev >= 0x2200u && dev <= 0x223Fu); }

static int nv_is_ampere_id(u16 dev) { return (dev >= 0x2200u && dev <= 0x25FFu); }

/* ------------------------------------------- BAR0 MMIO helpers */

u32 nv_rd32(u32 reg)
{
    if (!g_nv_bar0 || (reg & 3u) || (reg >> 2) >= s_nv_bar0_dwords) {
        return 0xFFFFFFFFu;
    }

    return g_nv_bar0[reg >> 2];
}

void nv_wr32(u32 reg, u32 val)
{
    if (!g_nv_bar0 || (reg & 3u) || (reg >> 2) >= s_nv_bar0_dwords) {
        return;
    }

    g_nv_bar0[reg >> 2] = val;
}

void nv_mask32(u32 reg, u32 mask, u32 val)
{
    u32 cur = nv_rd32(reg);
    nv_wr32(reg, (cur & ~mask) | (val & mask));
}

void nv_fb_flush(void)
{
    if (!g_nv_bar0) {
        return;
    }

    _mm_sfence();
    (void)nv_rd32(NV_PMC_BOOT_0);
    nv_wr32(NV_UFLUSH_FB_FLUSH, 0x00000001u);
    u64 deadline = time_us() + 10000ull; /* 10 ms cap so an MMU fault never stalls boot */
    while (nv_rd32(NV_UFLUSH_FB_FLUSH) & 0x00000003u) {
        if (time_us() >= deadline) {
            break;
        }

        _mm_pause();
    }
}

u32 nvgpu_read_temp_c(void)
{
    if (!g_nv_bar0) {
        return 0;
    }

    /* GP100+/Ampere GA102 (therm/gp100.c): 0x020460 bit 29 = valid, bits [16:8] = int C. */
    u32 ts = nv_rd32(NV_THERM_I2CS_SENSOR_00);
    if (ts != 0xFFFFFFFFu && (ts & 0x20000000u)) {
        u32 t = (ts & 0x0001FFF8u) >> 8;
        if (t > 0 && t < 150u) {
            return t;
        }
    }

    u32 raw = nv_rd32(NV_THERM_TEMP);
    if (raw != 0xFFFFFFFFu && raw > 0 && raw < 150u) {
        return raw;
    }

    return 0u;
}

u64 nvgpu_read_ptimer_ns(void)
{
    if (!g_nv_bar0) {
        return time_us() * 1000ull;
    }

    u32 hi0, lo, hi1;
    for (int i = 0; i < 8; i++) {
        hi0 = nv_rd32(NV_PTIMER_TIME_1);
        lo = nv_rd32(NV_PTIMER_TIME_0);

        hi1 = nv_rd32(NV_PTIMER_TIME_1);
        if (hi0 == hi1) {
            return ((u64)hi0 << 32) | (u64)lo;
        }
    }
    return ((u64)hi1 << 32) | (u64)lo;
}

/* ------------------------------------------- PCIe discovery */

/* Decode NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE (0x100CE0) per Linux ga102/fb.c:
 *   size = (mag << (scale + 20)); if bit 30 (ECC_MODE) set, multiply by 15/16. */
static u64 nv_read_vram_size(void)
{
    u32 reg = nv_rd32(NV_PFB_PRI_MMU_LOCAL_MEM_RANGE);
    if (reg == 0 || reg == 0xFFFFFFFFu) {
        return 0;
    }

    u32 scale = reg & NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE_LOWER_SCALE_MASK;

    u32 mag = (reg >> NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE_LOWER_MAG_SHIFT) &
              NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE_LOWER_MAG_MASK;
    if (scale > 16u || mag == 0) {
        return 0;
    }

    u64 size = (u64)mag << (scale + 20u);

    if (reg & NV_PFB_PRI_MMU_LOCAL_MEMORY_RANGE_ECC_MODE) {
        size = (size / 16ull) * 15ull;
    }

    return size;
}

int nvgpu_probe(NvGpuInfo *out)
{
    if (!g_nv_probed) {
        g_nv_probed = 1;
        memset(&g_nv_info, 0, sizeof g_nv_info);
        PciDev d;
        for (int idx = 0; pci_find_vendor(PCI_VENDOR_NVIDIA, idx, &d); idx++) {
            if (d.class_code != PCI_BASE_CLASS_DISPLAY) {
                continue;
            }

            s_nv_pci = d;
            g_nv_info.present = 1;
            g_nv_info.vendor = d.vendor;
            g_nv_info.device = d.device;
            g_nv_info.rev = pci_read8(&d, PCI_REVISION_ID);
            g_nv_info.bus = d.bus;
            g_nv_info.dev = d.dev;
            g_nv_info.func = d.fn;
            g_nv_info.is_ga102 = nv_is_ga102_id(d.device);
            g_nv_info.is_ampere = nv_is_ampere_id(d.device);
            g_nv_info.is_supported = g_nv_info.is_ga102;
            g_nv_info.bar0_pa = pci_bar(&d, 0, &g_nv_info.bar0_size);
            g_nv_info.bar1_pa = pci_bar(&d, 1, &g_nv_info.bar1_size);
            g_nv_info.bar3_pa = pci_bar(&d, 3, &g_nv_info.bar3_size);
            pci_link_info(&d, &g_nv_info.pcie_gen, &g_nv_info.pcie_width);
            u32 rebar_mask = 0;
            g_nv_info.has_rebar = pci_rebar_info(&d, 1, &rebar_mask, &g_nv_info.rebar_cur_mb);
            kstrlcpy(g_nv_info.name, nv_device_name(d.device), sizeof g_nv_info.name);
            g_nv_found = 1;
            break;
        }
    }

    if (out) {
        *out = g_nv_info;
    }

    return g_nv_found;
}

int nvgpu_is_supported(void)
{
    NvGpuInfo ni;
    return (nvgpu_probe(&ni) && ni.is_supported) ? 1 : 0;
}

int nvgpu_is_live(void) { return g_nv_found && g_nv_gsp.running; }

/* ------------------------------------------- DMA & VRAM allocators */

int nv_dma_alloc(NvDmaBuf *b, u64 size)
{
    if (!b || !size) {
        return 0;
    }

    memset(b, 0, sizeof *b);
    u64 np = (size + PAGE_SIZE - 1ull) / PAGE_SIZE;
    u64 pa = 0;

    void *va = dma_alloc(np, 1, DMA_HIGH | DMA_ZERO, &pa);
    if (!va) {
        return 0;
    }

    b->cpu = va;
    b->pa = pa;
    b->npages = np;
    b->size = size;
    return 1;
}

void nv_dma_free(NvDmaBuf *b)
{
    if (!b || !b->cpu || !b->npages) {
        return;
    }

    dma_free(b->cpu, b->npages);
    memset(b, 0, sizeof *b);
}

int nv_vram_alloc_init(NvVramAlloc *a, u64 base, u64 limit)
{
    if (!a || limit <= base) {
        return 0;
    }

    memset(a, 0, sizeof *a);
    a->base = base;
    a->limit = limit;
    a->total = limit - base;
    return 1;
}

u64 nv_vram_alloc_blk(NvVramAlloc *a, u64 size, u64 align)
{
    if (!a || !size) {
        return ~0ull;
    }

    if (align < PAGE_SIZE) {
        align = PAGE_SIZE;
    }

    if ((align & (align - 1ull)) != 0) {
        return ~0ull;
    }

    if (size > a->total) {
        return ~0ull;
    }

    size = (size + PAGE_SIZE - 1ull) & ~(PAGE_SIZE - 1ull);
    if (!size || size > a->total) {
        return ~0ull;
    }

    if (a->count >= NV_VRAM_MAX_EXTENTS) {
        return ~0ull;
    }

    /* Single-pass first-fit over sorted active extents: O(N) instead of O(N^2). */
    u64 cand = (a->base + align - 1ull) & ~(align - 1ull);
    u32 ins = a->count;
    for (u32 i = 0; i < a->count; i++) {
        u64 e0 = a->exts[i].off;
        if (cand <= e0 && size <= e0 - cand) {
            ins = i;
            break;
        }

        u64 e1 = e0 + a->exts[i].size;
        if (e1 > cand) {
            cand = (e1 + align - 1ull) & ~(align - 1ull);
        }
    }

    if (cand < a->base || cand > a->limit || size > a->limit - cand) {
        return ~0ull;
    }

    if (ins < a->count) {
        memmove(&a->exts[ins + 1], &a->exts[ins], (usize)(a->count - ins) * sizeof(NvVramExtent));
    }

    a->exts[ins].off = cand;
    a->exts[ins].size = size;
    a->count++;
    a->used_bytes += size;
    return cand;
}

void nv_vram_free_blk(NvVramAlloc *a, u64 off)
{
    if (!a || off == ~0ull || off < a->base || off >= a->limit || !a->count) {
        return;
    }

    /* Binary search sorted extents for exact offset match. */
    u32 lo = 0, hi = a->count;
    while (lo < hi) {
        u32 mid = lo + ((hi - lo) >> 1);
        if (a->exts[mid].off < off) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }

    if (lo < a->count && a->exts[lo].off == off) {
        if (a->used_bytes >= a->exts[lo].size) {
            a->used_bytes -= a->exts[lo].size;
        } else {
            a->used_bytes = 0;
        }

        if (lo + 1u < a->count) {
            memmove(&a->exts[lo], &a->exts[lo + 1u],
                    (usize)(a->count - lo - 1u) * sizeof(NvVramExtent));
        }

        a->count--;
    }
}

/* ------------------------------------------- Firmware binary parsers */

int nv_fw_parse_bin(const u8 *data, u64 size, NvFwBinHdr *out)
{
    if (!data || size < sizeof(NvFwBinHdr)) {
        return 0;
    }

    NvFwBinHdr h;
    memcpy(&h, data, sizeof h);

    if (h.bin_magic != NVFW_BIN_MAGIC) {
        return 0;
    }

    if (h.header_offset < sizeof(NvFwBinHdr) || h.header_offset >= size) {
        return 0;
    }

    if (h.data_offset < sizeof(NvFwBinHdr) || h.data_offset >= size) {
        return 0;
    }

    if (h.data_size == 0 || h.data_size > size - h.data_offset) {
        return 0;
    }

    if (out) {
        *out = h;
    }

    return 1;
}

int nv_fw_find_elf64_section(const u8 *elf, u64 elf_size, const char *sec_name, const u8 **out_ptr,
                             u64 *out_size)
{
    if (!elf || !sec_name || elf_size < ELF64_EHDR_SIZE) {
        return 0;
    }

    if (elf[0] != ELFMAG0 || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
        return 0;
    }

    if (elf[EI_CLASS] != ELFCLASS64 || elf[EI_DATA] != ELFDATA2LSB) {
        return 0;
    }

    u64 e_shoff = *(const u64 *)(elf + 40);
    u16 e_shentsize = *(const u16 *)(elf + 58);
    u16 e_shnum = *(const u16 *)(elf + 60);

    u16 e_shstrndx = *(const u16 *)(elf + 62);
    if (e_shentsize < ELF64_SHDR_SIZE || e_shnum == 0 || e_shstrndx >= e_shnum) {
        return 0;
    }

    if (e_shoff > elf_size || (u64)e_shnum * (u64)e_shentsize > elf_size - e_shoff) {
        return 0;
    }

    const u8 *str_sh = elf + e_shoff + (u64)e_shstrndx * e_shentsize;
    u64 shstr_off = *(const u64 *)(str_sh + 24);

    u64 shstr_size = *(const u64 *)(str_sh + 32);
    if (shstr_off > elf_size || shstr_size > elf_size - shstr_off) {
        return 0;
    }

    for (u16 i = 0; i < e_shnum; i++) {
        const u8 *sh = elf + e_shoff + (u64)i * e_shentsize;
        u32 sh_name = *(const u32 *)(sh + 0);
        u64 sh_off = *(const u64 *)(sh + 24);
        u64 sh_size = *(const u64 *)(sh + 32);

        if (sh_name >= shstr_size) {
            continue;
        }

        /* Ensure section name is NUL-terminated inside shstrtab. */
        u64 max_len = shstr_size - sh_name;
        const char *nm = (const char *)(elf + shstr_off + sh_name);
        u64 nlen = 0;
        while (nlen < max_len && nm[nlen]) {
            nlen++;
        }

        if (nlen == max_len) {
            continue;
        }

        if (kstrcmp(nm, sec_name) == 0) {
            if (sh_off > elf_size || sh_size > elf_size - sh_off) {
                return 0;
            }

            if (out_ptr) {
                *out_ptr = elf + sh_off;
            }

            if (out_size) {
                *out_size = sh_size;
            }

            return 1;
        }
    }
    return 0;
}

/* Safe unaligned read of 16/32-bit values from BAR0 MMIO (PROM / PRAMIN). */
static u16 nv_mmio_rd16(u32 base, u32 off)
{
    u32 w = nv_rd32(base + (off & ~3u));

    u32 s = (off & 3u) * 8u;
    if (s <= 16u) {
        return (u16)((w >> s) & 0xFFFFu);
    }

    u32 w2 = nv_rd32(base + (off & ~3u) + 4u);
    return (u16)(((w >> 24) & 0xFFu) | ((w2 & 0xFFu) << 8));
}

static u32 nv_mmio_rd32_unaligned(u32 base, u32 off)
{
    if ((off & 3u) == 0) {
        return nv_rd32(base + off);
    }

    return (u32)nv_mmio_rd16(base, off) | ((u32)nv_mmio_rd16(base, off + 2u) << 16);
}

/* Walk chained PCI ROM images (x86 + UEFI + NVIDIA NPDE / 0xBB77 / 0x4E56 FWSEC image). */
static u32 nv_vbios_read_chain(u32 mmio_base, u32 mmio_limit, u8 *buf, u32 cap, int *has_e0)
{
    u32 max_len = (cap < mmio_limit) ? cap : mmio_limit;
    u32 off = 0, total = 0;

    if (has_e0) {
        *has_e0 = 0;
    }

    while (off + PCI_ROM_IMAGE_BLOCK_SIZE <= max_len) {
        u16 sig = nv_mmio_rd16(mmio_base, off);
        if (sig != 0xAA55u && sig != 0xBB77u && sig != 0x4E56u && sig != 0x564Eu) {
            if (off > 0) {
                kprintf("nvgpu: vbios end @ 0x%x unexpected sig=0x%04x (w0=0x%08x)\n", off, sig,
                        nv_rd32(mmio_base + off));
            }

            break;
        }

        u32 pcir_off = nv_mmio_rd16(mmio_base, off + OFFSETOF_PCI_EXP_ROM_PCI_DATA_STRUCT_PTR);
        if (!pcir_off || off + pcir_off + PCI_DATA_STRUCT_SIZE > max_len) {
            break;
        }

        u32 pcir_sig = nv_mmio_rd32_unaligned(mmio_base, off + pcir_off);

        /* Linux bios/pcir.c: accept PCIR, RGIS, and NPDS (NVIDIA 0xE0 FWSEC image). */
        if (pcir_sig != 0x52494350u && pcir_sig != 0x53494752u && pcir_sig != 0x5344504Eu) {
            kprintf("nvgpu: vbios stop @ 0x%x sig=0x%04x pcir_off=0x%x pcir_sig=0x%08x\n", off, sig,
                    pcir_off, pcir_sig);
            break;
        }

        u32 img_len =
            (u32)nv_mmio_rd16(mmio_base, off + pcir_off + OFFSETOF_PCI_DATA_STRUCT_IMAGE_LEN) *
            PCI_ROM_IMAGE_BLOCK_SIZE;
        u16 ty_ind = nv_mmio_rd16(mmio_base, off + pcir_off + OFFSETOF_PCI_DATA_STRUCT_CODE_TYPE);
        u8 img_type = (u8)(ty_ind & 0xFFu);
        u8 ind = (u8)(ty_ind >> 8);
        u32 pcir_len = nv_mmio_rd16(mmio_base, off + pcir_off + OFFSETOF_PCI_DATA_STRUCT_LEN);

        if (img_type == 0xE0u && has_e0) {
            *has_e0 = 1;
        }

        /* Linux bios/npde.c & bios/image.c: NPDE ("NPDE" = 0x4544504E) overrides size (+0x08)
           and last-image flag (+0x0A bit 7) for all non-0x70 images. */
        if (img_type != 0x70u) {
            u32 npde_off = (pcir_off + (pcir_len ? pcir_len : PCI_DATA_STRUCT_SIZE) + 0xFu) & ~0xFu;
            if (off + npde_off + 16u <= max_len &&
                nv_mmio_rd32_unaligned(mmio_base, off + npde_off) == 0x4544504Eu) {
                u32 npde_len =
                    (u32)nv_mmio_rd16(mmio_base,
                                      off + npde_off + OFFSETOF_PCI_DATA_EXT_STRUCT_SUBIMAGE_LEN) *
                    PCI_ROM_IMAGE_BLOCK_SIZE;
                u8 npde_ind =
                    (u8)(nv_mmio_rd16(mmio_base,
                                      off + npde_off + OFFSETOF_PCI_DATA_EXT_STRUCT_LAST_IMAGE) &
                         0xFFu);

                if (npde_len) {
                    img_len = npde_len;
                }

                ind = npde_ind;
            }
        } else {
            ind = PCI_LAST_IMAGE;
        }

        if (!img_len || (img_len & 3u) || off + img_len > max_len) {
            break;
        }

        kprintf("nvgpu: vbios img @ 0x%x sig=0x%04x type=0x%02x len=0x%x last=%u\n", off, sig,
                img_type, img_len, (ind & PCI_LAST_IMAGE) ? 1u : 0u);
        for (u32 i = 0; i < img_len; i += 4u) {
            *(u32 *)(buf + off + i) = nv_rd32(mmio_base + off + i);
        }
        off += img_len;
        total = off;

        if (ind & PCI_LAST_IMAGE) {
            break;
        }
    }
    return total;
}

/* Read the GPU VBIOS image from BAR0 PROM (0x300000, full multi-image ROM with FWSEC)
 * first (clearing PCI ROM shadow bit at 0x088050 per Linux bios/shadowrom.c), then
 * fall back to PRAMIN shadow if PROM is unavailable. */
int nv_vbios_read(u8 *buf, u32 cap, u32 *out_size)
{
    if (!g_nv_bar0 || !buf || cap < 4096u || g_nv_gsp.running) {
        return 0;
    }

    /* 1. Try BAR0 PROM (0x300000) with PCI ROM shadow disabled (nvkm_pci_rom_shadow(false)). */
    u32 pci50 = nv_rd32(0x088050u);
    nv_wr32(0x088050u, pci50 & ~1u);
    (void)nv_rd32(0x088050u);
    int prom_has_e0 = 0;
    u32 prom_total = nv_vbios_read_chain(NV_PROM_BASE, 0x100000u, buf, cap, &prom_has_e0);
    nv_wr32(0x088050u, pci50);

    if (prom_total >= 4096u && prom_has_e0) {
        kprintf("nvgpu: VBIOS read from PROM (%u bytes, has_e0=1)\n", prom_total);

        if (out_size) {
            *out_size = prom_total;
        }

        return 1;
    }

    kprintf("nvgpu: PROM read returned %u bytes (has_e0=%d, sig=0x%08x)\n", prom_total, prom_has_e0,
            nv_rd32(NV_PROM_BASE));

    /* 2. Fallback: BAR0 PRAMIN top-of-VRAM / VGA workspace shadow. */
    u64 vram_sz = g_nv_info.vram_size;
    if (vram_sz >= (1ull << 20)) {
        u32 saved_win = nv_rd32(NV_PBUS_BAR0_WINDOW);
        u64 vram_top = vram_sz - (1ull << 20);
        nv_wr32(NV_PBUS_BAR0_WINDOW, (u32)(vram_top >> 16));
        (void)nv_rd32(NV_PBUS_BAR0_WINDOW);
        int ram_has_e0 = 0;
        u32 ram_total = nv_vbios_read_chain(NV_PRAMIN_BASE, NV_PRAMIN_SIZE, buf, cap, &ram_has_e0);
        nv_wr32(NV_PBUS_BAR0_WINDOW, saved_win);

        if (ram_total >= 4096u) {
            kprintf("nvgpu: VBIOS read from PRAMIN (%u bytes, has_e0=%d)\n", ram_total, ram_has_e0);

            if (out_size) {
                *out_size = ram_total;
            }

            return 1;
        }
    }

    if (prom_total >= 4096u) {
        if (out_size) {
            *out_size = prom_total;
        }

        return 1;
    }

    return 0;
}

/* ------------------------------------------- Driver init & quiesce */

int nvgpu_init(void)
{
    if (!nvgpu_probe(NULL) || !g_nv_info.is_supported) {
        return 0;
    }

    if (g_nv_quiesced) {
        return 0;
    }

    if (g_nv_gsp.running) {
        return 1;
    }

    pci_enable(&s_nv_pci);

    if (!g_nv_bar0) {
        if (!g_nv_info.bar0_pa || g_nv_info.bar0_size < 0x01000000ull) {
            kprintf("nvgpu: invalid BAR0 (pa=0x%llX size=0x%llX)\n", g_nv_info.bar0_pa,
                    g_nv_info.bar0_size);
            return 0;
        }

        g_nv_bar0 = (volatile u32 *)mmio_map(g_nv_info.bar0_pa, g_nv_info.bar0_size);
        if (!g_nv_bar0) {
            kprintf("nvgpu: failed to map BAR0 MMIO\n");
            return 0;
        }

        s_nv_bar0_dwords = (u32)(g_nv_info.bar0_size / 4ull);
    }

    u32 boot42 = nv_rd32(NV_PMC_BOOT_42);
    if (boot42 == 0xFFFFFFFFu) {
        kprintf("nvgpu: BAR0 read returned 0xFFFFFFFF (device unreachable)\n");
        return 0;
    }

    g_nv_info.chipset = (boot42 >> NV_PMC_BOOT_42_CHIP_ID_SHIFT) & NV_PMC_BOOT_42_CHIP_ID_MASK;
    if (g_nv_info.chipset != 0x172u) {
        kprintf("nvgpu: chipset 0x%X not supported by GA102 535.113.01 firmware\n",
                g_nv_info.chipset);
        return 0;
    }

    g_nv_info.vram_size = nv_read_vram_size();
    if (!g_nv_info.vram_size) {
        kprintf("nvgpu: failed to decode physical VRAM size from LOCAL_MEM_RANGE (0x%08x)\n",
                nv_rd32(NV_PFB_PRI_MMU_LOCAL_MEM_RANGE));
        return 0;
    }

    kprintf("nvgpu: %s (chipset=0x%X PCI %02u:%02u.%u %04X:%04X PCIe Gen%u x%u VRAM=%llu MB "
            "BAR1=%llu MB)\n",
            g_nv_info.name, g_nv_info.chipset, g_nv_info.bus, g_nv_info.dev, g_nv_info.func,
            g_nv_info.vendor, g_nv_info.device, g_nv_info.pcie_gen, g_nv_info.pcie_width,
            g_nv_info.vram_size >> 20, g_nv_info.bar1_size >> 20);

    if (!nvgpu_gsp_boot()) {
        kprintf("nvgpu: GSP-RM boot did not complete (%s); staying on UEFI GOP fallback\n",
                g_nv_gsp.status_msg[0] ? g_nv_gsp.status_msg : "firmware missing or init error");
        return 0;
    }

    /* Partition usable VRAM below GSP-RM's non-WPR reserved region:
     *   [0 .. vis_start): UEFI GOP framebuffer & kernel display staging (>= 64 MB)
     *   [vis_start .. min(bar1_map_cap, gsp_rsvd)): CPU-visible BAR1 VRAM pool
     *   [vis_end .. gsp_rsvd): high GPU-only VRAM pool */
    u64 rsvd_start = g_nv_gsp.non_wpr_heap_off;
    u64 vis_start = 64ull << 20;

    if (g_nv_info.bar1_pa && g_boot.fb_base >= g_nv_info.bar1_pa &&
        g_boot.fb_base < g_nv_info.bar1_pa + g_nv_info.bar1_size) {
        u64 gop_end = (g_boot.fb_base - g_nv_info.bar1_pa) +
                      (u64)g_boot.fb_pitch * (u64)g_boot.fb_height * 4ull;

        u64 gop_al = (gop_end + (2ull << 20) - 1ull) & ~((2ull << 20) - 1ull);
        if (gop_al > vis_start) {
            vis_start = gop_al;
        }
    }

    u64 bar1_cap = g_nv_info.bar1_size;
    if (bar1_cap > (256ull << 20)) {
        bar1_cap = 256ull << 20;
    }

    u64 vis_end = bar1_cap < rsvd_start ? bar1_cap : rsvd_start;

    if (!g_nv_vram_vis && vis_end > vis_start) {
        u64 np = (sizeof(NvVramAlloc) + PAGE_SIZE - 1ull) / PAGE_SIZE;

        g_nv_vram_vis = (NvVramAlloc *)pages_alloc(np, 1);
        if (g_nv_vram_vis) {
            nv_vram_alloc_init(g_nv_vram_vis, vis_start, vis_end);
        }
    }

    if (!g_nv_vram_hi && rsvd_start > vis_end) {
        u64 np = (sizeof(NvVramAlloc) + PAGE_SIZE - 1ull) / PAGE_SIZE;

        g_nv_vram_hi = (NvVramAlloc *)pages_alloc(np, 1);
        if (g_nv_vram_hi) {
            nv_vram_alloc_init(g_nv_vram_hi, vis_end, rsvd_start);
        }
    }

    /* Run display init BEFORE touching BAR1 probe so EDID/mask always complete cleanly. */
    (void)nvgpu_disp_init();

    /* Map BAR1 aperture (WC) and verify live VRAM read/write round-trip. */
    if (!g_nv_bar1 && g_nv_info.bar1_pa && g_nv_info.bar1_size >= (128ull << 20)) {
        u64 map_sz = bar1_cap;

        g_nv_bar1 = (volatile u8 *)mmio_map_wc(g_nv_info.bar1_pa, map_sz);
        if (g_nv_bar1) {
            g_nv_bar1_map_size = map_sz;
        }
    }

    if (g_nv_bar1 && g_nv_gsp.bar1_mapped && g_nv_bar1_map_size >= (64ull << 20) + 4ull) {
        volatile u32 *probe = (volatile u32 *)(g_nv_bar1 + (64ull << 20));
        u32 saved = *probe;
        *probe = 0x5A3CC3A5u;
        _mm_sfence();
        (void)nv_rd32(NV_PMC_BOOT_0);
        u32 got = *probe;
        *probe = saved;
        _mm_sfence();
        (void)nv_rd32(NV_PMC_BOOT_0);
        kprintf("nvgpu: BAR1 VRAM probe @ +64MB: %s (got=0x%08x BAR1_BLOCK=0x%08x fault=0x%08x)\n",
                (got == 0x5A3CC3A5u) ? "PASS" : "FAIL", got,
                nv_rd32(NV_VIRTUAL_FUNCTION_PRIV_BAR1_BLOCK),
                nv_rd32(NV_VIRTUAL_FUNCTION_PRIV_MMU_FAULT_STATUS));
    }

    return 1;
}

int nvgpu_has_nvk_icd(void)
{
    NvGpuInfo gi;

    if (!nvgpu_probe(&gi) || !gi.is_supported || !nvgpu_is_live()) {
        return 0;
    }

    FsStat st;
    return vfs_stat("C:\\PetraOS\\system\\vulkan_nouveau.dll", &st) == FS_OK &&
           !(st.attr & FS_ATTR_DIR);
}

int nvgpu_kexec_quiesce(u32 timeout_ms)
{
    g_nv_quiesced = 1;
    nvgpu_comp_shutdown();
    int ok = nvgpu_destroy_all_ctxs_timeout(timeout_ms);
    nvgpu_disp_restore_gop();

    if (g_nv_gsp.running) {
        nvgpu_gsp_shutdown();
    }

    return ok && !nvgpu_has_quarantined_ctx();
}
