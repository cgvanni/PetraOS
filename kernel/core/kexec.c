/* kexec.c -- hot kernel reload without UEFI or BIOS POST. */
#include "kexec.h"
#include "efi.h"
#include "audio.h"
#include "dev.h"
#include "file32.h"
#include "gpudev.h"
#include "wifi.h"
#include "disk.h"

#define KEXEC_MAX_IMAGE     (16ull << 20)
#define KEXEC_MAX_BOOTFILE  (64ull << 20)
#define KEXEC_MMAP_PAGES    8ull
#define KEXEC_ATTR_KERNEL   0x504554524B01ull /* reclaimed on next kexec */
#define KEXEC_ATTR_BOOTFILE 0x504554524B02ull /* reclaimed only when file is replaced */

static __inline u16 rd16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static __inline u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static __inline u64 rd64(const u8 *p) { return (u64)rd32(p) | ((u64)rd32(p + 4) << 32); }

static void set_err(char *err, usize cap, const char *msg)
{
    if (err && cap) {
        kstrlcpy(err, msg, cap);
    }
}

/* Sort descriptors by phys_start and merge adjacent type==7 (EfiConventionalMemory) runs
   so repeated kexec reloads cannot fragment the UEFI memory map. */
static void mmap_coalesce_conv(EfiMemDesc *descs, u32 *count)
{
    u32 n = *count;
    for (u32 i = 1; i < n; i++) {
        EfiMemDesc key = descs[i];
        u32 j = i;
        while (j > 0 && descs[j - 1].phys_start > key.phys_start) {
            descs[j] = descs[j - 1];
            j--;
        }
        descs[j] = key;
    }
    u32 out = 0;
    for (u32 i = 0; i < n; i++) {
        if (out > 0 && descs[out - 1].type == EfiConventionalMemory &&
            descs[i].type == EfiConventionalMemory &&
            descs[out - 1].phys_start + descs[out - 1].num_pages * PAGE_SIZE ==
                descs[i].phys_start) {
            descs[out - 1].num_pages += descs[i].num_pages;
        } else {
            descs[out++] = descs[i];
        }
    }
    *count = out;
}

/* Carve [start, end) out of any type==7 (EfiConventionalMemory) descriptors,
   replacing the carved range with (new_type, new_attr). Returns 1 on success. */
static int mmap_reserve(EfiMemDesc *descs, u32 *count, u32 max_descs, u64 start, u64 end,
                        u32 new_type, u64 new_attr)
{
    u32 n = *count;
    for (u32 i = 0; i < n; i++) {
        if (descs[i].type != EfiConventionalMemory) {
            continue;
        }

        u64 lo = descs[i].phys_start;

        u64 hi = lo + descs[i].num_pages * PAGE_SIZE;
        if (end <= lo || start >= hi) {
            continue;
        }

        u64 ov_lo = start > lo ? start : lo;
        u64 ov_hi = end < hi ? end : hi;
        int has_pre = ov_lo > lo;
        int has_post = ov_hi < hi;

        u32 extra = (u32)(has_pre + has_post);
        if (n + extra > max_descs) {
            return 0;
        }

        /* Overwrite descs[i] with the reserved slice and append any pre/post remainders. */
        descs[i].type = new_type;
        descs[i].pad = 0;
        descs[i].phys_start = ov_lo;
        descs[i].virt_start = ov_lo;
        descs[i].num_pages = (ov_hi - ov_lo) / PAGE_SIZE;
        descs[i].attr = new_attr;

        if (has_pre) {
            EfiMemDesc *d = &descs[n++];
            d->type = EfiConventionalMemory;
            d->pad = 0;
            d->phys_start = lo;
            d->virt_start = lo;
            d->num_pages = (ov_lo - lo) / PAGE_SIZE;
            d->attr = 0;
        }

        if (has_post) {
            EfiMemDesc *d = &descs[n++];
            d->type = EfiConventionalMemory;
            d->pad = 0;
            d->phys_start = ov_hi;
            d->virt_start = ov_hi;
            d->num_pages = (hi - ov_hi) / PAGE_SIZE;
            d->attr = 0;
        }
    }
    *count = n;
    return 1;
}

