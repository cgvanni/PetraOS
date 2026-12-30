/* infertest.cpp - inference-shaped C++ workload (cl /MT /EHsc):
   Creates a binary model weights file on disk, memory-maps it read-only
   (CreateFileMapping + MapViewOfFile), and runs a multi-layer transformer
   MLP forward pass (RMSNorm + SwiGLU FFN + residual + output projection +
   softmax) comparing single-threaded scalar vs multi-threaded AVX2+FMA.
   Works identically on Windows and PetraOS.

       infertest [weights_path] [threads]    default: infer_weights.bin, hw_threads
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
#include <mutex>
#include <condition_variable>
#include <chrono>

static void die(const char *msg)
{
    printf("infertest: FAIL %s (err %lu)\n", msg, GetLastError());
    fflush(stdout);
    exit(1);
}

/* Model shape: ~6.1 MB FP32 weights (fits comfortably on RAM/disk, fast in QEMU TCG) */
static constexpr int N_LAYERS = 4;
static constexpr int DIM = 256;
static constexpr int HIDDEN = 512;
static constexpr int VOCAB = 256;
static constexpr int SEQ_LEN = 8;

struct LayerWeights {
    float norm[DIM];
    float w_gate[HIDDEN * DIM];
    float w_up[HIDDEN * DIM];
    float w_down[DIM * HIDDEN];
};

struct ModelWeights {
    uint32_t magic;
    uint32_t version;
    LayerWeights layers[N_LAYERS];
    float final_norm[DIM];
    float lm_head[VOCAB * DIM];
};

static bool detect_avx2_fma()
{
    int r[4];
    __cpuid(r, 0);

    if (r[0] < 7) {
        return false;
    }

    __cpuid(r, 1);
    bool fma = (r[2] >> 12) & 1;
    bool osxsave = (r[2] >> 27) & 1;

    bool avx = (r[2] >> 28) & 1;
    if (!fma || !osxsave || !avx) {
        return false;
    }

    if ((_xgetbv(0) & 6) != 6) {
        return false;
    }

    __cpuidex(r, 7, 0);
    return ((r[1] >> 5) & 1) != 0;
}

static float deterministic_val(uint64_t idx, float scale)
{
    uint64_t x = idx * 6364136223846793005ULL + 1442695040888963407ULL;
    x ^= x >> 33;
    int32_t s = (int32_t)(x >> 32);
    return ((float)s / 2147483648.0f) * scale;
}

static void write_weights_file(const char *path)
{
    std::vector<uint8_t> buf(sizeof(ModelWeights));
    auto *w = reinterpret_cast<ModelWeights *>(buf.data());
    w->magic = 0x46554747u; /* "GGUF"-ish marker */
    w->version = 1;

    uint64_t k = 1;
    const float sc = 1.0f / std::sqrt((float)DIM);
    const float sc_h = 1.0f / std::sqrt((float)HIDDEN);
    for (int l = 0; l < N_LAYERS; l++) {
        for (int i = 0; i < DIM; i++) {
            w->layers[l].norm[i] = 0.9f + 0.2f * deterministic_val(k++, 1.0f);
        }
        for (int i = 0; i < HIDDEN * DIM; i++) {
            w->layers[l].w_gate[i] = deterministic_val(k++, sc);
        }
        for (int i = 0; i < HIDDEN * DIM; i++) {
            w->layers[l].w_up[i] = deterministic_val(k++, sc);
        }
        for (int i = 0; i < DIM * HIDDEN; i++) {
            w->layers[l].w_down[i] = deterministic_val(k++, sc_h);
        }
    }
    for (int i = 0; i < DIM; i++) {
        w->final_norm[i] = 1.0f + 0.1f * deterministic_val(k++, 1.0f);
    }
    for (int i = 0; i < VOCAB * DIM; i++) {
        w->lm_head[i] = deterministic_val(k++, sc);
    }

    FILE *f = fopen(path, "wb");
    if (!f) {
        die("fopen weights wb");
    }

    if (fwrite(buf.data(), 1, buf.size(), f) != buf.size()) {
        die("fwrite weights");
    }

    if (fclose(f) != 0) {
        die("fclose weights");
    }
}

static float dot_scalar(const float *a, const float *b, int n)
{
    float s = 0.0f;
    for (int i = 0; i < n; i++) {
        s += a[i] * b[i];
    }
    return s;
}

