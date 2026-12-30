/* nvgpu_vm.c -- NVIDIA GA102 (Ampere) 5-level GMMU Version-2 page tables.
 *
 * 49-bit GPU virtual address space matching Linux vmmgp100.c / vmmtu102.c:
 *   PD3  [48:47] :   4 x  8 B PDEs (4 KB table)
 *   PD2  [46:38] : 512 x  8 B PDEs (4 KB table)
 *   PD1  [37:29] : 512 x  8 B PDEs (4 KB table)
 *   PD0  [28:21] : 256 x 16 B Dual-PDEs (qword[0]=64K LPT, qword[1]=4K SPT)
 *   PT4K [20:12] : 512 x  8 B 4 KB PTEs (4 KB table)
 *
 * All page tables reside in coherent host DMA RAM (SYS_COH + VOL) and are
 * tracked in vm->tables so nvgpu_vm_destroy() frees every page with zero leaks.
 */
#include "nvgpu_int.h"

#define NV_VM_TABLE_TRACK_PAGES \
    ((sizeof(NvGmmuTable) * NV_VM_MAX_TABLES + PAGE_SIZE - 1ull) / PAGE_SIZE)
#define NV_VM_HASH_PAGES ((sizeof(i16) * NV_VM_HASH_BUCKETS + PAGE_SIZE - 1ull) / PAGE_SIZE)

static u32 nv_vm_hash_pa(u64 pa)
{
    u64 k = pa >> 12;
    return (u32)((k ^ (k >> 9) ^ (k >> 18)) & (NV_VM_HASH_BUCKETS - 1u));
}

static u64 nv_pde_sys_coh(u64 pa)
{
    return ((pa & ~0xFFFull) >> NV_PTE_ADDR_SHIFT) | NV_PDE_APER_SYS_COH | NV_PDE_VOLATILE;
}

static u64 nv_pde_vram(u64 vram_off)
{
    return ((vram_off & ~0xFFFull) >> NV_PTE_ADDR_SHIFT) | NV_PDE_APER_VRAM;
}

static u64 nv_pde_pa(u64 pde)
{
    if ((pde & 0x6ull) == 0) {
        return 0;
    }

    return ((pde >> NV_MMU_VER2_PDE_ADDRESS_SYS_SHIFT) & 0x0000000FFFFFFFFFull) << 12;
}

static int nv_pde_is_vram(u64 pde) { return (pde & 0x6ull) == NV_PDE_APER_VRAM; }

static u64 *nv_vm_find_cpu_by_pa(const NvGmmuVm *vm, u64 pa, int is_vram)
{
    if (!pa) {
        return NULL;
    }

    if (vm->pd3.pa == pa && vm->pd3_in_vram == is_vram) {
        return vm->pd3.cpu;
    }

    if (!vm->hash_head) {
        return NULL;
    }

    i16 idx = vm->hash_head[nv_vm_hash_pa(pa)];
    while (idx >= 0) {
        if (vm->tables[idx].pa == pa && (int)vm->tables[idx].is_vram == is_vram) {
            return vm->tables[idx].cpu;
        }

        idx = vm->tables[idx].next_hash;
    }
    return NULL;
}

