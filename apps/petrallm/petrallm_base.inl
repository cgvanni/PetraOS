/* petrallm_base.inl -- log, clock, half floats, quantized block formats, file reader.
   Part of petrallm.cpp, which includes it once, inside its namespace. */

/* ------------------------------------------- Log Tee Helper */
static FILE *g_logf = nullptr;
static void log_printf(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (n > 0) {
        size_t len = (size_t)std::min(n, (int)sizeof(buf) - 1);
        fwrite(buf, 1, len, stdout);
        fflush(stdout);

        if (g_logf) {
            if (fwrite(buf, 1, len, g_logf) != len || fflush(g_logf) != 0) {
                fclose(g_logf);
                g_logf = nullptr;
            }
        }
    }
}

/* ------------------------------------------- Timing & FP16 helpers */

static bool g_has_avx2 = false;
static bool g_has_f16c = false;
static bool g_force_tsc = false;
static bool g_profile = false;

/* now_ms(): milliseconds since clock_init(). QueryPerformanceCounter is a system call on PetraOS,
   so when CPUID leaf 0x80000007 reports an invariant TSC (EDX bit 8), now_ms() reads RDTSC and
   scales it by the TSC period that clock_init() measures against QueryPerformanceCounter over a
   Sleep(20). Without an invariant TSC now_ms() calls QueryPerformanceCounter unless --force-tsc is
   set. */
static struct {
    double ms_per_tick; /* measured TSC period; 0 if the measurement failed */
    double ms_per_qpc;
    uint64_t tsc0;
    int64_t qpc0;
    bool use_tsc;
} g_clk;

/* A QueryPerformanceCounter value and the TSC at the same moment: the midpoint of the TSC values
   read before and after the call, from the shortest of 5 attempts. */
static void clock_pair(int64_t &qpc, uint64_t &tsc)
{
    uint64_t best = ~0ull;
    for (int i = 0; i < 5; i++) {
        LARGE_INTEGER q;
        uint64_t a = __rdtsc();
        QueryPerformanceCounter(&q);

        uint64_t b = __rdtsc();
        if (b - a < best) {
            best = b - a;
            qpc = q.QuadPart;
            tsc = a + (b - a) / 2u;
        }
    }
}

static void clock_init()
{
    LARGE_INTEGER f;

    if (!QueryPerformanceFrequency(&f) || f.QuadPart <= 0) {
        f.QuadPart = 1000000;
    }

    g_clk.ms_per_qpc = 1000.0 / (double)f.QuadPart;
    int64_t q1;
    uint64_t t1;
    clock_pair(g_clk.qpc0, g_clk.tsc0);
    Sleep(20);
    clock_pair(q1, t1);
    g_clk.ms_per_tick =
        (t1 > g_clk.tsc0 && q1 > g_clk.qpc0)
            ? (double)(q1 - g_clk.qpc0) * g_clk.ms_per_qpc / (double)(t1 - g_clk.tsc0)
            : 0.0;
    int r[4];
    __cpuid(r, (int)0x80000000u);
    bool invariant = false;

    if ((uint32_t)r[0] >= 0x80000007u) {
        __cpuid(r, (int)0x80000007u);
        invariant = ((uint32_t)r[3] >> 8) & 1u;
    }

    g_clk.use_tsc = (invariant || g_force_tsc) && g_clk.ms_per_tick > 0.0;
}

static double now_ms()
{
    if (g_clk.use_tsc) {
        return (double)(int64_t)(__rdtsc() - g_clk.tsc0) * g_clk.ms_per_tick;
    }

    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (double)(q.QuadPart - g_clk.qpc0) * g_clk.ms_per_qpc;
}

static inline double prof_now_ms() { return g_profile ? now_ms() : 0.0; }

static inline float fp16_to_f32_scalar(uint16_t h)
{
    uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits;

    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            exp = 127u - 14u;
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1;
                exp--;
            }
            mant &= 0x03FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }

    float f;
    memcpy(&f, &bits, 4);
    return f;
}

/* F16C VCVTPH2PS: exact for every finite, subnormal and infinite input (checked against a scalar
   decoding of all 65536 values in --selftest). */
static inline float fp16_to_f32_f16c(uint16_t h)
{
    return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128(h)));
}

static inline float fp16_to_f32(uint16_t h)
{
#ifdef __AVX2__
    return fp16_to_f32_f16c(h);
#else
    return g_has_f16c ? fp16_to_f32_f16c(h) : fp16_to_f32_scalar(h);
#endif
}