static float dot_avx2(const float *a, const float *b, int n)
{
    __m256 s0 = _mm256_setzero_ps();
    __m256 s1 = _mm256_setzero_ps();
    int i = 0;
    for (; i + 16 <= n; i += 16) {
        s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
        s1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8), _mm256_loadu_ps(b + i + 8), s1);
    }
    s0 = _mm256_add_ps(s0, s1);
    for (; i + 8 <= n; i += 8) {
        s0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i), _mm256_loadu_ps(b + i), s0);
    }
    __m128 lo = _mm256_castps256_ps128(s0);
    __m128 hi = _mm256_extractf128_ps(s0, 1);
    lo = _mm_add_ps(lo, hi);
    lo = _mm_hadd_ps(lo, lo);
    lo = _mm_hadd_ps(lo, lo);
    float sum = _mm_cvtss_f32(lo);
    _mm256_zeroupper();
    for (; i < n; i++) {
        sum += a[i] * b[i];
    }
    return sum;
}

static void rmsnorm(float *out, const float *x, const float *w, int n)
{
    float ss = 0.0f;
    for (int i = 0; i < n; i++) {
        ss += x[i] * x[i];
    }
    float inv = 1.0f / std::sqrt(ss / (float)n + 1e-5f);
    for (int i = 0; i < n; i++) {
        out[i] = x[i] * inv * w[i];
    }
}

static void matvec_range(float *out, const float *W, const float *x, int r0, int r1, int cols,
                         bool avx2)
{
    for (int r = r0; r < r1; r++) {
        out[r] = avx2 ? dot_avx2(W + (size_t)r * cols, x, cols)
                      : dot_scalar(W + (size_t)r * cols, x, cols);
    }
}

class ThreadPool
{
    std::vector<std::thread> workers;
    std::mutex mtx;
    std::condition_variable cv_go, cv_done;
    int gen = 0, remaining = 0;
    bool stop = false;
    float *cur_out = nullptr;
    const float *cur_W = nullptr, *cur_x = nullptr;
    int cur_rows = 0, cur_cols = 0;
    bool cur_avx = false;

  public:
    explicit ThreadPool(int n)
    {
        if (n < 1) {
            n = 1;
        }

        workers.reserve(n);
        for (int id = 0; id < n; id++) {
            workers.emplace_back([this, id, n]() {
                int my_gen = 0;
                for (;;) {
                    std::unique_lock<std::mutex> lk(mtx);
                    cv_go.wait(lk, [&]() { return stop || gen != my_gen; });

                    if (stop) {
                        return;
                    }

                    my_gen = gen;
                    int r0 = cur_rows * id / n;
                    int r1 = cur_rows * (id + 1) / n;
                    float *out = cur_out;
                    const float *W = cur_W, *x = cur_x;
                    int cols = cur_cols;
                    bool avx = cur_avx;
                    lk.unlock();

                    matvec_range(out, W, x, r0, r1, cols, avx);

                    lk.lock();

                    if (--remaining == 0) {
                        cv_done.notify_one();
                    }
                }
            });
        }
    }

    ~ThreadPool()
    {
        {
            std::lock_guard<std::mutex> lk(mtx);
            stop = true;
        }
        cv_go.notify_all();
        for (auto &w : workers) {
            w.join();
        }
    }

    void matvec(float *out, const float *W, const float *x, int rows, int cols, bool avx2)
    {
        std::unique_lock<std::mutex> lk(mtx);
        cur_out = out;
        cur_W = W;
        cur_x = x;
        cur_rows = rows;
        cur_cols = cols;
        cur_avx = avx2;
        remaining = (int)workers.size();
        gen++;
        cv_go.notify_all();
        cv_done.wait(lk, [&]() { return remaining == 0; });
    }
};