void kexec_abort(KexecPlan *plan)
{
    if (!plan) {
        return;
    }

    if (plan->new_base) {
        pages_free(plan->new_base, plan->img_pages);
    }

    if (plan->new_bi) {
        pages_free(plan->new_bi, plan->bi_pages);
    }

    if (plan->new_mmap) {
        pages_free(plan->new_mmap, plan->mmap_pages);
    }

    if (plan->kexec_pt) {
        pages_free(plan->kexec_pt, plan->pt_pages);
    }

    for (u32 i = 0; i < plan->n_ov; i++) {
        if (plan->ov_va[i]) {
            pages_free(plan->ov_va[i], plan->ov_pages[i]);
        }
    }
    memset(plan, 0, sizeof *plan);
}

int kexec_prepare(const char *path, int overlay_boot, int keep_dev, KexecPlan *plan, char *err,
                  usize err_cap)
{
    memset(plan, 0, sizeof *plan);

    if (!path || !*path) {
        path = "C:\\BOOTX64.EFI";
    }

    if (gpudev_has_quarantined_ctx()) {
        set_err(err, err_cap,
                "cannot reload while a GPU VMID/context is quarantined (reboot required)");
        return 0;
    }

    if (gpudev_any_active_ctx()) {
        set_err(err, err_cap, "cannot reload while a GPU compute context is active or draining");
        return 0;
    }

    FsStat st;

    if (vfs_stat(path, &st) != FS_OK || (st.attr & FS_ATTR_DIR)) {
        set_err(err, err_cap, "kernel image not found");
        return 0;
    }

    if (st.size < 0x180 || st.size > KEXEC_MAX_IMAGE) {
        set_err(err, err_cap, "kernel image size out of range");
        return 0;
    }

    u64 raw_pages = (st.size + PAGE_SIZE - 1) / PAGE_SIZE;

    u8 *raw = (u8 *)pages_alloc(raw_pages, 0);
    if (!raw) {
        set_err(err, err_cap, "out of memory reading kernel image");
        return 0;
    }

    i64 got = vfs_read_file(path, raw, (usize)st.size);
    if (got != (i64)st.size) {
        pages_free(raw, raw_pages);
        set_err(err, err_cap, "failed to read kernel image");
        return 0;
    }

    /* Validate PE32+ EFI_APPLICATION headers with 64-bit bounds checks (RULES 3.4). */
    u64 fsz = st.size;

    if (rd16(raw) != 0x5A4Du) {
        pages_free(raw, raw_pages);
        set_err(err, err_cap, "not a PE image (bad MZ)");
        return 0;
    }

    u64 pe_off = rd32(raw + 0x3C);
    if (pe_off + 24ull + IMAGE_SIZEOF_NT_OPTIONAL64_HEADER > fsz ||
        rd32(raw + pe_off) != 0x00004550u) {
        pages_free(raw, raw_pages);
        set_err(err, err_cap, "invalid PE signature");
        return 0;
    }

    const u8 *coff = raw + pe_off + 4;
    u16 machine = rd16(coff + 0);
    u16 nsec = rd16(coff + 2);

    u16 opt_sz = rd16(coff + 16);
    if (machine != 0x8664u || nsec == 0 || nsec > 32 ||
        opt_sz < (int)IMAGE_SIZEOF_NT_OPTIONAL64_HEADER ||
        pe_off + 24ull + (u64)opt_sz + (u64)nsec * IMAGE_SIZEOF_SECTION_HEADER > fsz) {
        pages_free(raw, raw_pages);
        set_err(err, err_cap, "unsupported PE machine or section table");
        return 0;
    }

    const u8 *opt = coff + IMAGE_SIZEOF_FILE_HEADER;
    if (rd16(opt + 0) != 0x020Bu || rd16(opt + 68) != IMAGE_SUBSYSTEM_EFI_APPLICATION) {
        pages_free(raw, raw_pages);
        set_err(err, err_cap, "image is not a PE32+ EFI application");
        return 0;
    }

    u64 image_base = rd64(opt + 24);
    u64 size_of_img = rd32(opt + 56);
    u64 size_of_hdrs = rd32(opt + 60);
    u32 ndirs = rd32(opt + 108);

    if (size_of_img < PAGE_SIZE || size_of_img > KEXEC_MAX_IMAGE || size_of_hdrs > size_of_img ||
        size_of_hdrs > fsz) {
        pages_free(raw, raw_pages);
        set_err(err, err_cap, "invalid PE image size");
        return 0;
    }

    const u8 *secs = opt + opt_sz;
    for (u16 i = 0; i < nsec; i++) {
        const u8 *s = secs + (usize)i * IMAGE_SIZEOF_SECTION_HEADER;
        u64 vsz = rd32(s + 8), va = rd32(s + 12), rsz = rd32(s + 16), roff = rd32(s + 20);

        u64 span = vsz > rsz ? vsz : rsz;
        if (roff + rsz > fsz || va + span > size_of_img) {
            pages_free(raw, raw_pages);
            set_err(err, err_cap, "PE section out of bounds");
            return 0;
        }
    }

    u64 img_pages = (size_of_img + PAGE_SIZE - 1) / PAGE_SIZE;

    u8 *base = (u8 *)pages_alloc(img_pages, 1);
    if (!base) {
        pages_free(raw, raw_pages);
        set_err(err, err_cap, "out of memory below 4 GB for kernel image");
        return 0;
    }

    plan->new_base = base;
    plan->img_pages = img_pages;

    memcpy(base, raw, (usize)size_of_hdrs);
    for (u16 i = 0; i < nsec; i++) {
        const u8 *s = secs + (usize)i * IMAGE_SIZEOF_SECTION_HEADER;
        u64 va = rd32(s + 12), rsz = rd32(s + 16), roff = rd32(s + 20);

        if (rsz > 0) {
            memcpy(base + va, raw + roff, (usize)rsz);
        }
    }

    /* Extract base relocation directory before freeing raw buffer. */
    u64 rel_rva = 0, rel_sz = 0;

    if (ndirs > DIR_BASERELOC) {
        rel_rva = rd32(opt + 112 + DIR_BASERELOC * sizeof(DataDir));
        rel_sz = rd32(opt + 112 + DIR_BASERELOC * sizeof(DataDir) + 4);
    }

    pages_free(raw, raw_pages);

    if (!rel_rva || rel_rva + rel_sz > size_of_img) {
        kexec_abort(plan);
        set_err(err, err_cap, "kernel image lacks a valid .reloc table");
        return 0;
    }

    u64 delta = (u64)base - image_base;
    for (u64 off = 0; off + IMAGE_SIZEOF_BASE_RELOCATION <= rel_sz;) {
        u64 page_rva = rd32(base + rel_rva + off);

        u64 blk_sz = rd32(base + rel_rva + off + 4);
        if (blk_sz < IMAGE_SIZEOF_BASE_RELOCATION || off + blk_sz > rel_sz) {
            break;
        }

        u64 nent = (blk_sz - IMAGE_SIZEOF_BASE_RELOCATION) / 2;
        for (u64 i = 0; i < nent; i++) {
            u16 e = rd16(base + rel_rva + off + IMAGE_SIZEOF_BASE_RELOCATION + i * 2);
            if ((e >> 12) == IMAGE_REL_BASED_DIR64) {
                u64 target = page_rva + (u64)(e & 0xFFFu);
                if (target + 8ull <= size_of_img) {
                    *(u64 *)(base + target) += delta;
                }
            }
        }
        off += blk_sz;
    }

    /* Locate relocated KexecHeader inside the loaded image. XOR the constant so
       this comparison itself cannot false-match inside the new kernel's code. */
    u64 want0 = KEXEC_MAGIC0 ^ 1ull, want1 = KEXEC_MAGIC1 ^ 1ull;
    u64 found_entry = 0;
    for (u64 off = 0; off + sizeof(KexecHeader) <= size_of_img; off += 16) {
        const KexecHeader *kh = (const KexecHeader *)(base + off);
        if ((kh->magic0 ^ 1ull) == want0 && (kh->magic1 ^ 1ull) == want1 && kh->reserved == 0 &&
            kh->bootinfo_size == sizeof(BootInfo) && kh->entry_va >= (u64)base &&
            kh->entry_va < (u64)base + size_of_img) {
            found_entry = kh->entry_va;
            break;
        }
    }

    if (!found_entry) {
        kexec_abort(plan);
        set_err(err, err_cap, "image missing compatible PETRA_KEXEC_V1 header");
        return 0;
    }

    plan->entry_va = found_entry;

    /* Prepare the new BootInfo below 4 GB. */
    u64 bi_pages = (sizeof(BootInfo) + PAGE_SIZE - 1) / PAGE_SIZE;

    BootInfo *nbi = (BootInfo *)pages_alloc(bi_pages, 1);
    if (!nbi) {
        kexec_abort(plan);
        set_err(err, err_cap, "out of memory for BootInfo");
        return 0;
    }

    plan->new_bi = nbi;
    plan->bi_pages = bi_pages;
    memcpy(nbi, &g_boot, sizeof *nbi);
    nbi->boot_from_kexec = 1;
    nbi->kernel_base = (u64)base;
    nbi->kernel_size = img_pages * PAGE_SIZE;
    nbi->kexec_dev_port = 0;
    nbi->kexec_dev_allow_hw = 0;
    nbi->kexec_dev_from_file = 0;
    memset(nbi->kexec_dev_key, 0, sizeof nbi->kexec_dev_key);

    if (keep_dev) {
        dev_fill_kexec(nbi);
    }

    /* CFG-3: optional RAM overlay from protected C:\PetraOS\kexec\ onto the boot ramdisk
       (nbi->files[]). Files pushed by `petra push-os` live here instead of C:\PetraOS\system\
       so stale disk DLLs never shadow future cold USB boot images. */
    u64 replaced_pa[MAX_FILES];
    u32 n_replaced = 0;

    if (overlay_boot && fs_mounted()) {
        FsStat dst;

        if (vfs_stat("C:\\PetraOS\\kexec", &dst) == FS_OK && (dst.attr & FS_ATTR_DIR)) {
            u64 cookie = 0;
            FsStat fst;
            while (vfs_readdir("C:\\PetraOS\\kexec", &cookie, &fst) > 0) {
                if ((fst.attr & FS_ATTR_DIR) || fst.size == 0 || fst.size > KEXEC_MAX_BOOTFILE) {
                    continue;
                }

                if (kstricmp(fst.name, "BOOTX64.EFI") == 0) {
                    continue;
                }

                if (plan->n_ov >= MAX_FILES) {
                    break;
                }

                u32 slot = nbi->nfiles;
                for (u32 i = 0; i < nbi->nfiles; i++) {
                    if (kstricmp(nbi->files[i].name, fst.name) == 0) {
                        slot = i;
                        break;
                    }
                }

                if (slot >= MAX_FILES) {
                    continue;
                }

                char fpath[VFS_PATH];
                ksnprintf(fpath, sizeof fpath, "C:\\PetraOS\\kexec\\%s", fst.name);
                u64 fp = (fst.size + PAGE_SIZE - 1) / PAGE_SIZE;

                u8 *buf = (u8 *)pages_alloc(fp, 0);
                if (!buf) {
                    kexec_abort(plan);
                    set_err(err, err_cap, "out of memory loading C:\\PetraOS\\kexec overlay");
                    return 0;
                }

                if (vfs_read_file(fpath, buf, (usize)fst.size) != (i64)fst.size) {
                    pages_free(buf, fp);
                    kexec_abort(plan);
                    set_err(err, err_cap, "failed reading C:\\PetraOS\\kexec overlay file");
                    return 0;
                }

                plan->ov_va[plan->n_ov] = buf;
                plan->ov_pages[plan->n_ov] = fp;
                plan->n_ov++;

                if (slot < nbi->nfiles && n_replaced < MAX_FILES) {
                    replaced_pa[n_replaced++] = (u64)nbi->files[slot].data;
                }

                kstrlcpy(nbi->files[slot].name, fst.name, sizeof nbi->files[slot].name);
                nbi->files[slot].data = buf;
                nbi->files[slot].size = fst.size;

                if (slot == nbi->nfiles) {
                    nbi->nfiles++;
                }
            }
        }

        /* Also overlay C:\PetraOS\kexec\SysWOW64\* onto nbi->sub[] (32-bit system DLLs). */
        if (vfs_stat("C:\\PetraOS\\kexec\\SysWOW64", &dst) == FS_OK && (dst.attr & FS_ATTR_DIR)) {
            u16 dir_id = 0;
            for (u32 d = 0; d < nbi->ndirs; d++) {
                if (nbi->dirs[d].parent == 0 && kstricmp(nbi->dirs[d].name, "SysWOW64") == 0) {
                    dir_id = (u16)(d + 1);
                    break;
                }
            }

            if (!dir_id && nbi->ndirs < MAX_DIRS) {
                kstrlcpy(nbi->dirs[nbi->ndirs].name, "SysWOW64", sizeof nbi->dirs[nbi->ndirs].name);
                nbi->dirs[nbi->ndirs].parent = 0;
                dir_id = (u16)(++nbi->ndirs);
            }

            if (dir_id) {
                u64 cookie = 0;
                FsStat fst;
                while (vfs_readdir("C:\\PetraOS\\kexec\\SysWOW64", &cookie, &fst) > 0) {
                    if ((fst.attr & FS_ATTR_DIR) || fst.size == 0 ||
                        fst.size > KEXEC_MAX_BOOTFILE) {
                        continue;
                    }

                    if (plan->n_ov >= MAX_FILES) {
                        break;
                    }

                    u32 slot = nbi->nsub;
                    for (u32 i = 0; i < nbi->nsub; i++) {
                        if (nbi->sub_dir[i] == dir_id &&
                            kstricmp(nbi->sub[i].name, fst.name) == 0) {
                            slot = i;
                            break;
                        }
                    }

                    if (slot >= MAX_SUBFILES) {
                        continue;
                    }

                    char fpath[VFS_PATH];
                    ksnprintf(fpath, sizeof fpath, "C:\\PetraOS\\kexec\\SysWOW64\\%s", fst.name);
                    u64 fp = (fst.size + PAGE_SIZE - 1) / PAGE_SIZE;

                    u8 *buf = (u8 *)pages_alloc(fp, 0);
                    if (!buf) {
                        kexec_abort(plan);
                        set_err(err, err_cap, "out of memory loading SysWOW64 kexec overlay");
                        return 0;
                    }

                    if (vfs_read_file(fpath, buf, (usize)fst.size) != (i64)fst.size) {
                        pages_free(buf, fp);
                        kexec_abort(plan);
                        set_err(err, err_cap, "failed reading SysWOW64 kexec overlay file");
                        return 0;
                    }

                    plan->ov_va[plan->n_ov] = buf;
                    plan->ov_pages[plan->n_ov] = fp;
                    plan->n_ov++;

                    if (slot < nbi->nsub && n_replaced < MAX_FILES) {
                        replaced_pa[n_replaced++] = (u64)nbi->sub[slot].data;
                    }

                    kstrlcpy(nbi->sub[slot].name, fst.name, sizeof nbi->sub[slot].name);
                    nbi->sub[slot].data = buf;
                    nbi->sub[slot].size = fst.size;
                    nbi->sub_dir[slot] = dir_id;

                    if (slot == nbi->nsub) {
                        nbi->nsub++;
                    }
                }
            }
        }
    }

    /* Build an updated UEFI memory map below 4 GB:
       1. Reclaim prior KEXEC_ATTR_KERNEL descriptors (and replaced KEXEC_ATTR_BOOTFILE ones).
       2. Reserve the new kernel, new BootInfo, new mmap, and new C:\boot overlay files. */
    u8 *nm = (u8 *)pages_alloc(KEXEC_MMAP_PAGES, 1);
    if (!nm) {
        kexec_abort(plan);
        set_err(err, err_cap, "out of memory for kexec memory map");
        return 0;
    }

    plan->new_mmap = nm;
    plan->mmap_pages = KEXEC_MMAP_PAGES;

    EfiMemDesc *descs = (EfiMemDesc *)nm;
    u32 max_descs = (u32)((KEXEC_MMAP_PAGES * PAGE_SIZE) / sizeof(EfiMemDesc));
    u32 ndescs = 0;

    for (u64 off = 0; off + sizeof(EfiMemDesc) <= g_boot.mmap_size; off += g_boot.mmap_desc_size) {
        if (ndescs >= max_descs) {
            kexec_abort(plan);
            set_err(err, err_cap, "memory map too large for kexec");
            return 0;
        }

        EfiMemDesc d = *(const EfiMemDesc *)(g_boot.mmap + off);
        if (d.attr == KEXEC_ATTR_KERNEL) {
            d.type = EfiConventionalMemory;
            d.attr = 0;
        } else if (d.attr == KEXEC_ATTR_BOOTFILE) {
            for (u32 k = 0; k < n_replaced; k++) {
                if (d.phys_start == replaced_pa[k]) {
                    d.type = EfiConventionalMemory;
                    d.attr = 0;
                    break;
                }
            }
        }

        descs[ndescs++] = d;
    }
    mmap_coalesce_conv(descs, &ndescs);

    /* Build a dedicated 0..4 GB identity-map page table (PML4 + PDPT + 4 PDs = 6 pages)
       and reserve it in new_mmap so the new kernel's mm_init() cannot overwrite the
       active CR3 while allocating its own bitmap and page tables. */
    u8 *kpt = (u8 *)pages_alloc(6, 1);
    if (!kpt) {
        kexec_abort(plan);
        set_err(err, err_cap, "out of memory for kexec page tables");
        return 0;
    }

    plan->kexec_pt = kpt;
    plan->pt_pages = 6;
    {
        u64 *pml4 = (u64 *)(kpt + 0 * PAGE_SIZE);
        u64 *pdpt = (u64 *)(kpt + 1 * PAGE_SIZE);
        pml4[0] = (u64)pdpt | PTE_P | PTE_W;
        for (u64 i = 0; i < 4; i++) {
            u64 *pd = (u64 *)(kpt + (2 + i) * PAGE_SIZE);
            pdpt[i] = (u64)pd | PTE_P | PTE_W;
            for (u64 j = 0; j < 512; j++) {
                pd[j] = (i * 512 + j) * PAGE_2M | PTE_P | PTE_W | PTE_PS;
            }
        }
    }

    int ok = 1;
    ok &= mmap_reserve(descs, &ndescs, max_descs, (u64)base, (u64)base + img_pages * PAGE_SIZE, 1,
                       KEXEC_ATTR_KERNEL);
    ok &= mmap_reserve(descs, &ndescs, max_descs, (u64)nbi, (u64)nbi + bi_pages * PAGE_SIZE,
                       EfiLoaderData, KEXEC_ATTR_KERNEL);
    ok &= mmap_reserve(descs, &ndescs, max_descs, (u64)nm, (u64)nm + KEXEC_MMAP_PAGES * PAGE_SIZE,
                       EfiLoaderData, KEXEC_ATTR_KERNEL);
    ok &= mmap_reserve(descs, &ndescs, max_descs, (u64)kpt, (u64)kpt + 6 * PAGE_SIZE, EfiLoaderData,
                       KEXEC_ATTR_KERNEL);
    for (u32 i = 0; i < plan->n_ov && ok; i++) {
        u64 a = (u64)plan->ov_va[i];
        ok &= mmap_reserve(descs, &ndescs, max_descs, a, a + plan->ov_pages[i] * PAGE_SIZE,
                           EfiLoaderData, KEXEC_ATTR_BOOTFILE);
    }

    if (!ok) {
        kexec_abort(plan);
        set_err(err, err_cap, "memory map overflow reserving kexec ranges");
        return 0;
    }

    nbi->mmap = nm;
    nbi->mmap_size = (u64)ndescs * sizeof(EfiMemDesc);
    nbi->mmap_desc_size = sizeof(EfiMemDesc);

    /* Flush C: before reporting ready so unwritten data is never lost after telling
       the client OK (CORE-4). kexec_commit() still calls fs_sync_freeze() to lock C:. */
    if (fs_mounted()) {
        int sr = fs_sync();
        if (sr != FS_OK) {
            kexec_abort(plan);
            set_err(err, err_cap, "failed to flush C: before reload");
            return 0;
        }
    }

    /* Re-check after sleeping on disk I/O reading/flushing C:. */
    if (gpudev_has_quarantined_ctx()) {
        kexec_abort(plan);
        set_err(err, err_cap,
                "cannot reload while a GPU VMID/context is quarantined (reboot required)");
        return 0;
    }

    if (gpudev_any_active_ctx()) {
        kexec_abort(plan);
        set_err(err, err_cap, "cannot reload while a GPU compute context is active or draining");
        return 0;
    }

    return 1;
}

