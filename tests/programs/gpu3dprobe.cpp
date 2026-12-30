/* gpu3dprobe.cpp -- Ring-3 verification for PetraOS GFX0 + VMID1 + BAR0 WC + MEC0.
 *
 * Verifies the kernel GPU primitives required by Mesa RADV before running full
 * Vulkan workloads on bare-metal AMD RX 6900 XT (Navi 21 / GFX10.3) hardware.
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cmath>

#include "petragpu_abi.h"

typedef int (*FnGpuGetHwInfo)(PetraGpuHwInfoAbi *, uint64_t);
typedef uint64_t (*FnGpuCreateCtx)(void);
typedef uint64_t (*FnGpuCreateVmCtx)(uint64_t);
typedef int (*FnGpuDestroyCtx)(uint64_t);
typedef int (*FnGpuAllocVramEx)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *);
typedef int (*FnGpuFreeVram)(uint64_t, uint64_t);
typedef int (*FnGpuMapVram)(uint64_t, uint64_t, uint64_t, uint64_t *);
typedef int (*FnGpuUnmapVram)(uint64_t, uint64_t);
typedef int (*FnGpuVmMapVram)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef int (*FnGpuVmMapUser)(uint64_t, uint64_t, void *, uint64_t, uint64_t);
typedef int (*FnGpuVmUnmap)(uint64_t, uint64_t, uint64_t);
typedef int (*FnGpuSubmitCs)(uint64_t, uint64_t, const PetraGpuCsIbAbi *, uint64_t, uint64_t *);
typedef int (*FnGpuWaitFence)(uint64_t, uint64_t);
typedef int (*FnGpuMapFence)(uint64_t, uint64_t *);
typedef int (*FnGpuQueryFault)(uint64_t, PetraGpuVmFaultAbi *, uint64_t);
typedef uint64_t (*FnGpuPresentWin)(uint64_t, const PetraGpuPresentAbi *);
typedef HWND(WINAPI *FnCreateWindowExA)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND,
                                        HMENU, HINSTANCE, LPVOID);
typedef BOOL(WINAPI *FnDestroyWindow)(HWND);

/* PM4 Type-3 helpers (matching kernel/gpu/amdgpu.h) */
static inline uint32_t pm4_type3(uint32_t op, uint32_t n_args)
{
    return (3u << 30) | (((n_args - 1u) & 0x3FFFu) << 16) | ((op & 0xFFu) << 8);
}

#define PM4_OP_NOP             0x10u
#define PM4_OP_DISPATCH_DIRECT 0x15u
#define PM4_OP_WRITE_DATA      0x37u
#define PM4_OP_EVENT_WRITE     0x46u
#define PM4_OP_ACQUIRE_MEM     0x58u
#define PM4_OP_SET_SH_REG      0x76u
#define PM4_NOP_SINGLE_DW      0xFFFF1000u
#define PM4_SH_REG_BASE        0x2C00u

#define AMD_COMPUTE_NUM_THREAD_X    0x2E07u
#define AMD_COMPUTE_PGM_LO          0x2E0Cu
#define AMD_COMPUTE_PGM_RSRC1       0x2E12u
#define AMD_COMPUTE_PGM_RSRC3       0x2E28u
#define AMD_COMPUTE_STATIC_SE0      0x2E16u
#define AMD_COMPUTE_STATIC_SE1      0x2E17u
#define AMD_COMPUTE_STATIC_SE2      0x2E19u
#define AMD_COMPUTE_STATIC_SE3      0x2E1Au
#define AMD_COMPUTE_RESOURCE_LIMITS 0x2E15u
#define AMD_COMPUTE_USER_DATA_0     0x2E40u

/* LLVM-verified RDNA 2 (gfx1030) wave32 FP32 Vector Add: C[i] = A[i] + B[i]. */
static const uint32_t k_vecadd_gfx1030[] = {
    0x8F078706u, 0x34020082u, 0x4A020207u, 0xDC308000u, 0x02000001u, 0xDC308000u,
    0x03020001u, 0xBF8C0000u, 0x06040702u, 0xDC718000u, 0x00040201u, 0xBF810000u,
};

/* Mesa ACO-verified RDNA 3 (gfx1103) wave32 FP32 Vector Add: C[i] = A[i] + B[i]. */
static const uint32_t k_vecadd_gfx1103[] = {
    0x84078706u, 0x30020082u, 0x4A020207u, 0xDC520000u, 0x02000001u, 0xDC520000u,
    0x03020001u, 0xBF890000u, 0x06040702u, 0xDC6A4000u, 0x00040201u, 0xBFB00000u,
};

static void fail(const char *msg)
{
    printf("gpu3dprobe: FAIL %s\n", msg);
    fflush(stdout);
    exit(1);
}