static std::vector<float> forward_pass(const ModelWeights *m, bool avx2, ThreadPool *pool)
{
    std::vector<float> probs(SEQ_LEN * VOCAB);
    std::vector<float> x(DIM), xn(DIM), gate(HIDDEN), up(HIDDEN), down(DIM), logits(VOCAB);

    auto mv = [&](float *out, const float *W, const float *in, int rows, int cols) {
        if (pool) {
            pool->matvec(out, W, in, rows, cols, avx2);
        } else {
            matvec_range(out, W, in, 0, rows, cols, avx2);
        }
    };

    for (int t = 0; t < SEQ_LEN; t++) {
        for (int i = 0; i < DIM; i++) {
            x[i] = std::sin((float)(t * 17 + i) * 0.13f);
        }

        for (int l = 0; l < N_LAYERS; l++) {
            const LayerWeights &lw = m->layers[l];
            rmsnorm(xn.data(), x.data(), lw.norm, DIM);
            mv(gate.data(), lw.w_gate, xn.data(), HIDDEN, DIM);
            mv(up.data(), lw.w_up, xn.data(), HIDDEN, DIM);
            for (int i = 0; i < HIDDEN; i++) {
                float g = gate[i];
                float silu = g / (1.0f + std::exp(-g));
                gate[i] = silu * up[i];
            }
            mv(down.data(), lw.w_down, gate.data(), DIM, HIDDEN);
            for (int i = 0; i < DIM; i++) {
                x[i] += down[i];
            }
        }

        rmsnorm(xn.data(), x.data(), m->final_norm, DIM);
        mv(logits.data(), m->lm_head, xn.data(), VOCAB, DIM);

        float mx = logits[0];
        for (int i = 1; i < VOCAB; i++) {
            if (logits[i] > mx) {
                mx = logits[i];
            }
        }
        float sum = 0.0f;
        for (int i = 0; i < VOCAB; i++) {
            probs[t * VOCAB + i] = std::exp(logits[i] - mx);
            sum += probs[t * VOCAB + i];
        }
        for (int i = 0; i < VOCAB; i++) {
            probs[t * VOCAB + i] /= sum;
        }
    }
    return probs;
}

static uint64_t fnv1a_floats(const std::vector<float> &v)
{
    uint64_t h = 14695981039346656037ULL;
    const auto *b = reinterpret_cast<const uint8_t *>(v.data());
    size_t n = v.size() * sizeof(float);
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    return h;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "infer_weights.bin";

    int nthreads = argc > 2 ? atoi(argv[2]) : (int)std::thread::hardware_concurrency();
    if (nthreads < 1) {
        nthreads = 1;
    }

    if (nthreads > 16) {
        nthreads = 16;
    }

    bool avx2 = detect_avx2_fma();
    printf("infertest: %.2f MB weights, %d threads, AVX2+FMA %s\n",
           (double)sizeof(ModelWeights) / (1024.0 * 1024.0), nthreads, avx2 ? "yes" : "no");

    write_weights_file(path);

    HANDLE hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        die("CreateFileA");
    }

    HANDLE hm = CreateFileMappingA(hf, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hm) {
        die("CreateFileMappingA");
    }

    const auto *weights =
        reinterpret_cast<const ModelWeights *>(MapViewOfFile(hm, FILE_MAP_READ, 0, 0, 0));
    if (!weights) {
        die("MapViewOfFile");
    }

    if (weights->magic != 0x46554747u || weights->version != 1) {
        die("weights header");
    }

    auto t0 = std::chrono::steady_clock::now();
    auto ref = forward_pass(weights, false, nullptr);
    auto t1 = std::chrono::steady_clock::now();

    ThreadPool pool(nthreads);
    auto t2 = std::chrono::steady_clock::now();
    auto fast = forward_pass(weights, avx2, &pool);
    auto t3 = std::chrono::steady_clock::now();
    auto fast2 = forward_pass(weights, avx2, &pool);

    float max_diff = 0.0f;
    for (size_t i = 0; i < ref.size(); i++) {
        float d = std::fabs(ref[i] - fast[i]);
        if (d > max_diff) {
            max_diff = d;
        }
    }

    if (max_diff > 1e-4f) {
        printf("infertest: FAIL max_diff=%g\n", max_diff);
        return 1;
    }

    uint64_t h1 = fnv1a_floats(fast);

    uint64_t h2 = fnv1a_floats(fast2);
    if (h1 != h2) {
        die("non-deterministic parallel checksum");
    }

    double ms_ref = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double ms_fast = std::chrono::duration<double, std::milli>(t3 - t2).count();
    printf("infertest: scalar 1T %.1f ms, %s %dT %.1f ms, max_diff=%.2e, checksum=%016llx\n",
           ms_ref, avx2 ? "avx2" : "scalar", nthreads, ms_fast, max_diff, (unsigned long long)h1);

    if (!UnmapViewOfFile(weights)) {
        die("UnmapViewOfFile");
    }

    CloseHandle(hm);
    CloseHandle(hf);
    remove(path);

    printf("infertest: PASS\n");
    fflush(stdout);
    return 0;
}
