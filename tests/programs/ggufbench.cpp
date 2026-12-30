/* ggufbench.cpp -- Real GGUF v3 parser + GGML Q4_0 / Q8_0 quantized sparse
 * MoE (Top-2 of 8 Experts) AVX2 forward pass + end-to-end petragpu.dll Ring-3
 * test (VRAM alloc, DMA host pinning + VirtualFree guard, SDMA 5.2 submit).
 *
 * Usage:
 *   ggufbench                     -> run petragpu test + synthetic GGUF MoE benchmark (in RAM or
 * C:) ggufbench <path.gguf>         -> if file exists, inspect real GGUF v3 metadata & tensors;
 *                                    otherwise write synthetic MoE GGUF v3 there, mmap & benchmark
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <immintrin.h>
#include <intrin.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <thread>
#include <algorithm>
#include <chrono>

/* ------------------------------------------- petragpu.dll Ring-3 ABI */

#include "petragpu_abi.h"

typedef int (*FnGpuGetInfo)(PetraGpuInfoAbi *, uint64_t);
typedef uint64_t (*FnGpuCreateCtx)(void);
typedef int (*FnGpuDestroyCtx)(uint64_t);
typedef int (*FnGpuAllocVram)(uint64_t, uint64_t, uint64_t, uint64_t *);
typedef int (*FnGpuFreeVram)(uint64_t, uint64_t);
typedef int (*FnGpuPinHost)(uint64_t, void *, uint64_t, uint64_t *);
typedef int (*FnGpuUnpinHost)(uint64_t, uint64_t);
typedef int (*FnGpuSubmitCopy)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t *);
typedef int (*FnGpuSubmitDispatch)(uint64_t, const PetraGpuDispatchAbi *, uint64_t *);
typedef int (*FnGpuWaitFence)(uint64_t, uint64_t);

/* LLVM-verified RDNA 2 (gfx1030) wave32 FP32 Vector Add: C[i] = A[i] + B[i]. */
static const uint32_t k_r3_vecadd_gfx1030[] = {
    0x8F078706u, 0x34020082u, 0x4A020207u, 0xDC308000u, 0x02000001u, 0xDC308000u,
    0x03020001u, 0xBF8C0000u, 0x06040702u, 0xDC718000u, 0x00040201u, 0xBF810000u,
};

static void die(const char *msg)
{
    printf("ggufbench: FAIL %s (err %lu)\n", msg, GetLastError());
    fflush(stdout);
    exit(1);
}