static void emit_sh_reg(uint32_t *ib, uint32_t &n, uint32_t reg, const uint32_t *vals, uint32_t cnt)
{
    ib[n++] = pm4_type3(PM4_OP_SET_SH_REG, cnt + 1u);
    ib[n++] = reg - PM4_SH_REG_BASE;
    for (uint32_t i = 0; i < cnt; i++) {
        ib[n++] = vals[i];
    }
}

static void emit_acquire_mem(uint32_t *ib, uint32_t &n, uint32_t gcr)
{
    ib[n++] = pm4_type3(PM4_OP_ACQUIRE_MEM, 7u);
    ib[n++] = 0u;
    ib[n++] = 0xFFFFFFFFu;
    ib[n++] = 0x00FFFFFFu;
    ib[n++] = 0u;
    ib[n++] = 0u;
    ib[n++] = 10u;
    ib[n++] = gcr;
}

static int run_s1_child(const char *mode)
{
    char exe[512] = {};
    char cmd[640] = {};

    DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof(exe));
    if (n == 0 || n >= sizeof(exe)) {
        strcpy(exe, "gpu3dprobe.exe");
    }

    snprintf(cmd, sizeof(cmd), "\"%s\" --s1-child %s", exe, mode);

    STARTUPINFOA si = {};
    si.cb = sizeof(si);

    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return -1;
    }

    DWORD wr = WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 99;

    if (wr == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (wr == WAIT_OBJECT_0) ? (int)code : -2;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "--s1-child")) {
        HMODULE cmod = LoadLibraryA("petragpu.dll");
        if (!cmod) {
            return 2;
        }

        if (!strcmp(argv[2], "vm3")) {
            auto c_vm = (FnGpuCreateVmCtx)GetProcAddress(cmod, "PetraGpuCreateVmContext");

            auto d_ctx = (FnGpuDestroyCtx)GetProcAddress(cmod, "PetraGpuDestroyContext");
            if (!c_vm || !d_ctx) {
                return 3;
            }

            uint64_t v[3] = {};
            for (int i = 0; i < 3; i++) {
                v[i] = c_vm(0);
                if (!v[i]) {
                    for (int j = 0; j < i; j++) {
                        d_ctx(v[j]);
                    }
                    return 4 + i;
                }
            }
            uint64_t extra = c_vm(0);
            int bad = (extra != 0);

            if (extra) {
                d_ctx(extra);
            }

            for (int i = 0; i < 3; i++) {
                d_ctx(v[i]);
            }
            return bad ? 7 : 0;
        }

        bool expect_deny = !strcmp(argv[2], "deny");
        auto create_ctx = (FnGpuCreateCtx)GetProcAddress(cmod, "PetraGpuCreateContext");

        auto destroy_ctx = (FnGpuDestroyCtx)GetProcAddress(cmod, "PetraGpuDestroyContext");
        if (!create_ctx || !destroy_ctx) {
            return 3;
        }

        uint64_t c = create_ctx();

        if (expect_deny) {
            if (c != 0) {
                destroy_ctx(c);
                return 1;
            }

            return 0;
        }

        if (c == 0) {
            return 1;
        }

        destroy_ctx(c);
        return 0;
    }

    bool run_fault_test = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fault-test")) {
            run_fault_test = true;
        }
    }

    HMODULE mod = LoadLibraryA("petragpu.dll");
    if (!mod) {
        fail("LoadLibraryA(petragpu.dll)");
    }

    auto get_hw_info = (FnGpuGetHwInfo)GetProcAddress(mod, "PetraGpuGetHwInfo");
    auto create_ctx = (FnGpuCreateCtx)GetProcAddress(mod, "PetraGpuCreateContext");
    auto create_vm_ctx = (FnGpuCreateVmCtx)GetProcAddress(mod, "PetraGpuCreateVmContext");
    auto destroy_ctx = (FnGpuDestroyCtx)GetProcAddress(mod, "PetraGpuDestroyContext");
    auto alloc_vram_ex = (FnGpuAllocVramEx)GetProcAddress(mod, "PetraGpuAllocVramEx");
    auto free_vram = (FnGpuFreeVram)GetProcAddress(mod, "PetraGpuFreeVram");
    auto map_vram = (FnGpuMapVram)GetProcAddress(mod, "PetraGpuMapVram");
    auto unmap_vram = (FnGpuUnmapVram)GetProcAddress(mod, "PetraGpuUnmapVram");
    auto vm_map_vram = (FnGpuVmMapVram)GetProcAddress(mod, "PetraGpuVmMapVram");
    auto vm_map_user = (FnGpuVmMapUser)GetProcAddress(mod, "PetraGpuVmMapUser");
    auto vm_unmap = (FnGpuVmUnmap)GetProcAddress(mod, "PetraGpuVmUnmap");
    auto submit_cs = (FnGpuSubmitCs)GetProcAddress(mod, "PetraGpuSubmitCs");
    auto wait_fence = (FnGpuWaitFence)GetProcAddress(mod, "PetraGpuWaitFence");
    auto map_fence = (FnGpuMapFence)GetProcAddress(mod, "PetraGpuMapFence");
    auto query_fault = (FnGpuQueryFault)GetProcAddress(mod, "PetraGpuQueryFault");

    if (!get_hw_info || !create_ctx || !create_vm_ctx || !destroy_ctx || !alloc_vram_ex ||
        !free_vram || !map_vram || !unmap_vram || !vm_map_vram || !vm_map_user || !vm_unmap ||
        !submit_cs || !wait_fence || !map_fence || !query_fault) {
        fail("missing petragpu.dll export");
    }

    PetraGpuHwInfoAbi hw = {};
    if (!get_hw_info(&hw, sizeof(hw))) {
        fail("PetraGpuGetHwInfo");
    }

    printf("gpu3dprobe: live=%u PCI=%04x:%04x rev=0x%02x %02x:%02x.%u\n", hw.live, hw.vendor_id,
           hw.device_id, hw.pci_rev, hw.pci_bus, hw.pci_dev, hw.pci_func);
    printf("  VRAM=%llu MB (vis=%llu MB) GTT=%llu MB FB_VA=0x%llx\n",
           (unsigned long long)(hw.vram_size >> 20), (unsigned long long)(hw.vram_vis_size >> 20),
           (unsigned long long)(hw.gart_size >> 20), (unsigned long long)hw.vram_base_va);
    printf("  GB_ADDR_CONFIG=0x%08x RB_DIS=0x%08x USER_RB_DIS=0x%08x\n", hw.gb_addr_config,
           hw.rb_backend_disable, hw.user_rb_backend_disable);
    uint32_t total_cus = 0;
    for (uint32_t se = 0; se < 4; se++) {
        printf("  SE%u CU_MASK: SA0=0x%03x SA1=0x%03x\n", se, hw.cu_bitmap[se][0],
               hw.cu_bitmap[se][1]);
        for (uint32_t sa = 0; sa < 2; sa++) {
            uint32_t m = hw.cu_bitmap[se][sa];
            while (m) {
                total_cus += m & 1u;
                m >>= 1;
            }
        }
    }
    printf("  Total active CUs=%u (L2=%u KB, L3=%u MB)\n", total_cus, hw.l2_cache_size >> 10,
           hw.l3_cache_size_mb);
    fflush(stdout);

    uint64_t ctx = create_vm_ctx(0);
    if (!ctx) {
        fail("PetraGpuCreateVmContext");
    }

    uint64_t fence_uva = 0;

    if (hw.live) {
        if (!map_fence(ctx, &fence_uva) || !fence_uva) {
            fail("PetraGpuMapFence");
        }

        printf("  Fence page mapped at 0x%llx\n", (unsigned long long)fence_uva);
    }

    /* Clear any pre-existing fault before starting tests. */
    PetraGpuVmFaultAbi flt = {};
    if (!query_fault(ctx, &flt, 1)) {
        fail("PetraGpuQueryFault(init)");
    }

    /* Allocate 64 KB CPU-visible VRAM BO and map to CPU + VMID1. */
    uint64_t vram_off = 0;
    if (!alloc_vram_ex(ctx, 65536, 65536, PETRAGPU_ALLOC_VRAM_VIS, &vram_off)) {
        fail("PetraGpuAllocVramEx(VIS)");
    }

    uint64_t vram_cpu_u64 = 0;
    if (!map_vram(ctx, vram_off, 65536, &vram_cpu_u64)) {
        fail("PetraGpuMapVram");
    }

    volatile uint32_t *vram_cpu = (volatile uint32_t *)(uintptr_t)vram_cpu_u64;
    vram_cpu[0] = 0x11111111u;

    vram_cpu[1] = 0x22222222u;
    if (vram_cpu[0] != 0x11111111u || vram_cpu[1] != 0x22222222u) {
        fail("BAR0 WC CPU readback");
    }

    printf("  BAR0 WC VRAM off=0x%llx cpu=0x%llx: OK\n", (unsigned long long)vram_off,
           (unsigned long long)vram_cpu_u64);

    const uint64_t vram_gva = 0x0000001000100000ull;
    const uint64_t ib_gva = 0x0000001000200000ull;
    const uint64_t dst_gva = 0x0000001000300000ull;
    const uint64_t bad_gva = 0x0000001000900000ull;

    if (!vm_map_vram(ctx, vram_gva, vram_off, 65536, PETRAGPU_VM_WRITE | PETRAGPU_VM_EXE)) {
        fail("PetraGpuVmMapVram");
    }

    uint32_t *ib_cpu =
        (uint32_t *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);

    uint32_t *dst_cpu =
        (uint32_t *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!ib_cpu || !dst_cpu) {
        fail("VirtualAlloc");
    }

    memset(ib_cpu, 0, 4096);
    memset(dst_cpu, 0, 4096);

    if (!vm_map_user(ctx, ib_gva, ib_cpu, 4096, PETRAGPU_VM_EXE | PETRAGPU_VM_UC)) {
        fail("PetraGpuVmMapUser(ib)");
    }

    if (!vm_map_user(ctx, dst_gva, dst_cpu, 4096, PETRAGPU_VM_WRITE | PETRAGPU_VM_UC)) {
        fail("PetraGpuVmMapUser(dst)");
    }

    /* Test A: GFX0 VMID1 IB PACKET3_WRITE_DATA to both host GTT and VRAM. */
    {
        uint32_t n = 0;
        /* WRITE_DATA: DST_SEL=5 (TC_L2), WR_CONFIRM=(1<<20), ENGINE_SEL=ME(0) */
        ib_cpu[n++] = pm4_type3(PM4_OP_WRITE_DATA, 5u);
        ib_cpu[n++] = (5u << 8) | (1u << 20);
        ib_cpu[n++] = (uint32_t)dst_gva;
        ib_cpu[n++] = (uint32_t)(dst_gva >> 32);
        ib_cpu[n++] = 0xCAFE1234u;
        ib_cpu[n++] = 0xBEEF5678u;

        ib_cpu[n++] = pm4_type3(PM4_OP_WRITE_DATA, 5u);
        ib_cpu[n++] = (5u << 8) | (1u << 20);
        ib_cpu[n++] = (uint32_t)vram_gva;
        ib_cpu[n++] = (uint32_t)(vram_gva >> 32);
        ib_cpu[n++] = 0x3D6900AAu;
        ib_cpu[n++] = 0x3D6900BBu;

        /* Flush GL2 so CPU BAR0/GTT readback sees VRAM/GTT writes immediately. */
        emit_acquire_mem(ib_cpu, n, (1u << 15) | (1u << 14));
        while (n & 7u) {
            ib_cpu[n++] = PM4_NOP_SINGLE_DW;
        }

        PetraGpuCsIbAbi ib_desc = {ib_gva, n, 0u};

        uint64_t fence = 0;
        if (!submit_cs(ctx, PETRAGPU_RING_GFX, &ib_desc, 1, &fence)) {
            fail("PetraGpuSubmitCs(GFX Test A)");
        }

        if (!wait_fence(ctx, fence)) {
            fail("PetraGpuWaitFence(GFX Test A)");
        }

        if (hw.live) {
            volatile uint64_t *gf =
                (volatile uint64_t *)(uintptr_t)(fence_uva + PETRAGPU_FENCE_GFX_OFF);
            printf("  Test A (GFX0 VMID1 WRITE_DATA): fence=0x%llx host_gfx_seq=%llu\n",
                   (unsigned long long)fence, (unsigned long long)*gf);
            printf("    GTT=[0x%08x 0x%08x] VRAM=[0x%08x 0x%08x]\n", dst_cpu[0], dst_cpu[1],
                   vram_cpu[0], vram_cpu[1]);

            if (dst_cpu[0] != 0xCAFE1234u || dst_cpu[1] != 0xBEEF5678u) {
                fail("Test A GTT mismatch");
            }

            if (vram_cpu[0] != 0x3D6900AAu || vram_cpu[1] != 0x3D6900BBu) {
                fail("Test A VRAM mismatch");
            }

            if (!query_fault(ctx, &flt, 1)) {
                fail("PetraGpuQueryFault(A)");
            }

            if (flt.status) {
                printf("    UNEXPECTED FAULT: status=0x%08x vmid=%u addr=0x%llx\n", flt.status,
                       flt.vmid, (unsigned long long)flt.fault_addr);
                fail("Test A unexpected VM fault");
            }
        }

        printf("  Test A (GFX0 VMID1): PASS\n");
        fflush(stdout);
    }

    /* Test B: MEC0 VMID1 IB Compute Shader (vecadd in VRAM -> GTT buffers). */
    {
        const uint64_t shader_off = 4096;
        const uint64_t shader_gva = vram_gva + shader_off;
        const bool is_gfx11 = hw.gc_ip_ver >= PETRAGPU_IP_VER(11, 0, 0);
        const uint32_t *vecadd_code = is_gfx11 ? k_vecadd_gfx1103 : k_vecadd_gfx1030;
        const size_t vecadd_dw =
            is_gfx11 ? (sizeof(k_vecadd_gfx1103) / 4) : (sizeof(k_vecadd_gfx1030) / 4);
        for (size_t i = 0; i < vecadd_dw; i++) {
            vram_cpu[shader_off / 4 + i] = vecadd_code[i];
        }

        float *A = (float *)(dst_cpu + 0);   /* offset 0    */
        float *B = (float *)(dst_cpu + 64);  /* offset 256  */
        float *C = (float *)(dst_cpu + 128); /* offset 512  */
        for (int i = 0; i < 32; i++) {
            A[i] = (float)(i + 1) * 1.5f;
            B[i] = (float)(32 - i) * 0.25f;
            C[i] = -1.0f;
        }
        uint64_t a_gva = dst_gva + 0;
        uint64_t b_gva = dst_gva + 256;
        uint64_t c_gva = dst_gva + 512;

        uint32_t n = 0;
        /* Invalidate I$/L0/L1/GL2 */
        emit_acquire_mem(ib_cpu, n, 1u | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 14));

        uint32_t se_all = 0xFFFFFFFFu, rlim = 0u, rsrc3 = 0u;
        uint32_t nt[3] = {32u, 1u, 1u};
        uint32_t pgm[2] = {(uint32_t)(shader_gva >> 8), (uint32_t)(shader_gva >> 40)};
        /* rsrc1: VGPRS=1 (8 regs), SGPRS=1 (16 regs), FLOAT_MODE=0xC0 */
        uint32_t rsrc[2] = {(1u << 0) | (1u << 6) | (0xC0u << 12), (6u << 1) | (1u << 7)};
        uint32_t ud[6] = {
            (uint32_t)a_gva,         (uint32_t)(a_gva >> 32), (uint32_t)b_gva,
            (uint32_t)(b_gva >> 32), (uint32_t)c_gva,         (uint32_t)(c_gva >> 32),
        };
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_STATIC_SE0, &se_all, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_STATIC_SE1, &se_all, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_STATIC_SE2, &se_all, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_STATIC_SE3, &se_all, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_PGM_RSRC3, &rsrc3, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_RESOURCE_LIMITS, &rlim, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_NUM_THREAD_X, nt, 3);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_PGM_LO, pgm, 2);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_PGM_RSRC1, rsrc, 2);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_USER_DATA_0, ud, 6);

        ib_cpu[n++] = pm4_type3(PM4_OP_DISPATCH_DIRECT, 4u);
        ib_cpu[n++] = 1u;
        ib_cpu[n++] = 1u;
        ib_cpu[n++] = 1u;
        ib_cpu[n++] = 0x00008005u; /* COMPUTE_SHADER_EN | FORCE_START | CS_W32_EN */

        ib_cpu[n++] = pm4_type3(PM4_OP_EVENT_WRITE, 1u);
        ib_cpu[n++] = 7u | (4u << 8); /* CS_PARTIAL_FLUSH */
        emit_acquire_mem(ib_cpu, n, (1u << 15) | (1u << 14));
        while (n & 7u) {
            ib_cpu[n++] = PM4_NOP_SINGLE_DW;
        }

        PetraGpuCsIbAbi ib_desc = {ib_gva, n, 0u};

        uint64_t fence = 0;
        if (!submit_cs(ctx, PETRAGPU_RING_MEC, &ib_desc, 1, &fence)) {
            fail("PetraGpuSubmitCs(MEC Test B)");
        }

        if (!wait_fence(ctx, fence)) {
            fail("PetraGpuWaitFence(MEC Test B)");
        }

        if (hw.live) {
            int bad = 0;
            for (int i = 0; i < 32; i++) {
                float exp = A[i] + B[i];
                if (fabsf(C[i] - exp) > 1e-5f) {
                    bad++;
                }
            }
            printf(
                "  Test B (MEC0 VMID1 Shader): C[0]=%.2f (exp %.2f) C[31]=%.2f (exp %.2f) bad=%d\n",
                C[0], A[0] + B[0], C[31], A[31] + B[31], bad);

            if (bad) {
                fail("Test B shader output mismatch");
            }

            if (!query_fault(ctx, &flt, 1)) {
                fail("PetraGpuQueryFault(B)");
            }

            if (flt.status) {
                printf("    UNEXPECTED FAULT: status=0x%08x vmid=%u addr=0x%llx\n", flt.status,
                       flt.vmid, (unsigned long long)flt.fault_addr);
                fail("Test B unexpected VM fault");
            }
        }

        printf("  Test B (MEC0 VMID1 Shader): PASS\n");
        fflush(stdout);
    }

    /* Test C: Deliberate unmapped VA store via MEC0 compute shader in VMID1.
       Gated behind --fault-test because an unmapped TCP wave can stall MEC0 until reset. */
    if (hw.live && run_fault_test) {
        const uint64_t shader_gva = vram_gva + 4096;
        uint64_t a_gva = dst_gva + 0;
        uint64_t b_gva = dst_gva + 256;

        uint32_t n = 0;
        emit_acquire_mem(ib_cpu, n, 1u | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 14));

        uint32_t se_all = 0xFFFFFFFFu, rlim = 0u, rsrc3 = 0u;
        uint32_t nt[3] = {32u, 1u, 1u};
        uint32_t pgm[2] = {(uint32_t)(shader_gva >> 8), (uint32_t)(shader_gva >> 40)};
        uint32_t rsrc[2] = {(1u << 0) | (1u << 6) | (0xC0u << 12), (6u << 1) | (1u << 7)};
        uint32_t ud[6] = {
            (uint32_t)a_gva,         (uint32_t)(a_gva >> 32), (uint32_t)b_gva,
            (uint32_t)(b_gva >> 32), (uint32_t)bad_gva,       (uint32_t)(bad_gva >> 32),
        };
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_STATIC_SE0, &se_all, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_STATIC_SE1, &se_all, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_STATIC_SE2, &se_all, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_STATIC_SE3, &se_all, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_PGM_RSRC3, &rsrc3, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_RESOURCE_LIMITS, &rlim, 1);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_NUM_THREAD_X, nt, 3);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_PGM_LO, pgm, 2);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_PGM_RSRC1, rsrc, 2);
        emit_sh_reg(ib_cpu, n, AMD_COMPUTE_USER_DATA_0, ud, 6);

        ib_cpu[n++] = pm4_type3(PM4_OP_DISPATCH_DIRECT, 4u);
        ib_cpu[n++] = 1u;
        ib_cpu[n++] = 1u;
        ib_cpu[n++] = 1u;
        ib_cpu[n++] = 0x00008005u;

        ib_cpu[n++] = pm4_type3(PM4_OP_EVENT_WRITE, 1u);
        ib_cpu[n++] = 7u | (4u << 8); /* CS_PARTIAL_FLUSH */
        emit_acquire_mem(ib_cpu, n, (1u << 15) | (1u << 14));
        while (n & 7u) {
            ib_cpu[n++] = PM4_NOP_SINGLE_DW;
        }

        PetraGpuCsIbAbi ib_desc = {ib_gva, n, 0u};

        uint64_t fence = 0;
        if (!submit_cs(ctx, PETRAGPU_RING_MEC, &ib_desc, 1, &fence)) {
            fail("PetraGpuSubmitCs(MEC Test C)");
        }

        if (!wait_fence(ctx, fence)) {
            fail("PetraGpuWaitFence(MEC Test C)");
        }

        if (!query_fault(ctx, &flt, 1)) {
            fail("PetraGpuQueryFault(C)");
        }

        printf("  Test C (VMID Fault Isolation): status=0x%08x vmid=%u addr=0x%llx (exp 0x%llx)\n",
               flt.status, flt.vmid, (unsigned long long)flt.fault_addr,
               (unsigned long long)bad_gva);

        if (!flt.status || flt.vmid < 1u || flt.vmid > 7u || flt.fault_addr != bad_gva) {
            fail("Test C VM fault mismatch");
        }

        printf("  Test C (VMID Fault Isolation): PASS\n");
        fflush(stdout);

        /* Test D: Repeat GFX0 VMID1 WRITE_DATA after Test C to prove GFX0 survived cleanly. */
        n = 0;
        ib_cpu[n++] = pm4_type3(PM4_OP_WRITE_DATA, 5u);
        ib_cpu[n++] = (5u << 8) | (1u << 20);
        ib_cpu[n++] = (uint32_t)dst_gva;
        ib_cpu[n++] = (uint32_t)(dst_gva >> 32);
        ib_cpu[n++] = 0xD00DFEEDu;
        ib_cpu[n++] = 0x1234ABCDu;
        emit_acquire_mem(ib_cpu, n, (1u << 15) | (1u << 14));
        while (n & 7u) {
            ib_cpu[n++] = PM4_NOP_SINGLE_DW;
        }

        PetraGpuCsIbAbi ib_d = {ib_gva, n, 0u};

        fence = 0;
        if (!submit_cs(ctx, PETRAGPU_RING_GFX, &ib_d, 1, &fence)) {
            fail("PetraGpuSubmitCs(GFX Test D)");
        }

        if (!wait_fence(ctx, fence)) {
            fail("PetraGpuWaitFence(GFX Test D)");
        }

        if (dst_cpu[0] != 0xD00DFEEDu || dst_cpu[1] != 0x1234ABCDu) {
            fail("Test D post-fault GFX0 mismatch");
        }

        if (!query_fault(ctx, &flt, 1) || flt.status) {
            fail("Test D unexpected VM fault");
        }

        printf("  Test D (Post-Fault GFX0 Health): PASS\n");
        fflush(stdout);
    }

    /* Test E: PetraGpuPresentWindow ABI & validation check with a real hidden Win32 window. */
    {
        auto present_win = (FnGpuPresentWin)GetProcAddress(mod, "PetraGpuPresentWindow");
        if (!present_win) {
            fail("missing PetraGpuPresentWindow export");
        }

        HMODULE u32 = LoadLibraryA("user32.dll");
        if (!u32) {
            fail("Test E LoadLibraryA(user32.dll)");
        }

        auto create_win = (FnCreateWindowExA)GetProcAddress(u32, "CreateWindowExA");

        auto destroy_win = (FnDestroyWindow)GetProcAddress(u32, "DestroyWindow");
        if (!create_win || !destroy_win) {
            fail("Test E missing user32 window exports");
        }

        HWND hwnd = create_win(0, "STATIC", "gpu3dprobe", WS_POPUP, 0, 0, 64, 64, NULL, NULL,
                               GetModuleHandleA(NULL), NULL);
        if (!hwnd) {
            fail("Test E CreateWindowExA(STATIC)");
        }

        PetraGpuPresentAbi p = {};
        p.size = sizeof(p);
        p.flags = PETRAGPU_PRESENT_QUERY;
        p.hwnd = 0;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted null HWND query");
        }

        p.hwnd = 0xDEADBEEFull;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted unowned HWND query");
        }

        p.hwnd = (uint64_t)(uintptr_t)hwnd;
        p.size = sizeof(p) - 4u;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted short size query");
        }

        p.size = sizeof(p);

        uint64_t q = present_win(ctx, &p);
        if (!hw.live && q != 0) {
            fail("Test E non-live QUERY returned non-zero");
        }

        /* Present validation checks (flags = 0). */
        p.flags = 0;
        p.width = 64;
        p.height = 64;
        p.pitch_bytes = 256;
        p.vram_off = vram_off;

        p.hwnd = 0;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted null HWND present");
        }

        p.hwnd = 0xDEADBEEFull;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted unowned HWND present");
        }

        p.hwnd = (uint64_t)(uintptr_t)hwnd;
        p.size = sizeof(p) - 4u;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted bad size present");
        }

        p.size = sizeof(p);

        /* Integer overflow in height * pitch_bytes and vram_off + bytes wraparound. */
        p.width = 64;
        p.height = 0x40000001u;
        p.pitch_bytes = 256;
        p.vram_off = vram_off;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted height*pitch overflow");
        }

        p.width = 64;
        p.height = 64;
        p.pitch_bytes = 256;
        p.vram_off = 0xFFFFFFFFFFFFF000ull;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted vram_off wraparound");
        }

        /* Out-of-bounds vram_off (past 64 KB allocation and unowned offset). */
        p.vram_off = vram_off + 65536ull;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted out-of-bounds vram_off");
        }

        p.width = 256;
        p.height = 256;
        p.pitch_bytes = 1024;
        p.vram_off = vram_off;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted surface exceeding VRAM alloc");
        }

        /* Invalid gfx_fence values: MEC0 fence flag and unissued future GFX0 fence. */
        p.width = 64;
        p.height = 64;
        p.pitch_bytes = 256;
        p.vram_off = vram_off;
        p.gfx_fence = PETRAGPU_FENCE_MEC_FLAG | 1ull;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted MEC fence in gfx_fence");
        }

        p.gfx_fence = PETRAGPU_FENCE_GFX_FLAG | 0xFFFFFFull;

        if (present_win(ctx, &p) != 0) {
            fail("Test E accepted unissued future gfx_fence");
        }

        p.gfx_fence = 0;

        destroy_win(hwnd);
        printf("  Test E (PresentWindow ABI, query=%llu): PASS\n", (unsigned long long)q);
        fflush(stdout);
    }

    if (!vm_unmap(ctx, ib_gva, 4096)) {
        fail("vm_unmap(ib)");
    }

    if (!vm_unmap(ctx, dst_gva, 4096)) {
        fail("vm_unmap(dst)");
    }

    if (!vm_unmap(ctx, vram_gva, 65536)) {
        fail("vm_unmap(vram)");
    }

    if (!unmap_vram(ctx, vram_cpu_u64)) {
        fail("unmap_vram");
    }

    if (!free_vram(ctx, vram_off)) {
        fail("free_vram");
    }

    if (!destroy_ctx(ctx)) {
        fail("destroy_ctx");
    }

    VirtualFree(ib_cpu, 0, MEM_RELEASE);
    VirtualFree(dst_cpu, 0, MEM_RELEASE);

    /* Test F: S1 multi-process VMID 0 exclusivity check (both directions). */
    {
        uint64_t ctx0 = create_ctx();
        if (!ctx0) {
            fail("Test F PetraGpuCreateContext(parent)");
        }

        int rc_deny = run_s1_child("deny");

        if (!destroy_ctx(ctx0)) {
            fail("Test F PetraGpuDestroyContext(parent)");
        }

        if (rc_deny != 0) {
            printf("  Test F: --s1-child deny exited %d\n", rc_deny);
            fail("Test F second process was not denied VMID 0");
        }

        int rc_allow = run_s1_child("allow");
        if (rc_allow != 0) {
            printf("  Test F: --s1-child allow exited %d\n", rc_allow);
            fail("Test F child could not acquire VMID 0 after parent closed");
        }

        /* Reverse S1: while parent holds a VMID 1..7 context, child VMID 0 must be denied. */
        uint64_t vm_ctx = create_vm_ctx(0);
        if (!vm_ctx) {
            fail("Test F PetraGpuCreateVmContext(parent)");
        }

        int rc_rev_deny = run_s1_child("deny");

        if (!destroy_ctx(vm_ctx)) {
            fail("Test F PetraGpuDestroyContext(vm parent)");
        }

        if (rc_rev_deny != 0) {
            printf("  Test F: reverse --s1-child deny exited %d\n", rc_rev_deny);
            fail("Test F VMID 0 was not denied while VMID 1..7 context active");
        }

        int rc_rev_allow = run_s1_child("allow");
        if (rc_rev_allow != 0) {
            printf("  Test F: reverse --s1-child allow exited %d\n", rc_rev_allow);
            fail("Test F child could not acquire VMID 0 after VMID 1..7 closed");
        }

        printf("  Test F (S1 VMID0 Exclusivity): PASS\n");
        fflush(stdout);
    }

    /* Test G: Multi-VMID 1..7 pool + per-process cap (4 per process, 7 system-wide). */
    {
        uint64_t vms[4] = {};
        for (int i = 0; i < 4; i++) {
            vms[i] = create_vm_ctx(0);
            if (!vms[i]) {
                for (int j = 0; j < i; j++) {
                    destroy_ctx(vms[j]);
                }
                fail("Test G PetraGpuCreateVmContext(1..4) failed");
            }
        }

        /* 5th VM context in the same process must hit the per-process cap (GPUSYS-6). */
        uint64_t vm5 = create_vm_ctx(0);
        if (vm5 != 0) {
            destroy_ctx(vm5);
            for (int i = 0; i < 4; i++) {
                destroy_ctx(vms[i]);
            }
            fail("Test G 5th VM context in one process unexpectedly succeeded");
        }

        /* Child process must be able to take the remaining 3 VMIDs (5..7) and fail on 8th. */
        int rc_vm3 = run_s1_child("vm3");
        for (int i = 0; i < 4; i++) {
            if (!destroy_ctx(vms[i])) {
                fail("Test G PetraGpuDestroyContext(1..4) failed");
            }
        }

        if (rc_vm3 != 0) {
            printf("  Test G: --s1-child vm3 exited %d\n", rc_vm3);
            fail("Test G child multi-VMID pool check failed");
        }

        uint64_t vm_re = create_vm_ctx(0);
        if (!vm_re) {
            fail("Test G PetraGpuCreateVmContext(reacquire) failed");
        }

        if (!destroy_ctx(vm_re)) {
            fail("Test G PetraGpuDestroyContext(reacquire) failed");
        }

        printf("  Test G (Multi-VMID 1..7 Pool): PASS\n");
        fflush(stdout);
    }

    /* Test H: VK_ICD_FILENAMES fallback check (M7). */
    {
        char icd[512] = {};

        DWORD n = GetEnvironmentVariableA("VK_ICD_FILENAMES", icd, (DWORD)sizeof(icd));
        if (n == 0 || n >= sizeof(icd)) {
            fail("Test H VK_ICD_FILENAMES missing");
        }

        const char *lvp = strstr(icd, "lvp_icd.x86_64.json");
        if (!lvp) {
            fail("Test H VK_ICD_FILENAMES missing lvp_icd.x86_64.json");
        }

        if (hw.live && GetFileAttributesA("C:\\PetraOS\\system\\vulkan_radeon.dll") !=
                           INVALID_FILE_ATTRIBUTES) {
            const char *radv = strstr(icd, "radeon_icd.x86_64.json");
            if (!radv || radv >= lvp) {
                fail("Test H live GPU VK_ICD_FILENAMES must list radeon_icd before lvp_icd");
            }
        }

        printf("  Test H (VK_ICD_FILENAMES): PASS\n");
        fflush(stdout);
    }

    printf("gpu3dprobe: ALL PASS\n");
    fflush(stdout);
    return 0;
}
