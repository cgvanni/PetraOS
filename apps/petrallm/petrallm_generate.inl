/* petrallm_generate.inl -- sampling and text generation.
   Part of petrallm.cpp, which includes it once, inside its namespace. */

/* ------------------------------------------- Sampling */

static uint64_t s_rng = 0x123456789ABCDEF1ull;
static float rand_f32()
{
    s_rng ^= s_rng >> 12;
    s_rng ^= s_rng << 25;
    s_rng ^= s_rng >> 27;
    return (float)((s_rng * 2685821657736338717ull) >> 40) / 16777216.0f;
}

static int sample_token(const float *logits, uint32_t V, float temp)
{
    if (V == 0u) {
        return 0;
    }

    if (temp <= 1e-4f) {
        int best = 0;
        float best_v = logits[0];
        uint32_t i = 1;

        if (g_has_avx2 && V >= 8u) {
            __m256 vmax = _mm256_loadu_ps(logits);
            __m256i vidx = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
            __m256i vcur = vidx;
            const __m256i vstep = _mm256_set1_epi32(8);
            for (i = 8u; i + 8u <= V; i += 8u) {
                vcur = _mm256_add_epi32(vcur, vstep);
                __m256 v = _mm256_loadu_ps(logits + i);
                __m256 gt = _mm256_cmp_ps(v, vmax, _CMP_GT_OQ);
                vmax = _mm256_blendv_ps(vmax, v, gt);
                vidx = _mm256_castps_si256(
                    _mm256_blendv_ps(_mm256_castsi256_ps(vidx), _mm256_castsi256_ps(vcur), gt));
            }
            alignas(32) float mv[8];
            alignas(32) int mi[8];
            _mm256_store_ps(mv, vmax);
            _mm256_store_si256((__m256i *)mi, vidx);
            best = mi[0];
            best_v = mv[0];
            for (int k = 1; k < 8; k++) {
                if (mv[k] > best_v || (mv[k] == best_v && mi[k] < best)) {
                    best_v = mv[k];
                    best = mi[k];
                }
            }
        }

        for (; i < V; i++) {
            if (logits[i] > best_v) {
                best_v = logits[i];
                best = (int)i;
            }
        }
        return best;
    }

    /* Top-40 temperature sampling with AVX2 threshold skip (8 logits per compare). */
    const int K = 40;
    struct Cand {
        int id;
        float v;
    };
    Cand top[K];
    for (int i = 0; i < K; i++) {
        top[i].id = 0;
        top[i].v = -1e30f;
    }
    auto insert_cand = [&](int id, float val) {
        if (val > top[K - 1].v) {
            int j = K - 1;
            while (j > 0 && val > top[j - 1].v) {
                top[j] = top[j - 1];
                j--;
            }
            top[j].id = id;
            top[j].v = val;
        }
    };
    uint32_t i = 0;

    if (g_has_avx2 && V >= 8u) {
        __m256 vth = _mm256_set1_ps(top[K - 1].v);
        for (; i + 8u <= V; i += 8u) {
            __m256 v = _mm256_loadu_ps(logits + i);

            int mask = _mm256_movemask_ps(_mm256_cmp_ps(v, vth, _CMP_GT_OQ));
            if (mask) {
                while (mask) {
                    unsigned long bit = 0;
                    _BitScanForward(&bit, (unsigned long)mask);
                    mask &= mask - 1;
                    insert_cand((int)(i + (uint32_t)bit), logits[i + (uint32_t)bit]);
                }
                vth = _mm256_set1_ps(top[K - 1].v);
            }
        }
    }

    for (; i < V; i++) {
        insert_cand((int)i, logits[i]);
    }
    float mx = top[0].v, sum = 0.0f;
    for (int j = 0; j < K; j++) {
        top[j].v = expf((top[j].v - mx) / temp);
        sum += top[j].v;
    }
    float r = rand_f32() * sum, acc = 0.0f;
    for (int j = 0; j < K; j++) {
        acc += top[j].v;

        if (r <= acc) {
            return top[j].id;
        }
    }
    return top[0].id;
}

/* ------------------------------------------- Prompt Generation Driver */

static void build_chatml_prompt(const QwenModel &M, const std::string &user_prompt, bool raw,
                                std::vector<int> &ids,
                                const std::string &sys_prompt = std::string())
{
    ids.clear();

    if (raw || M.cfg.im_start_id < 0 || M.cfg.im_end_id < 0) {
        ids = M.tok.encode(user_prompt);
        return;
    }

    auto push_text = [&](const std::string &s) {
        auto v = M.tok.encode(s);
        ids.insert(ids.end(), v.begin(), v.end());
    };
    const std::string sys =
        sys_prompt.empty()
            ? "You are Petra, a concise and helpful AI assistant running bare-metal on PetraOS."
            : sys_prompt;
    ids.push_back(M.cfg.im_start_id);
    push_text("system\n" + sys);
    ids.push_back(M.cfg.im_end_id);
    push_text("\n");
    ids.push_back(M.cfg.im_start_id);
    push_text("user\n" + user_prompt);
    ids.push_back(M.cfg.im_end_id);
    push_text("\n");
    ids.push_back(M.cfg.im_start_id);
    push_text("assistant\n");
}

struct ChatTurn {
    std::string role, text;
};

/* A whole conversation. The oldest turns are left out when it does not fit into ctx tokens
   together with an answer of max_gen tokens; the last question always stays. Returns how many
   turns were left out. */