static void test_petragpu()
{
    HMODULE mod = LoadLibraryA("petragpu.dll");
    if (!mod) {
        printf(
            "ggufbench: petragpu.dll not present (running on Windows?), skipping GPU API test\n");
        return;
    }

    auto get_info = (FnGpuGetInfo)GetProcAddress(mod, "PetraGpuGetInfo");
    auto create_ctx = (FnGpuCreateCtx)GetProcAddress(mod, "PetraGpuCreateContext");
    auto destroy_ctx = (FnGpuDestroyCtx)GetProcAddress(mod, "PetraGpuDestroyContext");
    auto alloc_vram = (FnGpuAllocVram)GetProcAddress(mod, "PetraGpuAllocVram");
    auto free_vram = (FnGpuFreeVram)GetProcAddress(mod, "PetraGpuFreeVram");
    auto pin_host = (FnGpuPinHost)GetProcAddress(mod, "PetraGpuPinHost");
    auto unpin_host = (FnGpuUnpinHost)GetProcAddress(mod, "PetraGpuUnpinHost");
    auto submit_copy = (FnGpuSubmitCopy)GetProcAddress(mod, "PetraGpuSubmitCopy");
    auto submit_dispatch = (FnGpuSubmitDispatch)GetProcAddress(mod, "PetraGpuSubmitDispatch");

    auto wait_fence = (FnGpuWaitFence)GetProcAddress(mod, "PetraGpuWaitFence");
    if (!get_info || !create_ctx || !destroy_ctx || !alloc_vram || !free_vram || !pin_host ||
        !unpin_host || !submit_copy || !submit_dispatch || !wait_fence) {
        die("missing petragpu.dll export");
    }

    PetraGpuInfoAbi info = {};
    if (!get_info(&info, sizeof(info))) {
        die("PetraGpuGetInfo");
    }

    printf("ggufbench: GPU \"%s\" (hw=%u, VRAM=%llu MB)\n", info.name, info.present,
           (unsigned long long)(info.vram_size >> 20));

    uint64_t ctx = create_ctx();
    if (!ctx) {
        die("PetraGpuCreateContext");
    }

    uint64_t vram_va = 0;
    if (!alloc_vram(ctx, 4u << 20, 2u << 20, &vram_va) || !vram_va) {
        die("PetraGpuAllocVram");
    }

    /* Layout in 1 MB Ring-3 pinned buffer & 4 MB VRAM:
       +0x00000: shader (4 KB)
       +0x01000: A (256 KB = 65536 floats)
       +0x41000: B (256 KB = 65536 floats)
       +0x81000: C (256 KB = 65536 floats) */
    const size_t n_elems = 65536;
    const size_t vec_sz = n_elems * sizeof(float);
    const size_t off_a = 4096;
    const size_t off_b = off_a + vec_sz;
    const size_t off_c = off_b + vec_sz;
    const size_t host_sz = off_c + vec_sz;

    uint8_t *host =
        (uint8_t *)VirtualAlloc(nullptr, host_sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!host) {
        die("VirtualAlloc host buffer");
    }

    memset(host, 0, host_sz);
    memcpy(host, k_r3_vecadd_gfx1030, sizeof(k_r3_vecadd_gfx1030));
    float *hA = (float *)(host + off_a);
    float *hB = (float *)(host + off_b);
    float *hC = (float *)(host + off_c);
    for (size_t i = 0; i < n_elems; i++) {
        hA[i] = (float)((i & 255u) + 1u) * 0.25f;
        hB[i] = (float)(((i * 7u) & 255u) + 1u) * 0.5f;
        hC[i] = -1.0f;
    }

    uint64_t host_gva = 0;
    if (!pin_host(ctx, host, host_sz, &host_gva) || !host_gva) {
        die("PetraGpuPinHost");
    }

    /* Verify VirtualFree is blocked while DMA pin is active (ERROR_BUSY = 170). */
    if (VirtualFree(host, 0, MEM_RELEASE)) {
        die("VirtualFree succeeded on DMA-pinned buffer!");
    }

    if (GetLastError() != 170) {
        die("expected ERROR_BUSY (170) from VirtualFree on pinned buffer");
    }

    /* Upload shader + A + B from Ring-3 user RAM to RX 6900 XT VRAM via live SDMA 5.2! */
    uint64_t f_h2d = 0;
    if (!submit_copy(ctx, vram_va, host_gva, off_c, &f_h2d) || !f_h2d) {
        die("PetraGpuSubmitCopy H2D");
    }

    if (!wait_fence(ctx, f_h2d)) {
        die("PetraGpuWaitFence H2D");
    }

    /* Dispatch Ring-3 gfx1030 FP32 Vector Add compute shader on live MEC1 hardware! */
    PetraGpuDispatchAbi disp = {};
    disp.shader_va = vram_va;
    disp.rsrc1 = (1u << 29) | (1u << 30) | (1u << 31);
    disp.rsrc2 = (6u << 1) | (1u << 7); /* USER_SGPR=6 | TGID_X_EN */
    disp.local_x = 32;
    disp.local_y = 1;
    disp.local_z = 1;
    disp.grid_x = (uint32_t)(n_elems / 32);
    disp.grid_y = 1;
    disp.grid_z = 1;
    disp.num_user_sgprs = 6;
    uint64_t vA = vram_va + off_a, vB = vram_va + off_b, vC = vram_va + off_c;
    disp.user_sgprs[0] = (uint32_t)vA;
    disp.user_sgprs[1] = (uint32_t)(vA >> 32);
    disp.user_sgprs[2] = (uint32_t)vB;
    disp.user_sgprs[3] = (uint32_t)(vB >> 32);
    disp.user_sgprs[4] = (uint32_t)vC;
    disp.user_sgprs[5] = (uint32_t)(vC >> 32);

    uint64_t f_cs = 0;
    if (!submit_dispatch(ctx, &disp, &f_cs) || !f_cs) {
        die("PetraGpuSubmitDispatch");
    }

    if (!wait_fence(ctx, f_cs)) {
        die("PetraGpuWaitFence CS");
    }

    /* Read back C from VRAM -> Ring-3 user RAM via live SDMA 5.2 D2H! */
    uint64_t f_d2h = 0;
    if (!submit_copy(ctx, host_gva + off_c, vC, vec_sz, &f_d2h) || !f_d2h) {
        die("PetraGpuSubmitCopy D2H");
    }

    if (!wait_fence(ctx, f_d2h)) {
        die("PetraGpuWaitFence D2H");
    }

    if (info.present) {
        size_t bad = 0;
        for (size_t i = 0; i < n_elems; i++) {
            if (hC[i] != hA[i] + hB[i]) {
                bad++;
            }
        }
        printf("ggufbench: Ring-3 LIVE RX 6900 XT compute (65536 FP32 add): %s (bad=%zu, C[0]=%.3f "
               "C[65535]=%.3f)\n",
               bad == 0 ? "PASS" : "FAIL", bad, hC[0], hC[n_elems - 1]);

        if (bad) {
            die("Ring-3 GPU compute mismatch");
        }
    }

    if (!unpin_host(ctx, host_gva)) {
        die("PetraGpuUnpinHost");
    }

    if (!VirtualFree(host, 0, MEM_RELEASE)) {
        die("VirtualFree after unpin");
    }

    if (!free_vram(ctx, vram_va)) {
        die("PetraGpuFreeVram");
    }

    if (!destroy_ctx(ctx)) {
        die("PetraGpuDestroyContext");
    }

    printf("ggufbench: petragpu.dll (VRAM alloc, DMA pin + VirtualFree guard, SDMA5.2 copy, MEC1 "
           "dispatch) ok\n");
}