static u64 *nv_vm_alloc_table_ex(NvGmmuVm *vm, u64 *out_pa, int in_vram)
{
    if (!vm || !vm->tables || !vm->hash_head) {
        return NULL;
    }

    if (vm->ntables >= vm->cap_tables) {
        kprintf("nvgpu: GMMU page table cap reached (%u/%u)\n", vm->ntables, vm->cap_tables);
        return NULL;
    }

    u64 pa = 0;
    u64 *cpu = NULL;

    if (in_vram) {
        if (!g_nv_vram_vis || !g_nv_bar1) {
            return NULL;
        }

        pa = nv_vram_alloc_blk(g_nv_vram_vis, PAGE_SIZE, PAGE_SIZE);
        if (pa == ~0ull || !nv_span_ok(pa, PAGE_SIZE, g_nv_bar1_map_size)) {
            if (pa != ~0ull) {
                nv_vram_free_blk(g_nv_vram_vis, pa);
            }

            return NULL;
        }

        cpu = (u64 *)(g_nv_bar1 + pa);
        memset(cpu, 0, PAGE_SIZE);
    } else {
        cpu = (u64 *)dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &pa);
        if (!cpu) {
            return NULL;
        }
    }

    u32 idx = vm->ntables++;
    u32 b = nv_vm_hash_pa(pa);
    vm->tables[idx].cpu = cpu;
    vm->tables[idx].pa = pa;
    vm->tables[idx].next_hash = vm->hash_head[b];
    vm->tables[idx].is_vram = (u8)(in_vram ? 1u : 0u);
    vm->tables[idx].pad = 0;
    vm->hash_head[b] = (i16)idx;
    *out_pa = pa;
    return cpu;
}

static u64 *nv_vm_alloc_table(NvGmmuVm *vm, u64 *out_pa)
{
    return nv_vm_alloc_table_ex(vm, out_pa, 0);
}

int nvgpu_vm_init_ex(NvGmmuVm *vm, u32 rm_vaspace_handle, int vram_root)
{
    if (!vm) {
        return 0;
    }

    memset(vm, 0, sizeof *vm);

    vm->tables = (NvGmmuTable *)pages_alloc(NV_VM_TABLE_TRACK_PAGES, 1);

    vm->hash_head = (i16 *)pages_alloc(NV_VM_HASH_PAGES, 1);
    if (!vm->tables || !vm->hash_head) {
        if (vm->tables) {
            pages_free(vm->tables, NV_VM_TABLE_TRACK_PAGES);
        }

        if (vm->hash_head) {
            pages_free(vm->hash_head, NV_VM_HASH_PAGES);
        }

        vm->tables = NULL;
        vm->hash_head = NULL;
        return 0;
    }

    for (u32 i = 0; i < NV_VM_HASH_BUCKETS; i++) {
        vm->hash_head[i] = -1;
    }
    vm->cap_tables = NV_VM_MAX_TABLES;

    u64 pa = 0;
    u64 *pd3 = NULL;

    if (vram_root && g_nv_vram_vis && g_nv_bar1) {
        pa = nv_vram_alloc_blk(g_nv_vram_vis, PAGE_SIZE, PAGE_SIZE);
        if (pa == ~0ull || !nv_span_ok(pa, PAGE_SIZE, g_nv_bar1_map_size)) {
            if (pa != ~0ull) {
                nv_vram_free_blk(g_nv_vram_vis, pa);
            }

            goto fail;
        }

        pd3 = (u64 *)(g_nv_bar1 + pa);
        memset(pd3, 0, PAGE_SIZE);
        vm->pd3.cpu = pd3;
        vm->pd3.pa = pa;
        vm->pd3.is_vram = 1;
        vm->pd3_in_vram = 1;

        /* Pre-allocate PD2[0] and PD1[0] in VRAM for GSP-RM COPY_SERVER_RESERVED_PDES. */
        u64 pd2_pa = 0, pd1_pa = 0;
        u64 *pd2 = nv_vm_alloc_table_ex(vm, &pd2_pa, 1);

        u64 *pd1 = pd2 ? nv_vm_alloc_table_ex(vm, &pd1_pa, 1) : NULL;
        if (!pd2 || !pd1) {
            goto fail;
        }

        pd3[0] = nv_pde_vram(pd2_pa);
        pd2[0] = nv_pde_vram(pd1_pa);
        vm->pd2_0_pa = pd2_pa;
        vm->pd1_0_pa = pd1_pa;
        _mm_sfence();
        nv_fb_flush();
    } else {
        pd3 = (u64 *)dma_alloc(1, 1, DMA_HIGH | DMA_ZERO, &pa);
        if (!pd3) {
            goto fail;
        }

        vm->pd3.cpu = pd3;
        vm->pd3.pa = pa;
        vm->pd3.is_vram = 0;
        vm->pd3_in_vram = 0;
    }

    vm->rm_vaspace_handle = rm_vaspace_handle;
    vm->active = 1;
    return 1;

fail:
    nvgpu_vm_destroy(vm);
    return 0;
}