static int build_chatml_conversation(const QwenModel &M, const std::vector<ChatTurn> &turns,
                                     std::vector<int> &ids, const std::string &sys_prompt,
                                     uint32_t max_gen, uint32_t ctx)
{
    if (M.cfg.im_start_id < 0 || M.cfg.im_end_id < 0) {
        build_chatml_prompt(M, turns.back().text, true, ids);
        return (int)turns.size() - 1;
    }

    std::vector<int> tail;
    build_chatml_prompt(M, turns.back().text, false, ids, sys_prompt);
    std::vector<int> user_mark = M.tok.encode("user\n" + turns.back().text),
                     nl = M.tok.encode("\n"), answer = M.tok.encode("assistant\n");
    tail.push_back(M.cfg.im_start_id);
    tail.insert(tail.end(), user_mark.begin(), user_mark.end());
    tail.push_back(M.cfg.im_end_id);
    tail.insert(tail.end(), nl.begin(), nl.end());
    tail.push_back(M.cfg.im_start_id);
    tail.insert(tail.end(), answer.begin(), answer.end());

    if (ids.size() < tail.size()) {
        return (int)turns.size() - 1;
    }

    ids.resize(ids.size() - tail.size()); /* the system prompt alone */

    size_t room = ctx > 2u * max_gen + 64u ? ctx - max_gen - 64u : ctx / 2u;
    std::vector<std::vector<int>> parts;
    size_t used = ids.size() + tail.size();
    for (size_t i = turns.size() - 1; i-- > 0;) {
        std::vector<int> one, t = M.tok.encode(turns[i].role + "\n" + turns[i].text);
        one.push_back(M.cfg.im_start_id);
        one.insert(one.end(), t.begin(), t.end());
        one.push_back(M.cfg.im_end_id);
        one.insert(one.end(), nl.begin(), nl.end());

        if (used + one.size() > room) {
            break;
        }

        used += one.size();
        parts.push_back(one);
    }

    if (!parts.empty() && turns[turns.size() - 1 - parts.size()].role == "assistant") {
        parts.pop_back();
    }

    for (size_t i = parts.size(); i-- > 0;) {
        ids.insert(ids.end(), parts[i].begin(), parts[i].end());
    }
    ids.insert(ids.end(), tail.begin(), tail.end());
    return (int)(turns.size() - 1 - parts.size());
}

/* Asynchronous stdout writer for decode tokens: keeps fwrite/fflush off the decode critical path,
   flushes the first token immediately, batches subsequent output every 50 ms or 1 KB, and drains
   completely on finish() so the last token is printed before the timing summary. */
struct AsyncTokenWriter {
    using SinkFn = void (*)(void *ctx, const char *data, size_t len);
    SRWLOCK lock = SRWLOCK_INIT;
    std::string pending;
    std::atomic<uint32_t> sig{0};
    std::atomic<bool> done{false};
    SinkFn sink = nullptr;
    void *sink_ctx = nullptr;
    std::thread th;

    static void stdout_sink(void *, const char *data, size_t len)
    {
        fwrite(data, 1, len, stdout);
        fflush(stdout);
    }

    void start(SinkFn fn = stdout_sink, void *ctx = nullptr)
    {
        sink = fn;
        sink_ctx = ctx;
        done.store(false, std::memory_order_relaxed);
        sig.store(0u, std::memory_order_relaxed);
        pending.clear();
        pending.reserve(2048);
        th = std::thread([this]() {
            std::string local;
            local.reserve(2048);
            for (;;) {
                uint32_t s = sig.load(std::memory_order_acquire);
                AcquireSRWLockExclusive(&lock);
                local.swap(pending);
                ReleaseSRWLockExclusive(&lock);

                if (!local.empty()) {
                    sink(sink_ctx, local.data(), local.size());
                    local.clear();
                }

                if (done.load(std::memory_order_acquire)) {
                    AcquireSRWLockExclusive(&lock);
                    local.swap(pending);
                    ReleaseSRWLockExclusive(&lock);

                    if (!local.empty()) {
                        sink(sink_ctx, local.data(), local.size());
                        local.clear();
                    }

                    break;
                }

                if (sig.load(std::memory_order_acquire) == s) {
                    WaitOnAddress((volatile void *)&sig, &s, sizeof s, 50);
                }
            }
        });
    }

    void push(const std::string &piece, bool flush_now)
    {
        if (piece.empty()) {
            return;
        }

        AcquireSRWLockExclusive(&lock);
        pending.append(piece);
        bool wake = flush_now || pending.size() >= 1024u;
        ReleaseSRWLockExclusive(&lock);

        if (wake) {
            sig.fetch_add(1u, std::memory_order_release);
            WakeByAddressSingle((void *)&sig);
        }
    }

    void finish()
    {
        done.store(true, std::memory_order_release);
        sig.fetch_add(1u, std::memory_order_release);
        WakeByAddressSingle((void *)&sig);

        if (th.joinable()) {
            th.join();
        }
    }
};

struct GenStats {
    int tokens = 0;
    double tok_s = 0.0;
    double prefill_ms = 0.0; /* known before the first token is written */
    double decode_ms = 0.0;
    double decode_t0 = 0.0;
    uint32_t prompt_tokens = 0;
    uint32_t ctx_used = 0;
    const char *stop = "end"; /* "end", "limit" (max_gen), "context", "cancelled" */
    std::atomic<int> live{0}; /* tokens written so far; the writer thread reads it */
};