static void kexec_step(const char *msg) { kprintf("kexec: %s\n", msg); }

static NORETURN void kexec_fallback_reboot(const char *reason, int try_fs_flush)
{
    kprintf("kexec: ABORT (%s) -- falling back to full ACPI reboot\n", reason);

    if (try_fs_flush) {
        int fr = fs_sync_freeze_timeout(3000u);
        kprintf("kexec: fallback C: flush result=%d\n", fr);
    }

    udelay(500000);
    acpi_reboot();
}

NORETURN void kexec_commit(KexecPlan *plan)
{
    /* Migrate to CPU 0 (BSP) so only APs receive INIT IPIs and kmain starts on the BSP. */
    kexec_step("1/10 migrate to BSP");
    sched_set_affinity(g_thread, 1ull);
    while (this_cpu()->index != 0) {
        sched_yield();
    }

    /* Revert modified display timing and restore UEFI GOP scanout FIRST, then switch
       console output to direct GOP + COM1 so every subsequent step is visible on screen
       and serial if hardware stalls. */
    kexec_step("2/10 revert display timing and restore GOP");
    int disp_ok = gpudev_kexec_restore_gop(3000u);
    con_panic();
    con_set_attr(0x0E);
    kexec_step("2/10 GOP restored; direct screen + COM1 logging active");

    if (!disp_ok) {
        kexec_fallback_reboot("display timing revert timed out", 1);
    }

    /* Quiesce GPU rings/VMIDs BEFORE freezing C: so any thread holding a GPU mutex
       while loading firmware from C: can finish without deadlocking. Once quiesced,
       no new GPU context can start. */
    if (gpudev_has_quarantined_ctx()) {
        kexec_fallback_reboot("GPU VMID/context quarantined at commit", 1);
    }

    if (gpudev_any_active_ctx()) {
        kprintf("kexec: active/draining GPU context detected at commit; quiescing engines\n");
    }

    kexec_step("3/10 quiesce GPU engines and VMIDs");

    if (!gpudev_kexec_quiesce(3000u)) {
        kexec_fallback_reboot("GPU engine quiesce failed or timed out", 1);
    }

    /* Programs still run on the other CPUs until cpu_kexec_quiesce(). The flush keeps the
       lock of C:, so none of them can write between it and the end of disk access. */
    kexec_step("4/10 flush and freeze C:");

    int fr = fs_sync_freeze_timeout(5000u);
    if (fr == FS_EBUSY) {
        kexec_fallback_reboot("C: flush timed out waiting for filesystem lock", 0);
    }

    if (fr != FS_OK && fr != FS_ENODEV) {
        kprintf("kexec: flushing C: failed (error %d); continuing reload\n", fr);
    }

    kexec_step("5/10 quiesce audio");
    audio_kexec_quiesce();
    kexec_step("6/10 quiesce xHCI");
    xhci_kexec_quiesce();
    kexec_step("7/10 quiesce Wi-Fi");
    wifi_kexec_quiesce();
    kexec_step("8/10 quiesce Ethernet (alc)");
    alc_kexec_quiesce();
    kexec_step("9/10 quiesce PCI DMA and SMP APs");
    pci_quiesce_dma();
    cpu_kexec_quiesce();
    kexec_step("10/10 switch CR3 and jump to new kernel");
    /* Switch to the reserved 0..4 GB identity-map CR3 (clearing PGE to flush old global TLBs)
       so the new kernel's mm_init() cannot overwrite the active page tables. */
    __writecr4(__readcr4() & ~CR4_PGE);
    __writecr3((u64)plan->kexec_pt);

    typedef void (*KexecEntryFn)(const BootInfo *);
    ((KexecEntryFn)plan->entry_va)(plan->new_bi);
    for (;;) {
        __halt();
    }
}

