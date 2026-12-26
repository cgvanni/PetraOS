/* kexec.h -- hot kernel reload (reload [C:\BOOTX64.EFI]).
 *
 * Loads a new PE32+ BOOTX64.EFI into identity-mapped RAM below 4 GB,
 * applies base relocations, optionally overlays updated boot files from
 * C:\PetraOS\kexec\ onto the boot ramdisk, updates the UEFI memory map so previous
 * kexec allocations are reclaimed, quiesces PCIe DMA and APs, and jumps
 * directly into the new kernel without UEFI or BIOS POST.
 */
#pragma once
#include "kernel.h"

typedef struct KexecPlan {
    u8       *new_base;
    u64       img_pages;
    u64       entry_va;
    BootInfo *new_bi;
    u64       bi_pages;
    u8       *new_mmap;
    u64       mmap_pages;
    u8       *kexec_pt;             /* 6 pages: reserved 0..4 GB identity PML4/PDPT/4xPD */
    u64       pt_pages;
    u32       n_ov;
    u8       *ov_va[MAX_FILES];
    u64       ov_pages[MAX_FILES];
} KexecPlan;

/* Validate and prepare a hot reload from `path` (default C:\BOOTX64.EFI).
   Returns 1 on success (caller must then call kexec_commit or kexec_abort),
   0 on failure with reason written to err[err_cap]. */
int kexec_prepare(const char *path, int overlay_boot, int keep_dev,
                  KexecPlan *plan, char *err, usize err_cap);
void kexec_abort(KexecPlan *plan);
NORETURN void kexec_commit(KexecPlan *plan);

void kexec_cmd(const char *args);   /* shell command "reload [path]" */