/* *unfed receives the last token written out when the reply stopped at the token limit: the
   model has not seen it yet, so the next turn has to send it first. -1 otherwise. */
static void generate_reply(QwenModel &M, const std::vector<int> &prompt_ids, uint32_t &pos,
                           int max_gen, float temp, int *unfed = nullptr,
                           AsyncTokenWriter::SinkFn sink = AsyncTokenWriter::stdout_sink,
                           void *sink_ctx = nullptr, bool quiet = false,
                           GenStats *stats_out = nullptr,
                           const std::atomic<bool> *cancel_flag = nullptr)
{
    if (prompt_ids.empty() || M.gpu.gpu_err) {
        return;
    }

    M.gpu.gpu_gemv_ms = 0.0;
    M.gpu.gpu_dma_ms = 0.0;
    M.gpu.gpu_bytes_read = 0;

    bool greedy = (temp <= 1e-4f);
    bool q4_gpu_argmax =
        M.is_qwen4exp && M.output_on_gpu && (M.out_hc_norm_va != 0) && (M.q4_v_pad > 0u) && greedy;
    bool use_gpu_argmax_path = (M.gpu_full_resident && greedy) || q4_gpu_argmax;
    int next_tok = -1;
    const float *logits = nullptr;

    /* Prefill prompt tokens */
    double t_pf0 = now_ms();

    if (M.gpu_full_resident && M.prefill_max_B >= 4u && prompt_ids.size() >= 4 &&
        pos < M.cfg.n_ctx) {
        uint32_t n_pf = (uint32_t)std::min<size_t>(prompt_ids.size(), (size_t)(M.cfg.n_ctx - pos));
        bool pf_logits = (n_pf == prompt_ids.size());
        logits = M.prefill_gpu_resident(prompt_ids.data(), n_pf, pos, pf_logits,
                                        pf_logits && greedy, &next_tok);
        pos += n_pf;

        if (M.gpu.gpu_err) {
            return;
        }
    } else if (M.is_qwen4exp && M.q4_pf_max_B >= 4u && prompt_ids.size() >= 4 &&
               pos < M.qsa_gpu_kv_cap && pos < M.cfg.n_ctx) {
        M.q4_pf_prof.reset();
        uint32_t n_pf = (uint32_t)std::min<size_t>(prompt_ids.size(), (size_t)(M.cfg.n_ctx - pos));
        bool pf_logits = (n_pf == prompt_ids.size());
        logits = M.prefill_qwen4exp(prompt_ids.data(), n_pf, pos, pf_logits,
                                    pf_logits && q4_gpu_argmax, &next_tok);
        pos += n_pf;

        if (M.gpu.gpu_err) {
            return;
        }
    } else if (!M.gpu_full_resident && !M.is_qwen4exp && prompt_ids.size() >= 2 &&
               pos < M.cfg.n_ctx) {
        uint32_t n_pf = (uint32_t)std::min<size_t>(prompt_ids.size(), (size_t)(M.cfg.n_ctx - pos));
        bool pf_logits = (n_pf == prompt_ids.size());
        logits = M.prefill_standard(prompt_ids.data(), n_pf, pos, pf_logits);
        pos += n_pf;

        if (M.gpu.gpu_err) {
            return;
        }
    } else {
        for (size_t i = 0; i < prompt_ids.size(); i++) {
            if (pos >= M.cfg.n_ctx) {
                break;
            }

            bool last = (i + 1 == prompt_ids.size());

            if (M.gpu_full_resident) {
                logits =
                    M.forward_gpu_resident(prompt_ids[i], pos++, last, last && greedy, &next_tok);
            } else if (M.is_qwen4exp) {
                logits = M.forward_qwen4exp(prompt_ids[i], pos++, last, last && q4_gpu_argmax,
                                            &next_tok);
            } else {
                logits = M.forward(prompt_ids[i], pos++, last);
            }

            if (M.gpu.gpu_err) {
                return;
            }
        }
    }

    double t_pf_ms = now_ms() - t_pf0;

    if (stats_out) {
        stats_out->prompt_tokens = (uint32_t)prompt_ids.size();
        stats_out->prefill_ms = t_pf_ms;
        stats_out->ctx_used = pos;
        stats_out->decode_t0 = now_ms();
    }

    if (!use_gpu_argmax_path) {
        if (!logits) {
            return;
        }

        next_tok = sample_token(logits, M.cfg.vocab_size, temp);
    } else if (next_tok < 0) {
        return;
    }

    /* Decode loop */
    M.gpu.gpu_gemv_ms = 0.0;
    M.gpu.gpu_dma_ms = 0.0;
    M.gpu.gpu_bytes_read = 0;
    M.q4_prof.reset();
    uint64_t mc_hits0 = M.moe_cache.hits;
    uint64_t mc_look0 = M.moe_cache.lookups;
    uint64_t mc_prom0 = M.moe_cache.promotions;

    int n_gen = 0;
    bool at_limit = false;

    if (unfed) {
        *unfed = -1;
    }

    std::string log_buf;

    if (g_logf) {
        log_buf.reserve(4096);
    }

    AsyncTokenWriter writer;
    writer.start(sink, sink_ctx);
    double t_dec0 = now_ms();
    while (n_gen < max_gen && pos < M.cfg.n_ctx) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
            break;
        }

        if ((M.cfg.eos_id >= 0 && next_tok == M.cfg.eos_id) ||
            (M.cfg.im_end_id >= 0 && next_tok == M.cfg.im_end_id) ||
            (M.cfg.bos_id >= 0 && next_tok == M.cfg.bos_id)) {
            break;
        }

        double tio0 = prof_now_ms();
        std::string piece = M.tok.decode_token(next_tok);
        writer.push(piece, n_gen == 0);

        if (g_logf) {
            log_buf.append(piece);
        }

        M.q4_prof.io_ms += prof_now_ms() - tio0;
        n_gen++;

        if (stats_out) {
            stats_out->live.store(n_gen, std::memory_order_relaxed);
        }

        if (n_gen >= max_gen) {
            at_limit = true;

            if (unfed) {
                *unfed = next_tok;
            }

            break;
        }

        if (M.gpu_full_resident) {
            logits = M.forward_gpu_resident(next_tok, pos++, true, greedy, &next_tok);

            if (M.gpu.gpu_err) {
                break;
            }

            if (!greedy) {
                if (!logits) {
                    break;
                }

                next_tok = sample_token(logits, M.cfg.vocab_size, temp);
            } else if (next_tok < 0) {
                break;
            }
        } else if (q4_gpu_argmax) {
            M.forward_qwen4exp(next_tok, pos++, true, true, &next_tok);

            if (M.gpu.gpu_err || next_tok < 0) {
                break;
            }
        } else {
            logits = M.forward(next_tok, pos++, true);
            if (M.gpu.gpu_err || !logits) {
                break;
            }

            next_tok = sample_token(logits, M.cfg.vocab_size, temp);
        }
    }
    double tio_end = prof_now_ms();
    writer.finish();
    M.q4_prof.io_ms += prof_now_ms() - tio_end;

    if (g_logf && !log_buf.empty()) {
        if (fwrite(log_buf.data(), 1, log_buf.size(), g_logf) != log_buf.size() ||
            fflush(g_logf) != 0) {
            fclose(g_logf);
            g_logf = nullptr;
        }
    }

    double t_dec_ms = now_ms() - t_dec0;
    double tok_s = (n_gen > 1 && t_dec_ms > 0) ? ((n_gen - 1) * 1000.0 / t_dec_ms) : 0.0;

    if (stats_out) {
        stats_out->tokens = n_gen;
        stats_out->tok_s = tok_s;
        stats_out->prefill_ms = t_pf_ms;
        stats_out->decode_ms = t_dec_ms;
        stats_out->ctx_used = pos;
        stats_out->stop = at_limit             ? "limit"
                          : pos >= M.cfg.n_ctx ? "context"
                          : cancel_flag && cancel_flag->load(std::memory_order_relaxed)
                              ? "cancelled"
                              : "end";
    }

    if (quiet) {
        return;
    }

    log_printf(
        "\n\n[prefill: %u tok in %.0f ms (%.1f tok/s) | decode: %d tok in %.0f ms (%.2f tok/s)",
        (unsigned)prompt_ids.size(), t_pf_ms,
        t_pf_ms > 0 ? (prompt_ids.size() * 1000.0 / t_pf_ms) : 0.0, n_gen, t_dec_ms, tok_s);

    if (M.use_gpu && M.gpu.gpu_gemv_ms > 0.0) {
        double gbs = ((double)M.gpu.gpu_bytes_read / (1024.0 * 1024.0 * 1024.0)) /
                     (M.gpu.gpu_gemv_ms / 1000.0);
        log_printf(" | %s: %.0f ms (%.1f GB/s) DMA: %.0f ms",
                   M.gpu_full_resident ? "GPU-Batched" : "GPU GEMV+FFN", M.gpu.gpu_gemv_ms, gbs,
                   M.gpu.gpu_dma_ms);
    }

    log_printf(" | context: %u of %u tok]\n", (unsigned)pos, (unsigned)M.cfg.n_ctx);

    if (at_limit) {
        log_printf("[stopped at the limit of %d tokens, the reply was not finished; -n N sets the "
                   "limit]\n",
                   max_gen);
    } else if (pos >= M.cfg.n_ctx) {
        log_printf("[stopped: the context of %u tokens is full]\n", (unsigned)M.cfg.n_ctx);
    }

    if (g_profile && M.is_qwen4exp && M.q4_pf_prof.toks > 0) {
        const auto &pf = M.q4_pf_prof;
        double est_attn_per_l =
            pf.attn_pure_cnt ? (pf.attn_pure_ms / (double)pf.attn_pure_cnt) : 0.0;
        double est_all_attn = est_attn_per_l * (double)(pf.attn_pure_cnt + pf.attn_chained_cnt);
        double est_vram_moe =
            pf.moe_gpu_ms +
            std::max(0.0, pf.attn_chained_ms - est_attn_per_l * (double)pf.attn_chained_cnt);
        log_printf("[qwen4exp prefill ms (%u tok, %u chunks): Emb=%.1f PLE=%.1f AttnPure=%.1f(%uL) "
                   "Chained=%.1f(%uL) [est Attn=%.1f VramMoE=%.1f] RtrCPU+Meta=%.1f "
                   "MoE_GPU_flush=%.1f MoE_CPU=%.1f MoE_DMA=%.1f Promo=%.1f Tail=%.1f | grp "
                   "1tok=%llu multi=%llu | assign GPU=%llu CPU=%llu]\n",
                   pf.toks, pf.chunks, pf.emb_ms, pf.ple_ms, pf.attn_pure_ms, pf.attn_pure_cnt,
                   pf.attn_chained_ms, pf.attn_chained_cnt, est_all_attn, est_vram_moe, pf.rtr_ms,
                   pf.moe_gpu_ms, pf.moe_cpu_ms, pf.moe_dma_ms, pf.promo_ms, pf.tail_ms,
                   (unsigned long long)pf.grp_1tok, (unsigned long long)pf.grp_multi,
                   (unsigned long long)pf.gpu_assign, (unsigned long long)pf.cpu_assign);
    }

    if (g_profile && M.is_qwen4exp && M.q4_prof.toks > 0) {
        double inv = 1.0 / (double)M.q4_prof.toks;
        log_printf("[qwen4exp decode ms/tok (%u tok): PLE=%.2f HC=%.2f GDN_GPU=%.2f GDN_CPU=%.2f "
                   "Attn_GPU=%.2f Attn_CPU=%.2f Router=%.2f MoE_GPU=%.2f MoE_CPU=%.2f ShExp=%.2f "
                   "LM=%.2f IO=%.2f]\n",
                   M.q4_prof.toks, M.q4_prof.ple_ms * inv, M.q4_prof.hc_ms * inv,
                   M.q4_prof.gdn_gpu_ms * inv, M.q4_prof.gdn_cpu_ms * inv,
                   M.q4_prof.attn_gpu_ms * inv, M.q4_prof.attn_cpu_ms * inv,
                   M.q4_prof.router_ms * inv, M.q4_prof.moe_gpu_ms * inv,
                   M.q4_prof.moe_cpu_ms * inv, M.q4_prof.shexp_ms * inv, M.q4_prof.lm_ms * inv,
                   M.q4_prof.io_ms * inv);

        if (M.moe_cache.enabled()) {
            uint64_t dh = M.moe_cache.hits - mc_hits0;
            uint64_t dl = M.moe_cache.lookups - mc_look0;
            uint64_t dp = M.moe_cache.promotions - mc_prom0;

            if (dl > 0) {
                log_printf("[MoE-Cache: %zu slots, decode_hits=%llu/%llu (%.1f%%), promos=%llu "
                           "(total=%llu)]\n",
                           M.moe_cache.slots.size(), (unsigned long long)dh, (unsigned long long)dl,
                           100.0 * (double)dh / (double)dl, (unsigned long long)dp,
                           (unsigned long long)M.moe_cache.promotions);
            }
        }
    }
}

