/* petrallm_main.cpp -- entry point of petrallm.exe.
 *
 * tools\targets.py compiles petrallm.cpp twice: petrallm_avx2.obj with /arch:AVX2 (namespace
 * pllm_avx2; the compiler may use AVX2, FMA, F16C, BMI1, BMI2, LZCNT and MOVBE anywhere in it)
 * and petrallm.obj without /arch (namespace pllm_base; SSE2 code generation, its hand-written AVX2
 * kernels run only after the CPUID checks). This file is compiled without /arch. main() calls the
 * AVX2 copy only when the CPU and the OS support the x86-64-v3 feature set and --baseline-code is
 * not given; any other CPU (for example QEMU -cpu qemu64) runs the baseline copy.
 *
 * petrallm.obj is linked before petrallm_avx2.obj, so the linker keeps the baseline copies of the
 * C++ library functions that both objects instantiate.
 */
#include <intrin.h>
#include <cstdint>
#include <cstring>

/* x86-64-v3: AVX, AVX2, FMA, F16C, BMI1, BMI2, LZCNT, MOVBE, with the YMM state enabled by the OS.
   avx2_fma: AVX + AVX2 + FMA with the YMM state enabled. f16c: F16C with the XMM state enabled.
   Returns the x86-64-v3 result. */
bool petrallm_cpu_caps(bool &avx2_fma, bool &f16c)
{
    avx2_fma = false;
    f16c = false;
    int r[4] = {};
    __cpuid(r, 0);

    int max_leaf = r[0];
    if (max_leaf < 1) {
        return false;
    }

    __cpuid(r, 1);
    uint32_t ecx1 = (uint32_t)r[2];
    bool fma = (ecx1 >> 12) & 1u;
    bool movbe = (ecx1 >> 22) & 1u;
    bool osxsave = (ecx1 >> 27) & 1u;
    bool avx = (ecx1 >> 28) & 1u;
    bool has_f16c = (ecx1 >> 29) & 1u;

    if (!osxsave) {
        return false;
    }

    uint64_t xcr0 = _xgetbv(0);
    bool os_xmm = (xcr0 & 0x2u) != 0;
    bool os_ymm = (xcr0 & 0x6u) == 0x6u;
    f16c = has_f16c && os_xmm;
    bool avx2 = false, bmi1 = false, bmi2 = false;

    if (max_leaf >= 7) {
        __cpuidex(r, 7, 0);
        uint32_t ebx7 = (uint32_t)r[1];
        bmi1 = (ebx7 >> 3) & 1u;
        avx2 = (ebx7 >> 5) & 1u;
        bmi2 = (ebx7 >> 8) & 1u;
    }

    avx2_fma = avx && fma && avx2 && os_ymm;
    bool lzcnt = false;
    __cpuid(r, (int)0x80000000u);

    if ((uint32_t)r[0] >= 0x80000001u) {
        __cpuid(r, (int)0x80000001u);
        lzcnt = ((uint32_t)r[2] >> 5) & 1u;
    }

    return avx2_fma && has_f16c && bmi1 && bmi2 && lzcnt && movbe;
}

namespace pllm_avx2
{
int petrallm_main(int argc, char **argv);
}
namespace pllm_base
{
int petrallm_main(int argc, char **argv);
}

int main(int argc, char **argv)
{
    bool avx2_fma = false, f16c = false, baseline = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--baseline-code") == 0) {
            baseline = true;
        }
    }

    if (!baseline && petrallm_cpu_caps(avx2_fma, f16c)) {
        return pllm_avx2::petrallm_main(argc, argv);
    }

    return pllm_base::petrallm_main(argc, argv);
}
