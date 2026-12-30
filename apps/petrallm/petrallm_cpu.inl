/* petrallm_cpu.inl -- CPU kernels and the worker threads.
   Part of petrallm.cpp, which includes it once, inside its namespace. */

/* ------------------------------------------- CPU AVX2 Q8_0 GEMV & Transformer Ops */

static inline float hsum256_ps(__m256 v)
{
    __m128 hi = _mm256_extractf128_ps(v, 1);
    __m128 lo = _mm256_castps256_ps128(v);
    __m128 s = _mm_add_ps(lo, hi);
    s = _mm_hadd_ps(s, s);
    s = _mm_hadd_ps(s, s);
    return _mm_cvtss_f32(s);
}

static float dot_q8_0_f32_avx2(const BlockQ8_0 *row, const float *x, uint32_t nb)
{
    __m256 acc = _mm256_setzero_ps();
    for (uint32_t b = 0; b < nb; b++) {
        float d = fp16_to_f32(row[b].d);
        const int8_t *q = row[b].qs;
        const float *xp = x + b * 32;

        __m128i q0 = _mm_loadl_epi64((const __m128i *)(q + 0));
        __m128i q1 = _mm_loadl_epi64((const __m128i *)(q + 8));
        __m128i q2 = _mm_loadl_epi64((const __m128i *)(q + 16));
        __m128i q3 = _mm_loadl_epi64((const __m128i *)(q + 24));

        __m256 f0 = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(q0));
        __m256 f1 = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(q1));
        __m256 f2 = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(q2));
        __m256 f3 = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(q3));

        __m256 s = _mm256_mul_ps(f0, _mm256_loadu_ps(xp + 0));
        s = _mm256_fmadd_ps(f1, _mm256_loadu_ps(xp + 8), s);
        s = _mm256_fmadd_ps(f2, _mm256_loadu_ps(xp + 16), s);
        s = _mm256_fmadd_ps(f3, _mm256_loadu_ps(xp + 24), s);
        acc = _mm256_fmadd_ps(_mm256_set1_ps(d), s, acc);
    }
    return hsum256_ps(acc);
}

/* Build a CPU affinity order that lists one logical CPU per physical core first, followed by
   SMT siblings. Uses GetLogicalProcessorInformation when available, falling back to
   GetProcessAffinityMask / hardware_concurrency. */
static std::vector<uint32_t> build_cpu_order(int &phys_cores_out)
{
    std::vector<uint32_t> primary, siblings;
    DWORD len = 0;
    GetLogicalProcessorInformation(nullptr, &len);

    if (len > 0 && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        std::vector<uint8_t> buf(len);

        if (GetLogicalProcessorInformation((PSYSTEM_LOGICAL_PROCESSOR_INFORMATION)buf.data(),
                                           &len)) {
            size_t cnt = len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
            auto *info = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION *)buf.data();
            for (size_t i = 0; i < cnt; i++) {
                if (info[i].Relationship != RelationProcessorCore) {
                    continue;
                }

                ULONG_PTR m = info[i].ProcessorMask;
                bool first = true;
                for (uint32_t c = 0; c < 64u && m; c++) {
                    if (m & ((ULONG_PTR)1u << c)) {
                        if (first) {
                            primary.push_back(c);
                            first = false;
                        } else {
                            siblings.push_back(c);
                        }

                        m &= ~((ULONG_PTR)1u << c);
                    }
                }
            }
        }
    }

    if (primary.empty()) {
        DWORD_PTR pm = 0, sm = 0;
        if (GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm) && pm) {
            for (uint32_t c = 0; c < 64u; c++) {
                if (pm & ((DWORD_PTR)1u << c)) {
                    primary.push_back(c);
                }
            }
        } else {
            unsigned hc = std::thread::hardware_concurrency();
            if (!hc) {
                hc = 4;
            }

            for (uint32_t c = 0; c < std::min(hc, 64u); c++) {
                primary.push_back(c);
            }
        }
    }

    phys_cores_out = (int)primary.size();
    primary.insert(primary.end(), siblings.begin(), siblings.end());
    return primary;
}

/* Persistent thread pool; the calling thread runs part 0 of each task. After a task a worker spins
   on the shared go_state word for spin_us microseconds (TSC, checked every 64 pauses), so that the
   passes of one CPU MoE layer and consecutive CPU MoE layers start without a system call. Then it
   blocks in WaitOnAddress on `wake`, freeing the CPU for the GPU driver thread and OS threads.
   run() increments `wake` and calls WakeByAddressAll only when at least one worker is sleeping. */
struct WorkerPool {
    using TaskFn = void (*)(void *ctx, int tid, int nt);

    struct alignas(64) Slot {
        std::atomic<uint64_t> ack{0};
    };

    int cap = 0;
    uint64_t gen = 0;
    double spin_us = 1000.0;
    uint64_t spin_ticks = 0;
    std::vector<uint32_t> cpu_order;
    std::vector<std::thread> threads;

    /* Dispatch cache line: written once by run(), read-only by all workers.
       go_state packs (gen << 8) | active_nt so a worker never observes a mismatched nt. */
    alignas(64) std::atomic<uint64_t> go_state{0};
    std::atomic<bool> stop{false};
    TaskFn cur_fn = nullptr;
    void *cur_ctx = nullptr;

    /* Sleep/wake cache line: untouched on the hot spinning path when sleepers == 0. */
    alignas(64) std::atomic<uint32_t> wake{0};
    std::atomic<int32_t> sleepers{0};

    Slot slots[64];

    ~WorkerPool() { shutdown(); }

    void shutdown()
    {
        if (threads.empty()) {
            return;
        }

        stop.store(true, std::memory_order_release);
        uint64_t next_gen = ++gen;
        go_state.store((next_gen << 8) | (uint64_t)cap, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        wake.fetch_add(1u, std::memory_order_acq_rel);
        WakeByAddressAll((void *)&wake);
        for (auto &th : threads) {
            if (th.joinable()) {
                th.join();
            }
        }
        threads.clear();
        cap = 0;
        stop.store(false, std::memory_order_relaxed);
    }

    void ensure(int n_threads)
    {
        if (n_threads > 64) {
            n_threads = 64;
        }

        if (n_threads <= 1 || n_threads <= cap) {
            return;
        }

        shutdown();
        cap = n_threads;

        if (cpu_order.empty()) {
            int phys = 0;
            cpu_order = build_cpu_order(phys);
        }

        if (!cpu_order.empty() && cpu_order[0] < 64u) {
            SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1u << cpu_order[0]);
        }

        double ms_per_tick = g_clk.ms_per_tick > 0.0 ? g_clk.ms_per_tick : 1.0 / 3.0e6;
        spin_ticks = (uint64_t)(spin_us * 1e-3 / ms_per_tick);
        uint64_t start_gen = gen;
        go_state.store((start_gen << 8), std::memory_order_relaxed);
        for (int i = 0; i < cap; i++) {
            slots[i].ack.store(start_gen, std::memory_order_relaxed);
        }
        threads.reserve((size_t)(cap - 1));
        for (int tid = 1; tid < cap; tid++) {
            uint32_t cpu_id =
                cpu_order.empty() ? (uint32_t)tid : cpu_order[(size_t)tid % cpu_order.size()];
            threads.emplace_back([this, tid, start_gen, cpu_id]() {
                if (cpu_id < 64u) {
                    SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1u << cpu_id);
                }

                uint64_t seen = start_gen;
                for (;;) {
                    uint64_t st = go_state.load(std::memory_order_acquire);

                    uint64_t g = st >> 8;
                    if (g == seen) {
                        uint64_t spin_end = 0;
                        bool spinning = (spin_ticks != 0u);
                        uint32_t spins = 0;
                        while ((g = ((st = go_state.load(std::memory_order_acquire)) >> 8)) ==
                               seen) {
                            if (spinning) {
                                _mm_pause();

                                if ((++spins & 63u) == 0u) {
                                    uint64_t now = __rdtsc();

                                    if (spin_end == 0u) {
                                        spin_end = now + spin_ticks;
                                    } else if (now >= spin_end) {
                                        spinning = false;
                                    }
                                }

                                continue;
                            }

                            /* run() stores go_state before its seq_cst fence and sleepers load;
                               this thread increments sleepers (seq_cst) before re-reading go_state.
                             */
                            uint32_t w = wake.load(std::memory_order_acquire);
                            sleepers.fetch_add(1, std::memory_order_seq_cst);
                            st = go_state.load(std::memory_order_acquire);

                            g = st >> 8;
                            if (g == seen) {
                                WaitOnAddress((volatile void *)&wake, &w, sizeof w, 100);
                            }

                            sleepers.fetch_sub(1, std::memory_order_release);
                        }
                    }

                    seen = g;

                    if (stop.load(std::memory_order_acquire)) {
                        break;
                    }

                    int active_nt = (int)(st & 0xFFu);
                    if (tid < active_nt) {
                        cur_fn(cur_ctx, tid, active_nt);
                        slots[tid].ack.store(seen, std::memory_order_release);
                    }
                }
            });
        }
    }

    void run(int nt, TaskFn fn, void *ctx)
    {
        if (nt > 64) {
            nt = 64;
        }

        if (nt <= 1) {
            fn(ctx, 0, 1);
            return;
        }

        ensure(nt);
        cur_fn = fn;
        cur_ctx = ctx;
        uint64_t next_gen = ++gen;
        go_state.store((next_gen << 8) | (uint64_t)nt, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (sleepers.load(std::memory_order_relaxed) > 0) {
            wake.fetch_add(1u, std::memory_order_acq_rel);
            WakeByAddressAll((void *)&wake);
        }

        fn(ctx, 0, nt);
        for (int tid = 1; tid < nt; tid++) {
            while (slots[tid].ack.load(std::memory_order_acquire) != next_gen) {
                _mm_pause();
            }
        }
    }
};

/* Constructed on first use, not at program start: petrallm.exe links two copies of this file
   (petrallm_main.cpp), and a global constructor in the AVX2 copy would run on every CPU. */
static WorkerPool &worker_pool()
{
    static WorkerPool pool;
    return pool;
}
static int g_threads_opt = 0; /* --threads N; 0: min(logical CPUs, 12) */
static bool g_lm_head_q8 =
    false; /* --lm-head-q8: Q6_K LM head as Q8_BF16 (1.125 B/weight), not Q6_BF16 */
static uint32_t g_qsa_gpu_cap =
    8192; /* --qsa-gpu-cap: tokens of Qwen4 attention keys and values kept in VRAM (1 KB per token
             and layer); 0 = attention on the CPU */
static bool g_lm_fused_argmax =
    true; /* --no-fused-argmax clears it: greedy LM head as GEMV + argmax_p1/p2 */

/* Accurate AVX2 exp(x) via Cody-Waite range reduction + degree-6 polynomial (max rel err < 1e-6).
 */
static inline __m256 exp256_ps(__m256 x)
{
    const __m256 lo = _mm256_set1_ps(-87.33654475f);
    const __m256 hi = _mm256_set1_ps(88.37626266f);
    const __m256 log2e = _mm256_set1_ps(1.44269504088896341f);
    const __m256 ln2_hi = _mm256_set1_ps(0.693359375f);
    const __m256 ln2_lo = _mm256_set1_ps(-2.12194440e-4f);
    const __m256 c6 = _mm256_set1_ps(1.38888889e-3f);
    const __m256 c5 = _mm256_set1_ps(8.33333333e-3f);
    const __m256 c4 = _mm256_set1_ps(4.16666667e-2f);
    const __m256 c3 = _mm256_set1_ps(1.66666667e-1f);
    const __m256 c2 = _mm256_set1_ps(0.5f);
    const __m256 one = _mm256_set1_ps(1.0f);

    __m256 under = _mm256_cmp_ps(x, lo, _CMP_LE_OQ);
    x = _mm256_min_ps(_mm256_max_ps(x, lo), hi);
    __m256 k =
        _mm256_round_ps(_mm256_mul_ps(x, log2e), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    __m256 r = _mm256_fnmadd_ps(k, ln2_hi, x);
    r = _mm256_fnmadd_ps(k, ln2_lo, r);

    __m256 p = _mm256_fmadd_ps(c6, r, c5);
    p = _mm256_fmadd_ps(p, r, c4);
    p = _mm256_fmadd_ps(p, r, c3);
    p = _mm256_fmadd_ps(p, r, c2);
    p = _mm256_fmadd_ps(p, r, one);
    p = _mm256_fmadd_ps(p, r, one);

    __m256i ki = _mm256_add_epi32(_mm256_cvtps_epi32(k), _mm256_set1_epi32(127));
    __m256 pow2k = _mm256_castsi256_ps(_mm256_slli_epi32(ki, 23));
    __m256 res = _mm256_mul_ps(p, pow2k);
    return _mm256_andnot_ps(under, res);
}

static inline void silu_inplace_avx2(float *x, uint32_t n)
{
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 neg = _mm256_set1_ps(-0.0f);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 v = _mm256_loadu_ps(x + i);
        __m256 e = exp256_ps(_mm256_xor_ps(v, neg));
        _mm256_storeu_ps(x + i, _mm256_div_ps(v, _mm256_add_ps(one, e)));
    }
    for (; i < n; i++) {
        float v = x[i];
        x[i] = v / (1.0f + expf(-v));
    }
}

static inline void sigmoid_mul_inplace_avx2(float *dst, const float *gate, uint32_t n)
{
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 neg = _mm256_set1_ps(-0.0f);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 d = _mm256_loadu_ps(dst + i);
        __m256 g = _mm256_loadu_ps(gate + i);
        __m256 e = exp256_ps(_mm256_xor_ps(g, neg));
        _mm256_storeu_ps(dst + i, _mm256_div_ps(d, _mm256_add_ps(one, e)));
    }
    for (; i < n; i++) {
        dst[i] *= (1.0f / (1.0f + expf(-gate[i])));
    }
}

static inline void hc_collapse_avx2(float *out_cur, const float *xn, const float *gate, uint32_t hc,
                                    uint32_t D)
{
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 neg = _mm256_set1_ps(-0.0f);
    const float inv_hc = 1.0f / (float)hc;
    const __m256 invv = _mm256_set1_ps(inv_hc);
    uint32_t i = 0;
    for (; i + 8 <= D; i += 8) {
        __m256 acc = _mm256_setzero_ps();
        for (uint32_t s = 0; s < hc; s++) {
            __m256 xv = _mm256_loadu_ps(xn + (size_t)s * D + i);
            __m256 gv = _mm256_loadu_ps(gate + (size_t)s * D + i);
            __m256 sv = _mm256_div_ps(xv, _mm256_add_ps(one, exp256_ps(_mm256_xor_ps(gv, neg))));
            acc = _mm256_add_ps(acc, sv);
        }
        _mm256_storeu_ps(out_cur + i, _mm256_mul_ps(acc, invv));
    }
    for (; i < D; i++) {
        float acc = 0.0f;
        for (uint32_t s = 0; s < hc; s++) {
            float g = gate[(size_t)s * D + i];
            acc += xn[(size_t)s * D + i] / (1.0f + expf(-g));
        }
        out_cur[i] = acc * inv_hc;
    }
}

static void cpu_gemv_q8_0(const BlockQ8_0 *W, uint32_t M, uint32_t K, const float *x, float *y,
                          int n_threads)
{
    uint32_t nb = K / 32;

    if (n_threads <= 1 || M < 128) {
        for (uint32_t m = 0; m < M; m++) {
            y[m] = dot_q8_0_f32_avx2(W + (size_t)m * nb, x, nb);
        }
        return;
    }

    int nt = std::min(n_threads, (int)(M / 64));
    if (nt < 1) {
        nt = 1;
    }

    struct Job {
        const BlockQ8_0 *W;
        const float *x;
        float *y;
        uint32_t M, nb;
    } job = {W, x, y, M, nb};
    worker_pool().run(
        nt,
        [](void *p, int tid, int n) {
            auto *j = (const Job *)p;
            uint32_t r0 = (uint32_t)((uint64_t)tid * j->M / n);
            uint32_t r1 = (uint32_t)((uint64_t)(tid + 1) * j->M / n);
            for (uint32_t m = r0; m < r1; m++) {
                j->y[m] = dot_q8_0_f32_avx2(j->W + (size_t)m * j->nb, j->x, j->nb);
            }
        },
        &job);
}

static float dot_q4_0_f32_avx2(const BlockQ4_0 *row, const float *x, uint32_t nb)
{
    __m256 acc = _mm256_setzero_ps();
    const __m256i mask0f = _mm256_set1_epi32(0x0F);
    const __m256i eight = _mm256_set1_epi32(8);
    for (uint32_t b = 0; b < nb; b++) {
        float d = fp16_to_f32(row[b].d);
        const uint8_t *q = row[b].qs;
        const float *xp = x + b * 32;
        __m128i b0 = _mm_loadl_epi64((const __m128i *)(q + 0));
        __m128i b1 = _mm_loadl_epi64((const __m128i *)(q + 8));
        __m256i u0 = _mm256_cvtepu8_epi32(b0);
        __m256i u1 = _mm256_cvtepu8_epi32(b1);
        __m256 lo0 = _mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_and_si256(u0, mask0f), eight));
        __m256 lo1 = _mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_and_si256(u1, mask0f), eight));
        __m256 hi0 = _mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_srli_epi32(u0, 4), eight));
        __m256 hi1 = _mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_srli_epi32(u1, 4), eight));
        __m256 s = _mm256_mul_ps(lo0, _mm256_loadu_ps(xp + 0));
        s = _mm256_fmadd_ps(lo1, _mm256_loadu_ps(xp + 8), s);
        s = _mm256_fmadd_ps(hi0, _mm256_loadu_ps(xp + 16), s);
        s = _mm256_fmadd_ps(hi1, _mm256_loadu_ps(xp + 24), s);
        acc = _mm256_fmadd_ps(_mm256_set1_ps(d), s, acc);
    }
    return hsum256_ps(acc);
}

static void cpu_gemv_q4_0(const BlockQ4_0 *W, uint32_t M, uint32_t K, const float *x, float *y,
                          int n_threads)
{
    uint32_t nb = K / 32;

    if (n_threads <= 1 || M < 128) {
        for (uint32_t m = 0; m < M; m++) {
            y[m] = dot_q4_0_f32_avx2(W + (size_t)m * nb, x, nb);
        }
        return;
    }

    int nt = std::min(n_threads, (int)(M / 64));
    if (nt < 1) {
        nt = 1;
    }

    struct Job {
        const BlockQ4_0 *W;
        const float *x;
        float *y;
        uint32_t M, nb;
    } job = {W, x, y, M, nb};
    worker_pool().run(
        nt,
        [](void *p, int tid, int n) {
            auto *j = (const Job *)p;
            uint32_t r0 = (uint32_t)((uint64_t)tid * j->M / n);
            uint32_t r1 = (uint32_t)((uint64_t)(tid + 1) * j->M / n);
            for (uint32_t m = r0; m < r1; m++) {
                j->y[m] = dot_q4_0_f32_avx2(j->W + (size_t)m * j->nb, j->x, j->nb);
            }
        },
        &job);
}

static inline __m256 dot_iq4_sub32_avx2(const uint8_t *q, const float *xp, __m128i lut,
                                        __m128i mask0f)
{
    __m128i qb = _mm_loadu_si128((const __m128i *)q);
    __m128i lo_i8 = _mm_shuffle_epi8(lut, _mm_and_si128(qb, mask0f));
    __m128i hi_i8 = _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(qb, 4), mask0f));
    __m256 f0 = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(lo_i8));
    __m256 f1 = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_srli_si128(lo_i8, 8)));
    __m256 f2 = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(hi_i8));
    __m256 f3 = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_srli_si128(hi_i8, 8)));
    __m256 s = _mm256_mul_ps(f0, _mm256_loadu_ps(xp + 0));
    s = _mm256_fmadd_ps(f1, _mm256_loadu_ps(xp + 8), s);
    s = _mm256_fmadd_ps(f2, _mm256_loadu_ps(xp + 16), s);
    s = _mm256_fmadd_ps(f3, _mm256_loadu_ps(xp + 24), s);
    return s;
}

static float dot_iq4_nl_f32_avx2(const BlockIQ4_NL *row, const float *x, uint32_t nb)
{
    __m256 acc = _mm256_setzero_ps();
    const __m128i lut = _mm_loadu_si128((const __m128i *)kvalues_iq4nl);
    const __m128i mask0f = _mm_set1_epi8(0x0F);
    for (uint32_t b = 0; b < nb; b++) {
        float d = fp16_to_f32(row[b].d);
        __m256 s = dot_iq4_sub32_avx2(row[b].qs, x + b * 32, lut, mask0f);
        acc = _mm256_fmadd_ps(_mm256_set1_ps(d), s, acc);
    }
    return hsum256_ps(acc);
}

static float dot_iq4_xs_f32_avx2(const BlockIQ4_XS *row, const float *x, uint32_t nsb)
{
    __m256 acc = _mm256_setzero_ps();
    const __m128i lut = _mm_loadu_si128((const __m128i *)kvalues_iq4nl);
    const __m128i mask0f = _mm_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockIQ4_XS &B = row[sb];
        float d = fp16_to_f32(B.d);
        uint16_t sh = B.scales_h;
        const float *xb = x + sb * 256;
        for (int ib = 0; ib < 8; ib++) {
            int ls =
                ((B.scales_l[ib >> 1] >> (4 * (ib & 1))) & 0x0F) | (((sh >> (2 * ib)) & 0x03) << 4);
            float dl = d * (float)(ls - 32);
            __m256 s = dot_iq4_sub32_avx2(B.qs + ib * 16, xb + ib * 32, lut, mask0f);
            acc = _mm256_fmadd_ps(_mm256_set1_ps(dl), s, acc);
        }
    }
    return hsum256_ps(acc);
}

static float dot_q4_k_f32_avx2(const BlockQ4_K *row, const float *x, uint32_t nsb)
{
    __m256 acc = _mm256_setzero_ps();
    const __m256i mask0f = _mm256_set1_epi32(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ4_K &B = row[sb];
        float d = fp16_to_f32(B.d), dmin = fp16_to_f32(B.dmin);
        const uint8_t *q = B.qs;
        int is = 0;
        for (int j = 0; j < 256; j += 64) {
            uint8_t sc0, m0, sc1, m1;

            if (is < 4) {
                sc0 = B.scales[is] & 63;
                m0 = B.scales[is + 4] & 63;
                sc1 = B.scales[is + 1] & 63;
                m1 = B.scales[is + 5] & 63;
            } else {
                sc0 = (B.scales[is + 4] & 0xF) | ((B.scales[is - 4] >> 6) << 4);
                m0 = (B.scales[is + 4] >> 4) | ((B.scales[is] >> 6) << 4);
                sc1 = (B.scales[is + 5] & 0xF) | ((B.scales[is - 3] >> 6) << 4);
                m1 = (B.scales[is + 5] >> 4) | ((B.scales[is + 1] >> 6) << 4);
            }

            float d1 = d * (float)sc0, m1f = dmin * (float)m0;
            float d2 = d * (float)sc1, m2f = dmin * (float)m1;
            const float *xp = x + sb * 256 + j;
            __m256 sum_q1 = _mm256_setzero_ps(), sum_x1 = _mm256_setzero_ps();
            __m256 sum_q2 = _mm256_setzero_ps(), sum_x2 = _mm256_setzero_ps();
            for (int l = 0; l < 32; l += 8) {
                __m256i u = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(q + l)));
                __m256 x1 = _mm256_loadu_ps(xp + l);
                __m256 x2 = _mm256_loadu_ps(xp + 32 + l);
                sum_q1 =
                    _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_and_si256(u, mask0f)), x1, sum_q1);
                sum_x1 = _mm256_add_ps(sum_x1, x1);
                sum_q2 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(u, 4)), x2, sum_q2);
                sum_x2 = _mm256_add_ps(sum_x2, x2);
            }
            acc = _mm256_fmadd_ps(_mm256_set1_ps(d1), sum_q1, acc);
            acc = _mm256_fnmadd_ps(_mm256_set1_ps(m1f), sum_x1, acc);
            acc = _mm256_fmadd_ps(_mm256_set1_ps(d2), sum_q2, acc);
            acc = _mm256_fnmadd_ps(_mm256_set1_ps(m2f), sum_x2, acc);
            q += 32;
            is += 2;
        }
    }
    return hsum256_ps(acc);
}

static float dot_dequant_32_f32_avx2(const uint8_t *row, uint32_t qtype, const float *x,
                                     uint32_t nb)
{
    __m256 acc = _mm256_setzero_ps();
    float f32[32];
    size_t bsz = (qtype == GGML_Q4_1)   ? sizeof(BlockQ4_1)
                 : (qtype == GGML_Q5_0) ? sizeof(BlockQ5_0)
                                        : sizeof(BlockQ5_1);
    for (uint32_t b = 0; b < nb; b++) {
        const uint8_t *bp = row + (size_t)b * bsz;

        if (qtype == GGML_Q4_1) {
            dequant_q4_1_block(*(const BlockQ4_1 *)bp, f32);
        } else if (qtype == GGML_Q5_0) {
            dequant_q5_0_block(*(const BlockQ5_0 *)bp, f32);
        } else {
            dequant_q5_1_block(*(const BlockQ5_1 *)bp, f32);
        }

        const float *xp = x + b * 32;
        for (int i = 0; i < 32; i += 8) {
            acc = _mm256_fmadd_ps(_mm256_loadu_ps(f32 + i), _mm256_loadu_ps(xp + i), acc);
        }
    }
    return hsum256_ps(acc);
}

static float dot_dequant_k_f32_avx2(const uint8_t *row, uint32_t qtype, const float *x,
                                    uint32_t nsb)
{
    __m256 acc = _mm256_setzero_ps();
    float f256[256];
    size_t bsz = (qtype == GGML_Q2_K)   ? sizeof(BlockQ2_K)
                 : (qtype == GGML_Q3_K) ? sizeof(BlockQ3_K)
                 : (qtype == GGML_Q5_K) ? sizeof(BlockQ5_K)
                                        : sizeof(BlockQ6_K);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const uint8_t *bp = row + (size_t)sb * bsz;

        if (qtype == GGML_Q2_K) {
            dequant_q2_k_block(*(const BlockQ2_K *)bp, f256);
        } else if (qtype == GGML_Q3_K) {
            dequant_q3_k_block(*(const BlockQ3_K *)bp, f256);
        } else if (qtype == GGML_Q5_K) {
            dequant_q5_k_block(*(const BlockQ5_K *)bp, f256);
        } else {
            dequant_q6_k_block(*(const BlockQ6_K *)bp, f256);
        }

        const float *xp = x + sb * 256;
        for (int i = 0; i < 256; i += 8) {
            acc = _mm256_fmadd_ps(_mm256_loadu_ps(f256 + i), _mm256_loadu_ps(xp + i), acc);
        }
    }
    return hsum256_ps(acc);
}