int nvgpu_vm_init(NvGmmuVm *vm, u32 rm_vaspace_handle)
{
    return nvgpu_vm_init_ex(vm, rm_vaspace_handle, 0);
}

void nvgpu_vm_destroy(NvGmmuVm *vm)
{
    if (!vm) {
        return;
    }

    if (vm->tables) {
        for (u32 i = 0; i < vm->ntables; i++) {
            if (!vm->tables[i].cpu) {
                continue;
            }

            if (vm->tables[i].is_vram) {
                if (g_nv_vram_vis) {
                    nv_vram_free_blk(g_nv_vram_vis, vm->tables[i].pa);
                }
            } else {
                dma_free(vm->tables[i].cpu, 1);
            }
        }
        pages_free(vm->tables, NV_VM_TABLE_TRACK_PAGES);
        vm->tables = NULL;
    }

    if (vm->hash_head) {
        pages_free(vm->hash_head, NV_VM_HASH_PAGES);
        vm->hash_head = NULL;
    }

    if (vm->pd3.cpu) {
        if (vm->pd3_in_vram) {
            if (g_nv_vram_vis) {
                nv_vram_free_blk(g_nv_vram_vis, vm->pd3.pa);
            }
        } else {
            dma_free(vm->pd3.cpu, 1);
        }

        vm->pd3.cpu = NULL;
    }

    vm->pd3.pa = 0;
    vm->pd2_0_pa = 0;
    vm->pd1_0_pa = 0;
    vm->pd3_in_vram = 0;
    vm->ntables = 0;
    vm->cap_tables = 0;
    vm->mapped_pages = 0;
    vm->active = 0;
}

/* Walk 5-level GA102 GMMU page tables to the 4 KB PT4K page base covering gpu_va. */
static u64 *nv_vm_walk_pt4k(NvGmmuVm *vm, u64 gpu_va, int create)
{
    if (!vm || !vm->active || !vm->pd3.cpu) {
        return NULL;
    }

    if (gpu_va >= NV_GMMU_VA_LIMIT) {
        return NULL;
    }

    u32 i3 = (u32)((gpu_va >> 47) & 0x3u);
    u32 i2 = (u32)((gpu_va >> 38) & 0x1FFu);
    u32 i1 = (u32)((gpu_va >> 29) & 0x1FFu);
    u32 i0 = (u32)((gpu_va >> 21) & 0xFFu);

    /* Level 3 -> Level 2 */
    u64 e3 = vm->pd3.cpu[i3];

    u64 *pd2 = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e3), nv_pde_is_vram(e3));
    if (!pd2) {
        if (!create || e3 != 0) {
            return NULL;
        }

        u64 pa = 0;

        pd2 = nv_vm_alloc_table(vm, &pa);
        if (!pd2) {
            return NULL;
        }

        vm->pd3.cpu[i3] = nv_pde_sys_coh(pa);
    }

    /* Level 2 -> Level 1 */
    u64 e2 = pd2[i2];

    u64 *pd1 = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e2), nv_pde_is_vram(e2));
    if (!pd1) {
        if (!create || e2 != 0) {
            return NULL;
        }

        u64 pa = 0;

        pd1 = nv_vm_alloc_table(vm, &pa);
        if (!pd1) {
            return NULL;
        }

        pd2[i2] = nv_pde_sys_coh(pa);
    }

    /* Level 1 -> Level 0 (Dual PDE: 256 x 16 bytes) */
    u64 e1 = pd1[i1];

    u64 *pd0 = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e1), nv_pde_is_vram(e1));
    if (!pd0) {
        if (!create || e1 != 0) {
            return NULL;
        }

        u64 pa = 0;

        pd0 = nv_vm_alloc_table(vm, &pa);
        if (!pd0) {
            return NULL;
        }

        pd1[i1] = nv_pde_sys_coh(pa);
    }

    /* Level 0 -> PT4K (qword[2*i0 + 1] is the 4 KB Small Page Table PDE) */
    u64 *spt_pde = &pd0[i0 * 2u + 1u];
    u64 e0 = *spt_pde;

    u64 *pt4k = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e0), nv_pde_is_vram(e0));
    if (!pt4k) {
        if (!create || e0 != 0) {
            return NULL;
        }

        u64 pa = 0;

        pt4k = nv_vm_alloc_table(vm, &pa);
        if (!pt4k) {
            return NULL;
        }

        *spt_pde = nv_pde_sys_coh(pa);
    }

    return pt4k;
}