/* Scalar reference of one IQ4_XS row times Q8_K activations, in double. Decodes the block format
   directly (no shared code with the AVX2 kernels). *abs_sum receives the sum of |terms|. */
static double ref_dot_iq4_xs_q8k(const BlockIQ4_XS *row, const BlockQ8_K *q8, uint32_t nsb,
                                 double *abs_sum)
{
    double s = 0.0, a = 0.0;
    for (uint32_t sb = 0; sb < nsb; sb++) {
        const BlockIQ4_XS &B = row[sb];
        double d = (double)fp16_to_f32(B.d) * (double)q8[sb].d;
        for (int ib = 0; ib < 8; ib++) {
            int sc = (((B.scales_l[ib / 2] >> (4 * (ib % 2))) & 15) |
                      (((B.scales_h >> (2 * ib)) & 3) << 4)) -
                     32;
            for (int j = 0; j < 16; j++) {
                uint8_t q = B.qs[ib * 16 + j];
                double t0 = d * sc * kvalues_iq4nl[q & 15] * q8[sb].qs[ib * 32 + j];
                double t1 = d * sc * kvalues_iq4nl[q >> 4] * q8[sb].qs[ib * 32 + 16 + j];
                s += t0 + t1;
                a += fabs(t0) + fabs(t1);
            }
        }
    }
    *abs_sum = a;
    return s;
}