static inline void dot_iq4_xs_2rows_avx2(const BlockIQ4_XS *row0, const BlockIQ4_XS *row1,
                                         const float *x, uint32_t nsb, float &out0, float &out1)
{
    __m256 acc0 = _mm256_setzero_ps();
    __m256 acc1 = _mm256_setzero_ps();
    const __m128i lut = _mm_loadu_si128((const __m128i *)kvalues_iq4nl);
    const __m128i mask0f = _mm_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockIQ4_XS &B0 = row0[sb];
        const BlockIQ4_XS &B1 = row1[sb];
        float d0 = fp16_to_f32(B0.d), d1 = fp16_to_f32(B1.d);
        uint16_t sh0 = B0.scales_h, sh1 = B1.scales_h;
        const float *xb = x + sb * 256;
        for (int ib = 0; ib < 8; ib++) {
            const float *xp = xb + ib * 32;
            __m256 x0 = _mm256_loadu_ps(xp + 0);
            __m256 x1 = _mm256_loadu_ps(xp + 8);
            __m256 x2 = _mm256_loadu_ps(xp + 16);
            __m256 x3 = _mm256_loadu_ps(xp + 24);

            int ls0 = ((B0.scales_l[ib >> 1] >> (4 * (ib & 1))) & 0x0F) |
                      (((sh0 >> (2 * ib)) & 0x03) << 4);
            int ls1 = ((B1.scales_l[ib >> 1] >> (4 * (ib & 1))) & 0x0F) |
                      (((sh1 >> (2 * ib)) & 0x03) << 4);
            float dl0 = d0 * (float)(ls0 - 32);
            float dl1 = d1 * (float)(ls1 - 32);

            __m128i q0 = _mm_loadu_si128((const __m128i *)(B0.qs + ib * 16));
            __m128i lo0 = _mm_shuffle_epi8(lut, _mm_and_si128(q0, mask0f));
            __m128i hi0 = _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(q0, 4), mask0f));
            __m256 s0 = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(lo0)), x0);
            s0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_srli_si128(lo0, 8))),
                                 x1, s0);
            s0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(hi0)), x2, s0);
            s0 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_srli_si128(hi0, 8))),
                                 x3, s0);
            acc0 = _mm256_fmadd_ps(_mm256_set1_ps(dl0), s0, acc0);

            __m128i q1 = _mm_loadu_si128((const __m128i *)(B1.qs + ib * 16));
            __m128i lo1 = _mm_shuffle_epi8(lut, _mm_and_si128(q1, mask0f));
            __m128i hi1 = _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(q1, 4), mask0f));
            __m256 s1 = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(lo1)), x0);
            s1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_srli_si128(lo1, 8))),
                                 x1, s1);
            s1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(hi1)), x2, s1);
            s1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_srli_si128(hi1, 8))),
                                 x3, s1);
            acc1 = _mm256_fmadd_ps(_mm256_set1_ps(dl1), s1, acc1);
        }
    }
    out0 = hsum256_ps(acc0);
    out1 = hsum256_ps(acc1);
}

static inline void dot_q4_k_2rows_avx2(const BlockQ4_K *row0, const BlockQ4_K *row1, const float *x,
                                       uint32_t nsb, float &out0, float &out1)
{
    __m256 acc0 = _mm256_setzero_ps();
    __m256 acc1 = _mm256_setzero_ps();
    const __m256i mask0f = _mm256_set1_epi32(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ4_K &B0 = row0[sb];
        const BlockQ4_K &B1 = row1[sb];
        float d0 = fp16_to_f32(B0.d), dm0 = fp16_to_f32(B0.dmin);
        float d1 = fp16_to_f32(B1.d), dm1 = fp16_to_f32(B1.dmin);
        const uint8_t *q0 = B0.qs, *q1 = B1.qs;
        int is = 0;
        for (int j = 0; j < 256; j += 64) {
            uint8_t a_sc0, a_m0, a_sc1, a_m1, b_sc0, b_m0, b_sc1, b_m1;

            if (is < 4) {
                a_sc0 = B0.scales[is] & 63;
                a_m0 = B0.scales[is + 4] & 63;
                a_sc1 = B0.scales[is + 1] & 63;
                a_m1 = B0.scales[is + 5] & 63;
                b_sc0 = B1.scales[is] & 63;
                b_m0 = B1.scales[is + 4] & 63;
                b_sc1 = B1.scales[is + 1] & 63;
                b_m1 = B1.scales[is + 5] & 63;
            } else {
                a_sc0 = (B0.scales[is + 4] & 0xF) | ((B0.scales[is - 4] >> 6) << 4);
                a_m0 = (B0.scales[is + 4] >> 4) | ((B0.scales[is] >> 6) << 4);
                a_sc1 = (B0.scales[is + 5] & 0xF) | ((B0.scales[is - 3] >> 6) << 4);
                a_m1 = (B0.scales[is + 5] >> 4) | ((B0.scales[is + 1] >> 6) << 4);
                b_sc0 = (B1.scales[is + 4] & 0xF) | ((B1.scales[is - 4] >> 6) << 4);
                b_m0 = (B1.scales[is + 4] >> 4) | ((B1.scales[is] >> 6) << 4);
                b_sc1 = (B1.scales[is + 5] & 0xF) | ((B1.scales[is - 3] >> 6) << 4);
                b_m1 = (B1.scales[is + 5] >> 4) | ((B1.scales[is + 1] >> 6) << 4);
            }

            const float *xp = x + sb * 256 + j;
            __m256 sx1 = _mm256_setzero_ps(), sx2 = _mm256_setzero_ps();
            __m256 aq1 = _mm256_setzero_ps(), aq2 = _mm256_setzero_ps();
            __m256 bq1 = _mm256_setzero_ps(), bq2 = _mm256_setzero_ps();
            for (int l = 0; l < 32; l += 8) {
                __m256 x1 = _mm256_loadu_ps(xp + l);
                __m256 x2 = _mm256_loadu_ps(xp + 32 + l);
                sx1 = _mm256_add_ps(sx1, x1);
                sx2 = _mm256_add_ps(sx2, x2);
                __m256i u0 = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(q0 + l)));
                aq1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_and_si256(u0, mask0f)), x1, aq1);
                aq2 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(u0, 4)), x2, aq2);
                __m256i u1 = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(q1 + l)));
                bq1 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_and_si256(u1, mask0f)), x1, bq1);
                bq2 = _mm256_fmadd_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(u1, 4)), x2, bq2);
            }
            acc0 = _mm256_fmadd_ps(_mm256_set1_ps(d0 * (float)a_sc0), aq1, acc0);
            acc0 = _mm256_fnmadd_ps(_mm256_set1_ps(dm0 * (float)a_m0), sx1, acc0);
            acc0 = _mm256_fmadd_ps(_mm256_set1_ps(d0 * (float)a_sc1), aq2, acc0);
            acc0 = _mm256_fnmadd_ps(_mm256_set1_ps(dm0 * (float)a_m1), sx2, acc0);
            acc1 = _mm256_fmadd_ps(_mm256_set1_ps(d1 * (float)b_sc0), bq1, acc1);
            acc1 = _mm256_fnmadd_ps(_mm256_set1_ps(dm1 * (float)b_m0), sx1, acc1);
            acc1 = _mm256_fmadd_ps(_mm256_set1_ps(d1 * (float)b_sc1), bq2, acc1);
            acc1 = _mm256_fnmadd_ps(_mm256_set1_ps(dm1 * (float)b_m1), sx2, acc1);
            q0 += 32;
            q1 += 32;
            is += 2;
        }
    }
    out0 = hsum256_ps(acc0);
    out1 = hsum256_ps(acc1);
}

/* 2-row FP32 AVX2 dot product (halves x loads for 40-layer MoE router) */
static inline void dot_f32_2rows_avx2(const float *row0, const float *row1, const float *x,
                                      uint32_t K, float &out0, float &out1)
{
    __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps();
    uint32_t i = 0;
    for (; i + 8 <= K; i += 8) {
        __m256 xv = _mm256_loadu_ps(x + i);
        a0 = _mm256_fmadd_ps(_mm256_loadu_ps(row0 + i), xv, a0);
        a1 = _mm256_fmadd_ps(_mm256_loadu_ps(row1 + i), xv, a1);
    }
    float s0 = hsum256_ps(a0), s1 = hsum256_ps(a1);
    for (; i < K; i++) {
        s0 += row0[i] * x[i];
        s1 += row1[i] * x[i];
    }
    out0 = s0;
    out1 = s1;
}

/* Q8_K activation block (256 weights) for integer AVX2 CPU MoE dot products */
struct BlockQ8_K {
    float d;
    int8_t qs[256];
    int16_t bsums[16];
};

static inline void quantize_f32_to_q8_k(const float *x, BlockQ8_K *y, uint32_t K)
{
    uint32_t nsb = K / 256u;
    const __m256 sign_mask = _mm256_set1_ps(-0.0f);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const float *p = x + (size_t)sb * 256u;
        __m256 vmax = _mm256_setzero_ps();
        for (uint32_t i = 0; i < 256u; i += 8u) {
            vmax = _mm256_max_ps(vmax, _mm256_andnot_ps(sign_mask, _mm256_loadu_ps(p + i)));
        }
        __m128 hi = _mm256_extractf128_ps(vmax, 1);
        __m128 lo = _mm256_castps256_ps128(vmax);
        __m128 m4 = _mm_max_ps(lo, hi);
        m4 = _mm_max_ps(m4, _mm_movehl_ps(m4, m4));
        m4 = _mm_max_ss(m4, _mm_shuffle_ps(m4, m4, 1));

        float amax = _mm_cvtss_f32(m4);
        if (amax == 0.0f) {
            y[sb].d = 0.0f;
            memset(y[sb].qs, 0, 256);
            memset(y[sb].bsums, 0, sizeof(y[sb].bsums));
            continue;
        }

        float d = amax / 127.0f;
        float id = 127.0f / amax;
        y[sb].d = d;
        __m256 vid = _mm256_set1_ps(id);
        __m256 vmn = _mm256_set1_ps(-127.0f);
        __m256 vmx = _mm256_set1_ps(127.0f);
        int32_t tmp[8];
        for (uint32_t c = 0; c < 16u; c++) {
            int32_t bsum = 0;
            for (uint32_t sub = 0; sub < 2u; sub++) {
                uint32_t base = c * 16u + sub * 8u;
                __m256 v = _mm256_min_ps(
                    vmx, _mm256_max_ps(vmn, _mm256_mul_ps(_mm256_loadu_ps(p + base), vid)));
                _mm256_storeu_si256((__m256i *)tmp, _mm256_cvtps_epi32(v));
                for (uint32_t k = 0; k < 8u; k++) {
                    int8_t qv = (int8_t)tmp[k];
                    y[sb].qs[base + k] = qv;
                    bsum += (int32_t)qv;
                }
            }
            y[sb].bsums[c] = (int16_t)bsum;
        }
    }
}

/* Q8_K activations in the order dot_iq4_xs_q8kp_avx2 reads them. IQ4_XS keeps sub-blocks ib and
   ib+1 (32 weights each, ib even) in 32 bytes of qs: the low nibbles are weights 0..15 of both, the
   high nibbles weights 16..31. Each 64 values of qs are reordered to x(ib)[0..15], x(ib+1)[0..15],
   x(ib)[16..31], x(ib+1)[16..31], so that one 32-byte load of activations meets each nibble half.
 */
static inline void q8k_to_iq4_pair_order(const BlockQ8_K *src, BlockQ8_K *dst, uint32_t nsb)
{
    for (uint32_t sb = 0; sb < nsb; sb++) {
        dst[sb].d = src[sb].d;
        memcpy(dst[sb].bsums, src[sb].bsums, sizeof(dst[sb].bsums));
        for (int p = 0; p < 4; p++) {
            __m256i a = _mm256_loadu_si256((const __m256i *)(src[sb].qs + p * 64));
            __m256i b = _mm256_loadu_si256((const __m256i *)(src[sb].qs + p * 64 + 32));
            _mm256_storeu_si256((__m256i *)(dst[sb].qs + p * 64),
                                _mm256_permute2x128_si256(a, b, 0x20));
            _mm256_storeu_si256((__m256i *)(dst[sb].qs + p * 64 + 32),
                                _mm256_permute2x128_si256(a, b, 0x31));
        }
    }
}

/* NR IQ4_XS rows times one Q8_K vector in pair order (q8k_to_iq4_pair_order).
   - Per row and super-block the 8 sub-block scales are decoded once with AVX2 into 4 vectors of
     int16 pairs: sub-block ib in the low 128 bits, ib+1 in the high 128 bits.
   - One 32-byte load of qs covers two sub-blocks; no 128-bit insert per sub-block.
   - The integer sums of the low-nibble (aA) and high-nibble (aB) halves are folded into the lane
     order of dot_iq4_xs_q8k_2rows_avx2 before the conversion to float, so the result is
     bit-identical to that kernel (checked in --selftest).
   - pf_ahead != 0: per super-block, the 136 bytes at rows[r] + pf_ahead are prefetched. */
template <int NR>
static __forceinline void dot_iq4_xs_q8kp_avx2(const BlockIQ4_XS *const *rows, const BlockQ8_K *q8p,
                                               uint32_t nsb, ptrdiff_t pf_ahead, float *out)
{
    const __m256i lut =
        _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)kvalues_iq4nl));
    const __m256i m4 = _mm256_set1_epi8(0x0F);
    const __m256i sh_lo = _mm256_setr_epi32(0, 4, 8, 12, 16, 20, 24, 28);
    const __m256i sh_hi = _mm256_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14);
    __m256 acc[NR];
    for (int r = 0; r < NR; r++) {
        acc[r] = _mm256_setzero_ps();
    }
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const int8_t *xq = q8p[sb].qs;
        __m256i sc[NR][4];
        __m256i aA[NR], aB[NR];
        for (int r = 0; r < NR; r++) {
            const BlockIQ4_XS &B = rows[r][sb];

            if (pf_ahead) {
                const char *pf = (const char *)&B + pf_ahead;
                _mm_prefetch(pf, _MM_HINT_T0);
                _mm_prefetch(pf + 64, _MM_HINT_T0);
                _mm_prefetch(pf + 128, _MM_HINT_T0);
            }

            uint32_t sl;
            memcpy(&sl, B.scales_l, 4);
            __m256i lo = _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32((int)sl), sh_lo),
                                          _mm256_set1_epi32(0x0F));
            __m256i hi =
                _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32((int)B.scales_h), sh_hi),
                                 _mm256_set1_epi32(0x03));
            __m256i s = _mm256_sub_epi32(_mm256_or_si256(lo, _mm256_slli_epi32(hi, 4)),
                                         _mm256_set1_epi32(32));
            __m256i s2 = _mm256_or_si256(_mm256_and_si256(s, _mm256_set1_epi32(0xFFFF)),
                                         _mm256_slli_epi32(s, 16));
            sc[r][0] = _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(0, 0, 0, 0, 1, 1, 1, 1));
            sc[r][1] = _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(2, 2, 2, 2, 3, 3, 3, 3));
            sc[r][2] = _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(4, 4, 4, 4, 5, 5, 5, 5));
            sc[r][3] = _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(6, 6, 6, 6, 7, 7, 7, 7));
            aA[r] = _mm256_setzero_si256();
            aB[r] = _mm256_setzero_si256();
        }
        for (int p = 0; p < 4; p++) {
            __m256i xA = _mm256_loadu_si256((const __m256i *)(xq + p * 64));
            __m256i xB = _mm256_loadu_si256((const __m256i *)(xq + p * 64 + 32));
            __m256i axA = _mm256_abs_epi8(xA);
            __m256i axB = _mm256_abs_epi8(xB);
            for (int r = 0; r < NR; r++) {
                __m256i q = _mm256_loadu_si256((const __m256i *)(rows[r][sb].qs + p * 32));
                __m256i wA = _mm256_shuffle_epi8(lut, _mm256_and_si256(q, m4));
                __m256i wB =
                    _mm256_shuffle_epi8(lut, _mm256_and_si256(_mm256_srli_epi16(q, 4), m4));
                aA[r] = _mm256_add_epi32(
                    aA[r], _mm256_madd_epi16(_mm256_maddubs_epi16(axA, _mm256_sign_epi8(wA, xA)),
                                             sc[r][p]));
                aB[r] = _mm256_add_epi32(
                    aB[r], _mm256_madd_epi16(_mm256_maddubs_epi16(axB, _mm256_sign_epi8(wB, xB)),
                                             sc[r][p]));
            }
        }
        float qd = q8p[sb].d;
        for (int r = 0; r < NR; r++) {
            __m128i lo4 =
                _mm_add_epi32(_mm256_castsi256_si128(aA[r]), _mm256_extracti128_si256(aA[r], 1));
            __m128i hi4 =
                _mm_add_epi32(_mm256_castsi256_si128(aB[r]), _mm256_extracti128_si256(aB[r], 1));
            float d = fp16_to_f32_f16c(rows[r][sb].d) * qd;
            acc[r] = _mm256_fmadd_ps(_mm256_set1_ps(d),
                                     _mm256_cvtepi32_ps(_mm256_set_m128i(hi4, lo4)), acc[r]);
        }
    }
    for (int r = 0; r < NR; r++) {
        out[r] = hsum256_ps(acc[r]);
    }
}

/* Accumulate 4 IQ4_XS rows scaled by w into caller-owned acc[0..3] (Pass 2 expert-inner reduction).
 */
static __forceinline void dot_iq4_xs_q8kp_acc4_avx2(const BlockIQ4_XS *const rows[4],
                                                    const BlockQ8_K *q8p, uint32_t nsb, float w,
                                                    ptrdiff_t pf_ahead, __m256 acc[4])
{
    const __m256i lut =
        _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)kvalues_iq4nl));
    const __m256i m4 = _mm256_set1_epi8(0x0F);
    const __m256i sh_lo = _mm256_setr_epi32(0, 4, 8, 12, 16, 20, 24, 28);
    const __m256i sh_hi = _mm256_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const int8_t *xq = q8p[sb].qs;
        __m256i sc[4][4];
        __m256i aA[4], aB[4];
        for (int r = 0; r < 4; r++) {
            const BlockIQ4_XS &B = rows[r][sb];

            if (pf_ahead) {
                const char *pf = (const char *)&B + pf_ahead;
                _mm_prefetch(pf, _MM_HINT_T0);
                _mm_prefetch(pf + 64, _MM_HINT_T0);
                _mm_prefetch(pf + 128, _MM_HINT_T0);
            }

            uint32_t sl;
            memcpy(&sl, B.scales_l, 4);
            __m256i lo = _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32((int)sl), sh_lo),
                                          _mm256_set1_epi32(0x0F));
            __m256i hi =
                _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32((int)B.scales_h), sh_hi),
                                 _mm256_set1_epi32(0x03));
            __m256i s = _mm256_sub_epi32(_mm256_or_si256(lo, _mm256_slli_epi32(hi, 4)),
                                         _mm256_set1_epi32(32));
            __m256i s2 = _mm256_or_si256(_mm256_and_si256(s, _mm256_set1_epi32(0xFFFF)),
                                         _mm256_slli_epi32(s, 16));
            sc[r][0] = _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(0, 0, 0, 0, 1, 1, 1, 1));
            sc[r][1] = _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(2, 2, 2, 2, 3, 3, 3, 3));
            sc[r][2] = _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(4, 4, 4, 4, 5, 5, 5, 5));
            sc[r][3] = _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(6, 6, 6, 6, 7, 7, 7, 7));
            aA[r] = _mm256_setzero_si256();
            aB[r] = _mm256_setzero_si256();
        }
        for (int p = 0; p < 4; p++) {
            __m256i xA = _mm256_loadu_si256((const __m256i *)(xq + p * 64));
            __m256i xB = _mm256_loadu_si256((const __m256i *)(xq + p * 64 + 32));
            __m256i axA = _mm256_abs_epi8(xA);
            __m256i axB = _mm256_abs_epi8(xB);
            for (int r = 0; r < 4; r++) {
                __m256i q = _mm256_loadu_si256((const __m256i *)(rows[r][sb].qs + p * 32));
                __m256i wA = _mm256_shuffle_epi8(lut, _mm256_and_si256(q, m4));
                __m256i wB =
                    _mm256_shuffle_epi8(lut, _mm256_and_si256(_mm256_srli_epi16(q, 4), m4));
                aA[r] = _mm256_add_epi32(
                    aA[r], _mm256_madd_epi16(_mm256_maddubs_epi16(axA, _mm256_sign_epi8(wA, xA)),
                                             sc[r][p]));
                aB[r] = _mm256_add_epi32(
                    aB[r], _mm256_madd_epi16(_mm256_maddubs_epi16(axB, _mm256_sign_epi8(wB, xB)),
                                             sc[r][p]));
            }
        }
        float qdw = q8p[sb].d * w;
        for (int r = 0; r < 4; r++) {
            __m128i lo4 =
                _mm_add_epi32(_mm256_castsi256_si128(aA[r]), _mm256_extracti128_si256(aA[r], 1));
            __m128i hi4 =
                _mm_add_epi32(_mm256_castsi256_si128(aB[r]), _mm256_extracti128_si256(aB[r], 1));
            float d = fp16_to_f32_f16c(rows[r][sb].d) * qdw;
            acc[r] = _mm256_fmadd_ps(_mm256_set1_ps(d),
                                     _mm256_cvtepi32_ps(_mm256_set_m128i(hi4, lo4)), acc[r]);
        }
    }
}

static inline void dot_iq4_xs_q8k_2rows_avx2(const BlockIQ4_XS *row0, const BlockIQ4_XS *row1,
                                             const BlockQ8_K *q8, uint32_t nsb, float &out0,
                                             float &out1)
{
    __m256 acc0 = _mm256_setzero_ps();
    __m256 acc1 = _mm256_setzero_ps();
    const __m256i lut256 =
        _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)kvalues_iq4nl));
    const __m256i mask0f256 = _mm256_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockIQ4_XS &B0 = row0[sb];
        const BlockIQ4_XS &B1 = row1[sb];
        float qd = q8[sb].d;
        float d0 = fp16_to_f32(B0.d) * qd;
        float d1 = fp16_to_f32(B1.d) * qd;
        uint16_t sh0 = B0.scales_h, sh1 = B1.scales_h;
        __m256i ai0 = _mm256_setzero_si256(), ai1 = _mm256_setzero_si256();
        for (int ib = 0; ib < 8; ib++) {
            __m256i x8 = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + ib * 32));
            __m256i ax8 = _mm256_abs_epi8(x8);
            int sft = 4 * (ib & 1), hft = 2 * ib;
            int16_t s0 =
                (int16_t)((((B0.scales_l[ib >> 1] >> sft) & 0x0F) | (((sh0 >> hft) & 0x03) << 4)) -
                          32);
            int16_t s1 =
                (int16_t)((((B1.scales_l[ib >> 1] >> sft) & 0x0F) | (((sh1 >> hft) & 0x03) << 4)) -
                          32);

            __m128i q0 = _mm_loadu_si128((const __m128i *)(B0.qs + ib * 16));
            __m256i w0 = _mm256_shuffle_epi8(
                lut256, _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(q0, 4), q0), mask0f256));
            ai0 = _mm256_add_epi32(
                ai0, _mm256_madd_epi16(_mm256_maddubs_epi16(ax8, _mm256_sign_epi8(w0, x8)),
                                       _mm256_set1_epi16(s0)));

            __m128i q1 = _mm_loadu_si128((const __m128i *)(B1.qs + ib * 16));
            __m256i w1 = _mm256_shuffle_epi8(
                lut256, _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(q1, 4), q1), mask0f256));
            ai1 = _mm256_add_epi32(
                ai1, _mm256_madd_epi16(_mm256_maddubs_epi16(ax8, _mm256_sign_epi8(w1, x8)),
                                       _mm256_set1_epi16(s1)));
        }
        acc0 = _mm256_fmadd_ps(_mm256_set1_ps(d0), _mm256_cvtepi32_ps(ai0), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_set1_ps(d1), _mm256_cvtepi32_ps(ai1), acc1);
    }
    out0 = hsum256_ps(acc0);
    out1 = hsum256_ps(acc1);
}

static inline float dot_iq4_xs_q8k_avx2(const BlockIQ4_XS *row, const BlockQ8_K *q8, uint32_t nsb)
{
    __m256 acc = _mm256_setzero_ps();
    const __m256i lut256 =
        _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)kvalues_iq4nl));
    const __m256i mask0f256 = _mm256_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockIQ4_XS &B = row[sb];
        float d = fp16_to_f32(B.d) * q8[sb].d;
        uint16_t sh = B.scales_h;
        __m256i ai = _mm256_setzero_si256();
        for (int ib = 0; ib < 8; ib++) {
            __m256i x8 = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + ib * 32));
            __m256i ax8 = _mm256_abs_epi8(x8);
            int16_t s = (int16_t)((((B.scales_l[ib >> 1] >> (4 * (ib & 1))) & 0x0F) |
                                   (((sh >> (2 * ib)) & 0x03) << 4)) -
                                  32);
            __m128i q = _mm_loadu_si128((const __m128i *)(B.qs + ib * 16));
            __m256i w = _mm256_shuffle_epi8(
                lut256, _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(q, 4), q), mask0f256));
            ai = _mm256_add_epi32(
                ai, _mm256_madd_epi16(_mm256_maddubs_epi16(ax8, _mm256_sign_epi8(w, x8)),
                                      _mm256_set1_epi16(s)));
        }
        acc = _mm256_fmadd_ps(_mm256_set1_ps(d), _mm256_cvtepi32_ps(ai), acc);
    }
    return hsum256_ps(acc);
}

static inline void dot_q4_k_q8k_2rows_avx2(const BlockQ4_K *row0, const BlockQ4_K *row1,
                                           const BlockQ8_K *q8, uint32_t nsb, float &out0,
                                           float &out1)
{
    __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
    float smin0 = 0.0f, smin1 = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ4_K &B0 = row0[sb];
        const BlockQ4_K &B1 = row1[sb];
        float qd = q8[sb].d;
        float d0 = fp16_to_f32(B0.d) * qd, dm0 = fp16_to_f32(B0.dmin) * qd;
        float d1 = fp16_to_f32(B1.d) * qd, dm1 = fp16_to_f32(B1.dmin) * qd;
        const int16_t *bs = q8[sb].bsums;
        __m256i ai0 = _mm256_setzero_si256(), ai1 = _mm256_setzero_si256();
        int32_t sm0 = 0, sm1 = 0;
        const uint8_t *q0 = B0.qs, *q1 = B1.qs;
        int is = 0;
        for (int pair = 0; pair < 4; pair++) {
            uint8_t a_sc0, a_m0, a_sc1, a_m1, b_sc0, b_m0, b_sc1, b_m1;

            if (is < 4) {
                a_sc0 = B0.scales[is] & 63;
                a_m0 = B0.scales[is + 4] & 63;
                a_sc1 = B0.scales[is + 1] & 63;
                a_m1 = B0.scales[is + 5] & 63;
                b_sc0 = B1.scales[is] & 63;
                b_m0 = B1.scales[is + 4] & 63;
                b_sc1 = B1.scales[is + 1] & 63;
                b_m1 = B1.scales[is + 5] & 63;
            } else {
                a_sc0 = (B0.scales[is + 4] & 0xF) | ((B0.scales[is - 4] >> 6) << 4);
                a_m0 = (B0.scales[is + 4] >> 4) | ((B0.scales[is] >> 6) << 4);
                a_sc1 = (B0.scales[is + 5] & 0xF) | ((B0.scales[is - 3] >> 6) << 4);
                a_m1 = (B0.scales[is + 5] >> 4) | ((B0.scales[is + 1] >> 6) << 4);
                b_sc0 = (B1.scales[is + 4] & 0xF) | ((B1.scales[is - 4] >> 6) << 4);
                b_m0 = (B1.scales[is + 4] >> 4) | ((B1.scales[is] >> 6) << 4);
                b_sc1 = (B1.scales[is + 5] & 0xF) | ((B1.scales[is - 3] >> 6) << 4);
                b_m1 = (B1.scales[is + 5] >> 4) | ((B1.scales[is + 1] >> 6) << 4);
            }

            int32_t bs0 = (int32_t)bs[pair * 4 + 0] + (int32_t)bs[pair * 4 + 1];
            int32_t bs1 = (int32_t)bs[pair * 4 + 2] + (int32_t)bs[pair * 4 + 3];
            sm0 += (int32_t)a_m0 * bs0 + (int32_t)a_m1 * bs1;
            sm1 += (int32_t)b_m0 * bs0 + (int32_t)b_m1 * bs1;

            __m256i x_lo = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + pair * 64));
            __m256i x_hi = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + pair * 64 + 32));

            __m256i qb0 = _mm256_loadu_si256((const __m256i *)q0);
            ai0 = _mm256_add_epi32(
                ai0, _mm256_madd_epi16(_mm256_maddubs_epi16(_mm256_and_si256(qb0, mask0f), x_lo),
                                       _mm256_set1_epi16((int16_t)a_sc0)));
            ai0 = _mm256_add_epi32(
                ai0,
                _mm256_madd_epi16(
                    _mm256_maddubs_epi16(_mm256_and_si256(_mm256_srli_epi16(qb0, 4), mask0f), x_hi),
                    _mm256_set1_epi16((int16_t)a_sc1)));

            __m256i qb1 = _mm256_loadu_si256((const __m256i *)q1);
            ai1 = _mm256_add_epi32(
                ai1, _mm256_madd_epi16(_mm256_maddubs_epi16(_mm256_and_si256(qb1, mask0f), x_lo),
                                       _mm256_set1_epi16((int16_t)b_sc0)));
            ai1 = _mm256_add_epi32(
                ai1,
                _mm256_madd_epi16(
                    _mm256_maddubs_epi16(_mm256_and_si256(_mm256_srli_epi16(qb1, 4), mask0f), x_hi),
                    _mm256_set1_epi16((int16_t)b_sc1)));

            q0 += 32;
            q1 += 32;
            is += 2;
        }
        acc0 = _mm256_fmadd_ps(_mm256_set1_ps(d0), _mm256_cvtepi32_ps(ai0), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_set1_ps(d1), _mm256_cvtepi32_ps(ai1), acc1);
        smin0 += dm0 * (float)sm0;
        smin1 += dm1 * (float)sm1;
    }
    out0 = hsum256_ps(acc0) - smin0;
    out1 = hsum256_ps(acc1) - smin1;
}