void kexec_cmd(const char *args)
{
    char path[VFS_PATH], err[128];
    while (*args == ' ' || *args == '\t') {
        args++;
    }
    usize n = 0;
    while (*args && *args != ' ' && *args != '\t' && n + 1 < sizeof path) {
        path[n++] = *args++;
    }
    path[n] = 0;

    if (!path[0]) {
        kstrlcpy(path, "C:\\BOOTX64.EFI", sizeof path);
    }

    KexecPlan plan;
    kprintf("reload: loading %s...\n", path);

    if (!kexec_prepare(path, 1, 0, &plan, err, sizeof err)) {
        kprintf("reload: failed: %s\n", err);
        return;
    }

    if (gpudev_has_quarantined_ctx()) {
        kexec_abort(&plan);
        kprintf("reload: failed: cannot reload while a GPU VMID/context is quarantined (reboot "
                "required)\n");
        return;
    }

    if (gpudev_any_active_ctx()) {
        kexec_abort(&plan);
        kprintf(
            "reload: failed: cannot reload while a GPU compute context is active or draining\n");
        return;
    }

    kprintf("reload: jumping to new kernel at %p (%llu KB, %u boot overlay file(s))...\n",
            (void *)plan.new_base, plan.img_pages * 4ull, plan.n_ov);
    dev_stop();
    kexec_commit(&plan);
}