static u64 nv_make_pte(u64 phys, u64 aper, u8 pte_kind, u32 flags)
{
    if (flags & PETRANV_VM_SPARSE) {
        /* Sparse/PRT PTE: VALID=0, VOL=1 -> reads return 0, writes dropped. */
        return NV_PTE_VOLATILE;
    }

    u64 pte = NV_PTE_VALID | aper;
    pte |= ((phys & ~0xFFFull) >> NV_PTE_ADDR_SHIFT);
    pte |= ((u64)pte_kind << NV_PTE_KIND_SHIFT);

    if (flags & NV_VM_FLAG_PRIV) {
        pte |= NV_PTE_PRIV;
    }

    if (!(flags & PETRANV_VM_WRITE)) {
        pte |= NV_PTE_RO;
    }

    if (flags & PETRANV_VM_VOLATILE) {
        pte |= NV_PTE_VOLATILE;
    }

    if (flags & PETRANV_VM_NO_ATOMICS) {
        pte |= NV_PTE_ATOMIC_DISABLE;
    }

    return pte;
}

static int nv_range_ok(u64 gpu_va, u64 npages)
{
    if (!npages || (gpu_va & 0xFFFull)) {
        return 0;
    }

    if (npages > (NV_GMMU_VA_LIMIT >> 12)) {
        return 0;
    }

    u64 bytes = npages << 12;
    if (gpu_va + bytes < gpu_va || gpu_va + bytes > NV_GMMU_VA_LIMIT) {
        return 0;
    }

    return 1;
}

int nvgpu_vm_map_vram(NvGmmuVm *vm, u64 gpu_va, u64 vram_off, u64 npages, u8 pte_kind, u32 flags)
{
    if (!vm || !vm->active || !nv_range_ok(gpu_va, npages)) {
        return 0;
    }

    if (!(flags & PETRANV_VM_SPARSE) && (vram_off & 0xFFFull)) {
        return 0;
    }

    u64 i = 0;
    while (i < npages) {
        u64 cur_va = gpu_va + (i << 12);

        u64 *pt4k = nv_vm_walk_pt4k(vm, cur_va, 1);
        if (!pt4k) {
            if (i > 0) {
                nvgpu_vm_unmap(vm, gpu_va, i);
            }

            return 0;
        }

        u32 ip = (u32)((cur_va >> 12) & 0x1FFu);

        u64 run = 512ull - (u64)ip;
        if (run > npages - i) {
            run = npages - i;
        }

        for (u64 k = 0; k < run; k++) {
            u64 *slot = &pt4k[ip + (u32)k];
            int was_set = (*slot != 0);
            *slot = nv_make_pte(vram_off + ((i + k) << 12), NV_PTE_APER_VRAM, pte_kind, flags);

            if (!was_set) {
                vm->mapped_pages++;
            }
        }
        i += run;
    }
    _mm_sfence();

    if (vm->pd3_in_vram) {
        nv_fb_flush();
    }

    return 1;
}