static inline float dot_q4_k_q8k_avx2(const BlockQ4_K *row, const BlockQ8_K *q8, uint32_t nsb)
{
    __m256 acc = _mm256_setzero_ps();
    float smin = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ4_K &B = row[sb];
        float qd = q8[sb].d;
        float d = fp16_to_f32(B.d) * qd, dm = fp16_to_f32(B.dmin) * qd;
        const int16_t *bs = q8[sb].bsums;
        __m256i ai = _mm256_setzero_si256();
        int32_t sm = 0;
        const uint8_t *q = B.qs;
        int is = 0;
        for (int pair = 0; pair < 4; pair++) {
            uint8_t sc0, m0, sc1, m1;

            if (is < 4) {
                sc0 = B.scales[is] & 63;
                m0 = B.scales[is + 4] & 63;
                sc1 = B.scales[is + 1] & 63;
                m1 = B.scales[is + 5] & 63;
            } else {
                sc0 = (B.scales[is + 4] & 0xF) | ((B.scales[is - 4] >> 6) << 4);
                m0 = (B.scales[is + 4] >> 4) | ((B.scales[is] >> 6) << 4);
                sc1 = (B.scales[is + 5] & 0xF) | ((B.scales[is - 3] >> 6) << 4);
                m1 = (B.scales[is + 5] >> 4) | ((B.scales[is + 1] >> 6) << 4);
            }

            int32_t bs0 = (int32_t)bs[pair * 4 + 0] + (int32_t)bs[pair * 4 + 1];
            int32_t bs1 = (int32_t)bs[pair * 4 + 2] + (int32_t)bs[pair * 4 + 3];
            sm += (int32_t)m0 * bs0 + (int32_t)m1 * bs1;
            __m256i x_lo = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + pair * 64));
            __m256i x_hi = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + pair * 64 + 32));
            __m256i qb = _mm256_loadu_si256((const __m256i *)q);
            ai = _mm256_add_epi32(
                ai, _mm256_madd_epi16(_mm256_maddubs_epi16(_mm256_and_si256(qb, mask0f), x_lo),
                                      _mm256_set1_epi16((int16_t)sc0)));
            ai = _mm256_add_epi32(
                ai, _mm256_madd_epi16(_mm256_maddubs_epi16(
                                          _mm256_and_si256(_mm256_srli_epi16(qb, 4), mask0f), x_hi),
                                      _mm256_set1_epi16((int16_t)sc1)));
            q += 32;
            is += 2;
        }
        acc = _mm256_fmadd_ps(_mm256_set1_ps(d), _mm256_cvtepi32_ps(ai), acc);
        smin += dm * (float)sm;
    }
    return hsum256_ps(acc) - smin;
}

static inline float dot_q5_k_q8k_avx2(const BlockQ5_K *row, const BlockQ8_K *q8, uint32_t nsb)
{
    __m256 acc = _mm256_setzero_ps();
    float smin = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    const __m256i mask16 = _mm256_set1_epi8(16);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ5_K &B = row[sb];
        float qd = q8[sb].d;
        float d = fp16_to_f32(B.d) * qd, dm = fp16_to_f32(B.dmin) * qd;
        const int16_t *bs = q8[sb].bsums;
        __m256i ai = _mm256_setzero_si256();
        int32_t sm = 0;
        const uint8_t *q = B.qs;
        __m256i qhv = _mm256_loadu_si256((const __m256i *)B.qh);
        int is = 0;
        uint8_t u1 = 1, u2 = 2;
        for (int pair = 0; pair < 4; pair++) {
            uint8_t sc0, m0, sc1, m1;

            if (is < 4) {
                sc0 = B.scales[is] & 63;
                m0 = B.scales[is + 4] & 63;
                sc1 = B.scales[is + 1] & 63;
                m1 = B.scales[is + 5] & 63;
            } else {
                sc0 = (B.scales[is + 4] & 0xF) | ((B.scales[is - 4] >> 6) << 4);
                m0 = (B.scales[is + 4] >> 4) | ((B.scales[is] >> 6) << 4);
                sc1 = (B.scales[is + 5] & 0xF) | ((B.scales[is - 3] >> 6) << 4);
                m1 = (B.scales[is + 5] >> 4) | ((B.scales[is + 1] >> 6) << 4);
            }

            int32_t bs0 = (int32_t)bs[pair * 4 + 0] + (int32_t)bs[pair * 4 + 1];
            int32_t bs1 = (int32_t)bs[pair * 4 + 2] + (int32_t)bs[pair * 4 + 3];
            sm += (int32_t)m0 * bs0 + (int32_t)m1 * bs1;
            __m256i x_lo = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + pair * 64));
            __m256i x_hi = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + pair * 64 + 32));
            __m256i qb = _mm256_loadu_si256((const __m256i *)q);
            __m256i vu1 = _mm256_set1_epi8((char)u1);
            __m256i vu2 = _mm256_set1_epi8((char)u2);
            __m256i h_lo =
                _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_and_si256(qhv, vu1), vu1), mask16);
            __m256i h_hi =
                _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_and_si256(qhv, vu2), vu2), mask16);
            __m256i w_lo = _mm256_or_si256(_mm256_and_si256(qb, mask0f), h_lo);
            __m256i w_hi =
                _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(qb, 4), mask0f), h_hi);
            ai = _mm256_add_epi32(ai, _mm256_madd_epi16(_mm256_maddubs_epi16(w_lo, x_lo),
                                                        _mm256_set1_epi16((int16_t)sc0)));
            ai = _mm256_add_epi32(ai, _mm256_madd_epi16(_mm256_maddubs_epi16(w_hi, x_hi),
                                                        _mm256_set1_epi16((int16_t)sc1)));
            q += 32;
            is += 2;
            u1 <<= 2;
            u2 <<= 2;
        }
        acc = _mm256_fmadd_ps(_mm256_set1_ps(d), _mm256_cvtepi32_ps(ai), acc);
        smin += dm * (float)sm;
    }
    return hsum256_ps(acc) - smin;
}

static inline void dot_q5_k_q8k_2rows_avx2(const BlockQ5_K *row0, const BlockQ5_K *row1,
                                           const BlockQ8_K *q8, uint32_t nsb, float &out0,
                                           float &out1)
{
    __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
    float smin0 = 0.0f, smin1 = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    const __m256i mask16 = _mm256_set1_epi8(16);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ5_K &B0 = row0[sb], &B1 = row1[sb];
        float qd = q8[sb].d;
        float d0 = fp16_to_f32(B0.d) * qd, dm0 = fp16_to_f32(B0.dmin) * qd;
        float d1 = fp16_to_f32(B1.d) * qd, dm1 = fp16_to_f32(B1.dmin) * qd;
        const int16_t *bs = q8[sb].bsums;
        __m256i ai0 = _mm256_setzero_si256(), ai1 = _mm256_setzero_si256();
        int32_t sm0 = 0, sm1 = 0;
        const uint8_t *q0 = B0.qs, *q1 = B1.qs;
        __m256i qhv0 = _mm256_loadu_si256((const __m256i *)B0.qh);
        __m256i qhv1 = _mm256_loadu_si256((const __m256i *)B1.qh);
        int is = 0;
        uint8_t u1 = 1, u2 = 2;
        for (int pair = 0; pair < 4; pair++) {
            uint8_t a_sc0, a_m0, a_sc1, a_m1, b_sc0, b_m0, b_sc1, b_m1;

            if (is < 4) {
                a_sc0 = B0.scales[is] & 63;
                a_m0 = B0.scales[is + 4] & 63;
                a_sc1 = B0.scales[is + 1] & 63;
                a_m1 = B0.scales[is + 5] & 63;
                b_sc0 = B1.scales[is] & 63;
                b_m0 = B1.scales[is + 4] & 63;
                b_sc1 = B1.scales[is + 1] & 63;
                b_m1 = B1.scales[is + 5] & 63;
            } else {
                a_sc0 = (B0.scales[is + 4] & 0xF) | ((B0.scales[is - 4] >> 6) << 4);
                a_m0 = (B0.scales[is + 4] >> 4) | ((B0.scales[is] >> 6) << 4);
                a_sc1 = (B0.scales[is + 5] & 0xF) | ((B0.scales[is - 3] >> 6) << 4);
                a_m1 = (B0.scales[is + 5] >> 4) | ((B0.scales[is + 1] >> 6) << 4);
                b_sc0 = (B1.scales[is + 4] & 0xF) | ((B1.scales[is - 4] >> 6) << 4);
                b_m0 = (B1.scales[is + 4] >> 4) | ((B1.scales[is] >> 6) << 4);
                b_sc1 = (B1.scales[is + 5] & 0xF) | ((B1.scales[is - 3] >> 6) << 4);
                b_m1 = (B1.scales[is + 5] >> 4) | ((B1.scales[is + 1] >> 6) << 4);
            }

            int32_t bs0 = (int32_t)bs[pair * 4 + 0] + (int32_t)bs[pair * 4 + 1];
            int32_t bs1 = (int32_t)bs[pair * 4 + 2] + (int32_t)bs[pair * 4 + 3];
            sm0 += (int32_t)a_m0 * bs0 + (int32_t)a_m1 * bs1;
            sm1 += (int32_t)b_m0 * bs0 + (int32_t)b_m1 * bs1;
            __m256i x_lo = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + pair * 64));
            __m256i x_hi = _mm256_loadu_si256((const __m256i *)(q8[sb].qs + pair * 64 + 32));
            __m256i vu1 = _mm256_set1_epi8((char)u1);
            __m256i vu2 = _mm256_set1_epi8((char)u2);

            __m256i qb0 = _mm256_loadu_si256((const __m256i *)q0);
            __m256i w0_lo = _mm256_or_si256(
                _mm256_and_si256(qb0, mask0f),
                _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_and_si256(qhv0, vu1), vu1), mask16));
            __m256i w0_hi = _mm256_or_si256(
                _mm256_and_si256(_mm256_srli_epi16(qb0, 4), mask0f),
                _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_and_si256(qhv0, vu2), vu2), mask16));
            ai0 = _mm256_add_epi32(ai0, _mm256_madd_epi16(_mm256_maddubs_epi16(w0_lo, x_lo),
                                                          _mm256_set1_epi16((int16_t)a_sc0)));
            ai0 = _mm256_add_epi32(ai0, _mm256_madd_epi16(_mm256_maddubs_epi16(w0_hi, x_hi),
                                                          _mm256_set1_epi16((int16_t)a_sc1)));

            __m256i qb1 = _mm256_loadu_si256((const __m256i *)q1);
            __m256i w1_lo = _mm256_or_si256(
                _mm256_and_si256(qb1, mask0f),
                _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_and_si256(qhv1, vu1), vu1), mask16));
            __m256i w1_hi = _mm256_or_si256(
                _mm256_and_si256(_mm256_srli_epi16(qb1, 4), mask0f),
                _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_and_si256(qhv1, vu2), vu2), mask16));
            ai1 = _mm256_add_epi32(ai1, _mm256_madd_epi16(_mm256_maddubs_epi16(w1_lo, x_lo),
                                                          _mm256_set1_epi16((int16_t)b_sc0)));
            ai1 = _mm256_add_epi32(ai1, _mm256_madd_epi16(_mm256_maddubs_epi16(w1_hi, x_hi),
                                                          _mm256_set1_epi16((int16_t)b_sc1)));

            q0 += 32;
            q1 += 32;
            is += 2;
            u1 <<= 2;
            u2 <<= 2;
        }
        acc0 = _mm256_fmadd_ps(_mm256_set1_ps(d0), _mm256_cvtepi32_ps(ai0), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_set1_ps(d1), _mm256_cvtepi32_ps(ai1), acc1);
        smin0 += dm0 * (float)sm0;
        smin1 += dm1 * (float)sm1;
    }
    out0 = hsum256_ps(acc0) - smin0;
    out1 = hsum256_ps(acc1) - smin1;
}

static inline float dot_q6_k_q8k_avx2(const BlockQ6_K *row, const BlockQ8_K *q8, uint32_t nsb)
{
    __m256 acc = _mm256_setzero_ps();
    float smin = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    const __m256i mask30 = _mm256_set1_epi8(0x30);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ6_K &B = row[sb];
        float d = fp16_to_f32(B.d) * q8[sb].d;
        __m256i ai = _mm256_setzero_si256();
        int32_t sm = 0;
        for (int half = 0; half < 2; half++) {
            const uint8_t *ql = B.ql + half * 64;
            const uint8_t *qh = B.qh + half * 32;
            const int8_t *sc = B.scales + half * 8;
            const int8_t *qx = q8[sb].qs + half * 128;
            const int16_t *bs = q8[sb].bsums + half * 8;
            __m256i ql0 = _mm256_loadu_si256((const __m256i *)ql);
            __m256i ql1 = _mm256_loadu_si256((const __m256i *)(ql + 32));
            __m256i qhv = _mm256_loadu_si256((const __m256i *)qh);
            __m256i qg[4];
            qg[0] = _mm256_or_si256(_mm256_and_si256(ql0, mask0f),
                                    _mm256_and_si256(_mm256_slli_epi16(qhv, 4), mask30));
            qg[1] = _mm256_or_si256(_mm256_and_si256(ql1, mask0f),
                                    _mm256_and_si256(_mm256_slli_epi16(qhv, 2), mask30));
            qg[2] = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(ql0, 4), mask0f),
                                    _mm256_and_si256(qhv, mask30));
            qg[3] = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(ql1, 4), mask0f),
                                    _mm256_and_si256(_mm256_srli_epi16(qhv, 2), mask30));
            for (int g = 0; g < 4; g++) {
                __m256i x8 = _mm256_loadu_si256((const __m256i *)(qx + g * 32));
                __m256i scv = _mm256_set_m128i(_mm_set1_epi16((int16_t)sc[g * 2 + 1]),
                                               _mm_set1_epi16((int16_t)sc[g * 2 + 0]));
                ai = _mm256_add_epi32(ai, _mm256_madd_epi16(_mm256_maddubs_epi16(qg[g], x8), scv));
                sm += (int32_t)sc[g * 2 + 0] * (int32_t)bs[g * 2 + 0] +
                      (int32_t)sc[g * 2 + 1] * (int32_t)bs[g * 2 + 1];
            }
        }
        acc = _mm256_fmadd_ps(_mm256_set1_ps(d), _mm256_cvtepi32_ps(ai), acc);
        smin += d * (float)(32 * sm);
    }
    return hsum256_ps(acc) - smin;
}

static inline void dot_q6_k_q8k_2rows_avx2(const BlockQ6_K *row0, const BlockQ6_K *row1,
                                           const BlockQ8_K *q8, uint32_t nsb, float &out0,
                                           float &out1)
{
    __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
    float smin0 = 0.0f, smin1 = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    const __m256i mask30 = _mm256_set1_epi8(0x30);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ6_K &B0 = row0[sb], &B1 = row1[sb];
        float qd = q8[sb].d;
        float d0 = fp16_to_f32(B0.d) * qd, d1 = fp16_to_f32(B1.d) * qd;
        __m256i ai0 = _mm256_setzero_si256(), ai1 = _mm256_setzero_si256();
        int32_t sm0 = 0, sm1 = 0;
        for (int half = 0; half < 2; half++) {
            const int8_t *qx = q8[sb].qs + half * 128;
            const int16_t *bs = q8[sb].bsums + half * 8;
            const int8_t *sc0 = B0.scales + half * 8, *sc1 = B1.scales + half * 8;
            __m256i a_ql0 = _mm256_loadu_si256((const __m256i *)(B0.ql + half * 64));
            __m256i a_ql1 = _mm256_loadu_si256((const __m256i *)(B0.ql + half * 64 + 32));
            __m256i a_qh = _mm256_loadu_si256((const __m256i *)(B0.qh + half * 32));
            __m256i b_ql0 = _mm256_loadu_si256((const __m256i *)(B1.ql + half * 64));
            __m256i b_ql1 = _mm256_loadu_si256((const __m256i *)(B1.ql + half * 64 + 32));
            __m256i b_qh = _mm256_loadu_si256((const __m256i *)(B1.qh + half * 32));
            for (int g = 0; g < 4; g++) {
                __m256i x8 = _mm256_loadu_si256((const __m256i *)(qx + g * 32));
                __m256i qa, qb;

                if (g == 0) {
                    qa = _mm256_or_si256(_mm256_and_si256(a_ql0, mask0f),
                                         _mm256_and_si256(_mm256_slli_epi16(a_qh, 4), mask30));
                    qb = _mm256_or_si256(_mm256_and_si256(b_ql0, mask0f),
                                         _mm256_and_si256(_mm256_slli_epi16(b_qh, 4), mask30));
                } else if (g == 1) {
                    qa = _mm256_or_si256(_mm256_and_si256(a_ql1, mask0f),
                                         _mm256_and_si256(_mm256_slli_epi16(a_qh, 2), mask30));
                    qb = _mm256_or_si256(_mm256_and_si256(b_ql1, mask0f),
                                         _mm256_and_si256(_mm256_slli_epi16(b_qh, 2), mask30));
                } else if (g == 2) {
                    qa = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(a_ql0, 4), mask0f),
                                         _mm256_and_si256(a_qh, mask30));
                    qb = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(b_ql0, 4), mask0f),
                                         _mm256_and_si256(b_qh, mask30));
                } else {
                    qa = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(a_ql1, 4), mask0f),
                                         _mm256_and_si256(_mm256_srli_epi16(a_qh, 2), mask30));
                    qb = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(b_ql1, 4), mask0f),
                                         _mm256_and_si256(_mm256_srli_epi16(b_qh, 2), mask30));
                }

                __m256i sv0 = _mm256_set_m128i(_mm_set1_epi16((int16_t)sc0[g * 2 + 1]),
                                               _mm_set1_epi16((int16_t)sc0[g * 2 + 0]));
                __m256i sv1 = _mm256_set_m128i(_mm_set1_epi16((int16_t)sc1[g * 2 + 1]),
                                               _mm_set1_epi16((int16_t)sc1[g * 2 + 0]));
                ai0 = _mm256_add_epi32(ai0, _mm256_madd_epi16(_mm256_maddubs_epi16(qa, x8), sv0));
                ai1 = _mm256_add_epi32(ai1, _mm256_madd_epi16(_mm256_maddubs_epi16(qb, x8), sv1));
                sm0 += (int32_t)sc0[g * 2 + 0] * (int32_t)bs[g * 2 + 0] +
                       (int32_t)sc0[g * 2 + 1] * (int32_t)bs[g * 2 + 1];
                sm1 += (int32_t)sc1[g * 2 + 0] * (int32_t)bs[g * 2 + 0] +
                       (int32_t)sc1[g * 2 + 1] * (int32_t)bs[g * 2 + 1];
            }
        }
        acc0 = _mm256_fmadd_ps(_mm256_set1_ps(d0), _mm256_cvtepi32_ps(ai0), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_set1_ps(d1), _mm256_cvtepi32_ps(ai1), acc1);
        smin0 += d0 * (float)(32 * sm0);
        smin1 += d1 * (float)(32 * sm1);
    }
    out0 = hsum256_ps(acc0) - smin0;
    out1 = hsum256_ps(acc1) - smin1;
}

static float dot_f16_bf16_avx2(const uint16_t *row, uint32_t qtype, const float *x, uint32_t K)
{
    if (qtype == GGML_BF16) {
        __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps();
        __m256 a2 = _mm256_setzero_ps(), a3 = _mm256_setzero_ps();
        uint32_t i = 0;
        for (; i + 32 <= K; i += 32) {
            __m256 f0 = _mm256_castsi256_ps(_mm256_slli_epi32(
                _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(row + i))), 16));
            __m256 f1 = _mm256_castsi256_ps(_mm256_slli_epi32(
                _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(row + i + 8))), 16));
            __m256 f2 = _mm256_castsi256_ps(_mm256_slli_epi32(
                _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(row + i + 16))), 16));
            __m256 f3 = _mm256_castsi256_ps(_mm256_slli_epi32(
                _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(row + i + 24))), 16));
            a0 = _mm256_fmadd_ps(f0, _mm256_loadu_ps(x + i), a0);
            a1 = _mm256_fmadd_ps(f1, _mm256_loadu_ps(x + i + 8), a1);
            a2 = _mm256_fmadd_ps(f2, _mm256_loadu_ps(x + i + 16), a2);
            a3 = _mm256_fmadd_ps(f3, _mm256_loadu_ps(x + i + 24), a3);
        }
        __m256 acc = _mm256_add_ps(_mm256_add_ps(a0, a1), _mm256_add_ps(a2, a3));
        for (; i + 8 <= K; i += 8) {
            __m128i b = _mm_loadu_si128((const __m128i *)(row + i));
            __m256 f = _mm256_castsi256_ps(_mm256_slli_epi32(_mm256_cvtepu16_epi32(b), 16));
            acc = _mm256_fmadd_ps(f, _mm256_loadu_ps(x + i), acc);
        }
        float s = hsum256_ps(acc);
        for (; i < K; i++) {
            s += bf16_to_f32(row[i]) * x[i];
        }
        return s;
    }

    __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps();
    __m256 a2 = _mm256_setzero_ps(), a3 = _mm256_setzero_ps();
    uint32_t i = 0;
    for (; i + 32 <= K; i += 32) {
        a0 = _mm256_fmadd_ps(_mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(row + i))),
                             _mm256_loadu_ps(x + i), a0);
        a1 = _mm256_fmadd_ps(_mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(row + i + 8))),
                             _mm256_loadu_ps(x + i + 8), a1);
        a2 = _mm256_fmadd_ps(_mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(row + i + 16))),
                             _mm256_loadu_ps(x + i + 16), a2);
        a3 = _mm256_fmadd_ps(_mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(row + i + 24))),
                             _mm256_loadu_ps(x + i + 24), a3);
    }
    __m256 acc = _mm256_add_ps(_mm256_add_ps(a0, a1), _mm256_add_ps(a2, a3));
    for (; i + 8 <= K; i += 8) {
        acc = _mm256_fmadd_ps(_mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(row + i))),
                              _mm256_loadu_ps(x + i), acc);
    }
    float s = hsum256_ps(acc);
    for (; i < K; i++) {
        s += fp16_to_f32_f16c(row[i]) * x[i];
    }
    return s;
}

/* Uninitialized raw byte buffer for model weights: avoids std::vector zero-fill before ReadFile
   overwrites every byte, and uses VirtualAlloc for >= 2 MB allocations (so PetraOS maps 2 MB
   pages). */
struct RawBuf {
    uint8_t *ptr = nullptr;
    size_t len = 0;
    bool via_va = false;

    RawBuf() = default;
    ~RawBuf() { clear(); }
    RawBuf(const RawBuf &o)
    {
        if (o.len) {
            resize(o.len);
            memcpy(ptr, o.ptr, o.len);
        }
    }
    RawBuf &operator=(const RawBuf &o)
    {
        if (this != &o) {
            clear();

            if (o.len) {
                resize(o.len);
                memcpy(ptr, o.ptr, o.len);
            }
        }

        return *this;
    }
    RawBuf(RawBuf &&o) noexcept : ptr(o.ptr), len(o.len), via_va(o.via_va)
    {
        o.ptr = nullptr;
        o.len = 0;
        o.via_va = false;
    }
    RawBuf &operator=(RawBuf &&o) noexcept
    {
        if (this != &o) {
            clear();
            ptr = o.ptr;
            len = o.len;
            via_va = o.via_va;
            o.ptr = nullptr;
            o.len = 0;
            o.via_va = false;
        }

        return *this;
    }
    void clear()
    {
        if (ptr) {
            if (via_va) {
                VirtualFree(ptr, 0, MEM_RELEASE);
            } else {
                free(ptr);
            }

            ptr = nullptr;
        }

        len = 0;
        via_va = false;
    }
    void shrink_to_fit() {}
    void resize(size_t n)
    {
        if (n == len) {
            return;
        }

        clear();

        if (n == 0) {
            return;
        }

        if (n >= (2u << 20)) {
            ptr = (uint8_t *)VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!ptr) {
                throw std::bad_alloc();
            }

            via_va = true;
        } else {
            ptr = (uint8_t *)malloc(n);
            if (!ptr) {
                throw std::bad_alloc();
            }

            via_va = false;
        }

        len = n;
    }
    void swap(RawBuf &o) noexcept
    {
        std::swap(ptr, o.ptr);
        std::swap(len, o.len);
        std::swap(via_va, o.via_va);
    }
    uint8_t *data() { return ptr; }
    const uint8_t *data() const { return ptr; }
    size_t size() const { return len; }
    bool empty() const { return len == 0; }
    uint8_t &operator[](size_t i) { return ptr[i]; }
    const uint8_t &operator[](size_t i) const { return ptr[i]; }
};

/* Native-quant Host RAM tensor (zero upconversion bloat for 30B-35B UD-IQ4_XS/Q4_K models!) */
struct CpuTensor {
    uint32_t type = GGML_Q8_0;
    RawBuf data;

    bool empty() const { return data.empty(); }

    static size_t bytes_for(uint32_t t, size_t n_elems)
    {
        if (t == GGML_F32) {
            return n_elems * 4;
        }

        if (t == GGML_F16 || t == GGML_BF16) {
            return n_elems * 2;
        }

        if (t == GGML_Q8_0) {
            return (n_elems / 32) * sizeof(BlockQ8_0);
        }

        if (t == GGML_Q4_0) {
            return (n_elems / 32) * sizeof(BlockQ4_0);
        }

        if (t == GGML_Q4_1) {
            return (n_elems / 32) * sizeof(BlockQ4_1);
        }

        if (t == GGML_Q5_0) {
            return (n_elems / 32) * sizeof(BlockQ5_0);
        }

        if (t == GGML_Q5_1) {
            return (n_elems / 32) * sizeof(BlockQ5_1);
        }

        if (t == GGML_IQ4_NL) {
            return (n_elems / 32) * sizeof(BlockIQ4_NL);
        }

        if (t == GGML_Q2_K) {
            return (n_elems / 256) * sizeof(BlockQ2_K);
        }

        if (t == GGML_Q3_K) {
            return (n_elems / 256) * sizeof(BlockQ3_K);
        }

        if (t == GGML_Q4_K) {
            return (n_elems / 256) * sizeof(BlockQ4_K);
        }

        if (t == GGML_Q5_K) {
            return (n_elems / 256) * sizeof(BlockQ5_K);
        }

        if (t == GGML_Q6_K) {
            return (n_elems / 256) * sizeof(BlockQ6_K);
        }

        if (t == GGML_IQ4_XS) {
            return (n_elems / 256) * sizeof(BlockIQ4_XS);
        }

        return 0;
    }