static inline float bf16_to_f32(uint16_t h)
{
    uint32_t u = (uint32_t)h << 16;
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static inline uint16_t f32_to_bf16(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    u += 0x7FFFu + ((u >> 16) & 1u);
    return (uint16_t)(u >> 16);
}

static const int8_t kvalues_iq4nl[16] = {-127, -104, -83, -65, -49, -35, -22, -10,
                                         1,    13,   25,  38,  53,  69,  89,  113};

#pragma pack(push, 1)
struct BlockQ8_0 {
    uint16_t d;
    int8_t qs[32];
};
struct BlockQ4_0 {
    uint16_t d;
    uint8_t qs[16];
};
struct BlockQ4_1 {
    uint16_t d;
    uint16_t m;
    uint8_t qs[16];
};
struct BlockQ5_0 {
    uint16_t d;
    uint8_t qh[4];
    uint8_t qs[16];
};
struct BlockQ5_1 {
    uint16_t d;
    uint16_t m;
    uint8_t qh[4];
    uint8_t qs[16];
};
struct BlockQ2_K {
    uint8_t scales[16];
    uint8_t qs[64];
    uint16_t d;
    uint16_t dmin;
};
struct BlockQ3_K {
    uint8_t hmask[32];
    uint8_t qs[64];
    uint8_t scales[12];
    uint16_t d;
};
struct BlockQ4_K {
    uint16_t d;
    uint16_t dmin;
    uint8_t scales[12];
    uint8_t qs[128];
};
struct BlockQ5_K {
    uint16_t d;
    uint16_t dmin;
    uint8_t scales[12];
    uint8_t qh[32];
    uint8_t qs[128];
};
struct BlockQ6_K {
    uint8_t ql[128];
    uint8_t qh[64];
    int8_t scales[16];
    uint16_t d;
};
struct BlockIQ4_NL {
    uint16_t d;
    uint8_t qs[16];
};
struct BlockIQ4_XS {
    uint16_t d;
    uint16_t scales_h;
    uint8_t scales_l[4];
    uint8_t qs[128];
};
#pragma pack(pop)
static_assert(sizeof(BlockQ8_0) == 34, "BlockQ8_0 must be 34 bytes");
static_assert(sizeof(BlockQ4_0) == 18, "BlockQ4_0 must be 18 bytes");
static_assert(sizeof(BlockQ4_1) == 20, "BlockQ4_1 must be 20 bytes");
static_assert(sizeof(BlockQ5_0) == 22, "BlockQ5_0 must be 22 bytes");
static_assert(sizeof(BlockQ5_1) == 24, "BlockQ5_1 must be 24 bytes");
static_assert(sizeof(BlockQ2_K) == 84, "BlockQ2_K must be 84 bytes");
static_assert(sizeof(BlockQ3_K) == 110, "BlockQ3_K must be 110 bytes");
static_assert(sizeof(BlockQ4_K) == 144, "BlockQ4_K must be 144 bytes");
static_assert(sizeof(BlockQ5_K) == 176, "BlockQ5_K must be 176 bytes");
static_assert(sizeof(BlockQ6_K) == 210, "BlockQ6_K must be 210 bytes");
static_assert(sizeof(BlockIQ4_NL) == 18, "BlockIQ4_NL must be 18 bytes");
static_assert(sizeof(BlockIQ4_XS) == 136, "BlockIQ4_XS must be 136 bytes");

static inline void dequant_q4_1_block(const BlockQ4_1 &b, float *out)
{
    float d = fp16_to_f32(b.d), m = fp16_to_f32(b.m);
    for (int j = 0; j < 16; j++) {
        out[j] = d * (float)(b.qs[j] & 0x0F) + m;
        out[j + 16] = d * (float)(b.qs[j] >> 4) + m;
    }
}

static inline void dequant_q5_0_block(const BlockQ5_0 &b, float *out)
{
    float d = fp16_to_f32(b.d);
    uint32_t qh = 0;
    memcpy(&qh, b.qh, 4);
    for (int j = 0; j < 16; j++) {
        uint8_t xh0 = (uint8_t)(((qh >> j) << 4) & 0x10u);
        uint8_t xh1 = (uint8_t)((qh >> (j + 12)) & 0x10u);
        int32_t x0 = (int32_t)((b.qs[j] & 0x0Fu) | xh0) - 16;
        int32_t x1 = (int32_t)((b.qs[j] >> 4u) | xh1) - 16;
        out[j] = d * (float)x0;
        out[j + 16] = d * (float)x1;
    }
}

static inline void dequant_q5_1_block(const BlockQ5_1 &b, float *out)
{
    float d = fp16_to_f32(b.d), m = fp16_to_f32(b.m);
    uint32_t qh = 0;
    memcpy(&qh, b.qh, 4);
    for (int j = 0; j < 16; j++) {
        uint8_t xh0 = (uint8_t)(((qh >> j) << 4) & 0x10u);
        uint8_t xh1 = (uint8_t)((qh >> (j + 12)) & 0x10u);
        out[j] = d * (float)((b.qs[j] & 0x0Fu) | xh0) + m;
        out[j + 16] = d * (float)((b.qs[j] >> 4u) | xh1) + m;
    }
}

static inline void dequant_q2_k_block(const BlockQ2_K &b, float *out)
{
    float d = fp16_to_f32(b.d), minf = fp16_to_f32(b.dmin);
    const uint8_t *q = b.qs;
    int is = 0;
    float *y = out;
    for (int n = 0; n < 256; n += 128) {
        int shift = 0;
        for (int j = 0; j < 4; j++) {
            uint8_t sc = b.scales[is++];
            float dl = d * (float)(sc & 0x0F), ml = minf * (float)(sc >> 4);
            for (int l = 0; l < 16; l++) {
                *y++ = dl * (float)((q[l] >> shift) & 3) - ml;
            }
            sc = b.scales[is++];
            dl = d * (float)(sc & 0x0F);
            ml = minf * (float)(sc >> 4);
            for (int l = 0; l < 16; l++) {
                *y++ = dl * (float)((q[l + 16] >> shift) & 3) - ml;
            }
            shift += 2;
        }
        q += 32;
    }
}

static inline void dequant_q3_k_block(const BlockQ3_K &b, float *out)
{
    const uint32_t kmask1 = 0x03030303u, kmask2 = 0x0F0F0F0Fu;
    uint32_t aux[4] = {};
    memcpy(aux, b.scales, 12);
    uint32_t tmp = aux[2];
    aux[2] = ((aux[0] >> 4) & kmask2) | (((tmp >> 4) & kmask1) << 4);
    aux[3] = ((aux[1] >> 4) & kmask2) | (((tmp >> 6) & kmask1) << 4);
    aux[0] = (aux[0] & kmask2) | (((tmp >> 0) & kmask1) << 4);
    aux[1] = (aux[1] & kmask2) | (((tmp >> 2) & kmask1) << 4);
    const int8_t *sc = (const int8_t *)aux;
    float d_all = fp16_to_f32(b.d);
    const uint8_t *q = b.qs, *hm = b.hmask;
    uint8_t m = 1;
    int is = 0;
    float *y = out;
    for (int n = 0; n < 256; n += 128) {
        int shift = 0;
        for (int j = 0; j < 4; j++) {
            float dl = d_all * (float)(sc[is++] - 32);
            for (int l = 0; l < 16; l++) {
                *y++ = dl * (float)((int8_t)((q[l] >> shift) & 3) - ((hm[l] & m) ? 0 : 4));
            }
            dl = d_all * (float)(sc[is++] - 32);
            for (int l = 0; l < 16; l++) {
                *y++ =
                    dl * (float)((int8_t)((q[l + 16] >> shift) & 3) - ((hm[l + 16] & m) ? 0 : 4));
            }
            shift += 2;
            m <<= 1;
        }
        q += 32;
    }
}

static inline void dequant_q4_k_block(const BlockQ4_K &b, float *out)
{
    float d = fp16_to_f32(b.d), dmin = fp16_to_f32(b.dmin);
    const uint8_t *q = b.qs;
    int is = 0;
    for (int j = 0; j < 256; j += 64) {
        uint8_t sc0, m0, sc1, m1;

        if (is < 4) {
            sc0 = b.scales[is] & 63;
            m0 = b.scales[is + 4] & 63;
            sc1 = b.scales[is + 1] & 63;
            m1 = b.scales[is + 5] & 63;
        } else {
            sc0 = (b.scales[is + 4] & 0xF) | ((b.scales[is - 4] >> 6) << 4);
            m0 = (b.scales[is + 4] >> 4) | ((b.scales[is] >> 6) << 4);
            sc1 = (b.scales[is + 5] & 0xF) | ((b.scales[is - 3] >> 6) << 4);
            m1 = (b.scales[is + 5] >> 4) | ((b.scales[is + 1] >> 6) << 4);
        }

        float d1 = d * (float)sc0, m1f = dmin * (float)m0;
        float d2 = d * (float)sc1, m2f = dmin * (float)m1;
        for (int l = 0; l < 32; l++) {
            out[j + l] = d1 * (float)(q[l] & 0xF) - m1f;
        }
        for (int l = 0; l < 32; l++) {
            out[j + 32 + l] = d2 * (float)(q[l] >> 4) - m2f;
        }
        q += 32;
        is += 2;
    }
}

static inline void dequant_q6_k_block(const BlockQ6_K &b, float *out)
{
    float d = fp16_to_f32(b.d);
    const uint8_t *ql = b.ql, *qh = b.qh;
    const int8_t *sc = b.scales;
    for (int n = 0; n < 256; n += 128) {
        for (int l = 0; l < 32; l++) {
            int is = l / 16;
            int8_t q1 = (int8_t)((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32;
            int8_t q2 = (int8_t)((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32;
            int8_t q3 = (int8_t)((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32;
            int8_t q4 = (int8_t)((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32;
            out[n + l + 0] = d * (float)sc[is + 0] * (float)q1;
            out[n + l + 32] = d * (float)sc[is + 2] * (float)q2;
            out[n + l + 64] = d * (float)sc[is + 4] * (float)q3;
            out[n + l + 96] = d * (float)sc[is + 6] * (float)q4;
        }
        ql += 64;
        qh += 32;
        sc += 8;
    }
}

static inline void dequant_q5_k_block(const BlockQ5_K &b, float *out)
{
    float d = fp16_to_f32(b.d), dmin = fp16_to_f32(b.dmin);
    const uint8_t *ql = b.qs, *qh = b.qh;
    int is = 0;
    uint8_t u1 = 1, u2 = 2;
    for (int j = 0; j < 256; j += 64) {
        uint8_t sc0, m0, sc1, m1;

        if (is < 4) {
            sc0 = b.scales[is] & 63;
            m0 = b.scales[is + 4] & 63;
            sc1 = b.scales[is + 1] & 63;
            m1 = b.scales[is + 5] & 63;
        } else {
            sc0 = (b.scales[is + 4] & 0xF) | ((b.scales[is - 4] >> 6) << 4);
            m0 = (b.scales[is + 4] >> 4) | ((b.scales[is] >> 6) << 4);
            sc1 = (b.scales[is + 5] & 0xF) | ((b.scales[is - 3] >> 6) << 4);
            m1 = (b.scales[is + 5] >> 4) | ((b.scales[is + 1] >> 6) << 4);
        }

        float d1 = d * (float)sc0, m1f = dmin * (float)m0;
        float d2 = d * (float)sc1, m2f = dmin * (float)m1;
        for (int l = 0; l < 32; l++) {
            out[j + l] = d1 * (float)((ql[l] & 0xF) + ((qh[l] & u1) ? 16 : 0)) - m1f;
        }
        for (int l = 0; l < 32; l++) {
            out[j + 32 + l] = d2 * (float)((ql[l] >> 4) + ((qh[l] & u2) ? 16 : 0)) - m2f;
        }
        ql += 32;
        is += 2;
        u1 <<= 2;
        u2 <<= 2;
    }
}

static inline void dequant_iq4_nl_block(const BlockIQ4_NL &b, float *out)
{
    float d = fp16_to_f32(b.d);
    for (int j = 0; j < 16; j++) {
        out[j] = d * (float)kvalues_iq4nl[b.qs[j] & 0x0F];
        out[j + 16] = d * (float)kvalues_iq4nl[b.qs[j] >> 4];
    }
}

static inline void dequant_iq4_xs_block(const BlockIQ4_XS &b, float *out)
{
    float d = fp16_to_f32(b.d);
    for (int ib = 0; ib < 8; ib++) {
        int ls = ((b.scales_l[ib / 2] >> (4 * (ib & 1))) & 0x0F) |
                 (((b.scales_h >> (2 * ib)) & 0x03) << 4);
        float dl = d * (float)(ls - 32);
        const uint8_t *q = b.qs + ib * 16;
        float *o = out + ib * 32;
        for (int j = 0; j < 16; j++) {
            o[j] = dl * (float)kvalues_iq4nl[q[j] & 0x0F];
            o[j + 16] = dl * (float)kvalues_iq4nl[q[j] >> 4];
        }
    }
}

static inline uint16_t f32_to_fp16(float f)
{
    uint32_t x;
    memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;

    if (e <= 0) {
        return (uint16_t)s;
    }

    if (e >= 31) {
        return (uint16_t)(s | 0x7C00u);
    }

    return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
}

static inline void quantize_f32_to_q8_0(const float *src, BlockQ8_0 *dst, uint32_t n)
{
    uint32_t nb = n / 32;
    for (uint32_t b = 0; b < nb; b++) {
        const float *p = src + b * 32;
        float amax = 0.0f;
        for (int j = 0; j < 32; j++) {
            float a = fabsf(p[j]);
            if (a > amax) {
                amax = a;
            }
        }
        float d = amax / 127.0f;
        float id = d > 0.0f ? (1.0f / d) : 0.0f;
        dst[b].d = f32_to_fp16(d);
        for (int j = 0; j < 32; j++) {
            int v = (int)lrintf(p[j] * id);
            if (v > 127) {
                v = 127;
            }

            if (v < -127) {
                v = -127;
            }

            dst[b].qs[j] = (int8_t)v;
        }
    }
}

/* ------------------------------------------- Buffered 64-bit Win32 File Reader */

struct FileReader {
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t fsize = 0;
    uint64_t fpos = 0;
    std::vector<uint8_t> buf;
    size_t bpos = 0, blen = 0;

    bool open(const char *path)
    {
        h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER sz = {};
        if (!GetFileSizeEx(h, &sz)) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
            return false;
        }

        fsize = (uint64_t)sz.QuadPart;
        buf.resize(1u << 20); /* 1 MB sequential buffer */
        bpos = blen = 0;
        fpos = 0;
        return true;
    }

    void close()
    {
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }

    uint64_t tell() const { return fpos - (uint64_t)(blen - bpos); }

    bool seek(uint64_t pos)
    {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)pos;

        if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) {
            return false;
        }

        fpos = pos;
        bpos = blen = 0;
        return true;
    }

    bool read_exact(void *dst, size_t n)
    {
        uint8_t *out = (uint8_t *)dst;
        while (n > 0) {
            if (bpos < blen) {
                size_t take = std::min(n, blen - bpos);
                memcpy(out, buf.data() + bpos, take);
                out += take;
                bpos += take;
                n -= take;
                continue;
            }

            if (n >= buf.size()) {
                size_t chunk = std::min(n, (size_t)(16u << 20));

                DWORD got = 0;
                if (!ReadFile(h, out, (DWORD)chunk, &got, nullptr) || got == 0) {
                    return false;
                }

                out += got;
                fpos += got;
                n -= got;
            } else {
                DWORD got = 0;
                if (!ReadFile(h, buf.data(), (DWORD)buf.size(), &got, nullptr) || got == 0) {
                    return false;
                }

                fpos += got;
                bpos = 0;
                blen = got;
            }
        }
        return true;
    }

    bool skip(uint64_t n)
    {
        uint64_t rem = blen - bpos;
        if (n <= rem) {
            bpos += (size_t)n;
            return true;
        }

        return seek(tell() + n);
    }

    template <typename T> bool read_pod(T &v) { return read_exact(&v, sizeof(T)); }

    bool read_str(std::string &s)
    {
        uint64_t len = 0;
        if (!read_pod(len) || len > (64ull << 20)) {
            return false;
        }

        s.resize((size_t)len);
        return len == 0 || read_exact(&s[0], (size_t)len);
    }

    bool read_at(uint64_t off, void *dst, size_t n)
    {
        if (tell() != off && !seek(off)) {
            return false;
        }

        return read_exact(dst, n);
    }

    /* Direct positional random-access read via OVERLAPPED (1 syscall instead of seek + read). */
    bool read_unbuffered(uint64_t off, void *dst, size_t n)
    {
        uint8_t *out = (uint8_t *)dst;
        uint64_t cur = off;
        size_t rem = n;
        while (rem > 0) {
            DWORD want = (DWORD)std::min(rem, (size_t)(16u << 20));
            OVERLAPPED ov = {};
            ov.Offset = (DWORD)(cur & 0xFFFFFFFFu);
            ov.OffsetHigh = (DWORD)(cur >> 32);

            DWORD got = 0;
            if (!ReadFile(h, out, want, &got, &ov) || got == 0) {
                return false;
            }

            out += got;
            cur += got;
            rem -= got;
        }
        fpos = ~0ull;
        bpos = blen = 0;
        return true;
    }
};