int nvgpu_vm_map_sysmem(NvGmmuVm *vm, u64 gpu_va, const u64 *phys_pages, u64 npages, u8 pte_kind,
                        u32 flags)
{
    if (!vm || !vm->active || !phys_pages || !nv_range_ok(gpu_va, npages)) {
        return 0;
    }

    u64 aper = (flags & PETRANV_VM_COHERENT) ? NV_PTE_APER_SYS_COH : NV_PTE_APER_SYS_NCOH;
    u32 eff_flags = flags | ((flags & PETRANV_VM_COHERENT) ? PETRANV_VM_VOLATILE : 0u);

    u64 i = 0;
    while (i < npages) {
        u64 cur_va = gpu_va + (i << 12);

        u64 *pt4k = nv_vm_walk_pt4k(vm, cur_va, 1);
        if (!pt4k) {
            if (i > 0) {
                nvgpu_vm_unmap(vm, gpu_va, i);
            }

            return 0;
        }

        u32 ip = (u32)((cur_va >> 12) & 0x1FFu);

        u64 run = 512ull - (u64)ip;
        if (run > npages - i) {
            run = npages - i;
        }

        for (u64 k = 0; k < run; k++) {
            u64 pa = phys_pages[i + k];
            if (!(flags & PETRANV_VM_SPARSE) && (!pa || (pa & 0xFFFull))) {
                if (i + k > 0) {
                    nvgpu_vm_unmap(vm, gpu_va, i + k);
                }

                return 0;
            }

            u64 *slot = &pt4k[ip + (u32)k];
            int was_set = (*slot != 0);
            *slot = nv_make_pte(pa, aper, pte_kind, eff_flags);

            if (!was_set) {
                vm->mapped_pages++;
            }
        }
        i += run;
    }
    _mm_sfence();

    if (vm->pd3_in_vram) {
        nv_fb_flush();
    }

    return 1;
}

int nvgpu_vm_map_user(NvGmmuVm *vm, u64 gpu_va, u64 *as, u64 user_va, u64 npages, u8 pte_kind,
                      u32 flags)
{
    if (!vm || !vm->active || !nv_range_ok(gpu_va, npages)) {
        return 0;
    }

    if ((user_va & 0xFFFull) || (flags & PETRANV_VM_SPARSE)) {
        return 0;
    }

    u64 aper = (flags & PETRANV_VM_COHERENT) ? NV_PTE_APER_SYS_COH : NV_PTE_APER_SYS_NCOH;
    u32 eff_flags = flags | PETRANV_VM_VOLATILE; /* Host RAM mappings always bypass L2 staleness */

    u64 i = 0;
    while (i < npages) {
        u64 cur_va = gpu_va + (i << 12);

        u64 *pt4k = nv_vm_walk_pt4k(vm, cur_va, 1);
        if (!pt4k) {
            if (i > 0) {
                nvgpu_vm_unmap(vm, gpu_va, i);
            }

            return 0;
        }

        u32 ip = (u32)((cur_va >> 12) & 0x1FFu);

        u64 run = 512ull - (u64)ip;
        if (run > npages - i) {
            run = npages - i;
        }

        for (u64 k = 0; k < run; k++) {
            u64 hpa = vm_virt_to_phys(as, user_va + ((i + k) << 12));
            if (!hpa) {
                if (i + k > 0) {
                    nvgpu_vm_unmap(vm, gpu_va, i + k);
                }

                return 0;
            }

            u64 *slot = &pt4k[ip + (u32)k];
            int was_set = (*slot != 0);
            *slot = nv_make_pte(hpa, aper, pte_kind, eff_flags);

            if (!was_set) {
                vm->mapped_pages++;
            }
        }
        i += run;
    }
    _mm_sfence();

    if (vm->pd3_in_vram) {
        nv_fb_flush();
    }

    return 1;
}