    void dequant_row(size_t row_idx, uint32_t K, float *dst) const
    {
        size_t rb = bytes_for(type, K);
        const uint8_t *p = data.data() + row_idx * rb;

        if (type == GGML_F32) {
            memcpy(dst, p, (size_t)K * 4);
            return;
        }

        if (type == GGML_F16) {
            const uint16_t *h = (const uint16_t *)p;
            for (uint32_t i = 0; i < K; i++) {
                dst[i] = fp16_to_f32(h[i]);
            }
            return;
        }

        if (type == GGML_BF16) {
            const uint16_t *h = (const uint16_t *)p;
            for (uint32_t i = 0; i < K; i++) {
                dst[i] = bf16_to_f32(h[i]);
            }
            return;
        }

        if (type == GGML_Q8_0) {
            const BlockQ8_0 *b = (const BlockQ8_0 *)p;
            for (uint32_t i = 0; i < K / 32; i++) {
                float d = fp16_to_f32(b[i].d);
                for (int j = 0; j < 32; j++) {
                    dst[i * 32 + j] = d * (float)b[i].qs[j];
                }
            }
            return;
        }

        if (type == GGML_Q4_0) {
            const BlockQ4_0 *b = (const BlockQ4_0 *)p;
            for (uint32_t i = 0; i < K / 32; i++) {
                float d = fp16_to_f32(b[i].d);
                for (int j = 0; j < 16; j++) {
                    dst[i * 32 + j] = d * (float)((b[i].qs[j] & 0xF) - 8);
                    dst[i * 32 + 16 + j] = d * (float)((b[i].qs[j] >> 4) - 8);
                }
            }
            return;
        }

        if (type == GGML_Q4_1) {
            for (uint32_t i = 0; i < K / 32; i++) {
                dequant_q4_1_block(((const BlockQ4_1 *)p)[i], dst + i * 32);
            }
            return;
        }

        if (type == GGML_Q5_0) {
            for (uint32_t i = 0; i < K / 32; i++) {
                dequant_q5_0_block(((const BlockQ5_0 *)p)[i], dst + i * 32);
            }
            return;
        }

        if (type == GGML_Q5_1) {
            for (uint32_t i = 0; i < K / 32; i++) {
                dequant_q5_1_block(((const BlockQ5_1 *)p)[i], dst + i * 32);
            }
            return;
        }

        if (type == GGML_IQ4_NL) {
            for (uint32_t i = 0; i < K / 32; i++) {
                dequant_iq4_nl_block(((const BlockIQ4_NL *)p)[i], dst + i * 32);
            }
            return;
        }

        if (type == GGML_Q2_K) {
            for (uint32_t i = 0; i < K / 256; i++) {
                dequant_q2_k_block(((const BlockQ2_K *)p)[i], dst + i * 256);
            }
            return;
        }

        if (type == GGML_Q3_K) {
            for (uint32_t i = 0; i < K / 256; i++) {
                dequant_q3_k_block(((const BlockQ3_K *)p)[i], dst + i * 256);
            }
            return;
        }

        if (type == GGML_Q4_K) {
            for (uint32_t i = 0; i < K / 256; i++) {
                dequant_q4_k_block(((const BlockQ4_K *)p)[i], dst + i * 256);
            }
            return;
        }

        if (type == GGML_Q5_K) {
            for (uint32_t i = 0; i < K / 256; i++) {
                dequant_q5_k_block(((const BlockQ5_K *)p)[i], dst + i * 256);
            }
            return;
        }

        if (type == GGML_Q6_K) {
            for (uint32_t i = 0; i < K / 256; i++) {
                dequant_q6_k_block(((const BlockQ6_K *)p)[i], dst + i * 256);
            }
            return;
        }

        if (type == GGML_IQ4_XS) {
            for (uint32_t i = 0; i < K / 256; i++) {
                dequant_iq4_xs_block(((const BlockIQ4_XS *)p)[i], dst + i * 256);
            }
            return;
        }
    }
};

static float dot_f32_avx2(const float *a, const float *b, uint32_t n);

static inline float dot_row_any_avx2(const uint8_t *row, uint32_t qtype, const float *x, uint32_t K)
{
    switch (qtype) {
    case GGML_F32: return dot_f32_avx2((const float *)row, x, K);
    case GGML_F16:
    case GGML_BF16: return dot_f16_bf16_avx2((const uint16_t *)row, qtype, x, K);
    case GGML_Q8_0: return dot_q8_0_f32_avx2((const BlockQ8_0 *)row, x, K / 32);
    case GGML_Q4_0: return dot_q4_0_f32_avx2((const BlockQ4_0 *)row, x, K / 32);
    case GGML_Q4_1:
    case GGML_Q5_0:
    case GGML_Q5_1: return dot_dequant_32_f32_avx2(row, qtype, x, K / 32);
    case GGML_IQ4_NL: return dot_iq4_nl_f32_avx2((const BlockIQ4_NL *)row, x, K / 32);
    case GGML_IQ4_XS: return dot_iq4_xs_f32_avx2((const BlockIQ4_XS *)row, x, K / 256);
    case GGML_Q4_K: return dot_q4_k_f32_avx2((const BlockQ4_K *)row, x, K / 256);
    case GGML_Q2_K:
    case GGML_Q3_K:
    case GGML_Q5_K:
    case GGML_Q6_K: return dot_dequant_k_f32_avx2(row, qtype, x, K / 256);
    default: return 0.0f;
    }
}

static inline void dot_2rows_any_avx2(const uint8_t *row0, const uint8_t *row1, uint32_t qtype,
                                      const float *x, uint32_t K, float &out0, float &out1)
{
    if (qtype == GGML_F32) {
        dot_f32_2rows_avx2((const float *)row0, (const float *)row1, x, K, out0, out1);
        return;
    }

    if (qtype == GGML_IQ4_XS) {
        dot_iq4_xs_2rows_avx2((const BlockIQ4_XS *)row0, (const BlockIQ4_XS *)row1, x, K / 256,
                              out0, out1);
        return;
    }

    if (qtype == GGML_Q4_K) {
        dot_q4_k_2rows_avx2((const BlockQ4_K *)row0, (const BlockQ4_K *)row1, x, K / 256, out0,
                            out1);
        return;
    }

    out0 = dot_row_any_avx2(row0, qtype, x, K);
    out1 = dot_row_any_avx2(row1, qtype, x, K);
}

static void cpu_gemv_any(const CpuTensor &T, size_t byte_off, uint32_t M, uint32_t K,
                         const float *x, float *y, int n_threads, bool exact_f32 = false)
{
    size_t row_b = CpuTensor::bytes_for(T.type, K);
    const uint8_t *base = T.data.data() + byte_off;
    uint32_t qt = T.type;
    uint32_t nsb = K / 256u;
    bool use_q8 = !exact_f32 && M >= 32u && ((K % 256u) == 0u) && (nsb <= 64u) &&
                  (qt == GGML_IQ4_XS || qt == GGML_Q4_K || qt == GGML_Q5_K || qt == GGML_Q6_K);
    BlockQ8_K q8x[64];

    if (use_q8) {
        quantize_f32_to_q8_k(x, q8x, K);
    }

    auto run_rows = [&](uint32_t r0, uint32_t r1) {
        uint32_t m = r0;

        if (use_q8 && qt == GGML_IQ4_XS) {
            for (; m + 1 < r1; m += 2) {
                float v0, v1;
                dot_iq4_xs_q8k_2rows_avx2((const BlockIQ4_XS *)(base + (size_t)m * row_b),
                                          (const BlockIQ4_XS *)(base + (size_t)(m + 1) * row_b),
                                          q8x, nsb, v0, v1);
                y[m] = v0;
                y[m + 1] = v1;
            }

            if (m < r1) {
                y[m] =
                    dot_iq4_xs_q8k_avx2((const BlockIQ4_XS *)(base + (size_t)m * row_b), q8x, nsb);
            }

            return;
        }

        if (use_q8 && qt == GGML_Q4_K) {
            for (; m + 1 < r1; m += 2) {
                float v0, v1;
                dot_q4_k_q8k_2rows_avx2((const BlockQ4_K *)(base + (size_t)m * row_b),
                                        (const BlockQ4_K *)(base + (size_t)(m + 1) * row_b), q8x,
                                        nsb, v0, v1);
                y[m] = v0;
                y[m + 1] = v1;
            }

            if (m < r1) {
                y[m] = dot_q4_k_q8k_avx2((const BlockQ4_K *)(base + (size_t)m * row_b), q8x, nsb);
            }

            return;
        }

        if (use_q8 && qt == GGML_Q5_K) {
            for (; m + 1 < r1; m += 2) {
                float v0, v1;
                dot_q5_k_q8k_2rows_avx2((const BlockQ5_K *)(base + (size_t)m * row_b),
                                        (const BlockQ5_K *)(base + (size_t)(m + 1) * row_b), q8x,
                                        nsb, v0, v1);
                y[m] = v0;
                y[m + 1] = v1;
            }

            if (m < r1) {
                y[m] = dot_q5_k_q8k_avx2((const BlockQ5_K *)(base + (size_t)m * row_b), q8x, nsb);
            }

            return;
        }

        if (use_q8 && qt == GGML_Q6_K) {
            for (; m + 1 < r1; m += 2) {
                float v0, v1;
                dot_q6_k_q8k_2rows_avx2((const BlockQ6_K *)(base + (size_t)m * row_b),
                                        (const BlockQ6_K *)(base + (size_t)(m + 1) * row_b), q8x,
                                        nsb, v0, v1);
                y[m] = v0;
                y[m + 1] = v1;
            }

            if (m < r1) {
                y[m] = dot_q6_k_q8k_avx2((const BlockQ6_K *)(base + (size_t)m * row_b), q8x, nsb);
            }

            return;
        }

        for (; m + 1 < r1; m += 2) {
            float v0, v1;
            dot_2rows_any_avx2(base + (size_t)m * row_b, base + (size_t)(m + 1) * row_b, qt, x, K,
                               v0, v1);
            y[m] = v0;
            y[m + 1] = v1;
        }

        if (m < r1) {
            y[m] = dot_row_any_avx2(base + (size_t)m * row_b, qt, x, K);
        }
    };

    if (n_threads <= 1 || M < 128) {
        run_rows(0, M);
        return;
    }

    int nt = std::min(n_threads, (int)(M / 64));
    if (nt < 1) {
        nt = 1;
    }

    struct Job {
        decltype(run_rows) *fn;
        uint32_t M;
    } job = {&run_rows, M};
    worker_pool().run(
        nt,
        [](void *p, int tid, int n) {
            auto *j = (const Job *)p;
            uint32_t r0 = (uint32_t)((uint64_t)tid * j->M / n);
            uint32_t r1 = (uint32_t)((uint64_t)(tid + 1) * j->M / n);
            (*j->fn)(r0, r1);
        },
        &job);
}

/* ------------------------------------------- Batched CPU GEMM (4-token micro-kernels) */

static inline void dot_f32_1row_4tok_avx2(const float *row, const float *x0, const float *x1,
                                          const float *x2, const float *x3, uint32_t K,
                                          float out[4])
{
    __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps();
    __m256 a2 = _mm256_setzero_ps(), a3 = _mm256_setzero_ps();
    uint32_t i = 0;
    for (; i + 8u <= K; i += 8u) {
        __m256 w = _mm256_loadu_ps(row + i);
        a0 = _mm256_fmadd_ps(w, _mm256_loadu_ps(x0 + i), a0);
        a1 = _mm256_fmadd_ps(w, _mm256_loadu_ps(x1 + i), a1);
        a2 = _mm256_fmadd_ps(w, _mm256_loadu_ps(x2 + i), a2);
        a3 = _mm256_fmadd_ps(w, _mm256_loadu_ps(x3 + i), a3);
    }
    float s0 = hsum256_ps(a0), s1 = hsum256_ps(a1), s2 = hsum256_ps(a2), s3 = hsum256_ps(a3);
    for (; i < K; i++) {
        float w = row[i];
        s0 += w * x0[i];
        s1 += w * x1[i];
        s2 += w * x2[i];
        s3 += w * x3[i];
    }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
}

static inline void dot_q8_0_f32_1row_4tok_avx2(const BlockQ8_0 *row, const float *x0,
                                               const float *x1, const float *x2, const float *x3,
                                               uint32_t nb, float out[4])
{
    __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps();
    __m256 a2 = _mm256_setzero_ps(), a3 = _mm256_setzero_ps();
    for (uint32_t b = 0; b < nb; b++) {
        __m256 dv = _mm256_set1_ps(fp16_to_f32(row[b].d));
        const int8_t *q = row[b].qs;
        __m256 w0 = _mm256_mul_ps(dv, _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(
                                          _mm_loadl_epi64((const __m128i *)(q + 0)))));
        __m256 w1 = _mm256_mul_ps(dv, _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(
                                          _mm_loadl_epi64((const __m128i *)(q + 8)))));
        __m256 w2 = _mm256_mul_ps(dv, _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(
                                          _mm_loadl_epi64((const __m128i *)(q + 16)))));
        __m256 w3 = _mm256_mul_ps(dv, _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(
                                          _mm_loadl_epi64((const __m128i *)(q + 24)))));
        uint32_t off = b * 32u;
        a0 = _mm256_fmadd_ps(w0, _mm256_loadu_ps(x0 + off + 0), a0);
        a0 = _mm256_fmadd_ps(w1, _mm256_loadu_ps(x0 + off + 8), a0);
        a0 = _mm256_fmadd_ps(w2, _mm256_loadu_ps(x0 + off + 16), a0);
        a0 = _mm256_fmadd_ps(w3, _mm256_loadu_ps(x0 + off + 24), a0);

        a1 = _mm256_fmadd_ps(w0, _mm256_loadu_ps(x1 + off + 0), a1);
        a1 = _mm256_fmadd_ps(w1, _mm256_loadu_ps(x1 + off + 8), a1);
        a1 = _mm256_fmadd_ps(w2, _mm256_loadu_ps(x1 + off + 16), a1);
        a1 = _mm256_fmadd_ps(w3, _mm256_loadu_ps(x1 + off + 24), a1);

        a2 = _mm256_fmadd_ps(w0, _mm256_loadu_ps(x2 + off + 0), a2);
        a2 = _mm256_fmadd_ps(w1, _mm256_loadu_ps(x2 + off + 8), a2);
        a2 = _mm256_fmadd_ps(w2, _mm256_loadu_ps(x2 + off + 16), a2);
        a2 = _mm256_fmadd_ps(w3, _mm256_loadu_ps(x2 + off + 24), a2);

        a3 = _mm256_fmadd_ps(w0, _mm256_loadu_ps(x3 + off + 0), a3);
        a3 = _mm256_fmadd_ps(w1, _mm256_loadu_ps(x3 + off + 8), a3);
        a3 = _mm256_fmadd_ps(w2, _mm256_loadu_ps(x3 + off + 16), a3);
        a3 = _mm256_fmadd_ps(w3, _mm256_loadu_ps(x3 + off + 24), a3);
    }
    out[0] = hsum256_ps(a0);
    out[1] = hsum256_ps(a1);
    out[2] = hsum256_ps(a2);
    out[3] = hsum256_ps(a3);
}

static inline void dot_q4_0_f32_1row_4tok_avx2(const BlockQ4_0 *row, const float *x0,
                                               const float *x1, const float *x2, const float *x3,
                                               uint32_t nb, float out[4])
{
    __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps();
    __m256 a2 = _mm256_setzero_ps(), a3 = _mm256_setzero_ps();
    const __m128i m0f = _mm_set1_epi8(0x0F);
    const __m256i bias = _mm256_set1_epi32(8);
    for (uint32_t b = 0; b < nb; b++) {
        __m256 dv = _mm256_set1_ps(fp16_to_f32(row[b].d));
        __m128i q = _mm_loadu_si128((const __m128i *)row[b].qs);
        __m128i lo = _mm_and_si128(q, m0f);
        __m128i hi = _mm_and_si128(_mm_srli_epi16(q, 4), m0f);
        __m256 w0 =
            _mm256_mul_ps(dv, _mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(lo), bias)));
        __m256 w1 = _mm256_mul_ps(dv, _mm256_cvtepi32_ps(_mm256_sub_epi32(
                                          _mm256_cvtepu8_epi32(_mm_srli_si128(lo, 8)), bias)));
        __m256 w2 =
            _mm256_mul_ps(dv, _mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_cvtepu8_epi32(hi), bias)));
        __m256 w3 = _mm256_mul_ps(dv, _mm256_cvtepi32_ps(_mm256_sub_epi32(
                                          _mm256_cvtepu8_epi32(_mm_srli_si128(hi, 8)), bias)));
        uint32_t off = b * 32u;
        a0 = _mm256_fmadd_ps(w0, _mm256_loadu_ps(x0 + off + 0), a0);
        a0 = _mm256_fmadd_ps(w1, _mm256_loadu_ps(x0 + off + 8), a0);
        a0 = _mm256_fmadd_ps(w2, _mm256_loadu_ps(x0 + off + 16), a0);
        a0 = _mm256_fmadd_ps(w3, _mm256_loadu_ps(x0 + off + 24), a0);

        a1 = _mm256_fmadd_ps(w0, _mm256_loadu_ps(x1 + off + 0), a1);
        a1 = _mm256_fmadd_ps(w1, _mm256_loadu_ps(x1 + off + 8), a1);
        a1 = _mm256_fmadd_ps(w2, _mm256_loadu_ps(x1 + off + 16), a1);
        a1 = _mm256_fmadd_ps(w3, _mm256_loadu_ps(x1 + off + 24), a1);

        a2 = _mm256_fmadd_ps(w0, _mm256_loadu_ps(x2 + off + 0), a2);
        a2 = _mm256_fmadd_ps(w1, _mm256_loadu_ps(x2 + off + 8), a2);
        a2 = _mm256_fmadd_ps(w2, _mm256_loadu_ps(x2 + off + 16), a2);
        a2 = _mm256_fmadd_ps(w3, _mm256_loadu_ps(x2 + off + 24), a2);

        a3 = _mm256_fmadd_ps(w0, _mm256_loadu_ps(x3 + off + 0), a3);
        a3 = _mm256_fmadd_ps(w1, _mm256_loadu_ps(x3 + off + 8), a3);
        a3 = _mm256_fmadd_ps(w2, _mm256_loadu_ps(x3 + off + 16), a3);
        a3 = _mm256_fmadd_ps(w3, _mm256_loadu_ps(x3 + off + 24), a3);
    }
    out[0] = hsum256_ps(a0);
    out[1] = hsum256_ps(a1);
    out[2] = hsum256_ps(a2);
    out[3] = hsum256_ps(a3);
}

static inline void dot_q4_k_q8k_1row_4tok_avx2(const BlockQ4_K *row, const BlockQ8_K *q8_0,
                                               const BlockQ8_K *q8_1, const BlockQ8_K *q8_2,
                                               const BlockQ8_K *q8_3, uint32_t nsb, float out[4])
{
    __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
    __m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();
    float smin0 = 0.0f, smin1 = 0.0f, smin2 = 0.0f, smin3 = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ4_K &B = row[sb];
        float bd = fp16_to_f32(B.d), bdm = fp16_to_f32(B.dmin);
        __m256i ai0 = _mm256_setzero_si256(), ai1 = _mm256_setzero_si256();
        __m256i ai2 = _mm256_setzero_si256(), ai3 = _mm256_setzero_si256();
        int32_t sm0 = 0, sm1 = 0, sm2 = 0, sm3 = 0;
        const int16_t *bs0 = q8_0[sb].bsums, *bs1 = q8_1[sb].bsums;
        const int16_t *bs2 = q8_2[sb].bsums, *bs3 = q8_3[sb].bsums;
        const uint8_t *q = B.qs;
        int is = 0;
        for (int pair = 0; pair < 4; pair++) {
            uint8_t sc0, m0, sc1, m1;

            if (is < 4) {
                sc0 = B.scales[is] & 63;
                m0 = B.scales[is + 4] & 63;
                sc1 = B.scales[is + 1] & 63;
                m1 = B.scales[is + 5] & 63;
            } else {
                sc0 = (B.scales[is + 4] & 0xF) | ((B.scales[is - 4] >> 6) << 4);
                m0 = (B.scales[is + 4] >> 4) | ((B.scales[is] >> 6) << 4);
                sc1 = (B.scales[is + 5] & 0xF) | ((B.scales[is - 3] >> 6) << 4);
                m1 = (B.scales[is + 5] >> 4) | ((B.scales[is + 1] >> 6) << 4);
            }

            int p4 = pair * 4;
            sm0 += (int32_t)m0 * ((int32_t)bs0[p4] + bs0[p4 + 1]) +
                   (int32_t)m1 * ((int32_t)bs0[p4 + 2] + bs0[p4 + 3]);
            sm1 += (int32_t)m0 * ((int32_t)bs1[p4] + bs1[p4 + 1]) +
                   (int32_t)m1 * ((int32_t)bs1[p4 + 2] + bs1[p4 + 3]);
            sm2 += (int32_t)m0 * ((int32_t)bs2[p4] + bs2[p4 + 1]) +
                   (int32_t)m1 * ((int32_t)bs2[p4 + 2] + bs2[p4 + 3]);
            sm3 += (int32_t)m0 * ((int32_t)bs3[p4] + bs3[p4 + 1]) +
                   (int32_t)m1 * ((int32_t)bs3[p4 + 2] + bs3[p4 + 3]);

            __m256i qb = _mm256_loadu_si256((const __m256i *)q);
            __m256i w_lo = _mm256_and_si256(qb, mask0f);
            __m256i w_hi = _mm256_and_si256(_mm256_srli_epi16(qb, 4), mask0f);
            __m256i vsc0 = _mm256_set1_epi16((int16_t)sc0);
            __m256i vsc1 = _mm256_set1_epi16((int16_t)sc1);
            int qoff = pair * 64;

            ai0 = _mm256_add_epi32(
                ai0, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_lo, _mm256_loadu_si256((const __m256i *)(q8_0[sb].qs + qoff))),
                         vsc0));
            ai0 = _mm256_add_epi32(
                ai0, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_hi, _mm256_loadu_si256((const __m256i *)(q8_0[sb].qs + qoff + 32))),
                         vsc1));

            ai1 = _mm256_add_epi32(
                ai1, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_lo, _mm256_loadu_si256((const __m256i *)(q8_1[sb].qs + qoff))),
                         vsc0));
            ai1 = _mm256_add_epi32(
                ai1, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_hi, _mm256_loadu_si256((const __m256i *)(q8_1[sb].qs + qoff + 32))),
                         vsc1));

            ai2 = _mm256_add_epi32(
                ai2, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_lo, _mm256_loadu_si256((const __m256i *)(q8_2[sb].qs + qoff))),
                         vsc0));
            ai2 = _mm256_add_epi32(
                ai2, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_hi, _mm256_loadu_si256((const __m256i *)(q8_2[sb].qs + qoff + 32))),
                         vsc1));

            ai3 = _mm256_add_epi32(
                ai3, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_lo, _mm256_loadu_si256((const __m256i *)(q8_3[sb].qs + qoff))),
                         vsc0));
            ai3 = _mm256_add_epi32(
                ai3, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_hi, _mm256_loadu_si256((const __m256i *)(q8_3[sb].qs + qoff + 32))),
                         vsc1));

            q += 32;
            is += 2;
        }
        float qd0 = q8_0[sb].d, qd1 = q8_1[sb].d, qd2 = q8_2[sb].d, qd3 = q8_3[sb].d;
        acc0 = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd0), _mm256_cvtepi32_ps(ai0), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd1), _mm256_cvtepi32_ps(ai1), acc1);
        acc2 = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd2), _mm256_cvtepi32_ps(ai2), acc2);
        acc3 = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd3), _mm256_cvtepi32_ps(ai3), acc3);
        smin0 += bdm * qd0 * (float)sm0;
        smin1 += bdm * qd1 * (float)sm1;
        smin2 += bdm * qd2 * (float)sm2;
        smin3 += bdm * qd3 * (float)sm3;
    }
    out[0] = hsum256_ps(acc0) - smin0;
    out[1] = hsum256_ps(acc1) - smin1;
    out[2] = hsum256_ps(acc2) - smin2;
    out[3] = hsum256_ps(acc3) - smin3;
}

static inline void dot_iq4_xs_q8k_1row_4tok_avx2(const BlockIQ4_XS *row, const BlockQ8_K *q8_0,
                                                 const BlockQ8_K *q8_1, const BlockQ8_K *q8_2,
                                                 const BlockQ8_K *q8_3, uint32_t nsb, float out[4])
{
    __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
    __m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();
    const __m256i lut256 =
        _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)kvalues_iq4nl));
    const __m256i mask0f256 = _mm256_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockIQ4_XS &B = row[sb];
        float bd = fp16_to_f32(B.d);
        uint16_t sh = B.scales_h;
        __m256i ai0 = _mm256_setzero_si256(), ai1 = _mm256_setzero_si256();
        __m256i ai2 = _mm256_setzero_si256(), ai3 = _mm256_setzero_si256();
        for (int ib = 0; ib < 8; ib++) {
            int16_t s = (int16_t)((((B.scales_l[ib >> 1] >> (4 * (ib & 1))) & 0x0F) |
                                   (((sh >> (2 * ib)) & 0x03) << 4)) -
                                  32);
            __m256i vs = _mm256_set1_epi16(s);
            __m128i q = _mm_loadu_si128((const __m128i *)(B.qs + ib * 16));
            __m256i w = _mm256_shuffle_epi8(
                lut256, _mm256_and_si256(_mm256_set_m128i(_mm_srli_epi16(q, 4), q), mask0f256));
            int qoff = ib * 32;

            __m256i x0 = _mm256_loadu_si256((const __m256i *)(q8_0[sb].qs + qoff));
            ai0 = _mm256_add_epi32(
                ai0, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(_mm256_abs_epi8(x0), _mm256_sign_epi8(w, x0)), vs));
            __m256i x1 = _mm256_loadu_si256((const __m256i *)(q8_1[sb].qs + qoff));
            ai1 = _mm256_add_epi32(
                ai1, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(_mm256_abs_epi8(x1), _mm256_sign_epi8(w, x1)), vs));
            __m256i x2 = _mm256_loadu_si256((const __m256i *)(q8_2[sb].qs + qoff));
            ai2 = _mm256_add_epi32(
                ai2, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(_mm256_abs_epi8(x2), _mm256_sign_epi8(w, x2)), vs));
            __m256i x3 = _mm256_loadu_si256((const __m256i *)(q8_3[sb].qs + qoff));
            ai3 = _mm256_add_epi32(
                ai3, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(_mm256_abs_epi8(x3), _mm256_sign_epi8(w, x3)), vs));
        }
        acc0 = _mm256_fmadd_ps(_mm256_set1_ps(bd * q8_0[sb].d), _mm256_cvtepi32_ps(ai0), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_set1_ps(bd * q8_1[sb].d), _mm256_cvtepi32_ps(ai1), acc1);
        acc2 = _mm256_fmadd_ps(_mm256_set1_ps(bd * q8_2[sb].d), _mm256_cvtepi32_ps(ai2), acc2);
        acc3 = _mm256_fmadd_ps(_mm256_set1_ps(bd * q8_3[sb].d), _mm256_cvtepi32_ps(ai3), acc3);
    }
    out[0] = hsum256_ps(acc0);
    out[1] = hsum256_ps(acc1);
    out[2] = hsum256_ps(acc2);
    out[3] = hsum256_ps(acc3);
}