/* ------------------------------------------- FP16 & GGML Q4_0 / Q8_0 */

static uint16_t f32_to_f16(float f)
{
    uint32_t x;
    memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int exp = (int)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;

    if (exp <= 0) {
        return (uint16_t)sign;
    }

    if (exp >= 31) {
        return (uint16_t)(sign | 0x7C00u);
    }

    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static float f16_to_f32(uint16_t h)
{
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t f;

    if (exp == 0) {
        if (mant == 0) {
            f = sign;
        } else {
            float v = (float)mant * (1.0f / (1u << 24));
            return (h & 0x8000u) ? -v : v;
        }
    } else if (exp == 31) {
        f = sign | 0x7F800000u | (mant << 13);
    } else {
        f = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }

    float out;
    memcpy(&out, &f, 4);
    return out;
}

#pragma pack(push, 1)
struct BlockQ4_0 {
    uint16_t d;     /* fp16 scale */
    uint8_t qs[16]; /* 32 x 4-bit unsigned [0..15], bias -8 */
};
struct BlockQ8_0 {
    uint16_t d;    /* fp16 scale */
    int8_t qs[32]; /* 32 x int8 [-127..127] */
};
#pragma pack(pop)

static_assert(sizeof(BlockQ4_0) == 18, "BlockQ4_0 must be 18 bytes");
static_assert(sizeof(BlockQ8_0) == 34, "BlockQ8_0 must be 34 bytes");

static void quantize_q4_0(const float *src, BlockQ4_0 *dst, int n)
{
    for (int b = 0; b < n / 32; b++) {
        const float *x = src + b * 32;
        float amax = 0.0f;
        for (int i = 0; i < 32; i++) {
            float a = fabsf(x[i]);
            if (a > amax) {
                amax = a;
            }
        }
        float d = amax / 7.0f;
        float id = d > 0.0f ? 1.0f / d : 0.0f;
        dst[b].d = f32_to_f16(d);
        for (int j = 0; j < 16; j++) {
            int v0 = (int)roundf(x[j] * id) + 8;
            int v1 = (int)roundf(x[j + 16] * id) + 8;

            if (v0 < 0) {
                v0 = 0;
            }

            if (v0 > 15) {
                v0 = 15;
            }

            if (v1 < 0) {
                v1 = 0;
            }

            if (v1 > 15) {
                v1 = 15;
            }

            dst[b].qs[j] = (uint8_t)((v0 & 0xF) | ((v1 & 0xF) << 4));
        }
    }
}

static void quantize_q8_0(const float *src, BlockQ8_0 *dst, int n)
{
    for (int b = 0; b < n / 32; b++) {
        const float *x = src + b * 32;
        float amax = 0.0f;
        for (int i = 0; i < 32; i++) {
            float a = fabsf(x[i]);
            if (a > amax) {
                amax = a;
            }
        }
        float d = amax / 127.0f;
        float id = d > 0.0f ? 1.0f / d : 0.0f;
        dst[b].d = f32_to_f16(d);
        for (int i = 0; i < 32; i++) {
            int v = (int)roundf(x[i] * id);
            if (v < -127) {
                v = -127;
            }

            if (v > 127) {
                v = 127;
            }

            dst[b].qs[i] = (int8_t)v;
        }
    }
}

static float dot_q4_0_q8_0_scalar(const BlockQ4_0 *w, const BlockQ8_0 *x, int nblocks)
{
    float sum = 0.0f;
    for (int b = 0; b < nblocks; b++) {
        float scale = f16_to_f32(w[b].d) * f16_to_f32(x[b].d);
        int32_t isum = 0;
        for (int j = 0; j < 16; j++) {
            int q0 = (int)(w[b].qs[j] & 0x0Fu) - 8;
            int q1 = (int)(w[b].qs[j] >> 4) - 8;
            isum += q0 * x[b].qs[j] + q1 * x[b].qs[j + 16];
        }
        sum += scale * (float)isum;
    }
    return sum;
}

static bool detect_avx2()
{
    int r[4];
    __cpuid(r, 0);

    if (r[0] < 7) {
        return false;
    }

    __cpuid(r, 1);

    if (!((r[2] >> 27) & 1) || !((r[2] >> 28) & 1)) {
        return false;
    }

    uint64_t xcr0 = _xgetbv(0);
    if ((xcr0 & 6) != 6) {
        return false;
    }

    __cpuidex(r, 7, 0);
    return ((r[1] >> 5) & 1) != 0;
}

static float dot_q4_0_q8_0_avx2(const BlockQ4_0 *w, const BlockQ8_0 *x, int nblocks)
{
    const __m256i low_mask = _mm256_set1_epi8(0x0F);
    const __m256i bias8 = _mm256_set1_epi8(8);
    const __m256i ones16 = _mm256_set1_epi16(1);
    __m256 acc = _mm256_setzero_ps();

    for (int b = 0; b < nblocks; b++) {
        __m128i qraw = _mm_loadu_si128((const __m128i *)w[b].qs);
        __m128i qlo = _mm_and_si128(qraw, _mm256_castsi256_si128(low_mask));
        __m128i qhi = _mm_and_si128(_mm_srli_epi16(qraw, 4), _mm256_castsi256_si128(low_mask));
        __m256i q8 = _mm256_sub_epi8(_mm256_set_m128i(qhi, qlo), bias8);
        __m256i x8 = _mm256_loadu_si256((const __m256i *)x[b].qs);

        /* Signed 8-bit dot via sign-trick (maddubs_epi16 takes u8 * i8). */
        __m256i abs_q = _mm256_sign_epi8(q8, q8);
        __m256i sgn_x = _mm256_sign_epi8(x8, q8);
        __m256i prod16 = _mm256_maddubs_epi16(abs_q, sgn_x);
        __m256i prod32 = _mm256_madd_epi16(prod16, ones16);
        __m256 f32 = _mm256_cvtepi32_ps(prod32);
        __m256 sc = _mm256_set1_ps(f16_to_f32(w[b].d) * f16_to_f32(x[b].d));
        acc = _mm256_add_ps(acc, _mm256_mul_ps(f32, sc));
    }

    __m128 lo = _mm256_castps256_ps128(acc);
    __m128 hi = _mm256_extractf128_ps(acc, 1);
    __m128 s = _mm_add_ps(lo, hi);
    s = _mm_hadd_ps(s, s);
    s = _mm_hadd_ps(s, s);
    return _mm_cvtss_f32(s);
}

/* ------------------------------------------- GGUF v3 Writer & Reader */

static constexpr uint32_t GGUF_MAGIC = 0x46554747u; /* "GGUF" */
static constexpr uint32_t GGUF_T_UINT32 = 4;
static constexpr uint32_t GGUF_T_STRING = 8;
static constexpr uint32_t GGML_TYPE_F32 = 0;
static constexpr uint32_t GGML_TYPE_Q4_0 = 2;

struct GgufTensor {
    std::string name;
    uint32_t ndims;
    uint64_t dims[4];
    uint32_t type;
    uint64_t offset;
};

struct GgufFile {
    uint32_t version;
    std::string arch;
    uint32_t n_experts = 0;
    uint32_t n_used = 0;
    uint32_t embd = 0;
    uint32_t ffn = 0;
    std::vector<GgufTensor> tensors;
    size_t data_offset = 0;
};

struct BufReader {
    const uint8_t *p;
    size_t pos, len;
    template <typename T> bool rd(T &out)
    {
        if (pos + sizeof(T) > len) {
            return false;
        }

        memcpy(&out, p + pos, sizeof(T));
        pos += sizeof(T);
        return true;
    }
    bool rd_str(std::string &out)
    {
        uint64_t n = 0;
        if (!rd(n) || n > 4096 || pos + n > len) {
            return false;
        }

        out.assign((const char *)(p + pos), (size_t)n);
        pos += (size_t)n;
        return true;
    }
    bool skip_val(uint32_t vt)
    {
        switch (vt) {
        case 0:
        case 1:
        case 7: pos += 1; return pos <= len;
        case 2:
        case 3: pos += 2; return pos <= len;
        case 4:
        case 5:
        case 6: pos += 4; return pos <= len;
        case 10:
        case 11:
        case 12: pos += 8; return pos <= len;
        case 8: {
            std::string s;
            return rd_str(s);
        }
        case 9: {
            uint32_t et = 0;

            uint64_t cnt = 0;
            if (!rd(et) || !rd(cnt)) {
                return false;
            }

            for (uint64_t i = 0; i < cnt; i++) {
                if (!skip_val(et)) {
                    return false;
                }
            }
            return true;
        }
        default: return false;
        }
    }
};

static bool parse_gguf(const uint8_t *buf, size_t len, GgufFile &out)
{
    BufReader r = {buf, 0, len};
    uint32_t magic = 0;
    uint64_t nt = 0, nkv = 0;

    if (!r.rd(magic) || magic != GGUF_MAGIC) {
        return false;
    }

    if (!r.rd(out.version) || out.version < 2 || out.version > 3) {
        return false;
    }

    if (!r.rd(nt) || !r.rd(nkv) || nt > 65536 || nkv > 65536) {
        return false;
    }

    for (uint64_t i = 0; i < nkv; i++) {
        std::string key;

        uint32_t vt = 0;
        if (!r.rd_str(key) || !r.rd(vt)) {
            return false;
        }

        if (key == "general.architecture" && vt == GGUF_T_STRING) {
            if (!r.rd_str(out.arch)) {
                return false;
            }
        } else if (vt == GGUF_T_UINT32 && key.find("expert_count") != std::string::npos) {
            if (!r.rd(out.n_experts)) {
                return false;
            }
        } else if (vt == GGUF_T_UINT32 && key.find("expert_used_count") != std::string::npos) {
            if (!r.rd(out.n_used)) {
                return false;
            }
        } else if (vt == GGUF_T_UINT32 && key.find("embedding_length") != std::string::npos) {
            if (!r.rd(out.embd)) {
                return false;
            }
        } else if (vt == GGUF_T_UINT32 && key.find("feed_forward_length") != std::string::npos) {
            if (!r.rd(out.ffn)) {
                return false;
            }
        } else {
            if (!r.skip_val(vt)) {
                return false;
            }
        }
    }
    out.tensors.resize((size_t)nt);
    for (uint64_t i = 0; i < nt; i++) {
        GgufTensor &t = out.tensors[(size_t)i];

        if (!r.rd_str(t.name) || !r.rd(t.ndims) || t.ndims > 4) {
            return false;
        }

        for (uint32_t d = 0; d < t.ndims; d++) {
            if (!r.rd(t.dims[d])) {
                return false;
            }
        }

        if (!r.rd(t.type) || !r.rd(t.offset)) {
            return false;
        }
    }
    out.data_offset = (r.pos + 31u) & ~31ull;
    return out.data_offset <= len;
}

static void push_u32(std::vector<uint8_t> &v, uint32_t x)
{
    uint8_t b[4];
    memcpy(b, &x, 4);
    v.insert(v.end(), b, b + 4);
}
static void push_u64(std::vector<uint8_t> &v, uint64_t x)
{
    uint8_t b[8];
    memcpy(b, &x, 8);
    v.insert(v.end(), b, b + 8);
}
static void push_str(std::vector<uint8_t> &v, const char *s)
{
    uint64_t n = strlen(s);
    push_u64(v, n);
    v.insert(v.end(), (const uint8_t *)s, (const uint8_t *)s + n);
}

static std::vector<uint8_t> build_synthetic_moe_gguf(uint32_t n_exp, uint32_t n_used, uint32_t dim,
                                                     uint32_t ffn)
{
    std::vector<uint8_t> hdr, data;
    uint32_t ntensors = 1 + n_exp * 3; /* router + (gate, up, down) per expert */

    push_u32(hdr, GGUF_MAGIC);
    push_u32(hdr, 3);
    push_u64(hdr, ntensors);
    push_u64(hdr, 5);

    push_str(hdr, "general.architecture");
    push_u32(hdr, GGUF_T_STRING);
    push_str(hdr, "qwen3moe");
    push_str(hdr, "qwen3moe.expert_count");
    push_u32(hdr, GGUF_T_UINT32);
    push_u32(hdr, n_exp);
    push_str(hdr, "qwen3moe.expert_used_count");
    push_u32(hdr, GGUF_T_UINT32);
    push_u32(hdr, n_used);
    push_str(hdr, "qwen3moe.embedding_length");
    push_u32(hdr, GGUF_T_UINT32);
    push_u32(hdr, dim);
    push_str(hdr, "qwen3moe.feed_forward_length");
    push_u32(hdr, GGUF_T_UINT32);
    push_u32(hdr, ffn);

    uint32_t rng = 0x13579BDFu;
    auto randf = [&]() -> float {
        rng = rng * 1664525u + 1013904223u;
        return ((float)(int32_t)(rng >> 8) * (1.0f / 8388608.0f) - 1.0f) * 0.25f;
    };

    auto add_f32_tensor = [&](const char *name, uint64_t d0, uint64_t d1) {
        size_t off = (data.size() + 31u) & ~31ull;
        data.resize(off, 0);
        push_str(hdr, name);
        push_u32(hdr, 2);
        push_u64(hdr, d0);
        push_u64(hdr, d1);
        push_u32(hdr, GGML_TYPE_F32);
        push_u64(hdr, off);
        size_t n = (size_t)(d0 * d1);
        data.resize(off + n * 4);
        float *p = (float *)(data.data() + off);
        for (size_t i = 0; i < n; i++) {
            p[i] = randf();
        }
    };
    auto add_q4_tensor = [&](const char *name, uint64_t cols, uint64_t rows) {
        size_t off = (data.size() + 31u) & ~31ull;
        data.resize(off, 0);
        push_str(hdr, name);
        push_u32(hdr, 2);
        push_u64(hdr, cols);
        push_u64(hdr, rows);
        push_u32(hdr, GGML_TYPE_Q4_0);
        push_u64(hdr, off);
        size_t nb = (size_t)(rows * (cols / 32));
        data.resize(off + nb * sizeof(BlockQ4_0));
        std::vector<float> tmp((size_t)cols);
        BlockQ4_0 *dst = (BlockQ4_0 *)(data.data() + off);
        for (uint64_t r = 0; r < rows; r++) {
            for (uint64_t c = 0; c < cols; c++) {
                tmp[(size_t)c] = randf();
            }
            quantize_q4_0(tmp.data(), dst + r * (cols / 32), (int)cols);
        }
    };

    add_f32_tensor("blk.0.ffn_gate_inp.weight", dim, n_exp);
    char nm[64];
    for (uint32_t e = 0; e < n_exp; e++) {
        snprintf(nm, sizeof nm, "blk.0.ffn_gate.%u.weight", e);
        add_q4_tensor(nm, dim, ffn);
        snprintf(nm, sizeof nm, "blk.0.ffn_up.%u.weight", e);
        add_q4_tensor(nm, dim, ffn);
        snprintf(nm, sizeof nm, "blk.0.ffn_down.%u.weight", e);
        add_q4_tensor(nm, ffn, dim);
    }

    size_t aligned = (hdr.size() + 31u) & ~31ull;
    hdr.resize(aligned, 0);
    hdr.insert(hdr.end(), data.begin(), data.end());
    return hdr;
}

static void matvec_q4(const BlockQ4_0 *w, const BlockQ8_0 *xq, float *y, int rows, int cols,
                      bool avx2)
{
    int nb = cols / 32;
    for (int r = 0; r < rows; r++) {
        y[r] = avx2 ? dot_q4_0_q8_0_avx2(w + r * nb, xq, nb)
                    : dot_q4_0_q8_0_scalar(w + r * nb, xq, nb);
    }
}

int main(int argc, char **argv)
{
    test_petragpu();

    const char *path = argc > 1 ? argv[1] : nullptr;
    std::vector<uint8_t> mem_buf;
    const uint8_t *base = nullptr;
    size_t fsize = 0;
    HANDLE hf = INVALID_HANDLE_VALUE, hmap = nullptr;
    bool inspect_only = false;

    if (path) {
        DWORD attr = GetFileAttributesA(path);
        if (attr != INVALID_FILE_ATTRIBUTES) {
            inspect_only = true;
        }
    }

    if (!inspect_only) {
        /* 8 experts, top-2 active, dim=256, ffn=512 (Q4_0) -> ~1.7 MB GGUF v3 */
        mem_buf = build_synthetic_moe_gguf(8, 2, 256, 512);

        if (path) {
            HANDLE w = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (w == INVALID_HANDLE_VALUE) {
                die("create synthetic gguf");
            }

            DWORD wr = 0;
            if (!WriteFile(w, mem_buf.data(), (DWORD)mem_buf.size(), &wr, nullptr) ||
                wr != mem_buf.size()) {
                die("write synthetic gguf");
            }

            CloseHandle(w);
            mem_buf.clear();
        } else {
            base = mem_buf.data();
            fsize = mem_buf.size();
        }
    }

    if (path) {
        hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            die("open gguf");
        }

        LARGE_INTEGER li;

        if (!GetFileSizeEx(hf, &li) || li.QuadPart <= 0) {
            die("GetFileSizeEx");
        }

        fsize = (size_t)li.QuadPart;

        hmap = CreateFileMappingA(hf, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!hmap) {
            die("CreateFileMappingA");
        }

        base = (const uint8_t *)MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 0);
        if (!base) {
            die("MapViewOfFile");
        }
    }

    GgufFile gf;

    if (!parse_gguf(base, fsize, gf)) {
        die("parse_gguf");
    }

    printf("ggufbench: GGUF v%u arch=%s experts=%u (top-%u) dim=%u ffn=%u tensors=%zu (%zu KB)\n",
           gf.version, gf.arch.c_str(), gf.n_experts, gf.n_used, gf.embd, gf.ffn, gf.tensors.size(),
           fsize / 1024);

    if (!inspect_only) {
        const uint8_t *td = base + gf.data_offset;
        const float *router = (const float *)(td + gf.tensors[0].offset);
        uint32_t dim = gf.embd, ffn = gf.ffn, n_exp = gf.n_experts, top_k = gf.n_used;

        std::vector<float> x(dim);
        for (uint32_t i = 0; i < dim; i++) {
            x[i] = sinf((float)i * 0.13f);
        }

        /* Router logits -> softmax -> Top-2 experts */
        std::vector<std::pair<float, uint32_t>> scores(n_exp);
        for (uint32_t e = 0; e < n_exp; e++) {
            float s = 0.0f;
            for (uint32_t i = 0; i < dim; i++) {
                s += router[e * dim + i] * x[i];
            }
            scores[e] = {s, e};
        }
        std::sort(scores.begin(), scores.end(), [](auto &a, auto &b) { return a.first > b.first; });
        float w0 = expf(scores[0].first - scores[0].first);
        float w1 = expf(scores[1].first - scores[0].first);
        float inv = 1.0f / (w0 + w1);
        float rw[2] = {w0 * inv, w1 * inv};
        uint32_t ex[2] = {scores[0].second, scores[1].second};

        auto run_moe = [&](bool avx2, std::vector<float> &out) {
            out.assign(dim, 0.0f);
            std::vector<BlockQ8_0> xq(dim / 32), hq(ffn / 32);
            quantize_q8_0(x.data(), xq.data(), (int)dim);
            std::vector<float> g(ffn), u(ffn), h(ffn), d(dim);

            for (uint32_t k = 0; k < top_k; k++) {
                uint32_t e = ex[k];
                const BlockQ4_0 *wg = (const BlockQ4_0 *)(td + gf.tensors[1 + e * 3 + 0].offset);
                const BlockQ4_0 *wu = (const BlockQ4_0 *)(td + gf.tensors[1 + e * 3 + 1].offset);
                const BlockQ4_0 *wd = (const BlockQ4_0 *)(td + gf.tensors[1 + e * 3 + 2].offset);
                matvec_q4(wg, xq.data(), g.data(), (int)ffn, (int)dim, avx2);
                matvec_q4(wu, xq.data(), u.data(), (int)ffn, (int)dim, avx2);
                for (uint32_t i = 0; i < ffn; i++) {
                    float silu = g[i] / (1.0f + expf(-g[i]));
                    h[i] = silu * u[i];
                }
                quantize_q8_0(h.data(), hq.data(), (int)ffn);
                matvec_q4(wd, hq.data(), d.data(), (int)dim, (int)ffn, avx2);
                for (uint32_t i = 0; i < dim; i++) {
                    out[i] += rw[k] * d[i];
                }
            }
        };

        std::vector<float> y_scalar, y_avx2;
        auto t0 = std::chrono::steady_clock::now();
        run_moe(false, y_scalar);
        auto t1 = std::chrono::steady_clock::now();
        bool has_avx2 = detect_avx2();
        run_moe(has_avx2, y_avx2);
        auto t2 = std::chrono::steady_clock::now();

        float max_diff = 0.0f;
        for (uint32_t i = 0; i < dim; i++) {
            float df = fabsf(y_scalar[i] - y_avx2[i]);
            if (df > max_diff) {
                max_diff = df;
            }
        }

        if (max_diff > 1e-3f) {
            die("AVX2 Q4_0 mismatch vs scalar");
        }

        double ms_s = std::chrono::duration<double, std::milli>(t1 - t0).count();
        double ms_a = std::chrono::duration<double, std::milli>(t2 - t1).count();
        printf("ggufbench: Q4_0xQ8_0 Top-2 MoE (experts %u,%u) scalar=%.2fms %s=%.2fms "
               "max_diff=%.2e\n",
               ex[0], ex[1], ms_s, has_avx2 ? "avx2" : "scalar2", ms_a, max_diff);
    }

    if (base && hmap) {
        UnmapViewOfFile(base);
    }

    if (hmap) {
        CloseHandle(hmap);
    }

    if (hf != INVALID_HANDLE_VALUE) {
        CloseHandle(hf);
    }

    if (path && !inspect_only) {
        DeleteFileA(path);
    }

    printf("ggufbench: PASS\n");
    return 0;
}