int nvgpu_vm_unmap_ex(NvGmmuVm *vm, u64 gpu_va, u64 npages, u64 *cleared_out)
{
    if (cleared_out) {
        *cleared_out = 0;
    }

    if (!vm || !vm->active || !nv_range_ok(gpu_va, npages)) {
        return 0;
    }

    u64 cleared = 0;
    u64 i = 0;
    while (i < npages) {
        u64 cur_va = gpu_va + (i << 12);
        u32 ip = (u32)((cur_va >> 12) & 0x1FFu);

        u64 run = 512ull - (u64)ip;
        if (run > npages - i) {
            run = npages - i;
        }

        u64 *pt4k = nv_vm_walk_pt4k(vm, cur_va, 0);
        if (pt4k) {
            for (u64 k = 0; k < run; k++) {
                u64 *slot = &pt4k[ip + (u32)k];
                if (*slot) {
                    *slot = 0;
                    cleared++;

                    if (vm->mapped_pages) {
                        vm->mapped_pages--;
                    }
                }
            }
        }

        i += run;
    }

    if (cleared) {
        _mm_sfence();
    }

    if (cleared_out) {
        *cleared_out = cleared;
    }

    return 1;
}

int nvgpu_vm_unmap(NvGmmuVm *vm, u64 gpu_va, u64 npages)
{
    return nvgpu_vm_unmap_ex(vm, gpu_va, npages, NULL);
}

int nvgpu_vm_lookup(const NvGmmuVm *vm, u64 gpu_va, u64 *pte_out)
{
    if (pte_out) {
        *pte_out = 0;
    }

    if (!vm || !vm->active || !vm->pd3.cpu || gpu_va >= NV_GMMU_VA_LIMIT) {
        return 0;
    }

    u32 i3 = (u32)((gpu_va >> 47) & 0x3u);
    u32 i2 = (u32)((gpu_va >> 38) & 0x1FFu);
    u32 i1 = (u32)((gpu_va >> 29) & 0x1FFu);
    u32 i0 = (u32)((gpu_va >> 21) & 0xFFu);
    u32 ip = (u32)((gpu_va >> 12) & 0x1FFu);

    u64 e3 = vm->pd3.cpu[i3];

    const u64 *pd2 = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e3), nv_pde_is_vram(e3));
    if (!pd2) {
        return 0;
    }

    u64 e2 = pd2[i2];

    const u64 *pd1 = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e2), nv_pde_is_vram(e2));
    if (!pd1) {
        return 0;
    }

    u64 e1 = pd1[i1];

    const u64 *pd0 = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e1), nv_pde_is_vram(e1));
    if (!pd0) {
        return 0;
    }

    u64 e0 = pd0[i0 * 2u + 1u];

    const u64 *pt4k = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e0), nv_pde_is_vram(e0));
    if (!pt4k) {
        return 0;
    }

    u64 pte = pt4k[ip];

    if (pte_out) {
        *pte_out = pte;
    }

    return (pte != 0);
}