static inline void dot_q5_k_q8k_1row_4tok_avx2(const BlockQ5_K *row, const BlockQ8_K *q8_0,
                                               const BlockQ8_K *q8_1, const BlockQ8_K *q8_2,
                                               const BlockQ8_K *q8_3, uint32_t nsb, float out[4])
{
    __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
    __m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();
    float smin0 = 0.0f, smin1 = 0.0f, smin2 = 0.0f, smin3 = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    const __m256i mask16 = _mm256_set1_epi8(16);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ5_K &B = row[sb];
        float bd = fp16_to_f32(B.d), bdm = fp16_to_f32(B.dmin);
        __m256i ai0 = _mm256_setzero_si256(), ai1 = _mm256_setzero_si256();
        __m256i ai2 = _mm256_setzero_si256(), ai3 = _mm256_setzero_si256();
        int32_t sm0 = 0, sm1 = 0, sm2 = 0, sm3 = 0;
        const int16_t *bs0 = q8_0[sb].bsums, *bs1 = q8_1[sb].bsums;
        const int16_t *bs2 = q8_2[sb].bsums, *bs3 = q8_3[sb].bsums;
        const uint8_t *q = B.qs;
        __m256i qhv = _mm256_loadu_si256((const __m256i *)B.qh);
        int is = 0;
        uint8_t u1 = 1, u2 = 2;
        for (int pair = 0; pair < 4; pair++) {
            uint8_t sc0, m0, sc1, m1;

            if (is < 4) {
                sc0 = B.scales[is] & 63;
                m0 = B.scales[is + 4] & 63;
                sc1 = B.scales[is + 1] & 63;
                m1 = B.scales[is + 5] & 63;
            } else {
                sc0 = (B.scales[is + 4] & 0xF) | ((B.scales[is - 4] >> 6) << 4);
                m0 = (B.scales[is + 4] >> 4) | ((B.scales[is] >> 6) << 4);
                sc1 = (B.scales[is + 5] & 0xF) | ((B.scales[is - 3] >> 6) << 4);
                m1 = (B.scales[is + 5] >> 4) | ((B.scales[is + 1] >> 6) << 4);
            }

            int p4 = pair * 4;
            sm0 += (int32_t)m0 * ((int32_t)bs0[p4] + bs0[p4 + 1]) +
                   (int32_t)m1 * ((int32_t)bs0[p4 + 2] + bs0[p4 + 3]);
            sm1 += (int32_t)m0 * ((int32_t)bs1[p4] + bs1[p4 + 1]) +
                   (int32_t)m1 * ((int32_t)bs1[p4 + 2] + bs1[p4 + 3]);
            sm2 += (int32_t)m0 * ((int32_t)bs2[p4] + bs2[p4 + 1]) +
                   (int32_t)m1 * ((int32_t)bs2[p4 + 2] + bs2[p4 + 3]);
            sm3 += (int32_t)m0 * ((int32_t)bs3[p4] + bs3[p4 + 1]) +
                   (int32_t)m1 * ((int32_t)bs3[p4 + 2] + bs3[p4 + 3]);

            __m256i qb = _mm256_loadu_si256((const __m256i *)q);
            __m256i vu1 = _mm256_set1_epi8((char)u1);
            __m256i vu2 = _mm256_set1_epi8((char)u2);
            __m256i w_lo = _mm256_or_si256(
                _mm256_and_si256(qb, mask0f),
                _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_and_si256(qhv, vu1), vu1), mask16));
            __m256i w_hi = _mm256_or_si256(
                _mm256_and_si256(_mm256_srli_epi16(qb, 4), mask0f),
                _mm256_and_si256(_mm256_cmpeq_epi8(_mm256_and_si256(qhv, vu2), vu2), mask16));
            __m256i vsc0 = _mm256_set1_epi16((int16_t)sc0);
            __m256i vsc1 = _mm256_set1_epi16((int16_t)sc1);
            int qoff = pair * 64;

            ai0 = _mm256_add_epi32(
                ai0, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_lo, _mm256_loadu_si256((const __m256i *)(q8_0[sb].qs + qoff))),
                         vsc0));
            ai0 = _mm256_add_epi32(
                ai0, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_hi, _mm256_loadu_si256((const __m256i *)(q8_0[sb].qs + qoff + 32))),
                         vsc1));

            ai1 = _mm256_add_epi32(
                ai1, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_lo, _mm256_loadu_si256((const __m256i *)(q8_1[sb].qs + qoff))),
                         vsc0));
            ai1 = _mm256_add_epi32(
                ai1, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_hi, _mm256_loadu_si256((const __m256i *)(q8_1[sb].qs + qoff + 32))),
                         vsc1));

            ai2 = _mm256_add_epi32(
                ai2, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_lo, _mm256_loadu_si256((const __m256i *)(q8_2[sb].qs + qoff))),
                         vsc0));
            ai2 = _mm256_add_epi32(
                ai2, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_hi, _mm256_loadu_si256((const __m256i *)(q8_2[sb].qs + qoff + 32))),
                         vsc1));

            ai3 = _mm256_add_epi32(
                ai3, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_lo, _mm256_loadu_si256((const __m256i *)(q8_3[sb].qs + qoff))),
                         vsc0));
            ai3 = _mm256_add_epi32(
                ai3, _mm256_madd_epi16(
                         _mm256_maddubs_epi16(
                             w_hi, _mm256_loadu_si256((const __m256i *)(q8_3[sb].qs + qoff + 32))),
                         vsc1));

            q += 32;
            is += 2;
            u1 <<= 2;
            u2 <<= 2;
        }
        float qd0 = q8_0[sb].d, qd1 = q8_1[sb].d, qd2 = q8_2[sb].d, qd3 = q8_3[sb].d;
        acc0 = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd0), _mm256_cvtepi32_ps(ai0), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd1), _mm256_cvtepi32_ps(ai1), acc1);
        acc2 = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd2), _mm256_cvtepi32_ps(ai2), acc2);
        acc3 = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd3), _mm256_cvtepi32_ps(ai3), acc3);
        smin0 += bdm * qd0 * (float)sm0;
        smin1 += bdm * qd1 * (float)sm1;
        smin2 += bdm * qd2 * (float)sm2;
        smin3 += bdm * qd3 * (float)sm3;
    }
    out[0] = hsum256_ps(acc0) - smin0;
    out[1] = hsum256_ps(acc1) - smin1;
    out[2] = hsum256_ps(acc2) - smin2;
    out[3] = hsum256_ps(acc3) - smin3;
}

static inline void dot_q6_k_q8k_1row_4tok_avx2(const BlockQ6_K *row, const BlockQ8_K *q8_0,
                                               const BlockQ8_K *q8_1, const BlockQ8_K *q8_2,
                                               const BlockQ8_K *q8_3, uint32_t nsb, float out[4])
{
    __m256 acc0 = _mm256_setzero_ps(), acc1 = _mm256_setzero_ps();
    __m256 acc2 = _mm256_setzero_ps(), acc3 = _mm256_setzero_ps();
    float smin0 = 0.0f, smin1 = 0.0f, smin2 = 0.0f, smin3 = 0.0f;
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    const __m256i mask30 = _mm256_set1_epi8(0x30);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ6_K &B = row[sb];
        float bd = fp16_to_f32(B.d);
        __m256i ai0 = _mm256_setzero_si256(), ai1 = _mm256_setzero_si256();
        __m256i ai2 = _mm256_setzero_si256(), ai3 = _mm256_setzero_si256();
        int32_t sm0 = 0, sm1 = 0, sm2 = 0, sm3 = 0;
        for (int half = 0; half < 2; half++) {
            const uint8_t *ql = B.ql + half * 64;
            const uint8_t *qh = B.qh + half * 32;
            const int8_t *sc = B.scales + half * 8;
            __m256i ql0 = _mm256_loadu_si256((const __m256i *)ql);
            __m256i ql1 = _mm256_loadu_si256((const __m256i *)(ql + 32));
            __m256i qhv = _mm256_loadu_si256((const __m256i *)qh);
            __m256i qg[4];
            qg[0] = _mm256_or_si256(_mm256_and_si256(ql0, mask0f),
                                    _mm256_and_si256(_mm256_slli_epi16(qhv, 4), mask30));
            qg[1] = _mm256_or_si256(_mm256_and_si256(ql1, mask0f),
                                    _mm256_and_si256(_mm256_slli_epi16(qhv, 2), mask30));
            qg[2] = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(ql0, 4), mask0f),
                                    _mm256_and_si256(qhv, mask30));
            qg[3] = _mm256_or_si256(_mm256_and_si256(_mm256_srli_epi16(ql1, 4), mask0f),
                                    _mm256_and_si256(_mm256_srli_epi16(qhv, 2), mask30));
            const int8_t *qx0 = q8_0[sb].qs + half * 128, *qx1 = q8_1[sb].qs + half * 128;
            const int8_t *qx2 = q8_2[sb].qs + half * 128, *qx3 = q8_3[sb].qs + half * 128;
            const int16_t *bs0 = q8_0[sb].bsums + half * 8, *bs1 = q8_1[sb].bsums + half * 8;
            const int16_t *bs2 = q8_2[sb].bsums + half * 8, *bs3 = q8_3[sb].bsums + half * 8;
            for (int g = 0; g < 4; g++) {
                __m256i scv = _mm256_set_m128i(_mm_set1_epi16((int16_t)sc[g * 2 + 1]),
                                               _mm_set1_epi16((int16_t)sc[g * 2 + 0]));
                ai0 = _mm256_add_epi32(
                    ai0, _mm256_madd_epi16(
                             _mm256_maddubs_epi16(
                                 qg[g], _mm256_loadu_si256((const __m256i *)(qx0 + g * 32))),
                             scv));
                ai1 = _mm256_add_epi32(
                    ai1, _mm256_madd_epi16(
                             _mm256_maddubs_epi16(
                                 qg[g], _mm256_loadu_si256((const __m256i *)(qx1 + g * 32))),
                             scv));
                ai2 = _mm256_add_epi32(
                    ai2, _mm256_madd_epi16(
                             _mm256_maddubs_epi16(
                                 qg[g], _mm256_loadu_si256((const __m256i *)(qx2 + g * 32))),
                             scv));
                ai3 = _mm256_add_epi32(
                    ai3, _mm256_madd_epi16(
                             _mm256_maddubs_epi16(
                                 qg[g], _mm256_loadu_si256((const __m256i *)(qx3 + g * 32))),
                             scv));
                int s0 = (int32_t)sc[g * 2 + 0], s1 = (int32_t)sc[g * 2 + 1];
                sm0 += s0 * bs0[g * 2] + s1 * bs0[g * 2 + 1];
                sm1 += s0 * bs1[g * 2] + s1 * bs1[g * 2 + 1];
                sm2 += s0 * bs2[g * 2] + s1 * bs2[g * 2 + 1];
                sm3 += s0 * bs3[g * 2] + s1 * bs3[g * 2 + 1];
            }
        }
        float d0 = bd * q8_0[sb].d, d1 = bd * q8_1[sb].d, d2 = bd * q8_2[sb].d,
              d3 = bd * q8_3[sb].d;
        acc0 = _mm256_fmadd_ps(_mm256_set1_ps(d0), _mm256_cvtepi32_ps(ai0), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_set1_ps(d1), _mm256_cvtepi32_ps(ai1), acc1);
        acc2 = _mm256_fmadd_ps(_mm256_set1_ps(d2), _mm256_cvtepi32_ps(ai2), acc2);
        acc3 = _mm256_fmadd_ps(_mm256_set1_ps(d3), _mm256_cvtepi32_ps(ai3), acc3);
        smin0 += d0 * (float)(32 * sm0);
        smin1 += d1 * (float)(32 * sm1);
        smin2 += d2 * (float)(32 * sm2);
        smin3 += d3 * (float)(32 * sm3);
    }
    out[0] = hsum256_ps(acc0) - smin0;
    out[1] = hsum256_ps(acc1) - smin1;
    out[2] = hsum256_ps(acc2) - smin2;
    out[3] = hsum256_ps(acc3) - smin3;
}

static inline void dot_row_4tok_any_avx2(const uint8_t *row, uint32_t qtype, const float *x0,
                                         const float *x1, const float *x2, const float *x3,
                                         uint32_t K, float out[4])
{
    if (qtype == GGML_F32) {
        dot_f32_1row_4tok_avx2((const float *)row, x0, x1, x2, x3, K, out);
        return;
    }

    if (qtype == GGML_Q8_0) {
        dot_q8_0_f32_1row_4tok_avx2((const BlockQ8_0 *)row, x0, x1, x2, x3, K / 32u, out);
        return;
    }

    if (qtype == GGML_Q4_0) {
        dot_q4_0_f32_1row_4tok_avx2((const BlockQ4_0 *)row, x0, x1, x2, x3, K / 32u, out);
        return;
    }

    /* Generic block-dequantize-once 4-token path (4x less weight read & dequant for
     * F16/BF16/Q2_K/Q3_K/IQ4_NL/etc.) */
    float tmp[256];
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    uint32_t off = 0;
    while (off < K) {
        uint32_t blk = std::min(256u, K - off);

        if (qtype == GGML_F16) {
            const uint16_t *p = (const uint16_t *)row + off;
            for (uint32_t i = 0; i < blk; i++) {
                tmp[i] = fp16_to_f32(p[i]);
            }
        } else if (qtype == GGML_BF16) {
            const uint16_t *p = (const uint16_t *)row + off;
            for (uint32_t i = 0; i < blk; i++) {
                tmp[i] = bf16_to_f32(p[i]);
            }
        } else if (qtype == GGML_Q4_1) {
            for (uint32_t i = 0; i < blk / 32u; i++) {
                dequant_q4_1_block(((const BlockQ4_1 *)row)[off / 32u + i], tmp + i * 32u);
            }
        } else if (qtype == GGML_Q5_0) {
            for (uint32_t i = 0; i < blk / 32u; i++) {
                dequant_q5_0_block(((const BlockQ5_0 *)row)[off / 32u + i], tmp + i * 32u);
            }
        } else if (qtype == GGML_Q5_1) {
            for (uint32_t i = 0; i < blk / 32u; i++) {
                dequant_q5_1_block(((const BlockQ5_1 *)row)[off / 32u + i], tmp + i * 32u);
            }
        } else if (qtype == GGML_IQ4_NL) {
            for (uint32_t i = 0; i < blk / 32u; i++) {
                dequant_iq4_nl_block(((const BlockIQ4_NL *)row)[off / 32u + i], tmp + i * 32u);
            }
        } else if (qtype == GGML_Q2_K) {
            dequant_q2_k_block(((const BlockQ2_K *)row)[off / 256u], tmp);
        } else if (qtype == GGML_Q3_K) {
            dequant_q3_k_block(((const BlockQ3_K *)row)[off / 256u], tmp);
        } else if (qtype == GGML_Q4_K) {
            dequant_q4_k_block(((const BlockQ4_K *)row)[off / 256u], tmp);
        } else if (qtype == GGML_Q5_K) {
            dequant_q5_k_block(((const BlockQ5_K *)row)[off / 256u], tmp);
        } else if (qtype == GGML_Q6_K) {
            dequant_q6_k_block(((const BlockQ6_K *)row)[off / 256u], tmp);
        } else if (qtype == GGML_IQ4_XS) {
            dequant_iq4_xs_block(((const BlockIQ4_XS *)row)[off / 256u], tmp);
        } else {
            memset(tmp, 0, (size_t)blk * 4);
        }

        float po[4];
        dot_f32_1row_4tok_avx2(tmp, x0 + off, x1 + off, x2 + off, x3 + off, blk, po);
        s0 += po[0];
        s1 += po[1];
        s2 += po[2];
        s3 += po[3];
        off += blk;
    }
    out[0] = s0;
    out[1] = s1;
    out[2] = s2;
    out[3] = s3;
}

/* Batched CPU GEMM: Y[t, 0..M-1] = W[M, K] * X[t, 0..K-1] for t in 0..B-1.
 * Quantizes all B inputs once and tiles 4 tokens per weight-row load (4x RAM bandwidth reduction).
 */
static void cpu_gemm_any(const CpuTensor &T, size_t byte_off, uint32_t M, uint32_t K,
                         const float *X, uint32_t x_stride, float *Y, uint32_t y_stride, uint32_t B,
                         int n_threads, bool exact_f32 = false)
{
    if (B == 0u || M == 0u) {
        return;
    }

    if (B == 1u) {
        cpu_gemv_any(T, byte_off, M, K, X, Y, n_threads, exact_f32);
        return;
    }

    size_t row_b = CpuTensor::bytes_for(T.type, K);
    const uint8_t *base = T.data.data() + byte_off;
    uint32_t qt = T.type;
    uint32_t nsb = K / 256u;
    bool use_q8 = !exact_f32 && ((K % 256u) == 0u) && (nsb > 0u) && (nsb <= 64u) &&
                  (qt == GGML_IQ4_XS || qt == GGML_Q4_K || qt == GGML_Q5_K || qt == GGML_Q6_K);
    std::vector<BlockQ8_K> q8_all;

    if (use_q8) {
        q8_all.resize((size_t)B * nsb);
        for (uint32_t t = 0; t < B; t++) {
            quantize_f32_to_q8_k(X + (size_t)t * x_stride, q8_all.data() + (size_t)t * nsb, K);
        }
    }

    auto run_rows = [&](uint32_t r0, uint32_t r1) {
        const BlockQ8_K *q8p = use_q8 ? q8_all.data() : nullptr;
        for (uint32_t m = r0; m < r1; m++) {
            const uint8_t *rp = base + (size_t)m * row_b;

            if (m + 2u < r1) {
                _mm_prefetch((const char *)(rp + 2u * row_b), _MM_HINT_T0);
            }

            uint32_t t = 0;
            for (; t < B; t += 4u) {
                uint32_t rem = std::min(4u, B - t);
                if (rem == 1u) {
                    float v;

                    if (q8p && qt == GGML_Q4_K) {
                        v = dot_q4_k_q8k_avx2((const BlockQ4_K *)rp, q8p + (size_t)t * nsb, nsb);
                    } else if (q8p && qt == GGML_IQ4_XS) {
                        v = dot_iq4_xs_q8k_avx2((const BlockIQ4_XS *)rp, q8p + (size_t)t * nsb,
                                                nsb);
                    } else if (q8p && qt == GGML_Q5_K) {
                        v = dot_q5_k_q8k_avx2((const BlockQ5_K *)rp, q8p + (size_t)t * nsb, nsb);
                    } else if (q8p && qt == GGML_Q6_K) {
                        v = dot_q6_k_q8k_avx2((const BlockQ6_K *)rp, q8p + (size_t)t * nsb, nsb);
                    } else {
                        v = dot_row_any_avx2(rp, qt, X + (size_t)t * x_stride, K);
                    }

                    Y[(size_t)t * y_stride + m] = v;
                } else {
                    uint32_t t0 = t;
                    uint32_t t1 = (t + 1u < B) ? (t + 1u) : (B - 1u);
                    uint32_t t2 = (t + 2u < B) ? (t + 2u) : (B - 1u);
                    uint32_t t3 = (t + 3u < B) ? (t + 3u) : (B - 1u);
                    float o[4];

                    if (q8p && qt == GGML_Q4_K) {
                        dot_q4_k_q8k_1row_4tok_avx2((const BlockQ4_K *)rp, q8p + (size_t)t0 * nsb,
                                                    q8p + (size_t)t1 * nsb, q8p + (size_t)t2 * nsb,
                                                    q8p + (size_t)t3 * nsb, nsb, o);
                    } else if (q8p && qt == GGML_IQ4_XS) {
                        dot_iq4_xs_q8k_1row_4tok_avx2(
                            (const BlockIQ4_XS *)rp, q8p + (size_t)t0 * nsb, q8p + (size_t)t1 * nsb,
                            q8p + (size_t)t2 * nsb, q8p + (size_t)t3 * nsb, nsb, o);
                    } else if (q8p && qt == GGML_Q5_K) {
                        dot_q5_k_q8k_1row_4tok_avx2((const BlockQ5_K *)rp, q8p + (size_t)t0 * nsb,
                                                    q8p + (size_t)t1 * nsb, q8p + (size_t)t2 * nsb,
                                                    q8p + (size_t)t3 * nsb, nsb, o);
                    } else if (q8p && qt == GGML_Q6_K) {
                        dot_q6_k_q8k_1row_4tok_avx2((const BlockQ6_K *)rp, q8p + (size_t)t0 * nsb,
                                                    q8p + (size_t)t1 * nsb, q8p + (size_t)t2 * nsb,
                                                    q8p + (size_t)t3 * nsb, nsb, o);
                    } else {
                        dot_row_4tok_any_avx2(rp, qt, X + (size_t)t0 * x_stride,
                                              X + (size_t)t1 * x_stride, X + (size_t)t2 * x_stride,
                                              X + (size_t)t3 * x_stride, K, o);
                    }

                    for (uint32_t k = 0; k < rem; k++) {
                        Y[(size_t)(t + k) * y_stride + m] = o[k];
                    }
                }
            }
        }
    };

    if (n_threads <= 1 || M < 64u) {
        run_rows(0, M);
        return;
    }

    int nt = std::min(n_threads, (int)std::max(1u, M / 32u));
    struct Job {
        decltype(run_rows) *fn;
        uint32_t M;
    } job = {&run_rows, M};
    worker_pool().run(
        nt,
        [](void *p, int tid, int n) {
            auto *j = (const Job *)p;
            uint32_t r0 = (uint32_t)((uint64_t)tid * j->M / n);
            uint32_t r1 = (uint32_t)((uint64_t)(tid + 1) * j->M / n);
            (*j->fn)(r0, r1);
        },
        &job);
}

static void rmsnorm(float *o, const float *x, const float *w, uint32_t n, float eps)
{
    __m256 acc = _mm256_setzero_ps();
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 xv = _mm256_loadu_ps(x + i);
        acc = _mm256_fmadd_ps(xv, xv, acc);
    }
    float ss = hsum256_ps(acc);
    for (; i < n; i++) {
        ss += x[i] * x[i];
    }
    float inv = 1.0f / sqrtf(ss / (float)n + eps);
    __m256 invv = _mm256_set1_ps(inv);
    for (i = 0; i + 8 <= n; i += 8) {
        __m256 xv = _mm256_loadu_ps(x + i);
        __m256 wv = _mm256_loadu_ps(w + i);
        _mm256_storeu_ps(o + i, _mm256_mul_ps(_mm256_mul_ps(xv, invv), wv));
    }
    for (; i < n; i++) {
        o[i] = x[i] * inv * w[i];
    }
}

static void add_bias(float *y, const std::vector<float> &b)
{
    if (b.empty()) {
        return;
    }

    size_t n = b.size(), i = 0;
    for (; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(y + i,
                         _mm256_add_ps(_mm256_loadu_ps(y + i), _mm256_loadu_ps(b.data() + i)));
    }
    for (; i < n; i++) {
        y[i] += b[i];
    }
}

static void vec_add_inplace(float *dst, const float *src, uint32_t n)
{
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(dst + i,
                         _mm256_add_ps(_mm256_loadu_ps(dst + i), _mm256_loadu_ps(src + i)));
    }
    for (; i < n; i++) {
        dst[i] += src[i];
    }
}

static float dot_f32_avx2(const float *a, const float *b, uint32_t n)
{
    __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps();
    __m256 a2 = _mm256_setzero_ps(), a3 = _mm256_setzero_ps();
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        a0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), a0);
        a1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8), _mm256_loadu_ps(b + i + 8), a1);
        a2 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 16), _mm256_loadu_ps(b + i + 16), a2);
        a3 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 24), _mm256_loadu_ps(b + i + 24), a3);
    }
    __m256 acc = _mm256_add_ps(_mm256_add_ps(a0, a1), _mm256_add_ps(a2, a3));
    for (; i + 8 <= n; i += 8) {
        acc = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), acc);
    }
    float s = hsum256_ps(acc);
    for (; i < n; i++) {
        s += a[i] * b[i];
    }
    return s;
}

static void fmadd_f32_avx2(float *dst, const float *src, float scale, uint32_t n)
{
    __m256 sv = _mm256_set1_ps(scale);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(dst + i,
                         _mm256_fmadd_ps(sv, _mm256_loadu_ps(src + i), _mm256_loadu_ps(dst + i)));
    }
    for (; i < n; i++) {
        dst[i] += scale * src[i];
    }
}

static inline void copy_f32_to_bf16_avx2(uint16_t *dst, const float *src, uint32_t n)
{
    const __m256i rne_bias = _mm256_set1_epi32(0x7FFF);
    const __m256i one = _mm256_set1_epi32(1);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(src + i));
        __m256i lsb = _mm256_and_si256(_mm256_srli_epi32(v, 16), one);
        __m256i rounded = _mm256_add_epi32(v, _mm256_add_epi32(rne_bias, lsb));
        __m256i hi = _mm256_srli_epi32(rounded, 16);
        __m128i lo128 = _mm256_castsi256_si128(hi);
        __m128i hi128 = _mm256_extracti128_si256(hi, 1);
        _mm_storeu_si128((__m128i *)(dst + i), _mm_packus_epi32(lo128, hi128));
    }
    for (; i < n; i++) {
        dst[i] = f32_to_bf16(src[i]);
    }
}

static inline float dot_f32_bf16_avx2(const float *a, const uint16_t *b, uint32_t n)
{
    __m256 a0 = _mm256_setzero_ps(), a1 = _mm256_setzero_ps();
    __m256 a2 = _mm256_setzero_ps(), a3 = _mm256_setzero_ps();
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256 fb0 = _mm256_castsi256_ps(_mm256_slli_epi32(
            _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(b + i))), 16));
        __m256 fb1 = _mm256_castsi256_ps(_mm256_slli_epi32(
            _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(b + i + 8))), 16));
        __m256 fb2 = _mm256_castsi256_ps(_mm256_slli_epi32(
            _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(b + i + 16))), 16));
        __m256 fb3 = _mm256_castsi256_ps(_mm256_slli_epi32(
            _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(b + i + 24))), 16));
        a0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), fb0, a0);
        a1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8), fb1, a1);
        a2 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 16), fb2, a2);
        a3 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 24), fb3, a3);
    }
    __m256 acc = _mm256_add_ps(_mm256_add_ps(a0, a1), _mm256_add_ps(a2, a3));
    for (; i + 8 <= n; i += 8) {
        __m128i hb = _mm_loadu_si128((const __m128i *)(b + i));
        __m256 fb = _mm256_castsi256_ps(_mm256_slli_epi32(_mm256_cvtepu16_epi32(hb), 16));
        acc = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), fb, acc);
    }
    float s = hsum256_ps(acc);
    for (; i < n; i++) {
        s += a[i] * bf16_to_f32(b[i]);
    }
    return s;
}

static inline void fmadd_f32_bf16_avx2(float *dst, const uint16_t *src, float scale, uint32_t n)
{
    __m256 sv = _mm256_set1_ps(scale);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m128i hb = _mm_loadu_si128((const __m128i *)(src + i));
        __m256 fb = _mm256_castsi256_ps(_mm256_slli_epi32(_mm256_cvtepu16_epi32(hb), 16));
        _mm256_storeu_ps(dst + i, _mm256_fmadd_ps(sv, fb, _mm256_loadu_ps(dst + i)));
    }
    for (; i < n; i++) {
        dst[i] += scale * bf16_to_f32(src[i]);
    }
}