/* Random-data checks of the CPU kernels changed for the CPU MoE path:
   - fp16_to_f32 (F16C) against a scalar decoding of all 65536 values;
   - dot_iq4_xs_q8kp_avx2<4/2/1> bit-identical to dot_iq4_xs_q8k_2rows_avx2 / dot_iq4_xs_q8k_avx2,
     and within 1e-5 * sum|terms| of the scalar reference;
   - run_moe_cpu_fused with 5 threads (row ranges that are not multiples of 8 or 4, so the 8-, 2-
   and 1-row paths all run) against the scalar reference: pass 1 (gate, up, SiLU) and pass 2 (down
   rows times the Q8_K quantization of the kernel's own pass-1 output). Returns false on failure. */
static bool selftest_cpu_kernels()
{
    bool ok = true;
    for (uint32_t h = 0; h < 65536u; h++) {
        uint32_t e = (h >> 10) & 31u, m = h & 1023u;
        double v = e == 0
                       ? ldexp((double)m, -24)
                       : (e == 31 ? (m ? NAN : INFINITY) : ldexp((double)(1024u + m), (int)e - 25));

        if (h & 0x8000u) {
            v = -v;
        }

        float f = fp16_to_f32((uint16_t)h);
        if (std::isnan(v) ? !std::isnan(f) : (double)f != v) {
            printf("petrallm --selftest: FAIL fp16_to_f32(0x%04X) = %.9g, expected %.9g\n", h, f,
                   v);
            ok = false;
            break;
        }
    }

    uint32_t rs = 0x2545F491u;
    auto rnd = [&]() {
        rs ^= rs << 13;
        rs ^= rs >> 17;
        rs ^= rs << 5;
        return rs;
    };
    auto fill_iq4 = [&](uint8_t *p, size_t n_blocks) {
        for (size_t b = 0; b < n_blocks; b++) {
            BlockIQ4_XS &B = ((BlockIQ4_XS *)p)[b];
            for (size_t i = 0; i < sizeof B; i++) {
                ((uint8_t *)&B)[i] = (uint8_t)rnd();
            }
            B.d = f32_to_fp16(((float)(rnd() % 2001u) - 1000.0f) * 2e-6f);
        }
    };
    auto rnd_vec = [&](float *x, uint32_t n) {
        for (uint32_t i = 0; i < n; i++) {
            x[i] = ((float)(rnd() % 20001u) - 10000.0f) * 1e-4f;
        }
    };

    /* Kernel: 4 rows of 3 super-blocks. */
    {
        const uint32_t nsb = 3;
        std::vector<uint8_t> rows_b(4 * nsb * sizeof(BlockIQ4_XS));
        fill_iq4(rows_b.data(), 4 * nsb);
        float x[256 * nsb];
        rnd_vec(x, 256 * nsb);
        BlockQ8_K q8[nsb], q8p[nsb];
        quantize_f32_to_q8_k(x, q8, 256 * nsb);
        q8k_to_iq4_pair_order(q8, q8p, nsb);
        const BlockIQ4_XS *r[4];
        for (int i = 0; i < 4; i++) {
            r[i] = (const BlockIQ4_XS *)rows_b.data() + i * nsb;
        }
        float o4[4], o2[2], o1[1], old[4];
        dot_iq4_xs_q8kp_avx2<4>(r, q8p, nsb, 0, o4);
        dot_iq4_xs_q8kp_avx2<2>(r + 2, q8p, nsb, (ptrdiff_t)sizeof(BlockIQ4_XS), o2);
        dot_iq4_xs_q8kp_avx2<1>(r + 3, q8p, nsb, 0, o1);
        dot_iq4_xs_q8k_2rows_avx2(r[0], r[1], q8, nsb, old[0], old[1]);
        dot_iq4_xs_q8k_2rows_avx2(r[2], r[3], q8, nsb, old[2], old[3]);
        bool same = memcmp(o4, old, sizeof o4) == 0 && memcmp(o2, old + 2, sizeof o2) == 0 &&
                    memcmp(o1, old + 3, sizeof o1) == 0 &&
                    dot_iq4_xs_q8k_avx2(r[3], q8, nsb) == old[3];
        for (int i = 0; i < 4; i++) {
            double a;

            double ref = ref_dot_iq4_xs_q8k(r[i], q8, nsb, &a);
            if (!same || !(fabs((double)o4[i] - ref) <= 1e-5 * a)) {
                printf("petrallm --selftest: FAIL IQ4_XS q8k kernel row %d (got %.9g, 2-row kernel "
                       "%.9g, scalar %.9g)\n",
                       i, o4[i], old[i], ref);
                ok = false;
                break;
            }
        }
    }

    /* run_moe_cpu_fused: 5 experts, 3 used, D=768, Fexp=512, all IQ4_XS, 5 threads. */
    {
        const uint32_t E = 5, K = 3, D = 768, F = 512, nsb_d = D / 256u, nsb_f = F / 256u;
        CpuTensor tg, tu, td;
        tg.type = tu.type = td.type = GGML_IQ4_XS;
        const size_t g_rb = CpuTensor::bytes_for(GGML_IQ4_XS, D),
                     d_rb = CpuTensor::bytes_for(GGML_IQ4_XS, F);
        tg.data.resize((size_t)E * F * g_rb);
        tu.data.resize((size_t)E * F * g_rb);
        td.data.resize((size_t)E * D * d_rb);
        fill_iq4(tg.data.data(), tg.data.size() / sizeof(BlockIQ4_XS));
        fill_iq4(tu.data.data(), tu.data.size() / sizeof(BlockIQ4_XS));
        fill_iq4(td.data.data(), td.data.size() / sizeof(BlockIQ4_XS));
        std::vector<float> x(D), hb((size_t)K * F), out(D);
        rnd_vec(x.data(), D);
        uint32_t te[K] = {4, 0, 2};
        float tw[K] = {0.5f, 0.3f, 0.2f};
        run_moe_cpu_fused(tg, tu, td, te, tw, K, F, D, x.data(), hb.data(), out.data(), 5);
        worker_pool().shutdown();

        BlockQ8_K q8x[nsb_d], q8h[nsb_f];
        quantize_f32_to_q8_k(x.data(), q8x, D);
        double worst1 = 0.0, worst2 = 0.0;
        for (uint32_t k = 0; k < K; k++) {
            for (uint32_t m = 0; m < F; m++) {
                double ag, au;
                const uint8_t *gr = tg.data.data() + ((size_t)te[k] * F + m) * g_rb;
                const uint8_t *ur = tu.data.data() + ((size_t)te[k] * F + m) * g_rb;
                double g = ref_dot_iq4_xs_q8k((const BlockIQ4_XS *)gr, q8x, nsb_d, &ag);
                double u = ref_dot_iq4_xs_q8k((const BlockIQ4_XS *)ur, q8x, nsb_d, &au);
                double ref = g / (1.0 + exp(-g)) * u;
                double tol = 2e-5 * (ag * fabs(u) + (fabs(g) + ag) * au) + 1e-6 * fabs(ref) + 1e-30;
                worst1 = std::max(worst1, fabs((double)hb[(size_t)k * F + m] - ref) / tol);
            }
        }
        std::vector<double> ref_out(D, 0.0), ref_abs(D, 0.0);
        for (uint32_t k = 0; k < K; k++) {
            quantize_f32_to_q8_k(hb.data() + (size_t)k * F, q8h, F);
            for (uint32_t m = 0; m < D; m++) {
                double a;
                const uint8_t *dr = td.data.data() + ((size_t)te[k] * D + m) * d_rb;
                ref_out[m] += tw[k] * ref_dot_iq4_xs_q8k((const BlockIQ4_XS *)dr, q8h, nsb_f, &a);
                ref_abs[m] += tw[k] * a;
            }
        }
        for (uint32_t m = 0; m < D; m++) {
            worst2 =
                std::max(worst2, fabs((double)out[m] - ref_out[m]) / (1e-5 * ref_abs[m] + 1e-30));
        }

        if (!(worst1 <= 1.0) || !(worst2 <= 1.0)) {
            printf("petrallm --selftest: FAIL fused CPU MoE vs scalar (pass 1 error/tolerance "
                   "%.3g, pass 2 %.3g)\n",
                   worst1, worst2);
            ok = false;
        }
    }

    /* Float/F16/BF16 4-accumulator dots, AVX2 softmax, and AVX2 greedy sample_token */
    {
        const uint32_t N = 131u;
        float a[N], b[N], sm[N];
        uint16_t bf[N], fp[N];
        rnd_vec(a, N);
        rnd_vec(b, N);
        double ref_f32 = 0.0, ref_bf = 0.0, ref_f16 = 0.0;
        for (uint32_t i = 0; i < N; i++) {
            bf[i] = f32_to_bf16(b[i]);
            fp[i] = f32_to_fp16(b[i]);
            ref_f32 += (double)a[i] * (double)b[i];
            ref_bf += (double)a[i] * (double)bf16_to_f32(bf[i]);
            ref_f16 += (double)a[i] * (double)fp16_to_f32_scalar(fp[i]);
            sm[i] = a[i] * 5.0f;
        }
        float got_f32 = dot_f32_avx2(a, b, N);
        float got_bf = dot_f16_bf16_avx2(bf, GGML_BF16, a, N);

        float got_f16 = dot_f16_bf16_avx2(fp, GGML_F16, a, N);
        if (fabs((double)got_f32 - ref_f32) > 1e-4 * (1.0 + fabs(ref_f32)) ||
            fabs((double)got_bf - ref_bf) > 1e-4 * (1.0 + fabs(ref_bf)) ||
            fabs((double)got_f16 - ref_f16) > 1e-4 * (1.0 + fabs(ref_f16))) {
            printf("petrallm --selftest: FAIL float/bf16/f16 dot (f32 %.6g/%.6g bf16 %.6g/%.6g f16 "
                   "%.6g/%.6g)\n",
                   got_f32, ref_f32, got_bf, ref_bf, got_f16, ref_f16);
            ok = false;
        }

        float sm_ref[N];
        memcpy(sm_ref, sm, sizeof sm);
        softmax_inplace(sm, N);
        float mx = sm_ref[0];
        for (uint32_t i = 1; i < N; i++) {
            if (sm_ref[i] > mx) {
                mx = sm_ref[i];
            }
        }
        double ssum = 0.0;
        for (uint32_t i = 0; i < N; i++) {
            ssum += exp((double)sm_ref[i] - (double)mx);
        }
        for (uint32_t i = 0; i < N; i++) {
            double r = exp((double)sm_ref[i] - (double)mx) / ssum;
            if (fabs((double)sm[i] - r) > 1e-5) {
                printf("petrallm --selftest: FAIL softmax_inplace[%u] got %.7g ref %.7g\n", i,
                       sm[i], r);
                ok = false;
                break;
            }
        }
        const uint32_t V = 1029u;
        std::vector<float> lg(V);
        rnd_vec(lg.data(), V);
        lg[773] = 12.5f;

        if (sample_token(lg.data(), V, 0.0f) != 773) {
            printf("petrallm --selftest: FAIL sample_token greedy\n");
            ok = false;
        }
    }
    return ok;
}