/* Fast range validation: walk PD3->PT4K once per 2 MB leaf and scan PTEs directly. */
int nvgpu_vm_range_valid(const NvGmmuVm *vm, u64 p0, u64 p1, u64 *bad_va_out, u64 *bad_pte_out)
{
    if (!vm || !vm->active || !vm->pd3.cpu || p0 > p1 || p1 >= NV_GMMU_VA_LIMIT) {
        if (bad_va_out) {
            *bad_va_out = p0;
        }

        if (bad_pte_out) {
            *bad_pte_out = 0;
        }

        return 0;
    }

    u64 p = p0;
    while (p <= p1) {
        u32 i3 = (u32)((p >> 47) & 0x3u);
        u32 i2 = (u32)((p >> 38) & 0x1FFu);
        u32 i1 = (u32)((p >> 29) & 0x1FFu);
        u32 i0 = (u32)((p >> 21) & 0xFFu);

        u64 e3 = vm->pd3.cpu[i3];
        const u64 *pd2 = nv_vm_find_cpu_by_pa(vm, nv_pde_pa(e3), nv_pde_is_vram(e3));
        const u64 *pd1 =
            pd2 ? nv_vm_find_cpu_by_pa(vm, nv_pde_pa(pd2[i2]), nv_pde_is_vram(pd2[i2])) : NULL;
        const u64 *pd0 =
            pd1 ? nv_vm_find_cpu_by_pa(vm, nv_pde_pa(pd1[i1]), nv_pde_is_vram(pd1[i1])) : NULL;

        const u64 *pt4k = pd0 ? nv_vm_find_cpu_by_pa(vm, nv_pde_pa(pd0[i0 * 2u + 1u]),
                                                     nv_pde_is_vram(pd0[i0 * 2u + 1u]))
                              : NULL;
        if (!pt4k) {
            if (bad_va_out) {
                *bad_va_out = p;
            }

            if (bad_pte_out) {
                *bad_pte_out = 0;
            }

            return 0;
        }

        u64 leaf_end = (p & ~((1ull << 21) - 1ull)) + (1ull << 21) - NV_GMMU_PAGE_SIZE;
        u64 seg_end = (p1 < leaf_end) ? p1 : leaf_end;
        u32 ip0 = (u32)((p >> 12) & 0x1FFu);
        u32 ip1 = (u32)((seg_end >> 12) & 0x1FFu);
        for (u32 ip = ip0; ip <= ip1; ip++) {
            u64 pte = pt4k[ip];
            if (!(pte & NV_PTE_VALID)) {
                if (bad_va_out) {
                    *bad_va_out = (p & ~((1ull << 21) - 1ull)) + ((u64)ip << 12);
                }

                if (bad_pte_out) {
                    *bad_pte_out = pte;
                }

                return 0;
            }
        }

        if (seg_end >= NV_GMMU_VA_LIMIT - NV_GMMU_PAGE_SIZE) {
            break;
        }

        p = seg_end + NV_GMMU_PAGE_SIZE;
    }
    return 1;
}

/* Turing/Ampere MMU TLB invalidate via PRI_MMU_INVALIDATE_PDB (vmmtu102.c). */
int nvgpu_vm_flush_tlb(const NvGmmuVm *vm)
{
    if (!vm || !vm->active || !vm->pd3.pa) {
        return 0;
    }

    if (!g_nv_bar0 || !nvgpu_is_live()) {
        return 1;
    }

    /* Aperture bit [1]: 0 = VID_MEM (VRAM), 1 (0x2) = SYS_MEM (coherent host RAM). */
    _mm_sfence();

    if (vm->pd3_in_vram) {
        nv_fb_flush();
    }

    u32 aper = vm->pd3_in_vram ? NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE_PDB_APERTURE_VID_MEM
                               : NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE_PDB_APERTURE_SYS_MEM;
    nv_wr32(NV_PFB_TLB_INV_PDB_LO, ((u32)(vm->pd3.pa >> 8) & ~3u) | aper);
    nv_wr32(NV_PFB_TLB_INV_PDB_HI, (u32)(vm->pd3.pa >> 40));
    nv_wr32(NV_PFB_TLB_INV_TRIGGER, 0x80000001u); /* TRIGGER | PAGE_ALL */

    u64 deadline = time_us() + 2000000ull; /* 2 s per Linux vmmtu102.c */
    while (nv_rd32(NV_PFB_TLB_INV_TRIGGER) & NV_VIRTUAL_FUNCTION_PRIV_MMU_INVALIDATE_TRIGGER_TRUE) {
        if (time_us() >= deadline) {
            kprintf("nvgpu: GMMU TLB flush timeout (pdb=0x%llx)\n", vm->pd3.pa);
            return 0;
        }

        _mm_pause();
    }
    return 1;
}