static void apply_rope_partial_cached(float *v, uint32_t n_heads, uint32_t head_dim,
                                      uint32_t rope_dim, const float *cos_row, const float *sin_row,
                                      bool neox)
{
    uint32_t half = rope_dim / 2;
    for (uint32_t h = 0; h < n_heads; h++) {
        float *vh = v + (size_t)h * head_dim;

        if (neox) {
            uint32_t i = 0;
            for (; i + 8 <= half; i += 8) {
                __m256 x0 = _mm256_loadu_ps(vh + i);
                __m256 x1 = _mm256_loadu_ps(vh + i + half);
                __m256 c = _mm256_loadu_ps(cos_row + i);
                __m256 s = _mm256_loadu_ps(sin_row + i);
                _mm256_storeu_ps(vh + i, _mm256_fmsub_ps(x0, c, _mm256_mul_ps(x1, s)));
                _mm256_storeu_ps(vh + i + half, _mm256_fmadd_ps(x0, s, _mm256_mul_ps(x1, c)));
            }
            for (; i < half; i++) {
                float x0 = vh[i], x1 = vh[i + half], c = cos_row[i], s = sin_row[i];
                vh[i] = x0 * c - x1 * s;
                vh[i + half] = x0 * s + x1 * c;
            }
        } else {
            for (uint32_t i = 0; i < half; i++) {
                float x0 = vh[2 * i], x1 = vh[2 * i + 1], c = cos_row[i], s = sin_row[i];
                vh[2 * i] = x0 * c - x1 * s;
                vh[2 * i + 1] = x0 * s + x1 * c;
            }
        }
    }
}

static void apply_rope_cached(float *v, uint32_t n_heads, uint32_t head_dim, const float *cos_row,
                              const float *sin_row, bool neox)
{
    apply_rope_partial_cached(v, n_heads, head_dim, head_dim, cos_row, sin_row, neox);
}

/* Unit L2 norm matching llama.cpp build_gdn_l2_norm: x / sqrt(sum(x^2) + eps) */
static void l2norm_inplace(float *x, uint32_t n, float eps)
{
    __m256 acc = _mm256_setzero_ps();
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 v = _mm256_loadu_ps(x + i);
        acc = _mm256_fmadd_ps(v, v, acc);
    }
    float ss = hsum256_ps(acc);
    for (; i < n; i++) {
        ss += x[i] * x[i];
    }
    float inv = 1.0f / sqrtf(ss + eps);
    __m256 iv = _mm256_set1_ps(inv);
    for (i = 0; i + 8 <= n; i += 8) {
        _mm256_storeu_ps(x + i, _mm256_mul_ps(_mm256_loadu_ps(x + i), iv));
    }
    for (; i < n; i++) {
        x[i] *= inv;
    }
}

/* Single-pass L1-cache-resident multi-threaded AVX2 Gated DeltaNet step (32 x 128x128 heads!)
   Matches ggml_compute_forward_gated_delta_net_one_chunk bit-for-bit:
   For each V head h in [0..H_v), kh = h % H_k:
     S_row[j] *= exp(g[h])
     delta_j   = (v[h, j] - dot(S_row[j], k[kh])) * beta[h]
     S_row[j] += delta_j * k[kh]
     out[h, j] = dot(S_row[j], q[kh]) * (1 / sqrt(S_v)) */
static void gdn_step_avx2(float *state, const float *q, const float *k, const float *v,
                          const float *g, const float *beta, float *out, uint32_t H_k, uint32_t H_v,
                          uint32_t S_v, int n_threads)
{
    const float q_scale = 1.0f / sqrtf((float)S_v);
    auto run_range = [&](uint32_t h0, uint32_t h1) {
        for (uint32_t h = h0; h < h1; h++) {
            uint32_t kh = h % H_k;
            const float *qh = q + (size_t)kh * S_v;
            const float *khp = k + (size_t)kh * S_v;
            const float *vh = v + (size_t)h * S_v;
            float *oh = out + (size_t)h * S_v;
            float *S = state + (size_t)h * S_v * S_v;
            float decay = expf(g[h]);
            float b = beta[h];
            __m256 dv = _mm256_set1_ps(decay);
            for (uint32_t j = 0; j < S_v; j++) {
                float *row = S + (size_t)j * S_v;
                /* Pass 1: scale row by decay & dot with k (stays in L1!) */
                __m256 ak0 = _mm256_setzero_ps(), ak1 = _mm256_setzero_ps();
                uint32_t i = 0;
                for (; i + 16 <= S_v; i += 16) {
                    __m256 rv0 = _mm256_mul_ps(_mm256_loadu_ps(row + i), dv);
                    __m256 rv1 = _mm256_mul_ps(_mm256_loadu_ps(row + i + 8), dv);
                    _mm256_storeu_ps(row + i, rv0);
                    _mm256_storeu_ps(row + i + 8, rv1);
                    ak0 = _mm256_fmadd_ps(rv0, _mm256_loadu_ps(khp + i), ak0);
                    ak1 = _mm256_fmadd_ps(rv1, _mm256_loadu_ps(khp + i + 8), ak1);
                }
                __m256 ak = _mm256_add_ps(ak0, ak1);
                for (; i + 8 <= S_v; i += 8) {
                    __m256 rv = _mm256_mul_ps(_mm256_loadu_ps(row + i), dv);
                    _mm256_storeu_ps(row + i, rv);
                    ak = _mm256_fmadd_ps(rv, _mm256_loadu_ps(khp + i), ak);
                }
                float kv_mem = hsum256_ps(ak);
                for (; i < S_v; i++) {
                    row[i] *= decay;
                    kv_mem += row[i] * khp[i];
                }
                float dj = (vh[j] - kv_mem) * b;
                /* Pass 2: rank-1 update row += dj * k & dot with q (hot in L1!) */
                __m256 djv = _mm256_set1_ps(dj);
                __m256 aq0 = _mm256_setzero_ps(), aq1 = _mm256_setzero_ps();
                for (i = 0; i + 16 <= S_v; i += 16) {
                    __m256 rv0 =
                        _mm256_fmadd_ps(djv, _mm256_loadu_ps(khp + i), _mm256_loadu_ps(row + i));
                    __m256 rv1 = _mm256_fmadd_ps(djv, _mm256_loadu_ps(khp + i + 8),
                                                 _mm256_loadu_ps(row + i + 8));
                    _mm256_storeu_ps(row + i, rv0);
                    _mm256_storeu_ps(row + i + 8, rv1);
                    aq0 = _mm256_fmadd_ps(rv0, _mm256_loadu_ps(qh + i), aq0);
                    aq1 = _mm256_fmadd_ps(rv1, _mm256_loadu_ps(qh + i + 8), aq1);
                }
                __m256 aq = _mm256_add_ps(aq0, aq1);
                for (; i + 8 <= S_v; i += 8) {
                    __m256 rv =
                        _mm256_fmadd_ps(djv, _mm256_loadu_ps(khp + i), _mm256_loadu_ps(row + i));
                    _mm256_storeu_ps(row + i, rv);
                    aq = _mm256_fmadd_ps(rv, _mm256_loadu_ps(qh + i), aq);
                }
                float os = hsum256_ps(aq);
                for (; i < S_v; i++) {
                    row[i] += dj * khp[i];
                    os += row[i] * qh[i];
                }
                oh[j] = os * q_scale;
            }
        }
    };

    int nt = std::min(n_threads, (int)H_v);
    if (nt <= 1 || H_v < 4) {
        run_range(0, H_v);
        return;
    }

    struct Job {
        decltype(run_range) *fn;
        uint32_t H_v;
    } job = {&run_range, H_v};
    worker_pool().run(
        nt,
        [](void *p, int tid, int n) {
            auto *j = (const Job *)p;
            uint32_t h0 = (uint32_t)((uint64_t)tid * j->H_v / n);
            uint32_t h1 = (uint32_t)((uint64_t)(tid + 1) * j->H_v / n);
            (*j->fn)(h0, h1);
        },
        &job);
}

static void softmax_inplace(float *x, uint32_t n)
{
    if (n == 0u) {
        return;
    }

    float mx = x[0];
    for (uint32_t i = 1; i < n; i++) {
        if (x[i] > mx) {
            mx = x[i];
        }
    }
    float sum = 0.0f;
    uint32_t i = 0;

    if (g_has_avx2 && n >= 8u) {
        __m256 vmx = _mm256_set1_ps(mx);
        __m256 vsum = _mm256_setzero_ps();
        for (; i + 8u <= n; i += 8u) {
            __m256 e = exp256_ps(_mm256_sub_ps(_mm256_loadu_ps(x + i), vmx));
            _mm256_storeu_ps(x + i, e);
            vsum = _mm256_add_ps(vsum, e);
        }
        sum = hsum256_ps(vsum);
    }

    for (; i < n; i++) {
        x[i] = expf(x[i] - mx);
        sum += x[i];
    }
    float inv = 1.0f / sum;
    i = 0;

    if (g_has_avx2 && n >= 8u) {
        __m256 vinv = _mm256_set1_ps(inv);
        for (; i + 8u <= n; i += 8u) {
            _mm256_storeu_ps(x + i, _mm256_mul_ps(_mm256_loadu_ps(x + i), vinv));
        }
    }

    for (; i < n; i++) {
        x[i] *= inv;
    }
}

/* Fused 2-pass parallel CPU MoE (integer Q8_K AVX2 for IQ4_XS/Q4_K + fallback for other quants). */
static void run_moe_cpu_fused(const CpuTensor &gate_exps, const CpuTensor &up_exps,
                              const CpuTensor &down_exps, const uint32_t *top_e, const float *top_w,
                              uint32_t Kexp, uint32_t Fexp, uint32_t D, const float *in_x,
                              float *hb_all, float *out_y, int n_threads)
{
    if (Kexp == 0u) {
        memset(out_y, 0, (size_t)D * 4);
        return;
    }

    size_t g_row_b = CpuTensor::bytes_for(gate_exps.type, D);
    size_t u_row_b = CpuTensor::bytes_for(up_exps.type, D);
    size_t d_row_b = CpuTensor::bytes_for(down_exps.type, Fexp);
    size_t g_exp_b = g_row_b * Fexp;
    size_t u_exp_b = u_row_b * Fexp;
    size_t d_exp_b = d_row_b * D;

    bool use_q8_in = ((D % 256u) == 0u) && ((D / 256u) <= 64u) &&
                     (gate_exps.type == GGML_IQ4_XS || gate_exps.type == GGML_Q4_K ||
                      gate_exps.type == GGML_Q5_K || gate_exps.type == GGML_Q6_K ||
                      up_exps.type == GGML_IQ4_XS || up_exps.type == GGML_Q4_K ||
                      up_exps.type == GGML_Q5_K || up_exps.type == GGML_Q6_K);
    BlockQ8_K q8_in_buf[64], q8p_in_buf[64]; /* q8p: pair order for the IQ4_XS kernel */

    if (use_q8_in) {
        quantize_f32_to_q8_k(in_x, q8_in_buf, D);
        q8k_to_iq4_pair_order(q8_in_buf, q8p_in_buf, D / 256u);
    }

    /* Pass 1: All Kexp * Fexp rows of (gate, up, SiLU*up) with 32-row dynamic chunks (cache-line
     * aligned in hb_all) */
    struct Pass1 {
        const uint8_t *g_base, *u_base;
        uint32_t g_qt, u_qt, Kexp, Fexp, D;
        size_t g_row_b, u_row_b, g_exp_b, u_exp_b;
        const uint32_t *top_e;
        const float *in_x;
        const BlockQ8_K *q8_in, *q8p_in;
        float *hb_all;
        alignas(64) std::atomic<uint32_t> next_idx;
    } p1 = {gate_exps.data.data(),
            up_exps.data.data(),
            gate_exps.type,
            up_exps.type,
            Kexp,
            Fexp,
            D,
            g_row_b,
            u_row_b,
            g_exp_b,
            u_exp_b,
            top_e,
            in_x,
            use_q8_in ? q8_in_buf : nullptr,
            use_q8_in ? q8p_in_buf : nullptr,
            hb_all,
            {0u}};
    uint32_t total_gu = Kexp * Fexp;
    int nt1 = std::min(n_threads, (int)std::max(1u, total_gu / 32u));
    worker_pool().run(
        nt1,
        [](void *vp, int, int) {
            auto *j = (Pass1 *)vp;
            uint32_t tot = j->Kexp * j->Fexp;
            bool same_qt = (j->g_qt == j->u_qt);
            uint32_t nsb = j->D / 256u;
            const uint32_t chunk = 64u;
            for (;;) {
                uint32_t idx0 = j->next_idx.fetch_add(chunk, std::memory_order_relaxed);
                if (idx0 >= tot) {
                    break;
                }

                uint32_t idx1 = std::min(idx0 + chunk, tot);
                for (uint32_t idx = idx0; idx < idx1;) {
                    uint32_t k_i = idx / j->Fexp;
                    uint32_t m = idx - k_i * j->Fexp;
                    uint32_t e = j->top_e[k_i];
                    const uint8_t *gr = j->g_base + (size_t)e * j->g_exp_b + (size_t)m * j->g_row_b;
                    const uint8_t *ur = j->u_base + (size_t)e * j->u_exp_b + (size_t)m * j->u_row_b;

                    /* Gate and up rows of one type: 4-row calls (gate m, up m, gate m+1, up m+1)
                       that prefetch the rows of the next call, 2 rows (2 x 1088 bytes at D=2048)
                       ahead. */
                    if (same_qt && j->q8_in && j->g_qt == GGML_IQ4_XS && (idx + 7u < idx1) &&
                        (m + 7u < j->Fexp)) {
                        float gv[8], uv[8];
                        for (uint32_t p = 0; p < 8u; p += 2u) {
                            const uint8_t *grp = gr + (size_t)p * j->g_row_b;
                            const uint8_t *urp = ur + (size_t)p * j->u_row_b;
                            const BlockIQ4_XS *rows[4] = {(const BlockIQ4_XS *)grp,
                                                          (const BlockIQ4_XS *)urp,
                                                          (const BlockIQ4_XS *)(grp + j->g_row_b),
                                                          (const BlockIQ4_XS *)(urp + j->u_row_b)};
                            float o[4];
                            dot_iq4_xs_q8kp_avx2<4>(rows, j->q8p_in, nsb,
                                                    (ptrdiff_t)(2u * j->g_row_b), o);
                            gv[p] = o[0];
                            uv[p] = o[1];
                            gv[p + 1u] = o[2];
                            uv[p + 1u] = o[3];
                        }
                        __m256 vg = _mm256_loadu_ps(gv);
                        __m256 vu = _mm256_loadu_ps(uv);
                        __m256 ve = exp256_ps(_mm256_xor_ps(vg, _mm256_set1_ps(-0.0f)));
                        __m256 vr = _mm256_mul_ps(
                            _mm256_div_ps(vg, _mm256_add_ps(_mm256_set1_ps(1.0f), ve)), vu);
                        _mm256_storeu_ps(j->hb_all + idx, vr);
                        idx += 8u;
                        continue;
                    }

                    if (same_qt && j->q8_in && j->g_qt == GGML_IQ4_XS && (idx + 1u < idx1) &&
                        (m + 1u < j->Fexp)) {
                        const BlockIQ4_XS *rows[4] = {(const BlockIQ4_XS *)gr,
                                                      (const BlockIQ4_XS *)ur,
                                                      (const BlockIQ4_XS *)(gr + j->g_row_b),
                                                      (const BlockIQ4_XS *)(ur + j->u_row_b)};
                        float o[4];
                        dot_iq4_xs_q8kp_avx2<4>(rows, j->q8p_in, nsb, (ptrdiff_t)(2u * j->g_row_b),
                                                o);
                        j->hb_all[idx] = (o[0] / (1.0f + expf(-o[0]))) * o[1];
                        j->hb_all[idx + 1u] = (o[2] / (1.0f + expf(-o[2]))) * o[3];
                        idx += 2u;
                        continue;
                    }

                    if (idx + 2u < idx1 && m + 2u < j->Fexp) {
                        _mm_prefetch((const char *)(gr + 2u * j->g_row_b), _MM_HINT_T0);
                        _mm_prefetch((const char *)(ur + 2u * j->u_row_b), _MM_HINT_T0);
                    }

                    float gv, uv;

                    if (same_qt && j->q8_in && j->g_qt == GGML_IQ4_XS) {
                        const BlockIQ4_XS *rows[2] = {(const BlockIQ4_XS *)gr,
                                                      (const BlockIQ4_XS *)ur};
                        float o[2];
                        dot_iq4_xs_q8kp_avx2<2>(rows, j->q8p_in, nsb, 0, o);
                        gv = o[0];
                        uv = o[1];
                    } else if (same_qt && j->q8_in && j->g_qt == GGML_Q4_K) {
                        dot_q4_k_q8k_2rows_avx2((const BlockQ4_K *)gr, (const BlockQ4_K *)ur,
                                                j->q8_in, nsb, gv, uv);
                    } else if (same_qt && j->q8_in && j->g_qt == GGML_Q5_K) {
                        dot_q5_k_q8k_2rows_avx2((const BlockQ5_K *)gr, (const BlockQ5_K *)ur,
                                                j->q8_in, nsb, gv, uv);
                    } else if (same_qt && j->q8_in && j->g_qt == GGML_Q6_K) {
                        dot_q6_k_q8k_2rows_avx2((const BlockQ6_K *)gr, (const BlockQ6_K *)ur,
                                                j->q8_in, nsb, gv, uv);
                    } else if (same_qt) {
                        dot_2rows_any_avx2(gr, ur, j->g_qt, j->in_x, j->D, gv, uv);
                    } else {
                        if (j->q8_in && j->g_qt == GGML_IQ4_XS) {
                            gv = dot_iq4_xs_q8k_avx2((const BlockIQ4_XS *)gr, j->q8_in, nsb);
                        } else if (j->q8_in && j->g_qt == GGML_Q4_K) {
                            gv = dot_q4_k_q8k_avx2((const BlockQ4_K *)gr, j->q8_in, nsb);
                        } else if (j->q8_in && j->g_qt == GGML_Q5_K) {
                            gv = dot_q5_k_q8k_avx2((const BlockQ5_K *)gr, j->q8_in, nsb);
                        } else if (j->q8_in && j->g_qt == GGML_Q6_K) {
                            gv = dot_q6_k_q8k_avx2((const BlockQ6_K *)gr, j->q8_in, nsb);
                        } else {
                            gv = dot_row_any_avx2(gr, j->g_qt, j->in_x, j->D);
                        }

                        if (j->q8_in && j->u_qt == GGML_IQ4_XS) {
                            uv = dot_iq4_xs_q8k_avx2((const BlockIQ4_XS *)ur, j->q8_in, nsb);
                        } else if (j->q8_in && j->u_qt == GGML_Q4_K) {
                            uv = dot_q4_k_q8k_avx2((const BlockQ4_K *)ur, j->q8_in, nsb);
                        } else if (j->q8_in && j->u_qt == GGML_Q5_K) {
                            uv = dot_q5_k_q8k_avx2((const BlockQ5_K *)ur, j->q8_in, nsb);
                        } else if (j->q8_in && j->u_qt == GGML_Q6_K) {
                            uv = dot_q6_k_q8k_avx2((const BlockQ6_K *)ur, j->q8_in, nsb);
                        } else {
                            uv = dot_row_any_avx2(ur, j->u_qt, j->in_x, j->D);
                        }
                    }

                    j->hb_all[idx] = (gv / (1.0f + expf(-gv))) * uv;
                    idx++;
                }
            }
        },
        &p1);

    uint32_t f_nsb = Fexp / 256u;
    bool use_q8_hb = ((Fexp % 256u) == 0u) && ((size_t)Kexp * f_nsb <= 128u) &&
                     (down_exps.type == GGML_IQ4_XS || down_exps.type == GGML_Q4_K ||
                      down_exps.type == GGML_Q5_K || down_exps.type == GGML_Q6_K);
    BlockQ8_K q8_hb_buf[128], q8p_hb_buf[128];

    if (use_q8_hb) {
        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
            quantize_f32_to_q8_k(hb_all + (size_t)k_i * Fexp, q8_hb_buf + (size_t)k_i * f_nsb,
                                 Fexp);
        }
        q8k_to_iq4_pair_order(q8_hb_buf, q8p_hb_buf, Kexp * f_nsb);
    }

    /* Pass 2: 16-row dynamic chunks (64-byte aligned in out_y) */
    struct Pass2 {
        const uint8_t *d_base;
        uint32_t d_qt, Kexp, Fexp, D;
        size_t d_row_b, d_exp_b;
        const uint32_t *top_e;
        const float *top_w, *hb_all;
        const BlockQ8_K *q8_hb, *q8p_hb;
        float *out_y;
        alignas(64) std::atomic<uint32_t> next_row;
    } p2 = {down_exps.data.data(),
            down_exps.type,
            Kexp,
            Fexp,
            D,
            d_row_b,
            d_exp_b,
            top_e,
            top_w,
            hb_all,
            use_q8_hb ? q8_hb_buf : nullptr,
            use_q8_hb ? q8p_hb_buf : nullptr,
            out_y,
            {0u}};
    int nt2 = std::min(n_threads, (int)std::max(1u, D / 16u));
    worker_pool().run(
        nt2,
        [](void *vp, int, int) {
            auto *j = (Pass2 *)vp;
            uint32_t f_nsb = j->Fexp / 256u;
            const uint32_t chunk = 64u;
            for (;;) {
                uint32_t r0 = j->next_row.fetch_add(chunk, std::memory_order_relaxed);
                if (r0 >= j->D) {
                    break;
                }

                uint32_t r1 = std::min(r0 + chunk, j->D);
                uint32_t m_start = r0;

                if (j->q8p_hb && j->d_qt == GGML_IQ4_XS) {
                    /* Expert-inner 4-row reduction: fold w into FMA and do one horizontal sum per 4
                     * rows. */
                    for (; m_start + 3u < r1; m_start += 4u) {
                        __m256 acc[4] = {_mm256_setzero_ps(), _mm256_setzero_ps(),
                                         _mm256_setzero_ps(), _mm256_setzero_ps()};
                        for (uint32_t k_i = 0; k_i < j->Kexp; k_i++) {
                            uint32_t e = j->top_e[k_i];
                            const uint8_t *r0p =
                                j->d_base + (size_t)e * j->d_exp_b + (size_t)m_start * j->d_row_b;
                            const BlockIQ4_XS *rows[4] = {
                                (const BlockIQ4_XS *)r0p, (const BlockIQ4_XS *)(r0p + j->d_row_b),
                                (const BlockIQ4_XS *)(r0p + 2u * j->d_row_b),
                                (const BlockIQ4_XS *)(r0p + 3u * j->d_row_b)};
                            const BlockQ8_K *q8pe = j->q8p_hb + (size_t)k_i * f_nsb;
                            dot_iq4_xs_q8kp_acc4_avx2(rows, q8pe, f_nsb, j->top_w[k_i],
                                                      (ptrdiff_t)(8u * j->d_row_b), acc);
                        }
                        __m256 h01 = _mm256_hadd_ps(acc[0], acc[1]);
                        __m256 h23 = _mm256_hadd_ps(acc[2], acc[3]);
                        __m256 h0123 = _mm256_hadd_ps(h01, h23);
                        __m128 sum4 = _mm_add_ps(_mm256_castps256_ps128(h0123),
                                                 _mm256_extractf128_ps(h0123, 1));
                        _mm_storeu_ps(j->out_y + m_start, sum4);
                    }

                    if (m_start >= r1) {
                        continue;
                    }
                }

                for (uint32_t m = m_start; m < r1; m++) {
                    j->out_y[m] = 0.0f;
                }
                for (uint32_t k_i = 0; k_i < j->Kexp; k_i++) {
                    uint32_t e = j->top_e[k_i];
                    float w = j->top_w[k_i];
                    const uint8_t *eb = j->d_base + (size_t)e * j->d_exp_b;
                    const BlockQ8_K *q8e = j->q8_hb ? (j->q8_hb + (size_t)k_i * f_nsb) : nullptr;
                    const BlockQ8_K *q8pe = j->q8p_hb ? (j->q8p_hb + (size_t)k_i * f_nsb) : nullptr;
                    const float *hbe = j->hb_all + (size_t)k_i * j->Fexp;
                    uint32_t m = m_start;
                    for (; m + 1 < r1; m += 2) {
                        const uint8_t *r0p = eb + (size_t)m * j->d_row_b;
                        const uint8_t *r1p = r0p + j->d_row_b;

                        if (m + 3 < r1) {
                            _mm_prefetch((const char *)(r0p + 2u * j->d_row_b), _MM_HINT_T0);
                        }

                        float v0, v1;

                        if (q8e && j->d_qt == GGML_IQ4_XS) {
                            const BlockIQ4_XS *rows[2] = {(const BlockIQ4_XS *)r0p,
                                                          (const BlockIQ4_XS *)r1p};
                            float v[2];
                            dot_iq4_xs_q8kp_avx2<2>(rows, q8pe, f_nsb, 0, v);
                            v0 = v[0];
                            v1 = v[1];
                        } else if (q8e && j->d_qt == GGML_Q4_K) {
                            dot_q4_k_q8k_2rows_avx2((const BlockQ4_K *)r0p, (const BlockQ4_K *)r1p,
                                                    q8e, f_nsb, v0, v1);
                        } else if (q8e && j->d_qt == GGML_Q5_K) {
                            dot_q5_k_q8k_2rows_avx2((const BlockQ5_K *)r0p, (const BlockQ5_K *)r1p,
                                                    q8e, f_nsb, v0, v1);
                        } else if (q8e && j->d_qt == GGML_Q6_K) {
                            dot_q6_k_q8k_2rows_avx2((const BlockQ6_K *)r0p, (const BlockQ6_K *)r1p,
                                                    q8e, f_nsb, v0, v1);
                        } else {
                            dot_2rows_any_avx2(r0p, r1p, j->d_qt, hbe, j->Fexp, v0, v1);
                        }

                        j->out_y[m] += w * v0;
                        j->out_y[m + 1] += w * v1;
                    }

                    if (m < r1) {
                        const uint8_t *rb = eb + (size_t)m * j->d_row_b;
                        float v0;

                        if (q8e && j->d_qt == GGML_IQ4_XS) {
                            const BlockIQ4_XS *rows[1] = {(const BlockIQ4_XS *)rb};
                            dot_iq4_xs_q8kp_avx2<1>(rows, q8pe, f_nsb, 0, &v0);
                        } else if (q8e && j->d_qt == GGML_Q4_K) {
                            v0 = dot_q4_k_q8k_avx2((const BlockQ4_K *)rb, q8e, f_nsb);
                        } else if (q8e && j->d_qt == GGML_Q5_K) {
                            v0 = dot_q5_k_q8k_avx2((const BlockQ5_K *)rb, q8e, f_nsb);
                        } else if (q8e && j->d_qt == GGML_Q6_K) {
                            v0 = dot_q6_k_q8k_avx2((const BlockQ6_K *)rb, q8e, f_nsb);
                        } else {
                            v0 = dot_row_any_avx2(rb, j->d_qt, hbe, j->Fexp);
                        }

                        j->out_y[m] += w * v0;
                    }
                }
            }
        },
        &p2);
}

static void swiglu_inplace_avx2(float *g, const float *u, uint32_t n)
{
    uint32_t i = 0;

    if (g_has_avx2) {
        const __m256 vneg0 = _mm256_set1_ps(-0.0f);
        const __m256 vone = _mm256_set1_ps(1.0f);
        for (; i + 8u <= n; i += 8u) {
            __m256 vg = _mm256_loadu_ps(g + i);
            __m256 vu = _mm256_loadu_ps(u + i);
            __m256 ve = exp256_ps(_mm256_xor_ps(vg, vneg0));
            __m256 vr = _mm256_mul_ps(_mm256_div_ps(vg, _mm256_add_ps(vone, ve)), vu);
            _mm256_storeu_ps(g + i, vr);
        }
    }

    for (; i < n; i++) {
        g[i] = (g[i] / (1.0f + expf(-g[i]))) * u[i];
    }
}

/* Fast pair-order multi-token IQ4_XS dot product (NT = 2, 3, or 4 tokens per weight load).
 * Uses pre-reordered q8p activations (1x 256-bit weight load per 2 sub-blocks) and hoists
 * abs(w) once per weight row across all NT tokens (exact: kvalues_iq4nl and q8_k avoid -128). */