/* Timings printed by --selftest: cost of now_ms(), WorkerPool dispatch, the IQ4_XS 4-row kernel on
   L1-resident data, and run_moe_cpu_fused on one layer of Qwen4-35B-A3B size (D=2048, Fexp=512,
   8 of 8 experts, IQ4_XS, 13.4 MB). Informational: the values are not checked. */
static void selftest_bench()
{
    const int N = 20000;
    double t0 = now_ms();
    double sink = 0.0;
    for (int i = 0; i < N; i++) {
        sink += now_ms();
    }
    double clk_ns = (now_ms() - t0) * 1e6 / N;
    LARGE_INTEGER qv;
    t0 = now_ms();
    for (int i = 0; i < N; i++) {
        QueryPerformanceCounter(&qv);
        sink += (double)qv.QuadPart;
    }
    double qpc_ns = (now_ms() - t0) * 1e6 / N;

    const int nt = std::max(2, std::min(4, (int)std::thread::hardware_concurrency()));
    WorkerPool::TaskFn nop = [](void *, int, int) {};
    double hot_us, cold_us = 0.0;
    worker_pool().run(nt, nop, nullptr);
    t0 = now_ms();
    for (int i = 0; i < 2000; i++) {
        worker_pool().run(nt, nop, nullptr);
    }
    hot_us = (now_ms() - t0) * 1e3 / 2000;
    for (int i = 0; i < 20; i++) {
        Sleep(10);
        double c0 = now_ms();
        worker_pool().run(nt, nop, nullptr);
        cold_us += (now_ms() - c0) * 1e3 / 20;
    }

    const uint32_t D = 2048, F = 512, E = 8, K = 8;
    const size_t g_rb = CpuTensor::bytes_for(GGML_IQ4_XS, D),
                 d_rb = CpuTensor::bytes_for(GGML_IQ4_XS, F);
    CpuTensor tg, tu, td;
    tg.type = tu.type = td.type = GGML_IQ4_XS;
    tg.data.resize((size_t)E * F * g_rb);
    tu.data.resize((size_t)E * F * g_rb);
    td.data.resize((size_t)E * D * d_rb);
    uint32_t rs = 0x9E3779B9u;
    auto fill = [&](CpuTensor &t) {
        for (size_t i = 0; i < t.data.size(); i++) {
            rs = rs * 1664525u + 1013904223u;
            t.data[i] = (uint8_t)(rs >> 24);
        }
        for (size_t b = 0; b < t.data.size(); b += sizeof(BlockIQ4_XS)) {
            ((BlockIQ4_XS *)(t.data.data() + b))->d = f32_to_fp16(0.002f);
        }
    };
    fill(tg);
    fill(tu);
    fill(td);
    std::vector<float> xin(D), hb((size_t)K * F), out(D);
    for (uint32_t i = 0; i < D; i++) {
        xin[i] = sinf((float)i * 0.37f);
    }
    uint32_t te[K];
    float tw[K];
    for (uint32_t k = 0; k < K; k++) {
        te[k] = k;
        tw[k] = 1.0f / K;
    }

    BlockQ8_K q8[8], q8p[8];
    quantize_f32_to_q8_k(xin.data(), q8, D);
    q8k_to_iq4_pair_order(q8, q8p, D / 256u);
    const BlockIQ4_XS *r0 = (const BlockIQ4_XS *)tg.data.data();
    const BlockIQ4_XS *rows[4] = {r0, r0 + 8, r0 + 16, r0 + 24};
    float o[4] = {};
    const int KR = 2000;
    t0 = now_ms();
    for (int i = 0; i < KR; i++) {
        dot_iq4_xs_q8kp_avx2<4>(rows, q8p, 8, 0, o);
        sink += o[0];
    }
    double row_ns = (now_ms() - t0) * 1e6 / (KR * 4.0);

    run_moe_cpu_fused(tg, tu, td, te, tw, K, F, D, xin.data(), hb.data(), out.data(), nt);
    t0 = now_ms();
    for (int i = 0; i < 3; i++) {
        run_moe_cpu_fused(tg, tu, td, te, tw, K, F, D, xin.data(), hb.data(), out.data(), nt);
    }
    double moe_ms = (now_ms() - t0) / 3;

    /* Batched CPU GEMM (B=32) vs 32x GEMV (B=1) on IQ4_XS [2048, 2048] */
    const uint32_t BM = 2048u, BK = 2048u, BB = 32u;
    std::vector<float> bx((size_t)BB * BK), by((size_t)BB * BM);
    for (size_t i = 0; i < bx.size(); i++) {
        bx[i] = sinf((float)(i + 1) * 0.013f);
    }
    cpu_gemm_any(tg, 0, BM, BK, bx.data(), BK, by.data(), BM, BB, nt);
    t0 = now_ms();
    for (uint32_t t = 0; t < BB; t++) {
        cpu_gemv_any(tg, 0, BM, BK, bx.data() + (size_t)t * BK, by.data() + (size_t)t * BM, nt);
    }
    double gemv32_ms = now_ms() - t0;
    t0 = now_ms();
    cpu_gemm_any(tg, 0, BM, BK, bx.data(), BK, by.data(), BM, BB, nt);
    double gemm32_ms = now_ms() - t0;
    sink += by[0];

    worker_pool().shutdown();
    printf("petrallm --selftest bench: now_ms %.0f ns (%s), QueryPerformanceCounter %.0f ns, pool "
           "dispatch (%d threads) "
           "hot %.1f us, after 10 ms idle %.1f us, IQ4_XS q8k 4-row kernel %.1f ns/row (D=2048), "
           "MoE layer (13.4 MB, %d threads) %.1f ms, IQ4_XS [2048x2048] B=32 GEMV %.1f ms vs GEMM "
           "%.1f ms (%.2fx)%s\n",
           clk_ns, g_clk.use_tsc ? "TSC" : "QPC", qpc_ns, nt, hot_us, cold_us, row_ns, nt, moe_ms,
           gemv32_ms, gemm32_ms, gemm32_ms > 0.0 ? (gemv32_ms / gemm32_ms) : 0.0,
           sink == 1.2345 ? " " : "");
}