template <int NT>
static __forceinline void dot_iq4_xs_q8kp_ntok_avx2(const BlockIQ4_XS *row,
                                                    const BlockQ8_K *const q8p[NT], uint32_t nsb,
                                                    float out[NT])
{
    const __m256i lut =
        _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)kvalues_iq4nl));
    const __m256i m4 = _mm256_set1_epi8(0x0F);
    const __m256i sh_lo = _mm256_setr_epi32(0, 4, 8, 12, 16, 20, 24, 28);
    const __m256i sh_hi = _mm256_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14);
    __m256 acc[NT];
    for (int t = 0; t < NT; t++) {
        acc[t] = _mm256_setzero_ps();
    }
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockIQ4_XS &B = row[sb];
        float bd = fp16_to_f32_f16c(B.d);
        uint32_t sl;
        memcpy(&sl, B.scales_l, 4);
        __m256i lo = _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32((int)sl), sh_lo),
                                      _mm256_set1_epi32(0x0F));
        __m256i hi = _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32((int)B.scales_h), sh_hi),
                                      _mm256_set1_epi32(0x03));
        __m256i s =
            _mm256_sub_epi32(_mm256_or_si256(lo, _mm256_slli_epi32(hi, 4)), _mm256_set1_epi32(32));
        __m256i s2 = _mm256_or_si256(_mm256_and_si256(s, _mm256_set1_epi32(0xFFFF)),
                                     _mm256_slli_epi32(s, 16));
        __m256i sc[4] = {
            _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(0, 0, 0, 0, 1, 1, 1, 1)),
            _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(2, 2, 2, 2, 3, 3, 3, 3)),
            _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(4, 4, 4, 4, 5, 5, 5, 5)),
            _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(6, 6, 6, 6, 7, 7, 7, 7)),
        };
        __m256i ai[NT];
        for (int t = 0; t < NT; t++) {
            ai[t] = _mm256_setzero_si256();
        }
        for (int p = 0; p < 4; p++) {
            __m256i q = _mm256_loadu_si256((const __m256i *)(B.qs + p * 32));
            __m256i wA = _mm256_shuffle_epi8(lut, _mm256_and_si256(q, m4));
            __m256i wB = _mm256_shuffle_epi8(lut, _mm256_and_si256(_mm256_srli_epi16(q, 4), m4));
            __m256i awA = _mm256_abs_epi8(wA);
            __m256i awB = _mm256_abs_epi8(wB);
            for (int t = 0; t < NT; t++) {
                const int8_t *xq = q8p[t][sb].qs + p * 64;
                __m256i xA = _mm256_loadu_si256((const __m256i *)xq);
                __m256i xB = _mm256_loadu_si256((const __m256i *)(xq + 32));
                __m256i pA =
                    _mm256_madd_epi16(_mm256_maddubs_epi16(awA, _mm256_sign_epi8(xA, wA)), sc[p]);
                __m256i pB =
                    _mm256_madd_epi16(_mm256_maddubs_epi16(awB, _mm256_sign_epi8(xB, wB)), sc[p]);
                ai[t] = _mm256_add_epi32(ai[t], _mm256_add_epi32(pA, pB));
            }
        }
        for (int t = 0; t < NT; t++) {
            acc[t] = _mm256_fmadd_ps(_mm256_set1_ps(bd * q8p[t][sb].d), _mm256_cvtepi32_ps(ai[t]),
                                     acc[t]);
        }
    }
    for (int t = 0; t < NT; t++) {
        out[t] = hsum256_ps(acc[t]);
    }
}

/* Zero-waste multi-token Q4_K dot product (NT = 2, 3, or 4 tokens per weight load). */
template <int NT>
static __forceinline void dot_q4_k_q8k_ntok_avx2(const BlockQ4_K *row,
                                                 const BlockQ8_K *const q8[NT], uint32_t nsb,
                                                 float out[NT])
{
    __m256 acc[NT];
    float smin[NT];
    for (int t = 0; t < NT; t++) {
        acc[t] = _mm256_setzero_ps();
        smin[t] = 0.0f;
    }
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ4_K &B = row[sb];
        float bd = fp16_to_f32_f16c(B.d), bdm = fp16_to_f32_f16c(B.dmin);
        __m256i ai[NT];
        int32_t sm[NT];
        for (int t = 0; t < NT; t++) {
            ai[t] = _mm256_setzero_si256();
            sm[t] = 0;
        }
        const uint8_t *q = B.qs;
        int is = 0;
        for (int pair = 0; pair < 4; pair++) {
            uint8_t sc0, m0, sc1, m1;

            if (is < 4) {
                sc0 = B.scales[is] & 63;
                m0 = B.scales[is + 4] & 63;
                sc1 = B.scales[is + 1] & 63;
                m1 = B.scales[is + 5] & 63;
            } else {
                sc0 = (B.scales[is + 4] & 0xF) | ((B.scales[is - 4] >> 6) << 4);
                m0 = (B.scales[is + 4] >> 4) | ((B.scales[is] >> 6) << 4);
                sc1 = (B.scales[is + 5] & 0xF) | ((B.scales[is - 3] >> 6) << 4);
                m1 = (B.scales[is + 5] >> 4) | ((B.scales[is + 1] >> 6) << 4);
            }

            int p4 = pair * 4;
            __m256i qb = _mm256_loadu_si256((const __m256i *)q);
            __m256i w_lo = _mm256_and_si256(qb, mask0f);
            __m256i w_hi = _mm256_and_si256(_mm256_srli_epi16(qb, 4), mask0f);
            __m256i vsc0 = _mm256_set1_epi16((int16_t)sc0);
            __m256i vsc1 = _mm256_set1_epi16((int16_t)sc1);
            int qoff = pair * 64;
            for (int t = 0; t < NT; t++) {
                const int16_t *bs = q8[t][sb].bsums;
                sm[t] += (int32_t)m0 * ((int32_t)bs[p4] + bs[p4 + 1]) +
                         (int32_t)m1 * ((int32_t)bs[p4 + 2] + bs[p4 + 3]);
                ai[t] = _mm256_add_epi32(
                    ai[t], _mm256_madd_epi16(_mm256_maddubs_epi16(
                                                 w_lo, _mm256_loadu_si256(
                                                           (const __m256i *)(q8[t][sb].qs + qoff))),
                                             vsc0));
                ai[t] = _mm256_add_epi32(
                    ai[t],
                    _mm256_madd_epi16(
                        _mm256_maddubs_epi16(
                            w_hi, _mm256_loadu_si256((const __m256i *)(q8[t][sb].qs + qoff + 32))),
                        vsc1));
            }
            q += 32;
            is += 2;
        }
        for (int t = 0; t < NT; t++) {
            float qd = q8[t][sb].d;
            acc[t] = _mm256_fmadd_ps(_mm256_set1_ps(bd * qd), _mm256_cvtepi32_ps(ai[t]), acc[t]);
            smin[t] += bdm * qd * (float)sm[t];
        }
    }
    for (int t = 0; t < NT; t++) {
        out[t] = hsum256_ps(acc[t]) - smin[t];
    }
}

/* Wide multi-token IQ4_XS dot product (5..16 tokens per weight super-block unpack).
 * Unpacks each weight super-block and its LUT nibbles ONCE, keeping wA/wB/awA/awB/sc live in YMM
 * registers across all nt tokens (eliminates repeated weight loads & dequant for hot experts). */
static void dot_iq4_xs_q8kp_many_avx2(const BlockIQ4_XS *row, const BlockQ8_K *const *q8p,
                                      uint32_t nt, uint32_t nsb, float *out)
{
    const __m256i lut =
        _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)kvalues_iq4nl));
    const __m256i m4 = _mm256_set1_epi8(0x0F);
    const __m256i sh_lo = _mm256_setr_epi32(0, 4, 8, 12, 16, 20, 24, 28);
    const __m256i sh_hi = _mm256_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14);
    alignas(32) __m256 acc[16];
    alignas(32) __m256i ai[16];
    for (uint32_t t = 0; t < nt; t++) {
        acc[t] = _mm256_setzero_ps();
    }
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockIQ4_XS &B = row[sb];
        float bd = fp16_to_f32_f16c(B.d);
        uint32_t sl;
        memcpy(&sl, B.scales_l, 4);
        __m256i lo = _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32((int)sl), sh_lo),
                                      _mm256_set1_epi32(0x0F));
        __m256i hi = _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32((int)B.scales_h), sh_hi),
                                      _mm256_set1_epi32(0x03));
        __m256i s =
            _mm256_sub_epi32(_mm256_or_si256(lo, _mm256_slli_epi32(hi, 4)), _mm256_set1_epi32(32));
        __m256i s2 = _mm256_or_si256(_mm256_and_si256(s, _mm256_set1_epi32(0xFFFF)),
                                     _mm256_slli_epi32(s, 16));
        __m256i sc[4] = {
            _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(0, 0, 0, 0, 1, 1, 1, 1)),
            _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(2, 2, 2, 2, 3, 3, 3, 3)),
            _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(4, 4, 4, 4, 5, 5, 5, 5)),
            _mm256_permutevar8x32_epi32(s2, _mm256_setr_epi32(6, 6, 6, 6, 7, 7, 7, 7)),
        };
        for (int p = 0; p < 4; p++) {
            __m256i q = _mm256_loadu_si256((const __m256i *)(B.qs + p * 32));
            __m256i wA = _mm256_shuffle_epi8(lut, _mm256_and_si256(q, m4));
            __m256i wB = _mm256_shuffle_epi8(lut, _mm256_and_si256(_mm256_srli_epi16(q, 4), m4));
            __m256i awA = _mm256_abs_epi8(wA);
            __m256i awB = _mm256_abs_epi8(wB);
            __m256i scp = sc[p];
            int qoff = p * 64;

            if (p == 0) {
                for (uint32_t t = 0; t < nt; t++) {
                    const int8_t *xq = q8p[t][sb].qs;
                    __m256i xA = _mm256_loadu_si256((const __m256i *)xq);
                    __m256i xB = _mm256_loadu_si256((const __m256i *)(xq + 32));
                    __m256i pA =
                        _mm256_madd_epi16(_mm256_maddubs_epi16(awA, _mm256_sign_epi8(xA, wA)), scp);
                    __m256i pB =
                        _mm256_madd_epi16(_mm256_maddubs_epi16(awB, _mm256_sign_epi8(xB, wB)), scp);
                    ai[t] = _mm256_add_epi32(pA, pB);
                }
            } else if (p < 3) {
                for (uint32_t t = 0; t < nt; t++) {
                    const int8_t *xq = q8p[t][sb].qs + qoff;
                    __m256i xA = _mm256_loadu_si256((const __m256i *)xq);
                    __m256i xB = _mm256_loadu_si256((const __m256i *)(xq + 32));
                    __m256i pA =
                        _mm256_madd_epi16(_mm256_maddubs_epi16(awA, _mm256_sign_epi8(xA, wA)), scp);
                    __m256i pB =
                        _mm256_madd_epi16(_mm256_maddubs_epi16(awB, _mm256_sign_epi8(xB, wB)), scp);
                    ai[t] = _mm256_add_epi32(ai[t], _mm256_add_epi32(pA, pB));
                }
            } else {
                for (uint32_t t = 0; t < nt; t++) {
                    const int8_t *xq = q8p[t][sb].qs + qoff;
                    __m256i xA = _mm256_loadu_si256((const __m256i *)xq);
                    __m256i xB = _mm256_loadu_si256((const __m256i *)(xq + 32));
                    __m256i pA =
                        _mm256_madd_epi16(_mm256_maddubs_epi16(awA, _mm256_sign_epi8(xA, wA)), scp);
                    __m256i pB =
                        _mm256_madd_epi16(_mm256_maddubs_epi16(awB, _mm256_sign_epi8(xB, wB)), scp);
                    __m256i sum = _mm256_add_epi32(ai[t], _mm256_add_epi32(pA, pB));
                    acc[t] = _mm256_fmadd_ps(_mm256_set1_ps(bd * q8p[t][sb].d),
                                             _mm256_cvtepi32_ps(sum), acc[t]);
                }
            }
        }
    }
    for (uint32_t t = 0; t < nt; t++) {
        out[t] = hsum256_ps(acc[t]);
    }
}

/* Wide multi-token Q4_K dot product (5..16 tokens per weight super-block unpack). */
static void dot_q4_k_q8k_many_avx2(const BlockQ4_K *row, const BlockQ8_K *const *q8, uint32_t nt,
                                   uint32_t nsb, float *out)
{
    alignas(32) __m256 acc[16];
    alignas(32) __m256i ai[16];
    float smin[16];
    int32_t sm[16];
    for (uint32_t t = 0; t < nt; t++) {
        acc[t] = _mm256_setzero_ps();
        smin[t] = 0.0f;
    }
    const __m256i mask0f = _mm256_set1_epi8(0x0F);
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockQ4_K &B = row[sb];
        float bd = fp16_to_f32_f16c(B.d), bdm = fp16_to_f32_f16c(B.dmin);
        const uint8_t *q = B.qs;
        int is = 0;
        for (int pair = 0; pair < 4; pair++) {
            uint8_t sc0, m0, sc1, m1;

            if (is < 4) {
                sc0 = B.scales[is] & 63;
                m0 = B.scales[is + 4] & 63;
                sc1 = B.scales[is + 1] & 63;
                m1 = B.scales[is + 5] & 63;
            } else {
                sc0 = (B.scales[is + 4] & 0xF) | ((B.scales[is - 4] >> 6) << 4);
                m0 = (B.scales[is + 4] >> 4) | ((B.scales[is] >> 6) << 4);
                sc1 = (B.scales[is + 5] & 0xF) | ((B.scales[is - 3] >> 6) << 4);
                m1 = (B.scales[is + 5] >> 4) | ((B.scales[is + 1] >> 6) << 4);
            }

            int p4 = pair * 4;
            int qoff = pair * 64;
            __m256i qb = _mm256_loadu_si256((const __m256i *)q);
            __m256i w_lo = _mm256_and_si256(qb, mask0f);
            __m256i w_hi = _mm256_and_si256(_mm256_srli_epi16(qb, 4), mask0f);
            __m256i vsc0 = _mm256_set1_epi16((int16_t)sc0);
            __m256i vsc1 = _mm256_set1_epi16((int16_t)sc1);

            if (pair == 0) {
                for (uint32_t t = 0; t < nt; t++) {
                    const int16_t *bs = q8[t][sb].bsums;
                    sm[t] = (int32_t)m0 * ((int32_t)bs[p4] + bs[p4 + 1]) +
                            (int32_t)m1 * ((int32_t)bs[p4 + 2] + bs[p4 + 3]);
                    __m256i p0 = _mm256_madd_epi16(
                        _mm256_maddubs_epi16(
                            w_lo, _mm256_loadu_si256((const __m256i *)(q8[t][sb].qs + qoff))),
                        vsc0);
                    __m256i p1 = _mm256_madd_epi16(
                        _mm256_maddubs_epi16(
                            w_hi, _mm256_loadu_si256((const __m256i *)(q8[t][sb].qs + qoff + 32))),
                        vsc1);
                    ai[t] = _mm256_add_epi32(p0, p1);
                }
            } else if (pair < 3) {
                for (uint32_t t = 0; t < nt; t++) {
                    const int16_t *bs = q8[t][sb].bsums;
                    sm[t] += (int32_t)m0 * ((int32_t)bs[p4] + bs[p4 + 1]) +
                             (int32_t)m1 * ((int32_t)bs[p4 + 2] + bs[p4 + 3]);
                    __m256i p0 = _mm256_madd_epi16(
                        _mm256_maddubs_epi16(
                            w_lo, _mm256_loadu_si256((const __m256i *)(q8[t][sb].qs + qoff))),
                        vsc0);
                    __m256i p1 = _mm256_madd_epi16(
                        _mm256_maddubs_epi16(
                            w_hi, _mm256_loadu_si256((const __m256i *)(q8[t][sb].qs + qoff + 32))),
                        vsc1);
                    ai[t] = _mm256_add_epi32(ai[t], _mm256_add_epi32(p0, p1));
                }
            } else {
                for (uint32_t t = 0; t < nt; t++) {
                    const int16_t *bs = q8[t][sb].bsums;
                    int32_t sm_tot = sm[t] + (int32_t)m0 * ((int32_t)bs[p4] + bs[p4 + 1]) +
                                     (int32_t)m1 * ((int32_t)bs[p4 + 2] + bs[p4 + 3]);
                    __m256i p0 = _mm256_madd_epi16(
                        _mm256_maddubs_epi16(
                            w_lo, _mm256_loadu_si256((const __m256i *)(q8[t][sb].qs + qoff))),
                        vsc0);
                    __m256i p1 = _mm256_madd_epi16(
                        _mm256_maddubs_epi16(
                            w_hi, _mm256_loadu_si256((const __m256i *)(q8[t][sb].qs + qoff + 32))),
                        vsc1);
                    __m256i sum = _mm256_add_epi32(ai[t], _mm256_add_epi32(p0, p1));
                    float qd = q8[t][sb].d;
                    acc[t] =
                        _mm256_fmadd_ps(_mm256_set1_ps(bd * qd), _mm256_cvtepi32_ps(sum), acc[t]);
                    smin[t] += bdm * qd * (float)sm_tot;
                }
            }

            q += 32;
            is += 2;
        }
    }
    for (uint32_t t = 0; t < nt; t++) {
        out[t] = hsum256_ps(acc[t]) - smin[t];
    }
}

/* Reusable host scratch for run_moe_cpu_batch() to avoid per-layer heap alloc/page-fault churn. */
struct MoeCpuBatchScratch {
    std::vector<uint32_t> counts, offs, cur, b_tok, tok_slot;
    std::vector<float> b_wt, O_all, tls_gu, X_e, G_e, U_e;
    std::vector<BlockQ8_K> q8_in_all, q8p_in_all, tls_q8;
};

/* Expert-grouped batched CPU MoE for B tokens (single worker_pool dispatch, pre-quantized Q8_K
 * activations, L2-hot per-expert gate/up/swiglu/down, descending-ntok dynamic load balancing).
 * Any top_e[i] >= E (e.g. 0xFFFFFFFFu) is skipped, allowing GPU-cached experts to run concurrently.
 */
static void run_moe_cpu_batch(const CpuTensor &gate_exps, const CpuTensor &up_exps,
                              const CpuTensor &down_exps, uint32_t E, const uint32_t *top_e,
                              const float *top_w, uint32_t Kexp, uint32_t Fexp, uint32_t D,
                              const float *X, uint32_t x_stride, float *Y, uint32_t y_stride,
                              uint32_t B, int n_threads, MoeCpuBatchScratch *scratch = nullptr)
{
    if (B == 0u || Kexp == 0u || E == 0u) {
        for (uint32_t t = 0; t < B; t++) {
            memset(Y + (size_t)t * y_stride, 0, (size_t)D * sizeof(float));
        }
        return;
    }

    MoeCpuBatchScratch local_sc;
    MoeCpuBatchScratch &sc = scratch ? *scratch : local_sc;
    sc.counts.assign(E, 0u);
    uint32_t total_assign = B * Kexp;
    uint32_t active_assign = 0u;
    for (uint32_t i = 0; i < total_assign; i++) {
        uint32_t e = top_e[i];
        if (e < E) {
            sc.counts[e]++;
            active_assign++;
        }
    }

    if (active_assign == 0u) {
        for (uint32_t t = 0; t < B; t++) {
            memset(Y + (size_t)t * y_stride, 0, (size_t)D * sizeof(float));
        }
        return;
    }

    sc.offs.assign(E + 1u, 0u);
    struct ActiveExp {
        uint32_t e, o0, ntok;
    };
    std::vector<ActiveExp> active;
    active.reserve(std::min(E, active_assign));
    uint32_t max_ntok = 0u;
    for (uint32_t e = 0; e < E; e++) {
        sc.offs[e + 1u] = sc.offs[e] + sc.counts[e];

        if (sc.counts[e] > 0u) {
            active.push_back({e, sc.offs[e], sc.counts[e]});

            if (sc.counts[e] > max_ntok) {
                max_ntok = sc.counts[e];
            }
        }
    }
    /* Sort heaviest experts first for tight dynamic work-stealing tail balance */
    std::sort(active.begin(), active.end(),
              [](const ActiveExp &a, const ActiveExp &b) { return a.ntok > b.ntok; });

    sc.cur.assign(sc.offs.begin(), sc.offs.begin() + E);

    if (sc.b_tok.size() < active_assign) {
        sc.b_tok.resize(active_assign);
    }

    if (sc.b_wt.size() < active_assign) {
        sc.b_wt.resize(active_assign);
    }

    if (sc.tok_slot.size() < total_assign) {
        sc.tok_slot.resize(total_assign);
    }

    for (uint32_t t = 0; t < B; t++) {
        for (uint32_t k = 0; k < Kexp; k++) {
            uint32_t idx = t * Kexp + k;

            uint32_t e = top_e[idx];
            if (e < E) {
                uint32_t dst = sc.cur[e]++;
                sc.b_tok[dst] = t;
                sc.b_wt[dst] = top_w[idx];
                sc.tok_slot[idx] = dst;
            } else {
                sc.tok_slot[idx] = 0xFFFFFFFFu;
            }
        }
    }

    /* Pre-quantize all B input vectors ONCE (parallelized across worker_pool when B >= 16) */
    uint32_t nsb_in = D / 256u;
    uint32_t nsb_f = Fexp / 256u;
    uint32_t g_qt = gate_exps.type, u_qt = up_exps.type, d_qt = down_exps.type;
    bool use_q8_in =
        ((D % 256u) == 0u) && (nsb_in > 0u) && (nsb_in <= 64u) &&
        (g_qt == GGML_IQ4_XS || g_qt == GGML_Q4_K || g_qt == GGML_Q5_K || g_qt == GGML_Q6_K ||
         u_qt == GGML_IQ4_XS || u_qt == GGML_Q4_K || u_qt == GGML_Q5_K || u_qt == GGML_Q6_K);
    bool use_q8_hb =
        ((Fexp % 256u) == 0u) && (nsb_f > 0u) && (nsb_f <= 64u) &&
        (d_qt == GGML_IQ4_XS || d_qt == GGML_Q4_K || d_qt == GGML_Q5_K || d_qt == GGML_Q6_K);

    bool have_q8p_in = false;

    if (use_q8_in) {
        size_t need_q8 = (size_t)B * nsb_in;
        if (sc.q8_in_all.size() < need_q8) {
            sc.q8_in_all.resize(need_q8);
        }

        bool want_q8p = (g_qt == GGML_IQ4_XS || u_qt == GGML_IQ4_XS);
        if (want_q8p) {
            if (sc.q8p_in_all.size() < need_q8) {
                sc.q8p_in_all.resize(need_q8);
            }

            have_q8p_in = true;
        }

        if (n_threads > 1 && B >= 16u) {
            struct QJob {
                const float *X;
                uint32_t B, x_stride, D, nsb_in;
                BlockQ8_K *q8, *q8p;
            } qj = {X,
                    B,
                    x_stride,
                    D,
                    nsb_in,
                    sc.q8_in_all.data(),
                    want_q8p ? sc.q8p_in_all.data() : nullptr};
            int nt_q = std::min(n_threads, (int)std::max(1u, B / 4u));
            worker_pool().run(
                nt_q,
                [](void *vp, int tid, int n) {
                    auto *j = (const QJob *)vp;
                    uint32_t t0 = (uint32_t)((uint64_t)tid * j->B / n);
                    uint32_t t1 = (uint32_t)((uint64_t)(tid + 1) * j->B / n);
                    for (uint32_t t = t0; t < t1; t++) {
                        quantize_f32_to_q8_k(j->X + (size_t)t * j->x_stride,
                                             j->q8 + (size_t)t * j->nsb_in, j->D);
                    }

                    if (j->q8p && t1 > t0) {
                        q8k_to_iq4_pair_order(j->q8 + (size_t)t0 * j->nsb_in,
                                              j->q8p + (size_t)t0 * j->nsb_in,
                                              (t1 - t0) * j->nsb_in);
                    }
                },
                &qj);
        } else {
            for (uint32_t t = 0; t < B; t++) {
                quantize_f32_to_q8_k(X + (size_t)t * x_stride,
                                     sc.q8_in_all.data() + (size_t)t * nsb_in, D);
            }

            if (want_q8p) {
                q8k_to_iq4_pair_order(sc.q8_in_all.data(), sc.q8p_in_all.data(), B * nsb_in);
            }
        }
    }

    size_t g_row_b = CpuTensor::bytes_for(g_qt, D);
    size_t u_row_b = CpuTensor::bytes_for(u_qt, D);
    size_t d_row_b = CpuTensor::bytes_for(d_qt, Fexp);
    size_t g_exp_b = g_row_b * Fexp;
    size_t u_exp_b = u_row_b * Fexp;
    size_t d_exp_b = d_row_b * D;

    /* Per-assignment output buffer (reused across layers, lock-free parallel write across experts)
     */
    size_t need_o = (size_t)active_assign * D;
    if (sc.O_all.size() < need_o) {
        sc.O_all.resize(need_o);
    }

    int nt = std::min(std::max(1, n_threads), (int)active.size());

    /* When only a few experts are active (e.g. small B or skewed routing), parallelize rows per
     * expert */
    if (active.size() < (size_t)std::max(1, n_threads) * 2u) {
        if (sc.X_e.size() < (size_t)max_ntok * D) {
            sc.X_e.resize((size_t)max_ntok * D);
        }

        if (sc.G_e.size() < (size_t)max_ntok * Fexp) {
            sc.G_e.resize((size_t)max_ntok * Fexp);
        }

        if (sc.U_e.size() < (size_t)max_ntok * Fexp) {
            sc.U_e.resize((size_t)max_ntok * Fexp);
        }

        for (const auto &ae : active) {
            for (uint32_t i = 0; i < ae.ntok; i++) {
                memcpy(sc.X_e.data() + (size_t)i * D, X + (size_t)sc.b_tok[ae.o0 + i] * x_stride,
                       (size_t)D * sizeof(float));
            }
            cpu_gemm_any(gate_exps, (size_t)ae.e * g_exp_b, Fexp, D, sc.X_e.data(), D,
                         sc.G_e.data(), Fexp, ae.ntok, n_threads);
            cpu_gemm_any(up_exps, (size_t)ae.e * u_exp_b, Fexp, D, sc.X_e.data(), D, sc.U_e.data(),
                         Fexp, ae.ntok, n_threads);
            swiglu_inplace_avx2(sc.G_e.data(), sc.U_e.data(), ae.ntok * Fexp);
            cpu_gemm_any(down_exps, (size_t)ae.e * d_exp_b, D, Fexp, sc.G_e.data(), Fexp,
                         sc.O_all.data() + (size_t)ae.o0 * D, D, ae.ntok, n_threads);
        }
    } else {
        /* Per-thread reusable scratch buffers (keeps G_e, U_e, q8_hb hot in L1/L2 cache!) */
        size_t need_gu = (size_t)nt * 2u * max_ntok * Fexp;
        size_t need_tq = (size_t)nt * (use_q8_hb ? (size_t)max_ntok * nsb_f * 2u : 1u);

        if (sc.tls_gu.size() < need_gu) {
            sc.tls_gu.resize(need_gu);
        }

        if (sc.tls_q8.size() < need_tq) {
            sc.tls_q8.resize(need_tq);
        }

        struct BatchJob {
            const uint8_t *g_base, *u_base, *d_base;
            uint32_t g_qt, u_qt, d_qt, Fexp, D, nsb_in, nsb_f, x_stride, max_ntok;
            size_t g_row_b, u_row_b, d_row_b, g_exp_b, u_exp_b, d_exp_b;
            const ActiveExp *active;
            uint32_t n_active;
            const uint32_t *b_tok;
            const float *X;
            const BlockQ8_K *q8_in, *q8p_in;
            bool use_q8_hb;
            float *tls_gu;
            BlockQ8_K *tls_q8;
            float *O_all;
            alignas(64) std::atomic<uint32_t> next_ae;
        } bj = {gate_exps.data.data(),
                up_exps.data.data(),
                down_exps.data.data(),
                g_qt,
                u_qt,
                d_qt,
                Fexp,
                D,
                nsb_in,
                nsb_f,
                x_stride,
                max_ntok,
                g_row_b,
                u_row_b,
                d_row_b,
                g_exp_b,
                u_exp_b,
                d_exp_b,
                active.data(),
                (uint32_t)active.size(),
                sc.b_tok.data(),
                X,
                use_q8_in ? sc.q8_in_all.data() : nullptr,
                have_q8p_in ? sc.q8p_in_all.data() : nullptr,
                use_q8_hb,
                sc.tls_gu.data(),
                sc.tls_q8.data(),
                sc.O_all.data(),
                {0u}};

        worker_pool().run(
            nt,
            [](void *vp, int tid, int) {
                auto *j = (BatchJob *)vp;
                float *G_e = j->tls_gu + (size_t)tid * 2u * j->max_ntok * j->Fexp;
                float *U_e = G_e + (size_t)j->max_ntok * j->Fexp;
                BlockQ8_K *q8_hb = j->use_q8_hb
                                       ? (j->tls_q8 + (size_t)tid * 2u * j->max_ntok * j->nsb_f)
                                       : nullptr;
                BlockQ8_K *q8p_hb =
                    j->use_q8_hb ? (q8_hb + (size_t)j->max_ntok * j->nsb_f) : nullptr;
                const uint32_t Fexp = j->Fexp, D = j->D, nsb_in = j->nsb_in, nsb_f = j->nsb_f;
                const uint32_t g_qt = j->g_qt, u_qt = j->u_qt, d_qt = j->d_qt;

                auto dot1_q = [](const uint8_t *rp, uint32_t qt, const BlockQ8_K *q8,
                                 const BlockQ8_K *q8p, const float *xf, uint32_t K,
                                 uint32_t nsb) -> float {
                    if (q8 && qt == GGML_IQ4_XS) {
                        if (q8p) {
                            const BlockIQ4_XS *r1[1] = {(const BlockIQ4_XS *)rp};
                            float v;
                            dot_iq4_xs_q8kp_avx2<1>(r1, q8p, nsb, 0, &v);
                            return v;
                        }

                        return dot_iq4_xs_q8k_avx2((const BlockIQ4_XS *)rp, q8, nsb);
                    }

                    if (q8 && qt == GGML_Q4_K) {
                        return dot_q4_k_q8k_avx2((const BlockQ4_K *)rp, q8, nsb);
                    }

                    if (q8 && qt == GGML_Q5_K) {
                        return dot_q5_k_q8k_avx2((const BlockQ5_K *)rp, q8, nsb);
                    }

                    if (q8 && qt == GGML_Q6_K) {
                        return dot_q6_k_q8k_avx2((const BlockQ6_K *)rp, q8, nsb);
                    }

                    return dot_row_any_avx2(rp, qt, xf, K);
                };

                auto dotn_q = [](const uint8_t *rp, uint32_t qt, uint32_t rem,
                                 const BlockQ8_K *const q8[4], const BlockQ8_K *const q8p[4],
                                 const float *const xf[4], uint32_t K, uint32_t nsb, float o[4]) {
                    if (q8p[0] && qt == GGML_IQ4_XS) {
                        if (rem == 2u) {
                            dot_iq4_xs_q8kp_ntok_avx2<2>((const BlockIQ4_XS *)rp, q8p, nsb, o);
                        } else if (rem == 3u) {
                            dot_iq4_xs_q8kp_ntok_avx2<3>((const BlockIQ4_XS *)rp, q8p, nsb, o);
                        } else {
                            dot_iq4_xs_q8kp_ntok_avx2<4>((const BlockIQ4_XS *)rp, q8p, nsb, o);
                        }

                        return;
                    }

                    if (q8[0] && qt == GGML_Q4_K) {
                        if (rem == 2u) {
                            dot_q4_k_q8k_ntok_avx2<2>((const BlockQ4_K *)rp, q8, nsb, o);
                        } else if (rem == 3u) {
                            dot_q4_k_q8k_ntok_avx2<3>((const BlockQ4_K *)rp, q8, nsb, o);
                        } else {
                            dot_q4_k_q8k_ntok_avx2<4>((const BlockQ4_K *)rp, q8, nsb, o);
                        }

                        return;
                    }

                    if (q8[0] && qt == GGML_IQ4_XS) {
                        dot_iq4_xs_q8k_1row_4tok_avx2((const BlockIQ4_XS *)rp, q8[0], q8[1], q8[2],
                                                      q8[3], nsb, o);
                    } else if (q8[0] && qt == GGML_Q5_K) {
                        dot_q5_k_q8k_1row_4tok_avx2((const BlockQ5_K *)rp, q8[0], q8[1], q8[2],
                                                    q8[3], nsb, o);
                    } else if (q8[0] && qt == GGML_Q6_K) {
                        dot_q6_k_q8k_1row_4tok_avx2((const BlockQ6_K *)rp, q8[0], q8[1], q8[2],
                                                    q8[3], nsb, o);
                    } else {
                        dot_row_4tok_any_avx2(rp, qt, xf[0], xf[1], xf[2], xf[3], K, o);
                    }
                };

                for (;;) {
                    uint32_t ai = j->next_ae.fetch_add(1u, std::memory_order_relaxed);
                    if (ai >= j->n_active) {
                        break;
                    }

                    const ActiveExp ae = j->active[ai];
                    const uint32_t ntok = ae.ntok;
                    const uint32_t *toks = j->b_tok + ae.o0;
                    const uint8_t *gb = j->g_base + (size_t)ae.e * j->g_exp_b;
                    const uint8_t *ub = j->u_base + (size_t)ae.e * j->u_exp_b;
                    const uint8_t *db = j->d_base + (size_t)ae.e * j->d_exp_b;
                    float *O_e = j->O_all + (size_t)ae.o0 * D;

                    /* 1. Gate & Up -> G_e[ntok, Fexp], U_e[ntok, Fexp] */
                    if (ntok == 1u) {
                        uint32_t t0 = toks[0];
                        const float *x0 = j->X + (size_t)t0 * j->x_stride;
                        const BlockQ8_K *q0 = j->q8_in ? (j->q8_in + (size_t)t0 * nsb_in) : nullptr;
                        const BlockQ8_K *qp0 =
                            j->q8p_in ? (j->q8p_in + (size_t)t0 * nsb_in) : nullptr;
                        uint32_t m = 0u;

                        if (g_qt == u_qt && g_qt == GGML_IQ4_XS && qp0) {
                            for (; m + 1u < Fexp; m += 2u) {
                                const uint8_t *gr = gb + (size_t)m * j->g_row_b;
                                const uint8_t *ur = ub + (size_t)m * j->u_row_b;
                                const BlockIQ4_XS *rows[4] = {
                                    (const BlockIQ4_XS *)gr, (const BlockIQ4_XS *)ur,
                                    (const BlockIQ4_XS *)(gr + j->g_row_b),
                                    (const BlockIQ4_XS *)(ur + j->u_row_b)};
                                float o[4];
                                dot_iq4_xs_q8kp_avx2<4>(rows, qp0, nsb_in,
                                                        (ptrdiff_t)(2u * j->g_row_b), o);
                                G_e[m] = o[0];
                                U_e[m] = o[1];
                                G_e[m + 1u] = o[2];
                                U_e[m + 1u] = o[3];
                            }
                        }

                        for (; m < Fexp; m++) {
                            G_e[m] =
                                dot1_q(gb + (size_t)m * j->g_row_b, g_qt, q0, qp0, x0, D, nsb_in);
                            U_e[m] =
                                dot1_q(ub + (size_t)m * j->u_row_b, u_qt, q0, qp0, x0, D, nsb_in);
                        }
                    } else if (ntok >= 5u &&
                               ((g_qt == GGML_IQ4_XS && j->q8p_in) ||
                                (g_qt == GGML_Q4_K && j->q8_in)) &&
                               ((u_qt == GGML_IQ4_XS && j->q8p_in) ||
                                (u_qt == GGML_Q4_K && j->q8_in))) {
                        /* Wide 5..16-token chunks: unpack each weight row super-block ONCE per 16
                         * tokens */
                        for (uint32_t m = 0u; m < Fexp; m++) {
                            const uint8_t *gr = gb + (size_t)m * j->g_row_b;
                            const uint8_t *ur = ub + (size_t)m * j->u_row_b;

                            if (m + 2u < Fexp) {
                                _mm_prefetch((const char *)(gr + 2u * j->g_row_b), _MM_HINT_T0);
                                _mm_prefetch((const char *)(ur + 2u * j->u_row_b), _MM_HINT_T0);
                            }

                            for (uint32_t ti = 0u; ti < ntok; ti += 16u) {
                                uint32_t chunk = std::min(16u, ntok - ti);
                                if (chunk >= 5u) {
                                    const BlockQ8_K *qarr[16], *qparr[16];
                                    for (uint32_t k = 0; k < chunk; k++) {
                                        uint32_t tk = toks[ti + k];
                                        qarr[k] = j->q8_in + (size_t)tk * nsb_in;
                                        qparr[k] =
                                            j->q8p_in ? (j->q8p_in + (size_t)tk * nsb_in) : nullptr;
                                    }
                                    float og[16], ou[16];

                                    if (g_qt == GGML_IQ4_XS) {
                                        dot_iq4_xs_q8kp_many_avx2((const BlockIQ4_XS *)gr, qparr,
                                                                  chunk, nsb_in, og);
                                    } else {
                                        dot_q4_k_q8k_many_avx2((const BlockQ4_K *)gr, qarr, chunk,
                                                               nsb_in, og);
                                    }

                                    if (u_qt == GGML_IQ4_XS) {
                                        dot_iq4_xs_q8kp_many_avx2((const BlockIQ4_XS *)ur, qparr,
                                                                  chunk, nsb_in, ou);
                                    } else {
                                        dot_q4_k_q8k_many_avx2((const BlockQ4_K *)ur, qarr, chunk,
                                                               nsb_in, ou);
                                    }

                                    for (uint32_t k = 0; k < chunk; k++) {
                                        G_e[(size_t)(ti + k) * Fexp + m] = og[k];
                                        U_e[(size_t)(ti + k) * Fexp + m] = ou[k];
                                    }
                                } else if (chunk == 1u) {
                                    uint32_t t0 = toks[ti];
                                    const float *x0 = j->X + (size_t)t0 * j->x_stride;
                                    const BlockQ8_K *q0 = j->q8_in + (size_t)t0 * nsb_in;
                                    const BlockQ8_K *qp0 =
                                        j->q8p_in ? (j->q8p_in + (size_t)t0 * nsb_in) : nullptr;
                                    G_e[(size_t)ti * Fexp + m] =
                                        dot1_q(gr, g_qt, q0, qp0, x0, D, nsb_in);
                                    U_e[(size_t)ti * Fexp + m] =
                                        dot1_q(ur, u_qt, q0, qp0, x0, D, nsb_in);
                                } else {
                                    uint32_t t0 = toks[ti];
                                    uint32_t t1 = toks[(ti + 1u < ntok) ? (ti + 1u) : (ntok - 1u)];
                                    uint32_t t2 = toks[(ti + 2u < ntok) ? (ti + 2u) : (ntok - 1u)];
                                    uint32_t t3 = toks[(ti + 3u < ntok) ? (ti + 3u) : (ntok - 1u)];
                                    const BlockQ8_K *qarr[4] = {j->q8_in + (size_t)t0 * nsb_in,
                                                                j->q8_in + (size_t)t1 * nsb_in,
                                                                j->q8_in + (size_t)t2 * nsb_in,
                                                                j->q8_in + (size_t)t3 * nsb_in};
                                    const BlockQ8_K *qparr[4] = {
                                        j->q8p_in ? (j->q8p_in + (size_t)t0 * nsb_in) : nullptr,
                                        j->q8p_in ? (j->q8p_in + (size_t)t1 * nsb_in) : nullptr,
                                        j->q8p_in ? (j->q8p_in + (size_t)t2 * nsb_in) : nullptr,
                                        j->q8p_in ? (j->q8p_in + (size_t)t3 * nsb_in) : nullptr};
                                    const float *xarr[4] = {j->X + (size_t)t0 * j->x_stride,
                                                            j->X + (size_t)t1 * j->x_stride,
                                                            j->X + (size_t)t2 * j->x_stride,
                                                            j->X + (size_t)t3 * j->x_stride};
                                    float og[4], ou[4];
                                    dotn_q(gr, g_qt, chunk, qarr, qparr, xarr, D, nsb_in, og);
                                    dotn_q(ur, u_qt, chunk, qarr, qparr, xarr, D, nsb_in, ou);
                                    for (uint32_t k = 0; k < chunk; k++) {
                                        G_e[(size_t)(ti + k) * Fexp + m] = og[k];
                                        U_e[(size_t)(ti + k) * Fexp + m] = ou[k];
                                    }
                                }
                            }
                        }
                    } else {
                        for (uint32_t m = 0u; m < Fexp; m++) {
                            const uint8_t *gr = gb + (size_t)m * j->g_row_b;
                            const uint8_t *ur = ub + (size_t)m * j->u_row_b;

                            if (m + 2u < Fexp) {
                                _mm_prefetch((const char *)(gr + 2u * j->g_row_b), _MM_HINT_T0);
                                _mm_prefetch((const char *)(ur + 2u * j->u_row_b), _MM_HINT_T0);
                            }

                            for (uint32_t ti = 0u; ti < ntok; ti += 4u) {
                                uint32_t rem = std::min(4u, ntok - ti);
                                if (rem == 1u) {
                                    uint32_t t0 = toks[ti];
                                    const float *x0 = j->X + (size_t)t0 * j->x_stride;
                                    const BlockQ8_K *q0 =
                                        j->q8_in ? (j->q8_in + (size_t)t0 * nsb_in) : nullptr;
                                    const BlockQ8_K *qp0 =
                                        j->q8p_in ? (j->q8p_in + (size_t)t0 * nsb_in) : nullptr;
                                    G_e[(size_t)ti * Fexp + m] =
                                        dot1_q(gr, g_qt, q0, qp0, x0, D, nsb_in);
                                    U_e[(size_t)ti * Fexp + m] =
                                        dot1_q(ur, u_qt, q0, qp0, x0, D, nsb_in);
                                } else {
                                    uint32_t t0 = toks[ti];
                                    uint32_t t1 = toks[(ti + 1u < ntok) ? (ti + 1u) : (ntok - 1u)];
                                    uint32_t t2 = toks[(ti + 2u < ntok) ? (ti + 2u) : (ntok - 1u)];
                                    uint32_t t3 = toks[(ti + 3u < ntok) ? (ti + 3u) : (ntok - 1u)];
                                    const BlockQ8_K *qarr[4] = {
                                        j->q8_in ? (j->q8_in + (size_t)t0 * nsb_in) : nullptr,
                                        j->q8_in ? (j->q8_in + (size_t)t1 * nsb_in) : nullptr,
                                        j->q8_in ? (j->q8_in + (size_t)t2 * nsb_in) : nullptr,
                                        j->q8_in ? (j->q8_in + (size_t)t3 * nsb_in) : nullptr};
                                    const BlockQ8_K *qparr[4] = {
                                        j->q8p_in ? (j->q8p_in + (size_t)t0 * nsb_in) : nullptr,
                                        j->q8p_in ? (j->q8p_in + (size_t)t1 * nsb_in) : nullptr,
                                        j->q8p_in ? (j->q8p_in + (size_t)t2 * nsb_in) : nullptr,
                                        j->q8p_in ? (j->q8p_in + (size_t)t3 * nsb_in) : nullptr};
                                    const float *xarr[4] = {j->X + (size_t)t0 * j->x_stride,
                                                            j->X + (size_t)t1 * j->x_stride,
                                                            j->X + (size_t)t2 * j->x_stride,
                                                            j->X + (size_t)t3 * j->x_stride};
                                    float og[4], ou[4];
                                    dotn_q(gr, g_qt, rem, qarr, qparr, xarr, D, nsb_in, og);
                                    dotn_q(ur, u_qt, rem, qarr, qparr, xarr, D, nsb_in, ou);
                                    for (uint32_t k = 0; k < rem; k++) {
                                        G_e[(size_t)(ti + k) * Fexp + m] = og[k];
                                        U_e[(size_t)(ti + k) * Fexp + m] = ou[k];
                                    }
                                }
                            }
                        }
                    }

                    /* 2. SwiGLU in-place (L1/L2 hot) */
                    swiglu_inplace_avx2(G_e, U_e, ntok * Fexp);

                    /* 3. Quantize intermediate G_e -> q8_hb (L1/L2 hot) */
                    if (q8_hb) {
                        for (uint32_t ti = 0u; ti < ntok; ti++) {
                            quantize_f32_to_q8_k(G_e + (size_t)ti * Fexp,
                                                 q8_hb + (size_t)ti * nsb_f, Fexp);
                        }

                        if (d_qt == GGML_IQ4_XS) {
                            q8k_to_iq4_pair_order(q8_hb, q8p_hb, ntok * nsb_f);
                        }
                    }

                    /* 4. Down projection -> O_e[ntok, D] */
                    if (ntok == 1u) {
                        uint32_t m = 0u;

                        if (q8_hb && d_qt == GGML_Q4_K) {
                            for (; m + 1u < D; m += 2u) {
                                const uint8_t *r0 = db + (size_t)m * j->d_row_b;

                                if (m + 3u < D) {
                                    _mm_prefetch((const char *)(r0 + 2u * j->d_row_b), _MM_HINT_T0);
                                }

                                dot_q4_k_q8k_2rows_avx2((const BlockQ4_K *)r0,
                                                        (const BlockQ4_K *)(r0 + j->d_row_b), q8_hb,
                                                        nsb_f, O_e[m], O_e[m + 1u]);
                            }
                        } else if (q8_hb && d_qt == GGML_IQ4_XS) {
                            for (; m + 3u < D; m += 4u) {
                                const uint8_t *r0 = db + (size_t)m * j->d_row_b;
                                const BlockIQ4_XS *rows[4] = {
                                    (const BlockIQ4_XS *)r0, (const BlockIQ4_XS *)(r0 + j->d_row_b),
                                    (const BlockIQ4_XS *)(r0 + 2u * j->d_row_b),
                                    (const BlockIQ4_XS *)(r0 + 3u * j->d_row_b)};
                                dot_iq4_xs_q8kp_avx2<4>(rows, q8p_hb, nsb_f,
                                                        (ptrdiff_t)(4u * j->d_row_b), O_e + m);
                            }
                        }

                        for (; m < D; m++) {
                            O_e[m] =
                                dot1_q(db + (size_t)m * j->d_row_b, d_qt, q8_hb,
                                       d_qt == GGML_IQ4_XS ? q8p_hb : nullptr, G_e, Fexp, nsb_f);
                        }
                    } else if (ntok >= 5u && q8_hb && (d_qt == GGML_IQ4_XS || d_qt == GGML_Q4_K)) {
                        for (uint32_t m = 0u; m < D; m++) {
                            const uint8_t *dr = db + (size_t)m * j->d_row_b;

                            if (m + 2u < D) {
                                _mm_prefetch((const char *)(dr + 2u * j->d_row_b), _MM_HINT_T0);
                            }

                            for (uint32_t ti = 0u; ti < ntok; ti += 16u) {
                                uint32_t chunk = std::min(16u, ntok - ti);
                                if (chunk >= 5u) {
                                    const BlockQ8_K *qarr[16];
                                    const BlockQ8_K *src = (d_qt == GGML_IQ4_XS) ? q8p_hb : q8_hb;
                                    for (uint32_t k = 0; k < chunk; k++) {
                                        qarr[k] = src + (size_t)(ti + k) * nsb_f;
                                    }
                                    float od[16];

                                    if (d_qt == GGML_IQ4_XS) {
                                        dot_iq4_xs_q8kp_many_avx2((const BlockIQ4_XS *)dr, qarr,
                                                                  chunk, nsb_f, od);
                                    } else {
                                        dot_q4_k_q8k_many_avx2((const BlockQ4_K *)dr, qarr, chunk,
                                                               nsb_f, od);
                                    }

                                    for (uint32_t k = 0; k < chunk; k++) {
                                        O_e[(size_t)(ti + k) * D + m] = od[k];
                                    }
                                } else if (chunk == 1u) {
                                    O_e[(size_t)ti * D + m] =
                                        dot1_q(dr, d_qt, q8_hb + (size_t)ti * nsb_f,
                                               (d_qt == GGML_IQ4_XS) ? (q8p_hb + (size_t)ti * nsb_f)
                                                                     : nullptr,
                                               G_e + (size_t)ti * Fexp, Fexp, nsb_f);
                                } else {
                                    uint32_t i0 = ti;
                                    uint32_t i1 = (ti + 1u < ntok) ? (ti + 1u) : (ntok - 1u);
                                    uint32_t i2 = (ti + 2u < ntok) ? (ti + 2u) : (ntok - 1u);
                                    uint32_t i3 = (ti + 3u < ntok) ? (ti + 3u) : (ntok - 1u);
                                    const BlockQ8_K *qarr[4] = {
                                        q8_hb + (size_t)i0 * nsb_f, q8_hb + (size_t)i1 * nsb_f,
                                        q8_hb + (size_t)i2 * nsb_f, q8_hb + (size_t)i3 * nsb_f};
                                    const BlockQ8_K *qparr[4] = {
                                        (d_qt == GGML_IQ4_XS) ? (q8p_hb + (size_t)i0 * nsb_f)
                                                              : nullptr,
                                        (d_qt == GGML_IQ4_XS) ? (q8p_hb + (size_t)i1 * nsb_f)
                                                              : nullptr,
                                        (d_qt == GGML_IQ4_XS) ? (q8p_hb + (size_t)i2 * nsb_f)
                                                              : nullptr,
                                        (d_qt == GGML_IQ4_XS) ? (q8p_hb + (size_t)i3 * nsb_f)
                                                              : nullptr};
                                    const float *xarr[4] = {
                                        G_e + (size_t)i0 * Fexp, G_e + (size_t)i1 * Fexp,
                                        G_e + (size_t)i2 * Fexp, G_e + (size_t)i3 * Fexp};
                                    float od[4];
                                    dotn_q(dr, d_qt, chunk, qarr, qparr, xarr, Fexp, nsb_f, od);
                                    for (uint32_t k = 0; k < chunk; k++) {
                                        O_e[(size_t)(ti + k) * D + m] = od[k];
                                    }
                                }
                            }
                        }
                    } else {
                        for (uint32_t m = 0u; m < D; m++) {
                            const uint8_t *dr = db + (size_t)m * j->d_row_b;

                            if (m + 2u < D) {
                                _mm_prefetch((const char *)(dr + 2u * j->d_row_b), _MM_HINT_T0);
                            }

                            for (uint32_t ti = 0u; ti < ntok; ti += 4u) {
                                uint32_t rem = std::min(4u, ntok - ti);
                                if (rem == 1u) {
                                    O_e[(size_t)ti * D + m] = dot1_q(
                                        dr, d_qt, q8_hb ? (q8_hb + (size_t)ti * nsb_f) : nullptr,
                                        (q8_hb && d_qt == GGML_IQ4_XS)
                                            ? (q8p_hb + (size_t)ti * nsb_f)
                                            : nullptr,
                                        G_e + (size_t)ti * Fexp, Fexp, nsb_f);
                                } else {
                                    uint32_t i0 = ti;
                                    uint32_t i1 = (ti + 1u < ntok) ? (ti + 1u) : (ntok - 1u);
                                    uint32_t i2 = (ti + 2u < ntok) ? (ti + 2u) : (ntok - 1u);
                                    uint32_t i3 = (ti + 3u < ntok) ? (ti + 3u) : (ntok - 1u);
                                    const BlockQ8_K *qarr[4] = {
                                        q8_hb ? (q8_hb + (size_t)i0 * nsb_f) : nullptr,
                                        q8_hb ? (q8_hb + (size_t)i1 * nsb_f) : nullptr,
                                        q8_hb ? (q8_hb + (size_t)i2 * nsb_f) : nullptr,
                                        q8_hb ? (q8_hb + (size_t)i3 * nsb_f) : nullptr};
                                    const BlockQ8_K *qparr[4] = {(q8_hb && d_qt == GGML_IQ4_XS)
                                                                     ? (q8p_hb + (size_t)i0 * nsb_f)
                                                                     : nullptr,
                                                                 (q8_hb && d_qt == GGML_IQ4_XS)
                                                                     ? (q8p_hb + (size_t)i1 * nsb_f)
                                                                     : nullptr,
                                                                 (q8_hb && d_qt == GGML_IQ4_XS)
                                                                     ? (q8p_hb + (size_t)i2 * nsb_f)
                                                                     : nullptr,
                                                                 (q8_hb && d_qt == GGML_IQ4_XS)
                                                                     ? (q8p_hb + (size_t)i3 * nsb_f)
                                                                     : nullptr};
                                    const float *xarr[4] = {
                                        G_e + (size_t)i0 * Fexp, G_e + (size_t)i1 * Fexp,
                                        G_e + (size_t)i2 * Fexp, G_e + (size_t)i3 * Fexp};
                                    float od[4];
                                    dotn_q(dr, d_qt, rem, qarr, qparr, xarr, Fexp, nsb_f, od);
                                    for (uint32_t k = 0; k < rem; k++) {
                                        O_e[(size_t)(ti + k) * D + m] = od[k];
                                    }
                                }
                            }
                        }
                    }
                }
            },
            &bj);
    }

    /* Zero Y and weighted-gather O_all into Y[t, 0..D-1] (parallelized by token when B >= 16) */
    if (n_threads > 1 && B >= 16u) {
        struct SJob {
            float *Y;
            const float *O_all, *top_w;
            const uint32_t *tok_slot;
            uint32_t B, Kexp, D, y_stride;
        } sj = {Y, sc.O_all.data(), top_w, sc.tok_slot.data(), B, Kexp, D, y_stride};
        int nt_s = std::min(n_threads, (int)std::max(1u, B / 4u));
        worker_pool().run(
            nt_s,
            [](void *vp, int tid, int n) {
                auto *j = (const SJob *)vp;
                uint32_t t0 = (uint32_t)((uint64_t)tid * j->B / n);
                uint32_t t1 = (uint32_t)((uint64_t)(tid + 1) * j->B / n);
                for (uint32_t t = t0; t < t1; t++) {
                    float *yt = j->Y + (size_t)t * j->y_stride;
                    memset(yt, 0, (size_t)j->D * sizeof(float));
                    for (uint32_t k = 0; k < j->Kexp; k++) {
                        uint32_t idx = t * j->Kexp + k;

                        uint32_t slot = j->tok_slot[idx];
                        if (slot != 0xFFFFFFFFu) {
                            fmadd_f32_avx2(yt, j->O_all + (size_t)slot * j->D, j->top_w[idx], j->D);
                        }
                    }
                }
            },
            &sj);
    } else {
        for (uint32_t t = 0; t < B; t++) {
            float *yt = Y + (size_t)t * y_stride;
            memset(yt, 0, (size_t)D * sizeof(float));
            for (uint32_t k = 0; k < Kexp; k++) {
                uint32_t idx = t * Kexp + k;

                uint32_t slot = sc.tok_slot[idx];
                if (slot != 0xFFFFFFFFu) {
                    fmadd_f32_avx2(yt, sc.O_all.data() + (size_t)slot * D, top_w[idx], D);
                }
            }
        }
    }
}
