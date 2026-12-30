/* petrallm_model.inl -- layers and the model.
   Part of petrallm.cpp, which includes it once, inside its namespace. */

/* ------------------------------------------- Layer & Model Container */

struct LayerWeights {
    std::vector<float> attn_norm, ffn_norm;
    std::vector<float> q_norm, k_norm; /* optional Qwen3 per-head QK RMSNorm */
    std::vector<float> bq, bk, bv;
    /* Per-layer GPU residency flags (supports hybrid VRAM + Host RAM for dense & MoE models!) */
    bool attn_on_gpu = false;
    bool ffn_on_gpu = false;
    /* GPU handles & VRAM-resident norms/biases/KV cache (used when attn_on_gpu / ffn_on_gpu) */
    GpuMatrix g_wq, g_wk, g_wv, g_wo, g_wgate, g_wup, g_wdown;
    uint64_t attn_norm_va = 0, ffn_norm_va = 0;
    uint64_t bq_va = 0, bk_va = 0, bv_va = 0;
    uint64_t k_cache_va = 0, v_cache_va = 0;
    /* Compact native-quant CPU weights (used when offloaded to Host RAM, or layer 0 in --verify
     * mode) */
    CpuTensor c_wq, c_wk, c_wv, c_wo, c_wgate, c_wup, c_wdown;
    /* Sparse MoE layer weights (hybrid RX 6900 XT VRAM + compact native-quant Host RAM offload!) */
    bool is_moe = false;
    bool moe_on_gpu = false;
    uint32_t moe_vram_count = 0; /* number of experts [0..E] resident in VRAM */
    bool router_on_gpu = false;
    bool router_has_shexp_row = false;
    bool has_shexp = false;
    uint32_t shexp_ff = 0;
    std::vector<float> moe_router;     /* [n_experts, n_embd] F32 */
    std::vector<float> shexp_gate_inp; /* optional sigmoid gate [n_embd] */
    GpuMatrix g_moe_router;            /* Q8_0 [n_experts (+1 shexp_gate), n_embd] */
    GpuMatrix g_shexp_gate, g_shexp_up, g_shexp_down;
    CpuTensor c_shexp_gate, c_shexp_up, c_shexp_down;
    std::vector<GpuMatrix> g_moe_gate, g_moe_up, g_moe_down;
    GpuMoeStack g_moe_gate_stack, g_moe_up_stack, g_moe_down_stack;
    CpuTensor moe_gate_exps; /* [n_experts, n_ff_exp, n_embd] native quant */
    CpuTensor moe_up_exps;   /* [n_experts, n_ff_exp, n_embd] native quant */
    CpuTensor moe_down_exps; /* [n_experts, n_embd, n_ff_exp] native quant */

    /* Qwen4-Exp: Hyper-Connections + Gated DeltaNet + PLE + QSA Indexer */
    bool is_recr = false;
    bool is_ple = false;
    bool gdn_on_gpu = false;
    bool qsa_kv_on_gpu = false;
    uint64_t qk_norm_va = 0;
    std::vector<float> hc_attn_norm, hc_ffn_norm;
    uint64_t hc_attn_norm_va = 0, hc_ffn_norm_va = 0;
    GpuMatrix g_hc_attn_di, g_hc_attn_up, g_hc_ffn_di, g_hc_ffn_up;
    CpuTensor c_hc_attn_di, c_hc_attn_up, c_hc_ffn_di, c_hc_ffn_up;
    /* Gated DeltaNet (recurrent layers) */
    GpuMatrix g_qkv_gate, g_ssm_ba, g_ssm_out;
    CpuTensor c_qkv_gate, c_ssm_ba, c_ssm_out;
    std::vector<float> ssm_conv1d_w, ssm_dt_bias, ssm_a, ssm_norm;
    std::vector<float> ssm_conv_state; /* [(d_conv-1) * conv_dim] */
    std::vector<float> ssm_state;      /* [H_v * S_v * S_v] */
    uint64_t ssm_conv_w_va = 0, ssm_conv_state_va = 0, ssm_state_va = 0;
    uint64_t ssm_meta_va = 0, ssm_norm_va = 0;
    /* Per-Layer Embedding (PLE, layer 1) */
    bool ple_on_gpu = false;
    GpuMatrix g_ple_key, g_ple_value;
    CpuTensor c_ple_key, c_ple_value;
    std::vector<float> ple_norm_key, ple_norm_query, ple_norm_conv, ple_conv1d_w, ple_conv1d_wt;
    std::vector<float> ple_conv_state; /* [(ple_conv_kernel-1)*ple_ngram_size * hc_dim] */
    /* Optional QSA Indexer (loaded only when n_ctx > indexer_top_k) */
    bool has_indexer = false;
    CpuTensor c_idx_q, c_idx_k;
    std::vector<float> idx_q_norm, idx_k_norm;
    std::vector<float> idx_k_raw;  /* [n_ctx * idx_dim] */
    std::vector<float> idx_k_pool; /* [(n_ctx / kpool) * idx_dim] */
};

struct QwenModel {
    ModelConfig cfg;
    Tokenizer tok;
    PetraGpuEngine gpu;
    bool use_gpu = false;
    bool gpu_full_resident = false;
    bool output_on_gpu = false;
    bool is_qwen4exp = false;
    int n_threads = 4;

    /* Embeddings (compact native-quant CPU lookup: only 1 row read per token!) */
    CpuTensor embd;
    std::vector<float> out_norm;
    uint64_t out_norm_va = 0;
    uint64_t rope_cos_va = 0, rope_sin_va = 0;
    uint32_t v_pad = 0;

    /* Stage 21: Dynamic LFU/recency Hot-Expert VRAM Cache spanning all CPU MoE layers */
    struct MoeCacheSlot {
        GpuMatrix gate, up, down;
        int32_t layer = -1;
        int32_t expert = -1;
        uint64_t last_use = 0;
    };
    struct MoeVramCache {
        std::vector<MoeCacheSlot> slots;
        std::vector<int32_t> slot_of; /* [n_layers * E], -1 if uncached */
        std::vector<uint32_t> freq;   /* [n_layers * E] */
        uint32_t n_layers = 0, E = 0, Fexp = 0, D = 0;
        uint32_t q_gate = 0, q_up = 0, q_down = 0;
        uint64_t clock = 0;
        uint64_t hits = 0, lookups = 0, promotions = 0;
        std::vector<uint32_t> tmp_qs4;
        std::vector<float> tmp_sc;
        bool enabled() const { return !slots.empty(); }
    };
    MoeVramCache moe_cache;

    /* Reset per-request recurrent / conv states while keeping all model weights
       warm in GPU VRAM and host RAM (used by --serve between requests). */
    void reset_recurrent_state()
    {
        for (size_t i = 0; i < layers.size(); i++) {
            auto &L = layers[i];

            if (!L.ssm_conv_state.empty()) {
                std::fill(L.ssm_conv_state.begin(), L.ssm_conv_state.end(), 0.0f);

                if (use_gpu && L.gdn_on_gpu && L.ssm_conv_state_va && !gpu.gpu_err) {
                    gpu.upload_bytes(L.ssm_conv_state_va, L.ssm_conv_state.data(),
                                     (uint64_t)L.ssm_conv_state.size() * 4ull);
                }
            }

            if (!L.ssm_state.empty()) {
                std::fill(L.ssm_state.begin(), L.ssm_state.end(), 0.0f);

                if (use_gpu && L.gdn_on_gpu && L.ssm_state_va && !gpu.gpu_err) {
                    gpu.upload_bytes(L.ssm_state_va, L.ssm_state.data(),
                                     (uint64_t)L.ssm_state.size() * 4ull);
                }
            }

            if (!L.ple_conv_state.empty()) {
                std::fill(L.ple_conv_state.begin(), L.ple_conv_state.end(), 0.0f);
            }
        }
    }

    bool upload_native_into_slot(uint32_t qtype, const uint8_t *raw, uint32_t M, uint32_t K,
                                 GpuMatrix &dst, std::vector<uint32_t> &tmp_qs4,
                                 std::vector<float> &tmp_sc)
    {
        if (qtype == GGML_IQ4_XS) {
            return gpu.upload_iq4xs_matrix((const BlockIQ4_XS *)raw, M, K, dst, tmp_qs4, tmp_sc,
                                           dst.qs4_va, dst.sc_va);
        }

        if (qtype == GGML_IQ4_NL) {
            return gpu.upload_iq4nl_matrix((const BlockIQ4_NL *)raw, M, K, dst, tmp_qs4, tmp_sc,
                                           dst.qs4_va, dst.sc_va);
        }

        if (qtype == GGML_Q4_K) {
            return gpu.upload_q4k_matrix((const BlockQ4_K *)raw, M, K, dst, tmp_qs4, tmp_sc,
                                         dst.qs4_va, dst.sc_va);
        }

        if (qtype == GGML_Q5_K) {
            return gpu.upload_q5k_matrix((const BlockQ5_K *)raw, M, K, dst, tmp_qs4, tmp_sc,
                                         dst.qs4_va, dst.sc_va);
        }

        if (qtype == GGML_Q6_K) {
            return gpu.upload_q6k_matrix((const BlockQ6_K *)raw, M, K, dst, tmp_qs4, tmp_sc,
                                         dst.qs4_va, dst.sc_va);
        }

        if (qtype == GGML_Q4_0) {
            return gpu.upload_q4_matrix((const BlockQ4_0 *)raw, M, K, dst, tmp_qs4, tmp_sc,
                                        dst.qs4_va, dst.sc_va);
        }

        if (qtype == GGML_Q8_0) {
            return gpu.upload_q8_matrix((const BlockQ8_0 *)raw, M, K, dst, tmp_qs4, tmp_sc,
                                        dst.qs4_va, dst.sc_va);
        }

        return false;
    }

    bool promote_moe_cache_expert(uint32_t layer_idx, uint32_t e, const LayerWeights &L)
    {
        if (!moe_cache.enabled() || layer_idx >= moe_cache.n_layers || e >= moe_cache.E) {
            return false;
        }

        size_t key = (size_t)layer_idx * moe_cache.E + e;
        if (moe_cache.slot_of[key] >= 0) {
            return false;
        }

        uint32_t my_freq = moe_cache.freq[key];
        int32_t pick = -1;
        for (size_t s = 0; s < moe_cache.slots.size(); s++) {
            if (moe_cache.slots[s].layer < 0) {
                pick = (int32_t)s;
                break;
            }
        }

        if (pick < 0) {
            if (my_freq < 4u) {
                return false;
            }

            uint64_t best_score = ~0ull;
            for (size_t s = 0; s < moe_cache.slots.size(); s++) {
                const auto &sl = moe_cache.slots[s];

                if (moe_cache.clock - sl.last_use < 8ull) {
                    continue;
                }

                uint32_t vf = moe_cache.freq[(size_t)sl.layer * moe_cache.E + (uint32_t)sl.expert];
                if (vf * 2u >= my_freq) {
                    continue;
                }

                uint64_t sc = ((uint64_t)vf << 32) | sl.last_use;
                if (sc < best_score) {
                    best_score = sc;
                    pick = (int32_t)s;
                }
            }

            if (pick < 0) {
                return false;
            }
        } else if (my_freq < 2u) {
            return false;
        }

        auto &sl = moe_cache.slots[(size_t)pick];
        size_t g_eb =
            CpuTensor::bytes_for(L.moe_gate_exps.type, (size_t)moe_cache.Fexp * moe_cache.D);
        size_t u_eb =
            CpuTensor::bytes_for(L.moe_up_exps.type, (size_t)moe_cache.Fexp * moe_cache.D);

        size_t d_eb =
            CpuTensor::bytes_for(L.moe_down_exps.type, (size_t)moe_cache.D * moe_cache.Fexp);
        if (!g_eb || !u_eb || !d_eb) {
            return false;
        }

        if (!upload_native_into_slot(L.moe_gate_exps.type,
                                     L.moe_gate_exps.data.data() + (size_t)e * g_eb, moe_cache.Fexp,
                                     moe_cache.D, sl.gate, moe_cache.tmp_qs4, moe_cache.tmp_sc) ||
            !upload_native_into_slot(L.moe_up_exps.type,
                                     L.moe_up_exps.data.data() + (size_t)e * u_eb, moe_cache.Fexp,
                                     moe_cache.D, sl.up, moe_cache.tmp_qs4, moe_cache.tmp_sc) ||
            !upload_native_into_slot(
                L.moe_down_exps.type, L.moe_down_exps.data.data() + (size_t)e * d_eb, moe_cache.D,
                moe_cache.Fexp, sl.down, moe_cache.tmp_qs4, moe_cache.tmp_sc)) {
            return false;
        }

        if (sl.layer >= 0 && sl.expert >= 0) {
            moe_cache.slot_of[(size_t)sl.layer * moe_cache.E + (uint32_t)sl.expert] = -1;
        }

        sl.layer = (int32_t)layer_idx;
        sl.expert = (int32_t)e;
        sl.last_use = moe_cache.clock;
        moe_cache.slot_of[key] = pick;
        moe_cache.promotions++;
        return true;
    }

    /* Qwen4-Exp final output Hyper-Connection mixer + streamed NVMe PLE shard reader */
    std::vector<float> out_hc_norm;
    uint64_t out_hc_norm_va = 0;
    uint32_t q4_v_pad = 0;
    uint32_t qsa_gpu_kv_cap = 0;
    uint64_t qsa_rope_cs_va = 0;
    bool qsa_kv_synced_cpu = false;
    GpuMatrix g_out_hc_down, g_out_hc_up;
    CpuTensor c_out_hc_down, c_out_hc_up;
    FileReader ple_reader;
    static constexpr uint64_t PLE_CHUNK_BYTES = 128ull << 20;
    std::vector<uint8_t *> ple_ram_chunks;
    uint64_t ple_ram_bytes = 0;
    uint64_t ple_abs_off = 0;
    uint32_t ple_type = 0;
    size_t ple_row_bytes = 0;
    bool ple_open = false;
    static constexpr uint32_t PLE_CACHE_SIZE = 65536u;
    std::vector<uint64_t> ple_cache_keys;
    std::vector<uint8_t> ple_cache_vals;
    std::vector<int> tok_hist;
    std::vector<float> res_hc;

    ~QwenModel()
    {
        for (uint8_t *p : ple_ram_chunks) {
            if (p) {
                VirtualFree(p, 0, MEM_RELEASE);
            }
        }
        ple_ram_chunks.clear();
        ple_ram_bytes = 0;

        if (ple_open) {
            ple_reader.close();
            ple_open = false;
        }
    }

    /* LM head (output.weight) */
    GpuMatrix g_output;
    CpuTensor c_output;

    std::vector<LayerWeights> layers;

    /* KV cache: FP32 (verify_mode layer 0 only) + dynamic chunked BF16 for CPU attention (256K
     * context ready) */
    std::vector<std::vector<float>> k_cache, v_cache;
    std::vector<std::vector<uint16_t>> k_cache_bf16, v_cache_bf16;
    uint32_t kv_cap_len = 0;
    uint32_t att_heads_stride = 0;
    /* Precomputed RoPE cos/sin tables (extended lazily in 4096-token chunks for 256K context) */
    std::vector<float> rope_cos, rope_sin, rope_inv_freq;
    uint32_t rope_cached_len = 0;

    void ensure_kv_cap(uint32_t need)
    {
        if (need <= kv_cap_len) {
            return;
        }

        uint32_t new_cap = kv_cap_len ? kv_cap_len : 2048u;
        while (new_cap < need) {
            uint32_t next = new_cap + (new_cap < 16384u ? new_cap : 8192u);
            if (next <= new_cap) {
                new_cap = need;
                break;
            }

            new_cap = next;
        }

        if (cfg.n_ctx > 0u && new_cap > cfg.n_ctx) {
            new_cap = cfg.n_ctx;
        }

        if (new_cap < need) {
            new_cap = need;
        }

        if (!gpu_full_resident) {
            if (k_cache_bf16.size() < cfg.n_layers) {
                k_cache_bf16.resize(cfg.n_layers);
                v_cache_bf16.resize(cfg.n_layers);
            }

            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                if (layers[l].is_recr) {
                    continue;
                }

                k_cache_bf16[l].resize((size_t)new_cap * cfg.kv_dim, 0u);
                v_cache_bf16[l].resize((size_t)new_cap * cfg.kv_dim, 0u);

                if (layers[l].has_indexer && cfg.indexer_head_size > 0u) {
                    uint32_t kpool = (l < cfg.compress_ratios.size() && cfg.compress_ratios[l] > 1u)
                                         ? cfg.compress_ratios[l]
                                         : 4u;
                    layers[l].idx_k_raw.resize((size_t)new_cap * cfg.indexer_head_size, 0.0f);
                    layers[l].idx_k_pool.resize(
                        (size_t)(new_cap / kpool + 1u) * cfg.indexer_head_size, 0.0f);
                }
            }
        }

        if (att.size() < new_cap) {
            att.resize(new_cap);
        }

        if (is_qwen4exp) {
            att_heads_stride = new_cap;
            sc_att_heads.resize((size_t)cfg.n_heads * att_heads_stride);

            if (cfg.indexer_head_size && cfg.indexer_n_head) {
                sc_idx_keep.resize(new_cap);
                sc_idx_psc.resize(new_cap);
            }
        }

        kv_cap_len = new_cap;
    }

    void ensure_rope_pos(uint32_t pos)
    {
        if (pos < rope_cached_len) {
            return;
        }

        uint32_t rdim = cfg.rope_dim ? cfg.rope_dim : cfg.head_dim;
        uint32_t half = rdim / 2u;

        uint32_t target = ((pos + 4096u) & ~4095u);
        if (cfg.n_ctx > 0u && target > cfg.n_ctx) {
            target = cfg.n_ctx;
        }

        if (target <= pos) {
            target = pos + 1u;
        }

        rope_cos.resize((size_t)target * half);
        rope_sin.resize((size_t)target * half);
        for (uint32_t p = rope_cached_len; p < target; p++) {
            float *cr = rope_cos.data() + (size_t)p * half;
            float *sr = rope_sin.data() + (size_t)p * half;
            for (uint32_t i = 0; i < half; i++) {
                float ang = (float)p * rope_inv_freq[i];
                cr[i] = cosf(ang);
                sr[i] = sinf(ang);
            }
        }
        rope_cached_len = target;
    }

    /* Working activation buffers (pre-allocated once in load() -> 0 heap allocs per token) */
    std::vector<float> x, xb, xb2, q, k, v, hb, hb2, att, logits;

    /* Pre-allocated Qwen4-Exp / MoE scratch buffers */
    std::vector<float> sc_ple_emb, sc_ple_pk, sc_ple_pv, sc_ple_pq;
    std::vector<float> sc_ple_gated, sc_ple_normed, sc_ple_conv;
    std::vector<int64_t> sc_ple_wctx;
    CpuTensor sc_ple_tmp;
    std::vector<float> sc_hc_xn, sc_hc_lo, sc_hc_gate;
    std::vector<float> sc_gdn_qkvz, sc_gdn_ba, sc_gdn_beta, sc_gdn_g, sc_gdn_conv, sc_gdn_out;
    std::vector<float> sc_q_full, sc_q_gate, sc_idx_q, sc_qkv_pack, sc_att_heads;
    std::vector<uint8_t> sc_idx_keep;
    std::vector<std::pair<float, uint32_t>> sc_idx_psc;
    std::vector<float> sc_moe_r, sc_moe_top_w, sc_moe_outs, sc_moe_eout, sc_moe_hb;
    std::vector<uint32_t> sc_moe_top_e;

    /* Per-phase Qwen4-Exp decode timing breakdown (reset before decode, logged once at end) */
    struct Qwen4Prof {
        double ple_ms = 0, hc_ms = 0, gdn_gpu_ms = 0, gdn_cpu_ms = 0;
        double attn_gpu_ms = 0, attn_cpu_ms = 0;
        double router_ms = 0, moe_gpu_ms = 0, moe_cpu_ms = 0, shexp_ms = 0, lm_ms = 0, io_ms = 0;
        uint32_t toks = 0;
        void reset() { *this = {}; }
    } q4_prof;

    struct Qwen4PfProf {
        double emb_ms = 0, ple_ms = 0, attn_pure_ms = 0, attn_chained_ms = 0, rtr_ms = 0;
        double moe_gpu_ms = 0, moe_cpu_ms = 0, moe_dma_ms = 0, promo_ms = 0, tail_ms = 0;
        uint32_t toks = 0, chunks = 0, attn_pure_cnt = 0, attn_chained_cnt = 0;
        uint64_t gpu_assign = 0, cpu_assign = 0, grp_1tok = 0, grp_multi = 0;
        void reset() { *this = {}; }
    } q4_pf_prof;

    /* Auto-sized VRAM scratch for GPU-resident batched GEMM4 prefill */
    uint32_t prefill_max_B = 0;
    uint64_t pf_x_va = 0, pf_xb_va = 0, pf_q_va = 0, pf_k_va = 0, pf_ff0_va = 0, pf_ff1_va = 0;

    /* Auto-sized VRAM scratch for Qwen4-Exp batched prefill (persistent + phased overlay) */
    uint32_t q4_pf_max_B = 0;
    uint32_t q4_pf_max_slots = 0;
    uint32_t q4_pf_mp_di_max = 0;
    uint32_t q4_pf_mp_r_max = 0;
    uint32_t q4_pf_fsh_max = 0;
    uint32_t q4_pf_mp_qkv_max = 0;
    uint32_t q4_pf_mp_ba_max = 0;
    uint64_t q4_pf_rhc_va = 0, q4_pf_lo_va = 0, q4_pf_xb_va = 0, q4_pf_out_va = 0;
    uint64_t q4_pf_ovr_va = 0, q4_pf_ovr_bytes = 0;
    MoeCpuBatchScratch sc_moe_batch;

    bool load(const char *path, bool force_cpu, bool verify_mode, bool force_hybrid = false,
              uint32_t ctx_override = 0, bool inspect_mode = false, int gpu_layers_override = -1,
              bool stream_ple = false)
    {
        std::vector<FileReader> shards;
        std::unordered_map<std::string, TensorInfo> tensors;
        std::vector<std::string> kv_log;
        double t0 = now_ms();

        if (!open_gguf_shards(path, shards, cfg, tok, tensors, &kv_log)) {
            return false;
        }

        if (ctx_override > 0) {
            cfg.n_ctx = ctx_override;
        } else if (cfg.arch == "qwen4exp") {
            cfg.n_ctx = 16384u;
        }

        auto close_shards = [&]() {
            for (auto &f : shards) {
                f.close();
            }
        };
        bool dumped_inspect = false;
        auto fail_inspect = [&]() -> bool {
            if (!dumped_inspect) {
                dumped_inspect = true;
                dump_gguf_inspect(cfg, tensors, kv_log);
            }

            close_shards();
            return false;
        };
        auto read_tensor = [&](const TensorInfo *ti, uint64_t rel_off, void *dst,
                               size_t n) -> bool {
            if (!ti || ti->shard_idx >= shards.size()) {
                return false;
            }

            return shards[ti->shard_idx].read_at(ti->abs_offset + rel_off, dst, n);
        };

        int phys_cores = 0;

        if (worker_pool().cpu_order.empty()) {
            worker_pool().cpu_order = build_cpu_order(phys_cores);
        } else {
            phys_cores = (int)worker_pool().cpu_order.size();
        }

        unsigned hc = std::thread::hardware_concurrency();
        int def_nt = phys_cores > 0 ? std::min(phys_cores, 12) : (hc ? (int)std::min(hc, 12u) : 4);
        n_threads = g_threads_opt > 0 ? std::min(g_threads_opt, 64) : def_nt;

        log_printf("petrallm: %s (%s) | L=%u D=%u FF=%u H=%u/%u V=%u ctx=%u rope=%.0f\n",
                   cfg.name.empty() ? "GGUF" : cfg.name.c_str(), cfg.arch.c_str(), cfg.n_layers,
                   cfg.n_embd, cfg.n_ff, cfg.n_heads, cfg.n_kv_heads, cfg.vocab_size, cfg.n_ctx,
                   cfg.rope_freq_base);

        if (inspect_mode) {
            dump_gguf_inspect(cfg, tensors, kv_log);
            close_shards();
            return true;
        }

        auto req_tensor = [&](const std::string &name) -> const TensorInfo * {
            auto it = tensors.find(name);
            if (it == tensors.end()) {
                log_printf("petrallm: missing required tensor %s\n", name.c_str());
                return nullptr;
            }

            return &it->second;
        };

        auto opt_tensor = [&](const std::string &name) -> const TensorInfo * {
            auto it = tensors.find(name);
            return it != tensors.end() ? &it->second : nullptr;
        };

        /* Estimate exact VRAM needed for GPU weights (supports automatic Hybrid VRAM+RAM for dense,
         * MoE, and Qwen4-Exp!) */
        auto mat_vram_t = [](const TensorInfo *ti, uint32_t M, uint32_t K) -> uint64_t {
            uint32_t t = ti ? ti->type : GGML_Q8_0;
            uint32_t Mp = (M + 31u) & ~31u;
            uint64_t nb = (uint64_t)(K / 32u);
            uint64_t sc_nb = (t == GGML_IQ4_XS || t == GGML_IQ4_NL || t == GGML_Q8_0)
                                 ? ((nb + 1ull) & ~1ull)
                                 : nb;
            uint64_t qs = ((uint64_t)Mp * nb * PetraGpuEngine::gpu_qs_bpb(t) + 255ull) & ~255ull;
            uint64_t sc = ((uint64_t)Mp * sc_nb * PetraGpuEngine::gpu_sc_bpb(t) + 255ull) & ~255ull;
            return qs + sc;
        };
        auto ti_vram = [&](const TensorInfo *ti) -> uint64_t {
            if (!ti || ti->ndims < 2) {
                return 0ull;
            }

            return mat_vram_t(ti, (uint32_t)ti->dims[1], (uint32_t)ti->dims[0]);
        };
        is_qwen4exp = (cfg.arch == "qwen4exp");
        const TensorInfo *ti_q0 = opt_tensor("blk.0.attn_q.weight");
        const TensorInfo *ti_g0 = opt_tensor("blk.0.ffn_gate.weight");
        const TensorInfo *ti_ge0 = opt_tensor("blk.0.ffn_gate_exps.weight");
        const TensorInfo *ti_de0 = opt_tensor("blk.0.ffn_down_exps.weight");
        const TensorInfo *ti_sg0 = opt_tensor("blk.0.ffn_gate_shexp.weight");
        const TensorInfo *ti_out = opt_tensor("output.weight") ? opt_tensor("output.weight")
                                                               : opt_tensor("token_embd.weight");

        bool is_moe_model = (cfg.n_experts > 0u) || (ti_ge0 != nullptr);
        if (is_moe_model && !cfg.n_experts && ti_ge0 && ti_ge0->ndims == 3) {
            cfg.n_experts = (uint32_t)ti_ge0->dims[2];
        }

        if (is_moe_model && !cfg.n_ff_exp) {
            cfg.n_ff_exp = (ti_ge0 && ti_ge0->ndims >= 2) ? (uint32_t)ti_ge0->dims[1] : cfg.n_ff;
        }

        uint64_t shexp_vram = ti_sg0
                                  ? (mat_vram_t(ti_sg0, (uint32_t)ti_sg0->dims[1], cfg.n_embd) * 2 +
                                     mat_vram_t(ti_sg0, cfg.n_embd, (uint32_t)ti_sg0->dims[1]))
                                  : 0ull;
        uint64_t per_attn_vram = mat_vram_t(ti_q0, cfg.q_dim, cfg.n_embd) +
                                 mat_vram_t(ti_q0, cfg.n_embd, cfg.q_dim) +
                                 mat_vram_t(ti_q0, cfg.kv_dim, cfg.n_embd) * 2 + shexp_vram;
        uint64_t per_dense_ffn_vram = is_moe_model ? 0ull
                                                   : (mat_vram_t(ti_g0, cfg.n_ff, cfg.n_embd) * 2 +
                                                      mat_vram_t(ti_g0, cfg.n_embd, cfg.n_ff));
        uint64_t per_layer_vram = per_attn_vram + per_dense_ffn_vram;
        uint64_t out_vram = mat_vram_t(ti_out, cfg.vocab_size, cfg.n_embd);

        uint64_t kv_vram = is_moe_model
                               ? 0ull
                               : ((uint64_t)cfg.n_layers * 2ull *
                                  (((uint64_t)cfg.n_ctx * cfg.kv_dim * 4ull + 4095ull) & ~4095ull));
        uint64_t rope_vram =
            is_moe_model ? 0ull
                         : (2ull * (((uint64_t)cfg.n_ctx * (cfg.rope_dim / 2u) * 4ull + 4095ull) &
                                    ~4095ull));
        uint64_t norm_bias_vram = (uint64_t)(cfg.n_layers + 1u) * (64ull << 10);

        uint64_t budget = force_cpu ? 0ull : PetraGpuEngine::probe_vram_budget();

        uint32_t n_gpu_attn_layers = 0;
        uint32_t n_gpu_ffn_layers = 0;
        uint32_t n_vram_moe_layers = 0;
        uint32_t partial_moe_count = 0;
        uint32_t moe_cache_slots = 0;
        uint32_t moe_cache_qg = 0, moe_cache_qu = 0, moe_cache_qd = 0;
        output_on_gpu = false;
        bool out_q6_fast = false;
        uint64_t out_q8bf16_vram = 0ull;
        {
            uint32_t Mp_o = (cfg.vocab_size + 31u) & ~31u;
            uint64_t nb_o = (uint64_t)(cfg.n_embd / 32u);
            uint64_t qs_o = ((uint64_t)Mp_o * nb_o * 32ull + 255ull) & ~255ull;
            uint64_t sc_o = ((uint64_t)Mp_o * nb_o * 4ull + 255ull) & ~255ull;
            out_q8bf16_vram = qs_o + sc_o;
        }
        /* Q6_BF16 (the default for a Q6_K head, see use_q6bf16_out) needs no VRAM beyond the native
           Q6_K layout; Q8_BF16 (--lm-head-q8) needs out_q8_extra more. */
        uint64_t out_q8_extra =
            (g_lm_head_q8 && ti_out && ti_out->type == GGML_Q6_K && out_q8bf16_vram > out_vram)
                ? (out_q8bf16_vram - out_vram)
                : 0ull;
        uint64_t total_vram = 0;

        if (!force_cpu && budget > (32ull << 20)) {
            if (is_qwen4exp) {
                /* Exact per-layer VRAM budget for Qwen4-Exp (HC + FP16 GDN state + GPU QSA BF16 KV
                 * + PLE + Shared + MoE) */
                uint32_t want_qsa_kv = 0u;

                if (cfg.head_dim == 256u && cfg.rope_dim == 64u && cfg.n_kv_heads > 0u &&
                    (cfg.kv_dim % 32u == 0u) && ((cfg.n_heads % cfg.n_kv_heads) == 0u) &&
                    ((uint64_t)cfg.q_dim * 4ull <= 65536ull)) {
                    uint32_t km = cfg.n_heads / cfg.n_kv_heads;
                    if (km > 0u && (km & (km - 1u)) == 0u) {
                        /* The GPU attends to every earlier token (as the CPU does after the cache
                           moved to it), also past indexer_top_k; g_qsa_gpu_cap 0 keeps this
                           attention on the CPU. */
                        want_qsa_kv = std::min(cfg.n_ctx, g_qsa_gpu_cap);
                    }
                }

                uint64_t qsa_rope_b =
                    want_qsa_kv ? ((((uint64_t)want_qsa_kv * 64ull * 4ull) + 4095ull) & ~4095ull)
                                : 0ull;
                uint64_t qsa_kv_b =
                    want_qsa_kv ? (2ull * ((((uint64_t)want_qsa_kv * cfg.kv_dim * 2ull) + 4095ull) &
                                           ~4095ull) +
                                   4096ull)
                                : 0ull;

                uint64_t base_out = out_vram + ti_vram(opt_tensor("output_hc_down.weight")) +
                                    ti_vram(opt_tensor("output_hc_up.weight")) + qsa_rope_b +
                                    (64ull << 10);
                uint32_t conv_dim_est = 2u * cfg.ssm_group_count * cfg.ssm_state_size +
                                        cfg.ssm_dt_rank * cfg.ssm_state_size;
                uint64_t gdn_state_b =
                    (uint64_t)cfg.ssm_dt_rank * cfg.ssm_state_size * cfg.ssm_state_size * 2ull +
                    (uint64_t)(cfg.ssm_conv_kernel > 0u ? (2u * cfg.ssm_conv_kernel - 1u) : 7u) *
                        conv_dim_est * 4ull +
                    (64ull << 10);
                std::vector<uint64_t> l_non_moe(cfg.n_layers, 0ull), l_moe(cfg.n_layers, 0ull);
                uint64_t all_non_moe = 0ull;
                for (uint32_t l = 0; l < cfg.n_layers; l++) {
                    char pfx[32];
                    snprintf(pfx, sizeof pfx, "blk.%u.", l);
                    std::string p(pfx);
                    uint64_t nm = ti_vram(opt_tensor(p + "hc_attn_down_inject.weight")) +
                                  ti_vram(opt_tensor(p + "hc_attn_up.weight")) +
                                  ti_vram(opt_tensor(p + "hc_ffn_down_inject.weight")) +
                                  ti_vram(opt_tensor(p + "hc_ffn_up.weight")) +
                                  ti_vram(opt_tensor(p + "ffn_gate_shexp.weight")) +
                                  ti_vram(opt_tensor(p + "ffn_up_shexp.weight")) +
                                  ti_vram(opt_tensor(p + "ffn_down_shexp.weight")) +
                                  ti_vram(opt_tensor(p + "ple_key.weight")) +
                                  ti_vram(opt_tensor(p + "ple_value.weight")) + (128ull << 10);

                    if (opt_tensor(p + "ffn_gate_inp.weight") && cfg.n_experts > 0u) {
                        nm += mat_vram_t(nullptr, cfg.n_experts + 1u, cfg.n_embd);
                    }

                    if (l < cfg.is_recr.size() && cfg.is_recr[l]) {
                        nm += ti_vram(opt_tensor(p + "attn_qkv_gate.weight")) +
                              ti_vram(opt_tensor(p + "ssm_beta_alpha.weight")) +
                              ti_vram(opt_tensor(p + "ssm_out.weight")) + gdn_state_b;
                    } else {
                        nm += ti_vram(opt_tensor(p + "attn_q.weight")) +
                              ti_vram(opt_tensor(p + "attn_k.weight")) +
                              ti_vram(opt_tensor(p + "attn_v.weight")) +
                              ti_vram(opt_tensor(p + "attn_output.weight")) + qsa_kv_b;
                    }

                    l_non_moe[l] = nm;
                    all_non_moe += nm;
                    const TensorInfo *tge = opt_tensor(p + "ffn_gate_exps.weight");
                    const TensorInfo *tue = opt_tensor(p + "ffn_up_exps.weight");

                    const TensorInfo *tde = opt_tensor(p + "ffn_down_exps.weight");
                    if (tge && tue && tde) {
                        l_moe[l] =
                            (uint64_t)cfg.n_experts *
                            (mat_vram_t(tge, (uint32_t)tge->dims[1], (uint32_t)tge->dims[0]) +
                             mat_vram_t(tue, (uint32_t)tue->dims[1], (uint32_t)tue->dims[0]) +
                             mat_vram_t(tde, (uint32_t)tde->dims[1], (uint32_t)tde->dims[0]));
                    }
                }

                uint64_t rem = budget - (24ull << 20);
                if (base_out + all_non_moe <= rem) {
                    output_on_gpu = true;
                    n_gpu_attn_layers = cfg.n_layers;
                    qsa_gpu_kv_cap = want_qsa_kv;
                    rem -= (base_out + all_non_moe);
                    uint64_t moe_used = 0ull;
                    uint32_t max_m = (gpu_layers_override >= 0)
                                         ? std::min(cfg.n_layers, (uint32_t)gpu_layers_override)
                                         : cfg.n_layers;
                    for (uint32_t l = 0; l < max_m; l++) {
                        if (l_moe[l] > 0 && moe_used + l_moe[l] <= rem) {
                            moe_used += l_moe[l];
                            n_vram_moe_layers++;
                        } else {
                            break;
                        }
                    }

                    /* Upgrade Q6_K LM head to lossless Q8_BF16 in leftover VRAM (163 GB/s vs 76
                       GB/s) without sacrificing any full MoE layer or GPU QSA KV cache, then pack
                       partial experts */
                    uint64_t left = (rem > moe_used) ? (rem - moe_used) : 0ull;
                    if (out_q8_extra > 0ull && left >= out_q8_extra) {
                        out_q6_fast = true;
                        base_out += out_q8_extra;
                        rem -= out_q8_extra;
                        left -= out_q8_extra;
                    }

                    /* Reserve headroom for batched Qwen4-Exp prefill scratch (B=128 ~49 MB, B=64
                       ~25 MB, B=32 ~13 MB) from leftover VRAM before filling dynamic MoE cache
                       slots (never displaces full MoE layers). */
                    uint64_t q4_pf_rsv = 0ull;

                    if (left >= (64ull << 20)) {
                        q4_pf_rsv = 54ull << 20;
                    } else if (left >= (32ull << 20)) {
                        q4_pf_rsv = 28ull << 20;
                    } else if (left >= (16ull << 20)) {
                        q4_pf_rsv = 16ull << 20;
                    }

                    left -= q4_pf_rsv;

                    if (gpu_layers_override < 0 && n_vram_moe_layers < max_m &&
                        l_moe[n_vram_moe_layers] > 0 && cfg.n_experts > 1u) {
                        uint64_t per_exp = l_moe[n_vram_moe_layers] / (uint64_t)cfg.n_experts;

                        uint32_t fit_e =
                            per_exp
                                ? (uint32_t)std::min((uint64_t)(cfg.n_experts - 1u), left / per_exp)
                                : 0u;
                        if (fit_e >= 16u) {
                            /* Prefer global Dynamic Hot-Expert VRAM Cache across all CPU MoE layers
                               when all CPU MoE layers share uniform native GPU quant types. */
                            auto is_native_gpu_q = [](uint32_t qt) {
                                return qt == GGML_IQ4_XS || qt == GGML_IQ4_NL || qt == GGML_Q4_K ||
                                       qt == GGML_Q5_K || qt == GGML_Q6_K || qt == GGML_Q4_0 ||
                                       qt == GGML_Q8_0;
                            };
                            bool uniform_cpu_moe = true;
                            uint32_t qg0 = 0, qu0 = 0, qd0 = 0;
                            for (uint32_t lc = n_vram_moe_layers; lc < cfg.n_layers; lc++) {
                                char cpfx[32];
                                snprintf(cpfx, sizeof cpfx, "blk.%u.", lc);
                                std::string cp(cpfx);
                                const TensorInfo *cg = opt_tensor(cp + "ffn_gate_exps.weight");
                                const TensorInfo *cu = opt_tensor(cp + "ffn_up_exps.weight");

                                const TensorInfo *cd = opt_tensor(cp + "ffn_down_exps.weight");
                                if (!cg || !cu || !cd || !is_native_gpu_q(cg->type) ||
                                    !is_native_gpu_q(cu->type) || !is_native_gpu_q(cd->type) ||
                                    cg->dims[1] != cfg.n_ff_exp || cg->dims[0] != cfg.n_embd ||
                                    cu->dims[1] != cfg.n_ff_exp || cu->dims[0] != cfg.n_embd ||
                                    cd->dims[1] != cfg.n_embd || cd->dims[0] != cfg.n_ff_exp) {
                                    uniform_cpu_moe = false;
                                    break;
                                }

                                if (lc == n_vram_moe_layers) {
                                    qg0 = cg->type;
                                    qu0 = cu->type;
                                    qd0 = cd->type;
                                } else if (cg->type != qg0 || cu->type != qu0 || cd->type != qd0) {
                                    uniform_cpu_moe = false;
                                    break;
                                }
                            }

                            if (uniform_cpu_moe) {
                                moe_cache_slots = fit_e;
                                moe_cache_qg = qg0;
                                moe_cache_qu = qu0;
                                moe_cache_qd = qd0;
                            } else {
                                partial_moe_count = fit_e;
                            }

                            moe_used += (uint64_t)fit_e * per_exp;
                        }
                    }

                    total_vram = (24ull << 20) + base_out + all_non_moe + moe_used + q4_pf_rsv;
                } else {
                    qsa_gpu_kv_cap = 0u;

                    if (gpu_layers_override != 0 && base_out <= rem) {
                        output_on_gpu = true;
                        rem -= base_out;
                    }

                    uint64_t used = 0ull;
                    uint32_t max_a = (gpu_layers_override >= 0)
                                         ? std::min(cfg.n_layers, (uint32_t)gpu_layers_override)
                                         : cfg.n_layers;
                    for (uint32_t l = 0; l < max_a; l++) {
                        if (used + l_non_moe[l] <= rem) {
                            used += l_non_moe[l];
                            n_gpu_attn_layers++;
                        } else {
                            break;
                        }
                    }
                    total_vram = (24ull << 20) + (output_on_gpu ? base_out : 0ull) + used;
                }
            } else if (!is_moe_model) {
                uint64_t full_vram = (16ull << 20) + kv_vram + rope_vram + norm_bias_vram +
                                     (uint64_t)cfg.n_layers * per_layer_vram + out_vram;
                uint64_t pf_unit =
                    ((uint64_t)cfg.n_embd * 3ull + cfg.kv_dim + (uint64_t)cfg.n_ff * 2ull) * 4ull;
                uint64_t pf_want = pf_unit * 64ull + (1ull << 20);

                if (gpu_layers_override < 0 && full_vram <= budget) {
                    n_gpu_attn_layers = cfg.n_layers;
                    n_gpu_ffn_layers = cfg.n_layers;
                    output_on_gpu = true;
                    total_vram =
                        (full_vram + pf_want <= budget) ? (full_vram + pf_want) : full_vram;
                } else {
                    /* Automatic Hybrid VRAM + Host RAM dense offload (or explicit -ngl) */
                    uint64_t rem = budget - (16ull << 20);
                    if (gpu_layers_override != 0 && out_vram <= rem) {
                        output_on_gpu = true;
                        rem -= out_vram;
                    }

                    uint32_t fit_l = per_layer_vram ? (uint32_t)std::min((uint64_t)cfg.n_layers,
                                                                         rem / per_layer_vram)
                                                    : 0u;

                    if (gpu_layers_override >= 0) {
                        fit_l = std::min(fit_l, (uint32_t)gpu_layers_override);
                    }

                    n_gpu_attn_layers = fit_l;
                    n_gpu_ffn_layers = fit_l;
                    total_vram = (16ull << 20) + (uint64_t)fit_l * per_layer_vram +
                                 (output_on_gpu ? out_vram : 0ull);
                }
            } else {
                uint64_t rem = budget - (16ull << 20);

                uint64_t all_attn_out = (uint64_t)cfg.n_layers * per_attn_vram + out_vram;
                if (all_attn_out <= rem) {
                    n_gpu_attn_layers = cfg.n_layers;
                    output_on_gpu = true;
                    rem -= all_attn_out;

                    uint64_t per_moe_vram =
                        (ti_ge0 && ti_de0) ? ((uint64_t)cfg.n_experts *
                                              (mat_vram_t(ti_ge0, cfg.n_ff_exp, cfg.n_embd) * 2 +
                                               mat_vram_t(ti_de0, cfg.n_embd, cfg.n_ff_exp)))
                                           : 0ull;
                    if (per_moe_vram > 0) {
                        n_vram_moe_layers =
                            (uint32_t)std::min((uint64_t)cfg.n_layers, rem / per_moe_vram);

                        if (gpu_layers_override >= 0) {
                            n_vram_moe_layers =
                                std::min(n_vram_moe_layers, (uint32_t)gpu_layers_override);
                        }
                    }

                    total_vram =
                        (16ull << 20) + all_attn_out + (uint64_t)n_vram_moe_layers * per_moe_vram;
                } else {
                    if (gpu_layers_override != 0 && out_vram <= rem) {
                        output_on_gpu = true;
                        rem -= out_vram;
                    }

                    n_gpu_attn_layers = per_attn_vram ? (uint32_t)std::min((uint64_t)cfg.n_layers,
                                                                           rem / per_attn_vram)
                                                      : 0u;

                    if (gpu_layers_override >= 0) {
                        n_gpu_attn_layers =
                            std::min(n_gpu_attn_layers, (uint32_t)gpu_layers_override);
                    }

                    n_vram_moe_layers = 0;
                    total_vram = (16ull << 20) + (uint64_t)n_gpu_attn_layers * per_attn_vram +
                                 (output_on_gpu ? out_vram : 0ull);
                }
            }
        }

        bool want_gpu =
            !force_cpu && total_vram > (16ull << 20) && (n_gpu_attn_layers > 0 || output_on_gpu);
        if (want_gpu && gpu.init(total_vram)) {
            use_gpu = true;
            uint32_t vp = (cfg.vocab_size + 4095u) & ~4095u;
            bool has_qk_norm = (opt_tensor("blk.0.attn_q_norm.weight") != nullptr);
            bool all_on_gpu = !is_moe_model && !is_qwen4exp && output_on_gpu &&
                              (n_gpu_attn_layers == cfg.n_layers) &&
                              (n_gpu_ffn_layers == cfg.n_layers);
            gpu_full_resident = !force_hybrid && all_on_gpu && !has_qk_norm && cfg.rope_neox &&
                                cfg.head_dim == 128u && (cfg.q_dim == cfg.n_embd) &&
                                (cfg.n_embd % 128u == 0u) && (cfg.kv_dim % 32u == 0u) &&
                                (cfg.n_ff % 32u == 0u) && (vp <= 524288u) &&
                                (cfg.n_embd <= 16384u) && (cfg.n_ff <= 65536u);
            log_printf("petrallm: GPU LIVE \"%s\" (allocated %llu MB / %llu MB VRAM, mode=%s",
                       gpu.info.name, (unsigned long long)(gpu.arena_size >> 20),
                       (unsigned long long)(gpu.info.vram_size >> 20),
                       gpu_full_resident
                           ? "100%-VRAM-Batched-Fused"
                           : (is_qwen4exp
                                  ? "Qwen4Exp-Hybrid-VRAM+RAM+NVMePLE"
                                  : (is_moe_model ? "Hybrid-MoE-VRAM+RAM"
                                                  : (all_on_gpu ? "Hybrid-GEMV"
                                                                : "Hybrid-Dense-VRAM+RAM"))));

            if (is_moe_model || is_qwen4exp) {
                log_printf(", Attn-VRAM=%u/%u, MoE-VRAM=%u/%u", n_gpu_attn_layers, cfg.n_layers,
                           n_vram_moe_layers, cfg.n_layers);

                if (moe_cache_slots > 0u) {
                    log_printf("+%u-dyn-cache", moe_cache_slots);
                } else if (partial_moe_count > 0u) {
                    log_printf("+%u/%uexp", partial_moe_count, cfg.n_experts);
                }
            } else if (!all_on_gpu) {
                log_printf(", GPU-layers=%u/%u, LM-head=%s", n_gpu_attn_layers, cfg.n_layers,
                           output_on_gpu ? "VRAM" : "RAM");
            }

            log_printf(", boost=%s)\n", (gpu.info.reserved & 1u) ? "ON" : "OFF");
        } else {
            use_gpu = false;
            gpu_full_resident = false;
            output_on_gpu = false;
            n_gpu_attn_layers = 0;
            n_gpu_ffn_layers = 0;
            n_vram_moe_layers = 0;
            partial_moe_count = 0;
            moe_cache_slots = 0;
            log_printf("petrallm: CPU AVX2 backend (%d threads)\n", n_threads);
        }

        auto load_f32 = [&](const TensorInfo *ti, std::vector<float> &dst) -> bool {
            if (!ti) {
                dst.clear();
                return true;
            }

            size_t ne = (size_t)ti->nelements();

            if (ti->type == GGML_F32) {
                dst.resize(ne);
                return read_tensor(ti, 0, dst.data(), ne * 4);
            }

            if (ti->type == GGML_F16 || ti->type == GGML_BF16) {
                std::vector<uint16_t> h(ne);

                if (!read_tensor(ti, 0, h.data(), ne * 2)) {
                    return false;
                }

                dst.resize(ne);

                if (ti->type == GGML_F16) {
                    for (size_t i = 0; i < ne; i++) {
                        dst[i] = fp16_to_f32(h[i]);
                    }
                } else {
                    for (size_t i = 0; i < ne; i++) {
                        dst[i] = bf16_to_f32(h[i]);
                    }
                }

                return true;
            }

            log_printf("petrallm: expected F32/F16/BF16 for %s, got type %u (%s)\n",
                       ti->name.c_str(), ti->type, ggml_type_name(ti->type));
            return false;
        };

        std::vector<BlockQ8_0> raw_tmp;
        std::vector<uint8_t> raw_k_tmp;
        std::vector<uint32_t> tmp_qs4;
        std::vector<float> tmp_sc;

        auto is_supported_quant = [](uint32_t t) -> bool {
            return t == GGML_F32 || t == GGML_F16 || t == GGML_BF16 || t == GGML_Q4_0 ||
                   t == GGML_Q4_1 || t == GGML_Q5_0 || t == GGML_Q5_1 || t == GGML_Q8_0 ||
                   t == GGML_Q2_K || t == GGML_Q3_K || t == GGML_Q4_K || t == GGML_Q5_K ||
                   t == GGML_Q6_K || t == GGML_IQ4_NL || t == GGML_IQ4_XS;
        };

        auto convert_bytes_to_q8 = [&](uint32_t qtype, const uint8_t *src_bytes, size_t n_elems,
                                       std::vector<BlockQ8_0> &dst_q8) -> bool {
            if (n_elems % 32 != 0) {
                return false;
            }

            size_t nb = n_elems / 32;
            dst_q8.resize(nb);

            if (qtype == GGML_Q8_0) {
                memcpy(dst_q8.data(), src_bytes, nb * sizeof(BlockQ8_0));
                return true;
            }

            if (qtype == GGML_Q4_0) {
                const BlockQ4_0 *src = (const BlockQ4_0 *)src_bytes;
                for (size_t b = 0; b < nb; b++) {
                    dst_q8[b].d = src[b].d;
                    for (int j = 0; j < 16; j++) {
                        dst_q8[b].qs[j] = (int8_t)((src[b].qs[j] & 0x0F) - 8);
                        dst_q8[b].qs[j + 16] = (int8_t)((src[b].qs[j] >> 4) - 8);
                    }
                }
                return true;
            }

            if (qtype == GGML_IQ4_NL) {
                const BlockIQ4_NL *src = (const BlockIQ4_NL *)src_bytes;
                for (size_t b = 0; b < nb; b++) {
                    dst_q8[b].d = src[b].d;
                    for (int j = 0; j < 16; j++) {
                        dst_q8[b].qs[j] = kvalues_iq4nl[src[b].qs[j] & 0x0F];
                        dst_q8[b].qs[j + 16] = kvalues_iq4nl[src[b].qs[j] >> 4];
                    }
                }
                return true;
            }

            if (qtype == GGML_F32 || qtype == GGML_F16 || qtype == GGML_BF16 ||
                qtype == GGML_Q4_1 || qtype == GGML_Q5_0 || qtype == GGML_Q5_1) {
                float f32[32];
                for (size_t b = 0; b < nb; b++) {
                    if (qtype == GGML_F32) {
                        memcpy(f32, src_bytes + b * 128, 128);
                    } else if (qtype == GGML_F16) {
                        const uint16_t *h = (const uint16_t *)src_bytes + b * 32;
                        for (int j = 0; j < 32; j++) {
                            f32[j] = fp16_to_f32(h[j]);
                        }
                    } else if (qtype == GGML_BF16) {
                        const uint16_t *h = (const uint16_t *)src_bytes + b * 32;
                        for (int j = 0; j < 32; j++) {
                            f32[j] = bf16_to_f32(h[j]);
                        }
                    } else if (qtype == GGML_Q4_1) {
                        dequant_q4_1_block(((const BlockQ4_1 *)src_bytes)[b], f32);
                    } else if (qtype == GGML_Q5_0) {
                        dequant_q5_0_block(((const BlockQ5_0 *)src_bytes)[b], f32);
                    } else {
                        dequant_q5_1_block(((const BlockQ5_1 *)src_bytes)[b], f32);
                    }

                    quantize_f32_to_q8_0(f32, &dst_q8[b], 32);
                }
                return true;
            }

            if (n_elems % 256 != 0) {
                return false;
            }

            size_t n_super = n_elems / 256;
            size_t blk_sz = (qtype == GGML_Q2_K)     ? sizeof(BlockQ2_K)
                            : (qtype == GGML_Q3_K)   ? sizeof(BlockQ3_K)
                            : (qtype == GGML_Q4_K)   ? sizeof(BlockQ4_K)
                            : (qtype == GGML_Q5_K)   ? sizeof(BlockQ5_K)
                            : (qtype == GGML_IQ4_XS) ? sizeof(BlockIQ4_XS)
                                                     : sizeof(BlockQ6_K);
            float f256[256];
            for (size_t sb = 0; sb < n_super; sb++) {
                const uint8_t *bp = src_bytes + sb * blk_sz;

                if (qtype == GGML_Q2_K) {
                    dequant_q2_k_block(*(const BlockQ2_K *)bp, f256);
                } else if (qtype == GGML_Q3_K) {
                    dequant_q3_k_block(*(const BlockQ3_K *)bp, f256);
                } else if (qtype == GGML_Q4_K) {
                    dequant_q4_k_block(*(const BlockQ4_K *)bp, f256);
                } else if (qtype == GGML_Q5_K) {
                    dequant_q5_k_block(*(const BlockQ5_K *)bp, f256);
                } else if (qtype == GGML_IQ4_XS) {
                    dequant_iq4_xs_block(*(const BlockIQ4_XS *)bp, f256);
                } else {
                    dequant_q6_k_block(*(const BlockQ6_K *)bp, f256);
                }

                quantize_f32_to_q8_0(f256, dst_q8.data() + sb * 8, 256);
            }
            return true;
        };

        auto upload_bytes_to_gpu = [&](uint32_t qtype, const uint8_t *raw, uint32_t M, uint32_t K,
                                       GpuMatrix &gm, uint64_t dst_qs_va = 0,
                                       uint64_t dst_sc_va = 0) -> bool {
            if (qtype == GGML_Q4_0) {
                return gpu.upload_q4_matrix((const BlockQ4_0 *)raw, M, K, gm, tmp_qs4, tmp_sc,
                                            dst_qs_va, dst_sc_va);
            }

            if (qtype == GGML_Q4_K) {
                return gpu.upload_q4k_matrix((const BlockQ4_K *)raw, M, K, gm, tmp_qs4, tmp_sc,
                                             dst_qs_va, dst_sc_va);
            }

            if (qtype == GGML_Q5_K) {
                return gpu.upload_q5k_matrix((const BlockQ5_K *)raw, M, K, gm, tmp_qs4, tmp_sc,
                                             dst_qs_va, dst_sc_va);
            }

            if (qtype == GGML_Q6_K) {
                return gpu.upload_q6k_matrix((const BlockQ6_K *)raw, M, K, gm, tmp_qs4, tmp_sc,
                                             dst_qs_va, dst_sc_va);
            }

            if (qtype == GGML_IQ4_XS) {
                return gpu.upload_iq4xs_matrix((const BlockIQ4_XS *)raw, M, K, gm, tmp_qs4, tmp_sc,
                                               dst_qs_va, dst_sc_va);
            }

            if (qtype == GGML_IQ4_NL) {
                return gpu.upload_iq4nl_matrix((const BlockIQ4_NL *)raw, M, K, gm, tmp_qs4, tmp_sc,
                                               dst_qs_va, dst_sc_va);
            }

            if (qtype == GGML_Q8_0) {
                return gpu.upload_q8_matrix((const BlockQ8_0 *)raw, M, K, gm, tmp_qs4, tmp_sc,
                                            dst_qs_va, dst_sc_va);
            }

            if (!convert_bytes_to_q8(qtype, raw, (size_t)M * K, raw_tmp)) {
                return false;
            }

            return gpu.upload_q8_matrix(raw_tmp.data(), M, K, gm, tmp_qs4, tmp_sc, dst_qs_va,
                                        dst_sc_va);
        };

        /* Load any tensor natively in its exact compact quantized bytes into Host RAM! */
        auto load_cpu_native = [&](const TensorInfo *ti, CpuTensor &dst) -> bool {
            if (!ti || !is_supported_quant(ti->type)) {
                log_printf("petrallm: unsupported quant type %u (%s) for %s\n",
                           ti ? ti->type : 999u, ti ? ggml_type_name(ti->type) : "null",
                           ti ? ti->name.c_str() : "(null)");
                return false;
            }

            size_t nb = (size_t)ti->nbytes();
            if (!nb) {
                return false;
            }

            dst.type = ti->type;
            dst.data.resize(nb);
            return read_tensor(ti, 0, dst.data.data(), nb);
        };

        /* Load 2D weight matrix to GPU VRAM and/or compact native-quant Host RAM */
        auto load_matrix = [&](const TensorInfo *ti, bool on_gpu, GpuMatrix &gm, CpuTensor &cm,
                               bool keep_cpu) -> bool {
            if (!ti || ti->ndims != 2 || !is_supported_quant(ti->type)) {
                log_printf(
                    "petrallm: expected 2D supported quant for %s (got ndims=%u type=%u %s)\n",
                    ti ? ti->name.c_str() : "(null)", ti ? ti->ndims : 0u, ti ? ti->type : 999u,
                    ti ? ggml_type_name(ti->type) : "null");
                return false;
            }

            uint32_t K = (uint32_t)ti->dims[0];
            uint32_t M = (uint32_t)ti->dims[1];

            size_t nb = (size_t)ti->nbytes();
            if (!nb) {
                return false;
            }

            if (!on_gpu || keep_cpu) {
                cm.type = ti->type;
                cm.data.resize(nb);

                if (!read_tensor(ti, 0, cm.data.data(), nb)) {
                    return false;
                }

                if (!on_gpu) {
                    return true;
                }

                return upload_bytes_to_gpu(ti->type, cm.data.data(), M, K, gm);
            }

            raw_k_tmp.resize(nb);

            if (!read_tensor(ti, 0, raw_k_tmp.data(), nb)) {
                return false;
            }

            return upload_bytes_to_gpu(ti->type, raw_k_tmp.data(), M, K, gm);
        };

        /* Load token_embd.weight natively to Host RAM (1 row lookup per token, all 14 quant types,
         * zero bloat!) */
        const TensorInfo *t_emb = req_tensor("token_embd.weight");
        if (!t_emb || !load_cpu_native(t_emb, embd)) {
            return fail_inspect();
        }

        /* Load output norm (or Qwen4-Exp final output Hyper-Connection mixer) + output.weight */
        if (is_qwen4exp) {
            if (!load_f32(req_tensor("output_hc_norm.weight"), out_hc_norm) ||
                !load_matrix(req_tensor("output_hc_down.weight"), output_on_gpu, g_out_hc_down,
                             c_out_hc_down, false) ||
                !load_matrix(req_tensor("output_hc_up.weight"), output_on_gpu, g_out_hc_up,
                             c_out_hc_up, false)) {
                return fail_inspect();
            }

            if (output_on_gpu) {
                if (!gpu.upload_f32_vec(out_hc_norm, out_hc_norm_va)) {
                    return fail_inspect();
                }

                uint32_t vp = (cfg.vocab_size + 4095u) & ~4095u;
                if ((cfg.vocab_size % 32u == 0u) && (cfg.vocab_size >= 131072u) &&
                    (vp <= 524288u)) {
                    q4_v_pad = vp;
                    if (q4_v_pad > cfg.vocab_size) {
                        std::vector<float> pad_neg(q4_v_pad - cfg.vocab_size, -1e30f);

                        if (!gpu.upload_bytes(gpu.y0_va + (uint64_t)cfg.vocab_size * 4ull,
                                              pad_neg.data(), (uint64_t)pad_neg.size() * 4ull)) {
                            return fail_inspect();
                        }
                    }
                }
            }

            /* Record PLE table metadata (loaded into RAM or streamed from shard after layers load)
             */
            const TensorInfo *ti_ple = opt_tensor("per_layer_token_embd.weight");
            if (ti_ple && cfg.ple_head_dim > 0) {
                ple_abs_off = ti_ple->abs_offset;
                ple_type = ti_ple->type;

                ple_row_bytes = CpuTensor::bytes_for(ti_ple->type, cfg.ple_head_dim);
                if (!ple_row_bytes) {
                    return fail_inspect();
                }
            }
        } else {
            if (!load_f32(req_tensor("output_norm.weight"), out_norm)) {
                return fail_inspect();
            }

            if (gpu_full_resident && !gpu.upload_f32_vec(out_norm, out_norm_va)) {
                return fail_inspect();
            }
        }

        const TensorInfo *t_out = opt_tensor("output.weight");
        if (!t_out) {
            t_out = t_emb;
        }

        bool q6k_out_ok = (output_on_gpu && t_out->type == GGML_Q6_K && t_out->ndims >= 2 &&
                           (t_out->dims[0] % 256u == 0u));
        bool use_q6bf16_out = q6k_out_ok && is_qwen4exp && !g_lm_head_q8;
        bool use_q8bf16_out = q6k_out_ok && out_q6_fast && !use_q6bf16_out;
        const char *out_fmt = use_q6bf16_out   ? "Q6_BF16"
                              : use_q8bf16_out ? "Q8_BF16"
                                               : ggml_type_name(t_out->type);
        printf("petrallm: loading output.weight (%llux%llu, %s -> %s %s)...\n",
               (unsigned long long)t_out->dims[1], (unsigned long long)t_out->dims[0],
               ggml_type_name(t_out->type), out_fmt, output_on_gpu ? "VRAM" : "RAM");
        fflush(stdout);

        if (use_q8bf16_out || use_q6bf16_out) {
            uint32_t M_o = (uint32_t)t_out->dims[1], K_o = (uint32_t)t_out->dims[0];
            size_t nb_o = CpuTensor::bytes_for(GGML_Q6_K, (size_t)M_o * K_o);
            raw_k_tmp.resize(nb_o);

            if (!read_tensor(t_out, 0, raw_k_tmp.data(), nb_o) ||
                !gpu.upload_q6k_bf16_matrix((const BlockQ6_K *)raw_k_tmp.data(), M_o, K_o, g_output,
                                            tmp_qs4, tmp_sc, use_q6bf16_out)) {
                return fail_inspect();
            }
        } else {
            if (!load_matrix(t_out, output_on_gpu, g_output, c_output, false)) {
                return fail_inspect();
            }
        }

        /* Upload a 3D MoE expert stack [E, M, K] contiguously into RX 6900 XT VRAM so both
           per-expert GpuMatrix views and 2D indirect GpuMoeStack shaders work with zero overhead!
         */
        auto load_moe_gpu = [&](const TensorInfo *ti, uint32_t E, uint32_t M, uint32_t K,
                                std::vector<GpuMatrix> &out,
                                GpuMoeStack *stack_out = nullptr) -> bool {
            if (!ti || !is_supported_quant(ti->type)) {
                log_printf("petrallm: unsupported MoE quant type %u (%s) for %s\n",
                           ti ? ti->type : 999u, ti ? ggml_type_name(ti->type) : "null",
                           ti ? ti->name.c_str() : "(null)");
                return false;
            }

            out.resize(E);

            size_t exp_b = CpuTensor::bytes_for(ti->type, (size_t)M * K);
            if (!exp_b) {
                return false;
            }

            raw_k_tmp.resize(exp_b);

            uint64_t qs_b = 0, sc_b = 0;
            PetraGpuEngine::gpu_mat_bytes(ti->type, M, K, qs_b, sc_b);
            uint64_t qs_stride = (qs_b + 255ull) & ~255ull;
            uint64_t sc_stride = (sc_b + 255ull) & ~255ull;
            bool use_stack = (stack_out != nullptr) && (E > 0u) &&
                             ((uint64_t)(E - 1u) * qs_stride <= 0xFFFFFFFFull) &&
                             ((uint64_t)(E - 1u) * sc_stride <= 0xFFFFFFFFull);
            uint64_t qs_base = 0, sc_base = 0;

            if (use_stack) {
                qs_base = gpu.bump((uint64_t)E * qs_stride, 256);

                sc_base = gpu.bump((uint64_t)E * sc_stride, 256);
                if (!qs_base || !sc_base) {
                    return false;
                }
            }

            for (uint32_t e = 0; e < E; e++) {
                if (!read_tensor(ti, (uint64_t)e * exp_b, raw_k_tmp.data(), exp_b)) {
                    return false;
                }

                uint64_t dqs = use_stack ? (qs_base + (uint64_t)e * qs_stride) : 0ull;

                uint64_t dsc = use_stack ? (sc_base + (uint64_t)e * sc_stride) : 0ull;
                if (!upload_bytes_to_gpu(ti->type, raw_k_tmp.data(), M, K, out[e], dqs, dsc)) {
                    return false;
                }
            }

            if (stack_out) {
                if (use_stack) {
                    stack_out->qs4_va = qs_base;
                    stack_out->sc_va = sc_base;
                    stack_out->qs_stride = (uint32_t)qs_stride;
                    stack_out->sc_stride = (uint32_t)sc_stride;
                    stack_out->M = M;
                    stack_out->M_pad = (M + 31u) & ~31u;
                    stack_out->K = K;
                    stack_out->qtype = out[0].qtype;
                    stack_out->E = E;
                } else {
                    *stack_out = {};
                }
            }

            return true;
        };

        /* Load transformer layers */
        layers.resize(cfg.n_layers);
        bool first_qsa_saved = false;
        for (uint32_t l = 0; l < cfg.n_layers; l++) {
            char pfx[32];
            snprintf(pfx, sizeof pfx, "blk.%u.", l);
            std::string p(pfx);
            auto &L = layers[l];
            L.attn_on_gpu = (use_gpu && l < n_gpu_attn_layers);
            L.ffn_on_gpu = (use_gpu && l < n_gpu_ffn_layers);
            bool keep_cpu = (verify_mode && l == 0);

            if (is_qwen4exp) {
                L.is_recr = (l < cfg.is_recr.size() && cfg.is_recr[l] != 0);
                L.is_ple = (std::find(cfg.ple_layers.begin(), cfg.ple_layers.end(), l) !=
                            cfg.ple_layers.end());
                uint32_t hc = cfg.hc_count ? cfg.hc_count : 4u;
                uint32_t hc_dim = hc * cfg.n_embd;

                if (!load_f32(req_tensor(p + "hc_attn_norm.weight"), L.hc_attn_norm) ||
                    !load_f32(req_tensor(p + "hc_ffn_norm.weight"), L.hc_ffn_norm) ||
                    !load_matrix(req_tensor(p + "hc_attn_down_inject.weight"), L.attn_on_gpu,
                                 L.g_hc_attn_di, L.c_hc_attn_di, keep_cpu) ||
                    !load_matrix(req_tensor(p + "hc_attn_up.weight"), L.attn_on_gpu, L.g_hc_attn_up,
                                 L.c_hc_attn_up, keep_cpu) ||
                    !load_matrix(req_tensor(p + "hc_ffn_down_inject.weight"), L.attn_on_gpu,
                                 L.g_hc_ffn_di, L.c_hc_ffn_di, false) ||
                    !load_matrix(req_tensor(p + "hc_ffn_up.weight"), L.attn_on_gpu, L.g_hc_ffn_up,
                                 L.c_hc_ffn_up, false)) {
                    return fail_inspect();
                }

                if (L.attn_on_gpu && hc_dim <= 16384u && (cfg.n_embd % 32u == 0u)) {
                    if (!gpu.upload_f32_vec(L.hc_attn_norm, L.hc_attn_norm_va) ||
                        !gpu.upload_f32_vec(L.hc_ffn_norm, L.hc_ffn_norm_va)) {
                        return fail_inspect();
                    }
                }

                if (L.is_ple) {
                    const TensorInfo *t_pk = req_tensor(p + "ple_key.weight");
                    const TensorInfo *t_pv = req_tensor(p + "ple_value.weight");

                    bool can_ple_gpu =
                        L.attn_on_gpu && t_pk && t_pv && t_pk->ndims >= 2 && t_pv->ndims >= 2 &&
                        (t_pk->dims[0] % 32u == 0u) && (t_pv->dims[0] % 32u == 0u) &&
                        (t_pk->dims[0] * 4ull <= 16384ull) && (t_pv->dims[0] * 4ull <= 16384ull) &&
                        ((((uint32_t)t_pk->dims[1] + 31u) & ~31u) * 4ull <= 65536ull) &&
                        ((((uint32_t)t_pv->dims[1] + 31u) & ~31u) * 4ull <= 16384ull);
                    if (can_ple_gpu) {
                        if (!load_matrix(t_pk, true, L.g_ple_key, L.c_ple_key, false) ||
                            !load_matrix(t_pv, true, L.g_ple_value, L.c_ple_value, false)) {
                            return fail_inspect();
                        }

                        L.ple_on_gpu = true;
                    } else {
                        if (!load_cpu_native(t_pk, L.c_ple_key) ||
                            !load_cpu_native(t_pv, L.c_ple_value)) {
                            return fail_inspect();
                        }
                    }

                    if (!load_f32(req_tensor(p + "ple_norm_key.weight"), L.ple_norm_key) ||
                        !load_f32(req_tensor(p + "ple_norm_query.weight"), L.ple_norm_query) ||
                        !load_f32(req_tensor(p + "ple_norm_conv.weight"), L.ple_norm_conv) ||
                        !load_f32(req_tensor(p + "ple_conv1d.weight"), L.ple_conv1d_w)) {
                        return fail_inspect();
                    }

                    uint32_t kern = cfg.ple_conv_kernel;
                    uint32_t hist = (kern - 1u) * cfg.ple_ngram_size;
                    L.ple_conv_state.assign((size_t)hist * hc_dim, 0.0f);
                    L.ple_conv1d_wt.resize((size_t)kern * hc_dim);
                    for (uint32_t c = 0; c < hc_dim; c++) {
                        for (uint32_t k_i = 0; k_i < kern; k_i++) {
                            L.ple_conv1d_wt[(size_t)k_i * hc_dim + c] =
                                L.ple_conv1d_w[(size_t)c * kern + k_i];
                        }
                    }
                }

                if (L.is_recr) {
                    if (!load_matrix(req_tensor(p + "attn_qkv_gate.weight"), L.attn_on_gpu,
                                     L.g_qkv_gate, L.c_qkv_gate, keep_cpu) ||
                        !load_matrix(req_tensor(p + "ssm_beta_alpha.weight"), L.attn_on_gpu,
                                     L.g_ssm_ba, L.c_ssm_ba, keep_cpu) ||
                        !load_matrix(req_tensor(p + "ssm_out.weight"), L.attn_on_gpu, L.g_ssm_out,
                                     L.c_ssm_out, keep_cpu) ||
                        !load_f32(req_tensor(p + "ssm_conv1d.weight"), L.ssm_conv1d_w) ||
                        !load_f32(req_tensor(p + "ssm_dt.bias"), L.ssm_dt_bias) ||
                        !load_f32(req_tensor(p + "ssm_a"), L.ssm_a) ||
                        !load_f32(req_tensor(p + "ssm_norm.weight"), L.ssm_norm)) {
                        return fail_inspect();
                    }

                    uint32_t key_dim = cfg.ssm_group_count * cfg.ssm_state_size;
                    uint32_t val_dim = cfg.ssm_dt_rank * cfg.ssm_state_size;
                    uint32_t conv_dim = 2u * key_dim + val_dim;
                    uint32_t qkvz_dim = conv_dim + val_dim;
                    L.ssm_conv_state.assign((size_t)(cfg.ssm_conv_kernel - 1u) * conv_dim, 0.0f);
                    L.ssm_state.assign(
                        (size_t)cfg.ssm_dt_rank * cfg.ssm_state_size * cfg.ssm_state_size, 0.0f);

                    bool can_gdn_gpu =
                        L.attn_on_gpu && (L.hc_attn_norm_va != 0) && (cfg.ssm_state_size == 128u) &&
                        (cfg.ssm_conv_kernel == 4u) && (cfg.ssm_group_count > 0u) &&
                        ((cfg.ssm_group_count & (cfg.ssm_group_count - 1u)) == 0u) &&
                        (conv_dim % 32u == 0u) && (qkvz_dim <= 16384u) && (val_dim <= 16384u) &&
                        (2u * cfg.ssm_dt_rank <= 1024u) &&
                        (L.ssm_conv1d_w.size() >= (size_t)4u * conv_dim) &&
                        (L.ssm_dt_bias.size() >= cfg.ssm_dt_rank) &&
                        (L.ssm_a.size() >= cfg.ssm_dt_rank) && (L.ssm_norm.size() >= 128u);
                    if (can_gdn_gpu) {
                        std::vector<float> cw_t((size_t)4u * conv_dim);
                        for (uint32_t c = 0; c < conv_dim; c++) {
                            cw_t[(size_t)0u * conv_dim + c] = L.ssm_conv1d_w[(size_t)c * 4u + 0u];
                            cw_t[(size_t)1u * conv_dim + c] = L.ssm_conv1d_w[(size_t)c * 4u + 1u];
                            cw_t[(size_t)2u * conv_dim + c] = L.ssm_conv1d_w[(size_t)c * 4u + 2u];
                            cw_t[(size_t)3u * conv_dim + c] = L.ssm_conv1d_w[(size_t)c * 4u + 3u];
                        }
                        std::vector<float> meta((size_t)2u * cfg.ssm_dt_rank);
                        memcpy(meta.data(), L.ssm_dt_bias.data(), (size_t)cfg.ssm_dt_rank * 4ull);
                        memcpy(meta.data() + cfg.ssm_dt_rank, L.ssm_a.data(),
                               (size_t)cfg.ssm_dt_rank * 4ull);
                        uint64_t ssm_fp16_bytes = (uint64_t)L.ssm_state.size() * 2ull;
                        L.ssm_state_va = gpu.bump(ssm_fp16_bytes, 256);
                        std::vector<uint16_t> ssm_zero(L.ssm_state.size(), 0u);

                        if (!L.ssm_state_va || !gpu.upload_f32_vec(cw_t, L.ssm_conv_w_va) ||
                            !gpu.upload_f32_vec(L.ssm_conv_state, L.ssm_conv_state_va) ||
                            !gpu.upload_bytes(L.ssm_state_va, ssm_zero.data(), ssm_fp16_bytes) ||
                            !gpu.upload_f32_vec(meta, L.ssm_meta_va) ||
                            !gpu.upload_f32_vec(L.ssm_norm, L.ssm_norm_va)) {
                            return fail_inspect();
                        }

                        L.gdn_on_gpu = true;

                        if (!keep_cpu) {
                            L.ssm_conv_state.clear();
                            L.ssm_conv_state.shrink_to_fit();
                            L.ssm_state.clear();
                            L.ssm_state.shrink_to_fit();
                        }
                    }
                } else {
                    bool keep_qsa_cpu = verify_mode && !first_qsa_saved;
                    if (keep_qsa_cpu) {
                        first_qsa_saved = true;
                    }

                    if (!load_f32(req_tensor(p + "attn_q_norm.weight"), L.q_norm) ||
                        !load_f32(req_tensor(p + "attn_k_norm.weight"), L.k_norm) ||
                        !load_matrix(req_tensor(p + "attn_q.weight"), L.attn_on_gpu, L.g_wq, L.c_wq,
                                     keep_qsa_cpu) ||
                        !load_matrix(req_tensor(p + "attn_k.weight"), L.attn_on_gpu, L.g_wk, L.c_wk,
                                     keep_qsa_cpu) ||
                        !load_matrix(req_tensor(p + "attn_v.weight"), L.attn_on_gpu, L.g_wv, L.c_wv,
                                     keep_qsa_cpu) ||
                        !load_matrix(req_tensor(p + "attn_output.weight"), L.attn_on_gpu, L.g_wo,
                                     L.c_wo, keep_qsa_cpu)) {
                        return fail_inspect();
                    }

                    if (L.attn_on_gpu && qsa_gpu_kv_cap > 0u && L.q_norm.size() == 256u &&
                        L.k_norm.size() == 256u && L.g_wk.M_pad == cfg.kv_dim &&
                        L.g_wv.M_pad == cfg.kv_dim) {
                        std::vector<float> qkn(512u);
                        memcpy(qkn.data(), L.q_norm.data(), 256u * 4u);
                        memcpy(qkn.data() + 256u, L.k_norm.data(), 256u * 4u);
                        uint64_t qsa_kv_bytes = (uint64_t)qsa_gpu_kv_cap * cfg.kv_dim * 2ull;
                        L.k_cache_va = gpu.bump(qsa_kv_bytes, 4096);

                        L.v_cache_va = gpu.bump(qsa_kv_bytes, 4096);
                        if (!gpu.upload_f32_vec(qkn, L.qk_norm_va) || !L.k_cache_va ||
                            !L.v_cache_va) {
                            return fail_inspect();
                        }

                        L.qsa_kv_on_gpu = true;
                    }

                    /* Load QSA indexer only when n_ctx exceeds top_k (buffers grown lazily in
                     * ensure_kv_cap) */
                    if (cfg.n_ctx > cfg.indexer_top_k && cfg.indexer_head_size > 0 &&
                        opt_tensor(p + "indexer.q_proj.weight")) {
                        L.has_indexer = true;

                        if (!load_cpu_native(req_tensor(p + "indexer.q_proj.weight"), L.c_idx_q) ||
                            !load_cpu_native(req_tensor(p + "indexer.k_proj.weight"), L.c_idx_k) ||
                            !load_f32(req_tensor(p + "indexer.q_norm.weight"), L.idx_q_norm) ||
                            !load_f32(req_tensor(p + "indexer.k_norm.weight"), L.idx_k_norm)) {
                            return fail_inspect();
                        }

                        /* Convert tiny F16 indexer.k_proj to F32 once at load so decode uses AVX2
                         * dot_f32_2rows */
                        if (L.c_idx_k.type == GGML_F16 && (L.c_idx_k.data.size() & 1u) == 0u) {
                            size_t n_el = L.c_idx_k.data.size() / 2u;
                            RawBuf f32_buf;
                            f32_buf.resize(n_el * 4u);
                            const uint16_t *src16 = (const uint16_t *)L.c_idx_k.data.data();
                            float *dst32 = (float *)f32_buf.data();
                            for (size_t i = 0; i < n_el; i++) {
                                dst32[i] = fp16_to_f32(src16[i]);
                            }
                            L.c_idx_k.type = GGML_F32;
                            L.c_idx_k.data.swap(f32_buf);
                        }
                    }
                }
            } else {
                if (!load_f32(req_tensor(p + "attn_norm.weight"), L.attn_norm) ||
                    !load_f32(req_tensor(p + "ffn_norm.weight"), L.ffn_norm) ||
                    !load_f32(opt_tensor(p + "attn_q_norm.weight"), L.q_norm) ||
                    !load_f32(opt_tensor(p + "attn_k_norm.weight"), L.k_norm) ||
                    !load_f32(opt_tensor(p + "attn_q.bias"), L.bq) ||
                    !load_f32(opt_tensor(p + "attn_k.bias"), L.bk) ||
                    !load_f32(opt_tensor(p + "attn_v.bias"), L.bv)) {
                    return fail_inspect();
                }

                if (gpu_full_resident) {
                    if (!gpu.upload_f32_vec(L.attn_norm, L.attn_norm_va) ||
                        !gpu.upload_f32_vec(L.ffn_norm, L.ffn_norm_va) ||
                        !gpu.upload_f32_vec(L.bq, L.bq_va) || !gpu.upload_f32_vec(L.bk, L.bk_va) ||
                        !gpu.upload_f32_vec(L.bv, L.bv_va)) {
                        return fail_inspect();
                    }
                }

                if (!load_matrix(req_tensor(p + "attn_q.weight"), L.attn_on_gpu, L.g_wq, L.c_wq,
                                 keep_cpu) ||
                    !load_matrix(req_tensor(p + "attn_k.weight"), L.attn_on_gpu, L.g_wk, L.c_wk,
                                 keep_cpu) ||
                    !load_matrix(req_tensor(p + "attn_v.weight"), L.attn_on_gpu, L.g_wv, L.c_wv,
                                 keep_cpu) ||
                    !load_matrix(req_tensor(p + "attn_output.weight"), L.attn_on_gpu, L.g_wo,
                                 L.c_wo, keep_cpu)) {
                    return fail_inspect();
                }
            }

            const TensorInfo *t_rtr = opt_tensor(p + "ffn_gate_inp.weight");
            if (is_moe_model && t_rtr) {
                L.is_moe = true;

                if (!load_f32(t_rtr, L.moe_router)) {
                    return fail_inspect();
                }

                const TensorInfo *t_ge = req_tensor(p + "ffn_gate_exps.weight");
                const TensorInfo *t_ue = req_tensor(p + "ffn_up_exps.weight");
                const TensorInfo *t_de = req_tensor(p + "ffn_down_exps.weight");

                if (use_gpu && l < n_vram_moe_layers) {
                    L.moe_on_gpu = true;
                    L.moe_vram_count = cfg.n_experts;

                    if (!load_moe_gpu(t_ge, cfg.n_experts, cfg.n_ff_exp, cfg.n_embd, L.g_moe_gate,
                                      &L.g_moe_gate_stack) ||
                        !load_moe_gpu(t_ue, cfg.n_experts, cfg.n_ff_exp, cfg.n_embd, L.g_moe_up,
                                      &L.g_moe_up_stack) ||
                        !load_moe_gpu(t_de, cfg.n_experts, cfg.n_embd, cfg.n_ff_exp, L.g_moe_down,
                                      &L.g_moe_down_stack)) {
                        return fail_inspect();
                    }

                    if (keep_cpu && t_ge) {
                        size_t exp0_b =
                            CpuTensor::bytes_for(t_ge->type, (size_t)cfg.n_ff_exp * cfg.n_embd);
                        if (exp0_b) {
                            L.moe_gate_exps.type = t_ge->type;
                            L.moe_gate_exps.data.resize(exp0_b);

                            if (!read_tensor(t_ge, 0, L.moe_gate_exps.data.data(), exp0_b)) {
                                L.moe_gate_exps.data.clear();
                            }
                        }
                    }
                } else {
                    if (use_gpu && l == n_vram_moe_layers && partial_moe_count > 0u) {
                        if (!load_moe_gpu(t_ge, partial_moe_count, cfg.n_ff_exp, cfg.n_embd,
                                          L.g_moe_gate) ||
                            !load_moe_gpu(t_ue, partial_moe_count, cfg.n_ff_exp, cfg.n_embd,
                                          L.g_moe_up) ||
                            !load_moe_gpu(t_de, partial_moe_count, cfg.n_embd, cfg.n_ff_exp,
                                          L.g_moe_down)) {
                            return fail_inspect();
                        }

                        L.moe_vram_count = partial_moe_count;
                    }

                    if (!load_cpu_native(t_ge, L.moe_gate_exps) ||
                        !load_cpu_native(t_ue, L.moe_up_exps) ||
                        !load_cpu_native(t_de, L.moe_down_exps)) {
                        return fail_inspect();
                    }
                }

                const TensorInfo *t_sg = opt_tensor(p + "ffn_gate_shexp.weight");
                if (t_sg) {
                    L.has_shexp = true;
                    L.shexp_ff = (uint32_t)t_sg->dims[1];

                    if (!load_f32(opt_tensor(p + "ffn_gate_inp_shexp.weight"), L.shexp_gate_inp) ||
                        !load_matrix(t_sg, L.attn_on_gpu, L.g_shexp_gate, L.c_shexp_gate, false) ||
                        !load_matrix(req_tensor(p + "ffn_up_shexp.weight"), L.attn_on_gpu,
                                     L.g_shexp_up, L.c_shexp_up, false) ||
                        !load_matrix(req_tensor(p + "ffn_down_shexp.weight"), L.attn_on_gpu,
                                     L.g_shexp_down, L.c_shexp_down, false)) {
                        return fail_inspect();
                    }
                }

                if (is_qwen4exp && L.attn_on_gpu && (cfg.n_embd % 32u == 0u) &&
                    L.moe_router.size() == (size_t)cfg.n_experts * cfg.n_embd) {
                    bool has_sh_gate = (L.has_shexp && L.shexp_gate_inp.size() == cfg.n_embd);
                    uint32_t r_rows = cfg.n_experts + (has_sh_gate ? 1u : 0u);
                    uint32_t r_mp = (r_rows + 31u) & ~31u;

                    uint32_t r_sk = gpu.choose_split_k(r_mp, cfg.n_embd / 32u);
                    if ((uint64_t)r_sk * r_mp * 4ull <= 2048ull * 1024ull &&
                        (uint64_t)r_mp * 4ull <= 256ull * 1024ull) {
                        uint32_t nb_r = cfg.n_embd / 32u;
                        raw_tmp.resize((size_t)r_rows * nb_r);
                        for (uint32_t e = 0; e < cfg.n_experts; e++) {
                            quantize_f32_to_q8_0(L.moe_router.data() + (size_t)e * cfg.n_embd,
                                                 raw_tmp.data() + (size_t)e * nb_r, cfg.n_embd);
                        }

                        if (has_sh_gate) {
                            quantize_f32_to_q8_0(L.shexp_gate_inp.data(),
                                                 raw_tmp.data() + (size_t)cfg.n_experts * nb_r,
                                                 cfg.n_embd);
                        }

                        if (!gpu.upload_q8_matrix(raw_tmp.data(), r_rows, cfg.n_embd,
                                                  L.g_moe_router, tmp_qs4, tmp_sc)) {
                            return fail_inspect();
                        }

                        L.router_on_gpu = true;
                        L.router_has_shexp_row = has_sh_gate;
                    }
                }
            } else {
                if (!load_matrix(req_tensor(p + "ffn_gate.weight"), L.ffn_on_gpu, L.g_wgate,
                                 L.c_wgate, keep_cpu) ||
                    !load_matrix(req_tensor(p + "ffn_up.weight"), L.ffn_on_gpu, L.g_wup, L.c_wup,
                                 keep_cpu) ||
                    !load_matrix(req_tensor(p + "ffn_down.weight"), L.ffn_on_gpu, L.g_wdown,
                                 L.c_wdown, keep_cpu)) {
                    return fail_inspect();
                }
            }

            if (((l + 1) % 5 == 0) || l + 1 == cfg.n_layers) {
                printf("petrallm: loaded %u/%u layers (%.1f s)\n", l + 1, cfg.n_layers,
                       (now_ms() - t0) / 1000.0);
                fflush(stdout);
            }
        }
        /* Free temporary pack buffers before optional RAM PLE load */
        raw_tmp.clear();
        raw_tmp.shrink_to_fit();
        raw_k_tmp.clear();
        raw_k_tmp.shrink_to_fit();
        tmp_qs4.clear();
        tmp_qs4.shrink_to_fit();
        tmp_sc.clear();
        tmp_sc.shrink_to_fit();

        /* Stage 21: Pre-allocate Dynamic Hot-Expert VRAM Cache slots spanning all CPU MoE layers */
        moe_cache = {};

        if (use_gpu && moe_cache_slots > 0u) {
            uint64_t g_qs_b = 0, g_sc_b = 0, u_qs_b = 0, u_sc_b = 0, d_qs_b = 0, d_sc_b = 0;
            PetraGpuEngine::gpu_mat_bytes(moe_cache_qg, cfg.n_ff_exp, cfg.n_embd, g_qs_b, g_sc_b);
            PetraGpuEngine::gpu_mat_bytes(moe_cache_qu, cfg.n_ff_exp, cfg.n_embd, u_qs_b, u_sc_b);
            PetraGpuEngine::gpu_mat_bytes(moe_cache_qd, cfg.n_embd, cfg.n_ff_exp, d_qs_b, d_sc_b);
            uint32_t Fp = (cfg.n_ff_exp + 31u) & ~31u;
            uint32_t Dp = (cfg.n_embd + 31u) & ~31u;
            moe_cache.slots.resize(moe_cache_slots);
            bool alloc_ok = true;
            for (uint32_t s = 0; s < moe_cache_slots; s++) {
                auto &sl = moe_cache.slots[s];
                sl.gate.M = cfg.n_ff_exp;
                sl.gate.M_pad = Fp;
                sl.gate.K = cfg.n_embd;
                sl.gate.qtype = moe_cache_qg;
                sl.up.M = cfg.n_ff_exp;
                sl.up.M_pad = Fp;
                sl.up.K = cfg.n_embd;
                sl.up.qtype = moe_cache_qu;
                sl.down.M = cfg.n_embd;
                sl.down.M_pad = Dp;
                sl.down.K = cfg.n_ff_exp;
                sl.down.qtype = moe_cache_qd;
                sl.gate.qs4_va = gpu.bump(g_qs_b, 256);
                sl.gate.sc_va = gpu.bump(g_sc_b, 256);
                sl.up.qs4_va = gpu.bump(u_qs_b, 256);
                sl.up.sc_va = gpu.bump(u_sc_b, 256);
                sl.down.qs4_va = gpu.bump(d_qs_b, 256);

                sl.down.sc_va = gpu.bump(d_sc_b, 256);
                if (!sl.gate.qs4_va || !sl.gate.sc_va || !sl.up.qs4_va || !sl.up.sc_va ||
                    !sl.down.qs4_va || !sl.down.sc_va) {
                    alloc_ok = false;
                    break;
                }
            }

            if (alloc_ok) {
                moe_cache.n_layers = cfg.n_layers;
                moe_cache.E = cfg.n_experts;
                moe_cache.Fexp = cfg.n_ff_exp;
                moe_cache.D = cfg.n_embd;
                moe_cache.q_gate = moe_cache_qg;
                moe_cache.q_up = moe_cache_qu;
                moe_cache.q_down = moe_cache_qd;
                moe_cache.slot_of.assign((size_t)cfg.n_layers * cfg.n_experts, -1);
                moe_cache.freq.assign((size_t)cfg.n_layers * cfg.n_experts, 0u);
            } else {
                moe_cache.slots.clear();
            }
        }

        if (is_qwen4exp) {
            uint32_t cpu_moe_n = 0;
            uint32_t cg_t = 999u, cu_t = 999u, cd_t = 999u;
            uint32_t gq_t = 999u, go_t = 999u, aq_t = 999u, ao_t = 999u, hd_t = 999u, hu_t = 999u;
            bool ple_gpu = false;
            uint32_t pk_t = 999u, pv_t = 999u;
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                const auto &L = layers[l];

                if (L.is_moe && !L.moe_on_gpu) {
                    cpu_moe_n++;

                    if (cg_t == 999u) {
                        cg_t = L.moe_gate_exps.type;
                        cu_t = L.moe_up_exps.type;
                        cd_t = L.moe_down_exps.type;
                    }
                }

                if (L.is_recr && gq_t == 999u) {
                    gq_t = L.attn_on_gpu ? L.g_qkv_gate.qtype : L.c_qkv_gate.type;
                    go_t = L.attn_on_gpu ? L.g_ssm_out.qtype : L.c_ssm_out.type;
                }

                if (!L.is_recr && aq_t == 999u) {
                    aq_t = L.attn_on_gpu ? L.g_wq.qtype : L.c_wq.type;
                    ao_t = L.attn_on_gpu ? L.g_wo.qtype : L.c_wo.type;
                }

                if (hd_t == 999u) {
                    hd_t = L.attn_on_gpu ? L.g_hc_attn_di.qtype : L.c_hc_attn_di.type;
                    hu_t = L.attn_on_gpu ? L.g_hc_attn_up.qtype : L.c_hc_attn_up.type;
                }

                if (L.is_ple) {
                    ple_gpu = L.ple_on_gpu;
                    pk_t = L.ple_on_gpu ? L.g_ple_key.qtype : L.c_ple_key.type;
                    pv_t = L.ple_on_gpu ? L.g_ple_value.qtype : L.c_ple_value.type;
                }
            }
            log_printf("petrallm: Qwen4Exp layout | CPU-MoE=%u (%s/%s/%s) GDN=%s/%s Attn=%s/%s "
                       "HC=%s/%s PLE-VRAM=%s (%s/%s) LM=%s\n",
                       cpu_moe_n, cg_t == 999u ? "-" : ggml_type_name(cg_t),
                       cu_t == 999u ? "-" : ggml_type_name(cu_t),
                       cd_t == 999u ? "-" : ggml_type_name(cd_t),
                       gq_t == 999u ? "-" : ggml_type_name(gq_t),
                       go_t == 999u ? "-" : ggml_type_name(go_t),
                       aq_t == 999u ? "-" : ggml_type_name(aq_t),
                       ao_t == 999u ? "-" : ggml_type_name(ao_t),
                       hd_t == 999u ? "-" : ggml_type_name(hd_t),
                       hu_t == 999u ? "-" : ggml_type_name(hu_t), ple_gpu ? "yes" : "no",
                       pk_t == 999u ? "-" : ggml_type_name(pk_t),
                       pv_t == 999u ? "-" : ggml_type_name(pv_t), out_fmt);
        }

        /* Transfer PLE shard handle or preload PLE table into Host RAM (128 MB chunks) if >= 8 GB
         * headroom remains */
        if (is_qwen4exp && ple_row_bytes > 0) {
            const TensorInfo *ti_ple = opt_tensor("per_layer_token_embd.weight");
            if (ti_ple && ti_ple->shard_idx < shards.size()) {
                uint64_t ple_nb = ti_ple->nbytes();
                bool loaded_ram = false;

                if (!stream_ple && ple_nb > 0) {
                    MEMORYSTATUSEX ms = {};
                    ms.dwLength = sizeof(ms);

                    if (GlobalMemoryStatusEx(&ms) && ms.ullAvailPhys >= ple_nb + (8ull << 30)) {
                        printf("petrallm: preloading PLE table (%.1f MB) into Host RAM (avail %.1f "
                               "GB)...\n",
                               (double)ple_nb / (1024.0 * 1024.0),
                               (double)ms.ullAvailPhys / (1024.0 * 1024.0 * 1024.0));
                        fflush(stdout);
                        double tple0 = now_ms();
                        auto &sh = shards[ti_ple->shard_idx];
                        bool rd_ok = true;
                        uint64_t nchunks = (ple_nb + PLE_CHUNK_BYTES - 1ull) / PLE_CHUNK_BYTES;
                        ple_ram_chunks.reserve((size_t)nchunks);
                        for (uint64_t ci = 0; ci < nchunks; ci++) {
                            uint64_t c_off = ci * PLE_CHUNK_BYTES;
                            uint64_t c_sz = std::min(PLE_CHUNK_BYTES, ple_nb - c_off);

                            uint8_t *cbuf = (uint8_t *)VirtualAlloc(
                                nullptr, (SIZE_T)c_sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                            if (!cbuf) {
                                rd_ok = false;
                                break;
                            }

                            ple_ram_chunks.push_back(cbuf);
                            const uint64_t rstep = 16ull << 20;
                            for (uint64_t ro = 0; ro < c_sz; ro += rstep) {
                                size_t want = (size_t)std::min(rstep, c_sz - ro);
                                if (!sh.read_unbuffered(ti_ple->abs_offset + c_off + ro, cbuf + ro,
                                                        want)) {
                                    rd_ok = false;
                                    break;
                                }
                            }

                            if (!rd_ok) {
                                break;
                            }
                        }

                        if (rd_ok) {
                            ple_ram_bytes = ple_nb;
                            ple_open = true;
                            loaded_ram = true;
                            log_printf("petrallm: PLE table %s (%.1f MB) loaded into RAM in %.1f s "
                                       "(0 NVMe reads/tok)\n",
                                       ggml_type_name(ti_ple->type),
                                       (double)ple_nb / (1024.0 * 1024.0),
                                       (now_ms() - tple0) / 1000.0);
                        } else {
                            for (uint8_t *p : ple_ram_chunks) {
                                if (p) {
                                    VirtualFree(p, 0, MEM_RELEASE);
                                }
                            }
                            ple_ram_chunks.clear();
                            ple_ram_bytes = 0;
                        }
                    }
                }

                if (!loaded_ram) {
                    ple_reader = std::move(shards[ti_ple->shard_idx]);
                    shards[ti_ple->shard_idx].h = INVALID_HANDLE_VALUE;
                    ple_open = true;
                    log_printf("petrallm: PLE table %s (%.1f MB) streamed on-demand from shard %u "
                               "(0 MB RAM/VRAM)\n",
                               ggml_type_name(ti_ple->type), (double)ple_nb / (1024.0 * 1024.0),
                               ti_ple->shard_idx + 1);
                }
            }
        }

        close_shards();

        uint32_t rdim = cfg.rope_dim ? cfg.rope_dim : cfg.head_dim;
        uint32_t half = rdim / 2;
        rope_inv_freq.resize(half);
        for (uint32_t i = 0; i < half; i++) {
            rope_inv_freq[i] = 1.0f / powf(cfg.rope_freq_base, (float)(2 * i) / (float)rdim);
        }
        rope_cached_len = 0;
        rope_cos.clear();
        rope_sin.clear();

        uint32_t init_rope = gpu_full_resident ? cfg.n_ctx : std::min(cfg.n_ctx, 16384u);
        if (init_rope > 0u) {
            ensure_rope_pos(init_rope - 1u);
        }

        v_pad = (cfg.vocab_size + 4095u) & ~4095u;
        kv_cap_len = 0;

        if (gpu_full_resident) {
            if (!gpu.upload_f32_vec(rope_cos, rope_cos_va) ||
                !gpu.upload_f32_vec(rope_sin, rope_sin_va)) {
                return false;
            }

            uint64_t kv_bytes = (uint64_t)cfg.n_ctx * cfg.kv_dim * 4ull;
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                layers[l].k_cache_va = gpu.bump(kv_bytes, 4096);

                layers[l].v_cache_va = gpu.bump(kv_bytes, 4096);
                if (!layers[l].k_cache_va || !layers[l].v_cache_va) {
                    return false;
                }
            }

            if (v_pad > cfg.vocab_size) {
                std::vector<float> pad_neg(v_pad - cfg.vocab_size, -1e30f);

                if (!gpu.upload_bytes(gpu.y0_va + (uint64_t)cfg.vocab_size * 4ull, pad_neg.data(),
                                      (uint64_t)pad_neg.size() * 4ull)) {
                    return false;
                }
            }

            /* Only allocate CPU KV cache for layer 0 if --verify is requested */
            if (verify_mode) {
                k_cache.resize(1);
                v_cache.resize(1);
                k_cache[0].assign((size_t)cfg.n_ctx * cfg.kv_dim, 0.0f);
                v_cache[0].assign((size_t)cfg.n_ctx * cfg.kv_dim, 0.0f);
            }

            /* Auto-size batched GEMM4 prefill scratch from remaining VRAM arena (never displaces
             * weights) */
            prefill_max_B = 0;
            bool shapes_ok = (cfg.n_ff >= cfg.n_embd) && (cfg.n_layers > 0u);
            for (uint32_t l = 0; l < cfg.n_layers && shapes_ok; l++) {
                const auto &L = layers[l];

                if (L.g_wq.M_pad != cfg.q_dim || L.g_wk.M_pad != cfg.kv_dim ||
                    L.g_wv.M_pad != cfg.kv_dim || L.g_wo.M_pad != cfg.n_embd ||
                    L.g_wgate.M_pad != cfg.n_ff || L.g_wup.M_pad != cfg.n_ff ||
                    L.g_wdown.M_pad != cfg.n_embd) {
                    shapes_ok = false;
                }
            }

            if (shapes_ok && gpu.arena_size > gpu.arena_cur) {
                uint64_t avail = gpu.arena_size - gpu.arena_cur;
                static const uint32_t cands[] = {64u, 32u, 16u, 8u, 4u};
                for (uint32_t B_cand : cands) {
                    auto al4k = [](uint64_t b) { return (b + 4095ull) & ~4095ull; };
                    uint64_t bx = al4k((uint64_t)B_cand * cfg.n_embd * 4ull);
                    uint64_t bq = al4k((uint64_t)B_cand * cfg.q_dim * 4ull);
                    uint64_t bk = al4k((uint64_t)B_cand * cfg.kv_dim * 4ull);
                    uint64_t bff = al4k((uint64_t)B_cand * cfg.n_ff * 4ull);

                    uint64_t need = bx * 2ull + bq + bk + bff * 2ull + 65536ull;
                    if (need <= avail) {
                        pf_x_va = gpu.bump(bx, 4096);
                        pf_xb_va = gpu.bump(bx, 4096);
                        pf_q_va = gpu.bump(bq, 4096);
                        pf_k_va = gpu.bump(bk, 4096);
                        pf_ff0_va = gpu.bump(bff, 4096);

                        pf_ff1_va = gpu.bump(bff, 4096);
                        if (pf_x_va && pf_xb_va && pf_q_va && pf_k_va && pf_ff0_va && pf_ff1_va) {
                            std::vector<float> zbuf((size_t)B_cand * cfg.n_embd, 0.0f);
                            gpu.upload_bytes(pf_x_va, zbuf.data(), (uint64_t)zbuf.size() * 4ull);
                            gpu.upload_bytes(pf_xb_va, zbuf.data(), (uint64_t)zbuf.size() * 4ull);
                            prefill_max_B = B_cand;
                            log_printf("petrallm: GPU batched GEMM4 prefill enabled (max_B=%u, "
                                       "scratch=%.1f MB)\n",
                                       prefill_max_B,
                                       (double)(need - 65536ull) / (1024.0 * 1024.0));
                        }

                        break;
                    }
                }
            }
        } else {
            ensure_kv_cap(std::min(cfg.n_ctx, 2048u));
        }

        if (is_qwen4exp) {
            uint32_t hc = cfg.hc_count ? cfg.hc_count : 4u;
            uint32_t hc_dim = hc * cfg.n_embd;
            uint32_t lr = cfg.hc_low_rank ? cfg.hc_low_rank : 256u;
            res_hc.resize(hc_dim);
            tok_hist.clear();
            tok_hist.reserve(std::min(cfg.n_ctx, 16384u));
            sc_hc_xn.resize(hc_dim);
            sc_hc_lo.resize(lr + hc);
            sc_hc_gate.resize(hc_dim);

            if (ple_open && cfg.ple_ngram_size >= 2u && cfg.ple_heads_per_ngram &&
                cfg.ple_head_dim) {
                uint32_t n_heads = (cfg.ple_ngram_size - 1u) * cfg.ple_heads_per_ngram;
                sc_ple_emb.resize((size_t)n_heads * cfg.ple_head_dim);
                sc_ple_wctx.resize(cfg.ple_ngram_size);
                sc_ple_tmp.type = ple_type;
                sc_ple_tmp.data.resize(ple_row_bytes);
                sc_ple_pk.resize(hc_dim);
                sc_ple_pv.resize(cfg.n_embd);
                sc_ple_pq.resize(hc_dim);
                sc_ple_gated.resize(hc_dim);
                sc_ple_normed.resize(hc_dim);
                sc_ple_conv.resize(hc_dim);

                if (ple_ram_chunks.empty()) {
                    ple_cache_keys.assign(PLE_CACHE_SIZE, 0ull);
                    ple_cache_vals.resize((size_t)PLE_CACHE_SIZE * ple_row_bytes);
                }
            }

            if (cfg.ssm_state_size && cfg.ssm_group_count && cfg.ssm_dt_rank) {
                uint32_t key_dim = cfg.ssm_group_count * cfg.ssm_state_size;
                uint32_t val_dim = cfg.ssm_dt_rank * cfg.ssm_state_size;
                uint32_t conv_dim = 2u * key_dim + val_dim;
                uint32_t qkvz_dim = conv_dim + val_dim;
                sc_gdn_qkvz.resize(qkvz_dim);
                sc_gdn_ba.resize(2u * cfg.ssm_dt_rank);
                sc_gdn_beta.resize(cfg.ssm_dt_rank);
                sc_gdn_g.resize(cfg.ssm_dt_rank);
                sc_gdn_conv.resize(conv_dim);
                sc_gdn_out.resize(val_dim);
            }

            sc_q_full.resize(2u * cfg.q_dim);
            sc_q_gate.resize(cfg.q_dim);
            {
                uint32_t pq = (2u * cfg.q_dim + 31u) & ~31u;
                uint32_t pk = (cfg.kv_dim + 31u) & ~31u;
                sc_qkv_pack.resize((size_t)pq + 2u * pk);
            }

            if (use_gpu && qsa_gpu_kv_cap > 0u && rdim == 64u &&
                rope_cached_len >= qsa_gpu_kv_cap) {
                std::vector<float> qsa_rcs((size_t)qsa_gpu_kv_cap * 64u);
                for (uint32_t p = 0; p < qsa_gpu_kv_cap; p++) {
                    memcpy(qsa_rcs.data() + (size_t)p * 64u, rope_cos.data() + (size_t)p * 32u,
                           32u * 4u);
                    memcpy(qsa_rcs.data() + (size_t)p * 64u + 32u,
                           rope_sin.data() + (size_t)p * 32u, 32u * 4u);
                }

                if (!gpu.upload_f32_vec(qsa_rcs, qsa_rope_cs_va)) {
                    return false;
                }
            }

            if (use_gpu) {
                /* Auto-size batched Qwen4-Exp prefill scratch from remaining VRAM arena */
                q4_pf_max_B = 0;
                uint32_t D = cfg.n_embd;
                uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;
                uint32_t Fexp = cfg.n_ff_exp ? cfg.n_ff_exp : cfg.n_ff;
                uint32_t S_v = cfg.ssm_state_size, H_k = cfg.ssm_group_count, H_v = cfg.ssm_dt_rank;
                uint32_t key_dim = H_k * S_v, val_dim = H_v * S_v,
                         conv_dim = 2u * key_dim + val_dim;
                bool q4_shapes_ok =
                    gpu.live && output_on_gpu && (out_hc_norm_va != 0ull) && (D >= 128u) &&
                    ((D % 128u) == 0u) && (cfg.n_layers > 0u) && (qsa_gpu_kv_cap > 0u) &&
                    (qsa_rope_cs_va != 0ull) && ((uint64_t)cfg.q_dim * 4ull <= 65536ull) &&
                    (cfg.head_dim == 256u) && (S_v == 128u) && (cfg.ssm_conv_kernel == 4u) &&
                    ((conv_dim % 32u) == 0u) && (Fexp > 0u) && ((Fexp % 32u) == 0u) &&
                    (cfg.n_heads > 0u) && (cfg.n_kv_heads > 0u);
                uint32_t mp_di_max = (lr + hc + 31u) & ~31u;
                uint32_t mp_r_max = (cfg.n_experts + 1u + 31u) & ~31u;
                uint32_t fsh_max = Fexp;
                uint32_t mp_qkv_max = (conv_dim + val_dim + 31u) & ~31u;
                uint32_t mp_ba_max = (2u * H_v + 31u) & ~31u;
                for (uint32_t l = 0; l < cfg.n_layers && q4_shapes_ok; l++) {
                    const auto &L = layers[l];

                    if (!L.attn_on_gpu || !L.hc_attn_norm_va || !L.hc_ffn_norm_va) {
                        q4_shapes_ok = false;
                        break;
                    }

                    uint32_t mad = L.g_hc_attn_di.M_pad ? L.g_hc_attn_di.M_pad : L.g_hc_attn_di.M;

                    uint32_t mfd = L.g_hc_ffn_di.M_pad ? L.g_hc_ffn_di.M_pad : L.g_hc_ffn_di.M;
                    if ((mad % 32u) || (mfd % 32u) || L.g_hc_attn_up.M_pad != hc_dim ||
                        L.g_hc_ffn_up.M_pad != hc_dim) {
                        q4_shapes_ok = false;
                        break;
                    }

                    mp_di_max = std::max(mp_di_max, std::max(mad, mfd));

                    if (L.is_recr) {
                        if (!L.gdn_on_gpu || L.g_ssm_out.M_pad != D ||
                            !gpu.gemm4_shader_for(L.g_ssm_ba.qtype)) {
                            q4_shapes_ok = false;
                            break;
                        }

                        uint32_t mq = L.g_qkv_gate.M_pad ? L.g_qkv_gate.M_pad : L.g_qkv_gate.M;

                        uint32_t mb = L.g_ssm_ba.M_pad ? L.g_ssm_ba.M_pad : L.g_ssm_ba.M;
                        if ((mq % 32u) || (mb % 32u)) {
                            q4_shapes_ok = false;
                            break;
                        }

                        mp_qkv_max = std::max(mp_qkv_max, mq);
                        mp_ba_max = std::max(mp_ba_max, mb);
                    } else {
                        uint32_t Mp_q = L.g_wq.M_pad ? L.g_wq.M_pad : L.g_wq.M;
                        uint32_t Mp_k = L.g_wk.M_pad ? L.g_wk.M_pad : L.g_wk.M;
                        uint32_t Mp_v = L.g_wv.M_pad ? L.g_wv.M_pad : L.g_wv.M;
                        uint32_t sk_q = gpu.choose_split_k(Mp_q, L.g_wq.K / 32u, L.g_wq.qtype);
                        bool q_sat = (sk_q == 1u && Mp_q >= 4096u);
                        uint32_t sk_k =
                            q_sat ? 1u : gpu.choose_split_k(Mp_k, L.g_wk.K / 32u, L.g_wk.qtype);
                        uint32_t sk_v =
                            q_sat ? 1u : gpu.choose_split_k(Mp_v, L.g_wv.K / 32u, L.g_wv.qtype);
                        uint64_t pv_off = (((uint64_t)sk_k * Mp_k * 4ull) + 255ull) & ~255ull;

                        bool qkv_fits =
                            ((uint64_t)sk_q * Mp_q * 4ull <= 2048ull * 1024ull) &&
                            (pv_off + (uint64_t)sk_v * Mp_v * 4ull <= 512ull * 1024ull) &&
                            ((uint64_t)(Mp_q + Mp_k + Mp_v) * 4ull <= 256ull * 1024ull);
                        if (!L.qsa_kv_on_gpu || !qkv_fits || L.g_wq.M_pad != 2u * cfg.q_dim ||
                            L.g_wk.M_pad != cfg.kv_dim || L.g_wv.M_pad != cfg.kv_dim ||
                            L.g_wo.M_pad != D) {
                            q4_shapes_ok = false;
                            break;
                        }
                    }

                    if (!L.is_moe || !L.router_on_gpu ||
                        !gpu.gemm4_shader_for(L.g_moe_router.qtype)) {
                        q4_shapes_ok = false;
                        break;
                    }

                    uint32_t mr = L.g_moe_router.M_pad ? L.g_moe_router.M_pad : L.g_moe_router.M;
                    if (mr % 32u) {
                        q4_shapes_ok = false;
                        break;
                    }

                    mp_r_max = std::max(mp_r_max, mr);

                    if (L.is_moe && L.moe_on_gpu) {
                        if (L.g_moe_gate.size() < cfg.n_experts ||
                            L.g_moe_up.size() < cfg.n_experts ||
                            L.g_moe_down.size() < cfg.n_experts || L.g_moe_gate[0].M_pad != Fexp ||
                            L.g_moe_up[0].M_pad != Fexp || L.g_moe_down[0].M_pad != D ||
                            L.g_moe_down[0].K != Fexp) {
                            q4_shapes_ok = false;
                            break;
                        }
                    } else if (L.is_moe && L.moe_vram_count > 0u) {
                        if (L.g_moe_gate.size() < L.moe_vram_count ||
                            L.g_moe_up.size() < L.moe_vram_count ||
                            L.g_moe_down.size() < L.moe_vram_count ||
                            L.g_moe_gate[0].M_pad != Fexp || L.g_moe_up[0].M_pad != Fexp ||
                            L.g_moe_down[0].M_pad != D || L.g_moe_down[0].K != Fexp) {
                            q4_shapes_ok = false;
                            break;
                        }
                    }

                    if (L.is_ple && L.ple_on_gpu &&
                        (L.g_ple_key.M_pad != hc_dim || L.g_ple_value.M_pad != D)) {
                        q4_shapes_ok = false;
                        break;
                    }

                    if (L.has_shexp) {
                        uint32_t fs =
                            L.g_shexp_gate.M_pad ? L.g_shexp_gate.M_pad : L.g_shexp_gate.M;
                        if ((fs % 32u) || L.g_shexp_down.M_pad != D || L.g_shexp_down.K != fs) {
                            q4_shapes_ok = false;
                            break;
                        }

                        fsh_max = std::max(fsh_max, fs);
                    }
                }

                if (q4_shapes_ok && gpu.arena_size > gpu.arena_cur) {
                    uint64_t avail = gpu.arena_size - gpu.arena_cur;
                    uint32_t ple_dim = (uint32_t)sc_ple_emb.size();
                    static const uint32_t cands[] = {128u, 64u, 32u, 16u, 8u, 4u};
                    for (uint32_t B_cand : cands) {
                        auto al4k = [](uint64_t b) { return (b + 4095ull) & ~4095ull; };
                        uint32_t S_max = 2u * B_cand * Kexp;
                        uint64_t b_rhc = al4k((uint64_t)B_cand * hc_dim * 4ull);
                        uint64_t b_lo = al4k((uint64_t)B_cand * mp_di_max * 4ull);
                        uint64_t b_xb = al4k((uint64_t)B_cand * std::max(D, cfg.q_dim) * 4ull);
                        uint64_t b_out = al4k((uint64_t)B_cand * D * 4ull);
                        uint64_t ovr_a = al4k((uint64_t)B_cand * hc_dim * 4ull) * 2ull;
                        uint64_t ovr_b1 = al4k((uint64_t)B_cand * mp_qkv_max * 4ull) +
                                          al4k((uint64_t)B_cand * mp_ba_max * 4ull) +
                                          al4k((uint64_t)B_cand * conv_dim * 4ull) +
                                          al4k((uint64_t)B_cand * val_dim * 4ull);
                        uint64_t ovr_b2 = al4k((uint64_t)B_cand * 2u * cfg.q_dim * 4ull) +
                                          al4k((uint64_t)B_cand * cfg.kv_dim * 8ull);
                        uint64_t ovr_c =
                            al4k((uint64_t)B_cand * mp_r_max * 4ull) +
                            al4k((uint64_t)B_cand * fsh_max * 4ull) * 2ull +
                            al4k((uint64_t)B_cand * D * 4ull) +
                            al4k((uint64_t)S_max * D * 4ull) * 2ull +
                            al4k((uint64_t)S_max * Fexp * 4ull) * 2ull +
                            al4k(((uint64_t)S_max + 2ull * B_cand * Kexp + B_cand) * 4ull +
                                 1024ull);
                        uint64_t ovr_d = ple_dim ? (al4k((uint64_t)B_cand * ple_dim * 4ull) +
                                                    al4k((uint64_t)B_cand * hc_dim * 4ull) +
                                                    al4k((uint64_t)B_cand * D * 4ull))
                                                 : 0ull;
                        uint64_t b_ovr = std::max({ovr_a, ovr_b1, ovr_b2, ovr_c, ovr_d});

                        uint64_t need = b_rhc + b_lo + b_xb + b_out + b_ovr + 65536ull;
                        if (need <= avail) {
                            q4_pf_rhc_va = gpu.bump(b_rhc, 4096);
                            q4_pf_lo_va = gpu.bump(b_lo, 4096);
                            q4_pf_xb_va = gpu.bump(b_xb, 4096);
                            q4_pf_out_va = gpu.bump(b_out, 4096);

                            q4_pf_ovr_va = gpu.bump(b_ovr, 4096);
                            if (q4_pf_rhc_va && q4_pf_lo_va && q4_pf_xb_va && q4_pf_out_va &&
                                q4_pf_ovr_va) {
                                q4_pf_max_B = B_cand;
                                q4_pf_max_slots = S_max;
                                q4_pf_mp_di_max = mp_di_max;
                                q4_pf_mp_r_max = mp_r_max;
                                q4_pf_fsh_max = fsh_max;
                                q4_pf_mp_qkv_max = mp_qkv_max;
                                q4_pf_mp_ba_max = mp_ba_max;
                                q4_pf_ovr_bytes = b_ovr;
                                log_printf("petrallm: Qwen4Exp GPU batched prefill enabled "
                                           "(max_B=%u, scratch=%.1f MB)\n",
                                           q4_pf_max_B,
                                           (double)(need - 65536ull) / (1024.0 * 1024.0));
                            }

                            break;
                        }
                    }
                }

                uint32_t n_gdn_gpu = 0, n_gdn_tot = 0, n_rtr_gpu = 0, n_rtr_tot = 0, n_qsa_gpu = 0,
                         n_qsa_tot = 0;
                for (uint32_t l = 0; l < cfg.n_layers; l++) {
                    if (layers[l].is_recr) {
                        n_gdn_tot++;

                        if (layers[l].gdn_on_gpu) {
                            n_gdn_gpu++;
                        }
                    } else {
                        n_qsa_tot++;

                        if (layers[l].qsa_kv_on_gpu && qsa_rope_cs_va) {
                            n_qsa_gpu++;
                        }
                    }

                    if (layers[l].is_moe) {
                        n_rtr_tot++;

                        if (layers[l].router_on_gpu) {
                            n_rtr_gpu++;
                        }
                    }
                }
                log_printf("petrallm: Qwen4Exp GPU residency: GDN-VRAM=%u/%u (FP16), "
                           "QSA-KV-VRAM=%u/%u (cap=%u), Router-VRAM=%u/%u, KV=BF16-chunked, "
                           "GPU-Argmax=%s, VRAM-used=%llu/%llu MB\n",
                           n_gdn_gpu, n_gdn_tot, n_qsa_gpu, n_qsa_tot, qsa_gpu_kv_cap, n_rtr_gpu,
                           n_rtr_tot, (output_on_gpu && q4_v_pad > 0) ? "on" : "off",
                           (unsigned long long)(gpu.arena_cur >> 20),
                           (unsigned long long)(gpu.arena_size >> 20));
            }

            if (cfg.indexer_head_size && cfg.indexer_n_head) {
                sc_idx_q.resize((size_t)cfg.indexer_n_head * cfg.indexer_head_size);
                sc_idx_keep.resize(kv_cap_len);
                sc_idx_psc.resize(kv_cap_len);
            }
        }

        if (cfg.n_experts > 0) {
            uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;

            uint32_t Fexp = cfg.n_ff_exp ? cfg.n_ff_exp : cfg.n_ff;
            if (!Fexp) {
                Fexp = cfg.n_embd;
            }

            sc_moe_r.resize(cfg.n_experts + 1u);
            sc_moe_top_e.resize(Kexp);
            sc_moe_top_w.resize(Kexp);
            sc_moe_outs.resize((size_t)(Kexp + 1u) * cfg.n_embd);
            sc_moe_eout.resize(cfg.n_embd);
            sc_moe_hb.resize((size_t)Kexp * Fexp);
        }

        /* Warm persistent worker pool once at load time (zero per-token thread creation). */
        if (n_threads > 1) {
            worker_pool().ensure(n_threads);
        }

        x.resize(cfg.n_embd);
        xb.resize(std::max(cfg.n_embd, cfg.q_dim));
        xb2.resize(cfg.n_embd);
        q.resize(cfg.q_dim);
        k.resize(cfg.kv_dim);
        v.resize(cfg.kv_dim);

        uint32_t ff_max = std::max(cfg.n_ff, cfg.n_ff_exp);
        if (!ff_max) {
            ff_max = cfg.n_embd;
        }

        hb.resize(ff_max);
        hb2.resize(ff_max);

        if (att.size() < std::min(cfg.n_ctx, 2048u)) {
            att.resize(std::min(cfg.n_ctx, 2048u));
        }

        logits.resize(cfg.vocab_size);
        return true;
    }

    void dequant_embd_row(int token, float *dst) const
    {
        embd.dequant_row((size_t)token, cfg.n_embd, dst);
    }

    /* Record 1 complete transformer layer into gpu.batch (100% VRAM-resident, Stage 6 Ultra-Fused!)
       - Q/K/V bias fused into splitk_reduce_bias (V writes straight into v_cache[pos]: -84 add, -28
       copy, -28 barriers/tok!)
       - Wo & Wdown splitk_reduce fused into splitk_add_rmsnorm (-56 reduce, -56 barriers/tok!) */
    void rec_gpu_layer(uint32_t l, uint32_t pos, bool xb_ready, uint64_t next_norm_va)
    {
        const auto &L = layers[l];
        uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
        float inv_sqrt_hd = 1.0f / sqrtf((float)cfg.head_dim);
        uint64_t kv_off = (uint64_t)pos * (uint64_t)cfg.kv_dim * 4ull;

        /* 1. Attention RMSNorm: x_va -> xb_va (already done by previous layer's fused
         * splitk_add_rmsnorm if xb_ready!) */
        if (!xb_ready) {
            gpu.rec_rmsnorm(gpu.x_va, L.attn_norm_va, gpu.xb_va, cfg.n_embd, cfg.rms_eps, false);
        }

        /* 2. Concurrent Q, K, V GEMV -> partials (or direct if sk==1) */
        uint32_t sk0 = gpu.choose_split_k(L.g_wq.M, L.g_wq.K / 32u, L.g_wq.qtype);
        uint32_t sk1 = gpu.choose_split_k(L.g_wk.M, L.g_wk.K / 32u, L.g_wk.qtype);
        uint32_t sk2 = gpu.choose_split_k(L.g_wv.M, L.g_wv.K / 32u, L.g_wv.qtype);
        uint64_t p0_va = gpu.y0_va;
        uint64_t p1_va = gpu.y1_va;
        uint64_t p2_va = gpu.y1_va + (((uint64_t)sk1 * L.g_wk.M * 4ull + 255ull) & ~255ull);
        uint64_t v_dst = L.v_cache_va + kv_off;

        gpu.rec_gemv(L.g_wq, gpu.xb_va, sk0 > 1u ? p0_va : gpu.q_va, sk0, true);
        gpu.rec_gemv(L.g_wk, gpu.xb_va, sk1 > 1u ? p1_va : gpu.k_va, sk1, false);
        gpu.rec_gemv(L.g_wv, gpu.xb_va, sk2 > 1u ? p2_va : v_dst, sk2, false);

        /* 3. Fused Split-K Reduce + Bias (and V writes directly into v_cache[pos]!) */
        bool need_b0 = (L.bq_va != 0 && sk0 <= 1u);
        bool need_b1 = (L.bk_va != 0 && sk1 <= 1u);
        bool need_b2 = (L.bv_va != 0 && sk2 <= 1u);

        if (sk0 > 1u || sk1 > 1u || sk2 > 1u) {
            bool first_bar = true;

            if (sk0 > 1u) {
                if (L.bq_va) {
                    gpu.rec_splitk_reduce_bias(p0_va, gpu.q_va, L.bq_va, cfg.n_embd, sk0,
                                               first_bar);
                } else {
                    gpu.rec_splitk_reduce(p0_va, gpu.q_va, cfg.n_embd, sk0, first_bar);
                }

                first_bar = false;
            }

            if (sk1 > 1u) {
                if (L.bk_va) {
                    gpu.rec_splitk_reduce_bias(p1_va, gpu.k_va, L.bk_va, cfg.kv_dim, sk1,
                                               first_bar);
                } else {
                    gpu.rec_splitk_reduce(p1_va, gpu.k_va, cfg.kv_dim, sk1, first_bar);
                }

                first_bar = false;
            }

            if (sk2 > 1u) {
                if (L.bv_va) {
                    gpu.rec_splitk_reduce_bias(p2_va, v_dst, L.bv_va, cfg.kv_dim, sk2, first_bar);
                } else {
                    gpu.rec_splitk_reduce(p2_va, v_dst, cfg.kv_dim, sk2, first_bar);
                }
            }
        }

        if (need_b0 || need_b1 || need_b2) {
            bool first_bar = true;

            if (need_b0) {
                gpu.rec_add(gpu.q_va, L.bq_va, cfg.n_embd, first_bar);
                first_bar = false;
            }

            if (need_b1) {
                gpu.rec_add(gpu.k_va, L.bk_va, cfg.kv_dim, first_bar);
                first_bar = false;
            }

            if (need_b2) {
                gpu.rec_add(v_dst, L.bv_va, cfg.kv_dim, first_bar);
            }
        }

        /* 4. Concurrent: RoPE Q in-place + Fused RoPE K straight into k_cache[pos]! (V already in
         * v_cache[pos]!) */
        uint64_t rc_va = rope_cos_va + (uint64_t)pos * (cfg.head_dim / 2u) * 4ull;
        uint64_t rs_va = rope_sin_va + (uint64_t)pos * (cfg.head_dim / 2u) * 4ull;
        gpu.rec_rope_neox(gpu.q_va, gpu.q_va, rc_va, rs_va, cfg.n_heads, cfg.head_dim, true);
        gpu.rec_rope_neox(gpu.k_va, L.k_cache_va + kv_off, rc_va, rs_va, cfg.n_kv_heads,
                          cfg.head_dim, false);

        /* 5. Flash-GQA Attention -> xb_va */
        gpu.rec_flash_gqa(gpu.q_va, L.k_cache_va, L.v_cache_va, gpu.xb_va, pos + 1u, cfg.kv_dim,
                          cfg.n_kv_heads, kv_mul, inv_sqrt_hd, true);

        /* 6. Output projection Wo + FUSED Split-K Reduce + Residual Add + FFN RMSNorm! */
        uint32_t sk_o = gpu.choose_split_k(L.g_wo.M, L.g_wo.K / 32u, L.g_wo.qtype);
        gpu.rec_gemv(L.g_wo, gpu.xb_va, gpu.y1_va, sk_o, true);

        if (sk_o > 1u) {
            gpu.rec_splitk_add_rmsnorm(gpu.x_va, gpu.y1_va, L.ffn_norm_va, gpu.xb_va, cfg.n_embd,
                                       cfg.rms_eps, sk_o, true);
        } else {
            gpu.rec_add_rmsnorm(gpu.x_va, gpu.y1_va, L.ffn_norm_va, gpu.xb_va, cfg.n_embd,
                                cfg.rms_eps, true);
        }

        /* 7. FFN Gate & Up + SwiGLU + Down + FUSED Split-K Reduce + Residual Add + Next RMSNorm! */
        gpu.rec_gemv(L.g_wgate, gpu.xb_va, gpu.y0_va, 1u, true);
        gpu.rec_gemv(L.g_wup, gpu.xb_va, gpu.y1_va, 1u, false);
        gpu.rec_swiglu(gpu.y0_va, gpu.y1_va, cfg.n_ff, true);
        uint32_t sk_down = gpu.choose_split_k(L.g_wdown.M, L.g_wdown.K / 32u, L.g_wdown.qtype);
        gpu.rec_gemv(L.g_wdown, gpu.y0_va, gpu.y1_va, sk_down, true);

        if (next_norm_va) {
            if (sk_down > 1u) {
                gpu.rec_splitk_add_rmsnorm(gpu.x_va, gpu.y1_va, next_norm_va, gpu.xb_va, cfg.n_embd,
                                           cfg.rms_eps, sk_down, true);
            } else {
                gpu.rec_add_rmsnorm(gpu.x_va, gpu.y1_va, next_norm_va, gpu.xb_va, cfg.n_embd,
                                    cfg.rms_eps, true);
            }
        } else {
            if (sk_down > 1u) {
                gpu.rec_splitk_reduce_bias(gpu.y1_va, gpu.x_va, gpu.x_va, cfg.n_embd, sk_down,
                                           true);
            } else {
                gpu.rec_add(gpu.x_va, gpu.y1_va, cfg.n_embd, true);
            }
        }
    }

    /* Per-phase RX 6900 XT silicon micro-profiler (--profile) */
    void profile_gpu_phases()
    {
        if (!gpu_full_resident) {
            log_printf("petrallm: --profile requires 100%%-VRAM-resident mode\n");
            return;
        }

        dequant_embd_row(cfg.im_start_id >= 0 ? cfg.im_start_id : 1, x.data());

        if (!gpu.upload_bytes(gpu.x_va, x.data(), (uint64_t)cfg.n_embd * 4ull)) {
            return;
        }

        const uint32_t pos = 48u;
        const uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
        const float inv_sqrt_hd = 1.0f / sqrtf((float)cfg.head_dim);
        uint64_t kv_off = (uint64_t)pos * (uint64_t)cfg.kv_dim * 4ull;
        uint64_t rc_va = rope_cos_va + (uint64_t)pos * (cfg.head_dim / 2u) * 4ull;
        uint64_t rs_va = rope_sin_va + (uint64_t)pos * (cfg.head_dim / 2u) * 4ull;

        /* Warmup 1 full token */
        int dummy_tok = 0;
        forward_gpu_resident(1, pos, true, true, &dummy_tok);

        if (gpu.gpu_err) {
            return;
        }

        const int ITERS = 4;
        double t_qkv = 0, t_attn = 0, t_wo = 0, t_ffn_gu = 0, t_ffn_dn = 0, t_lm = 0, t_am = 0,
               t_full = 0;
        for (int it = 0; it < ITERS; it++) {
            /* 1. 28x QKV + ReduceBias */
            gpu.batch_begin();
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                const auto &L = layers[l];
                uint32_t sk0 = gpu.choose_split_k(L.g_wq.M, L.g_wq.K / 32u, L.g_wq.qtype);
                uint32_t sk1 = gpu.choose_split_k(L.g_wk.M, L.g_wk.K / 32u, L.g_wk.qtype);
                uint32_t sk2 = gpu.choose_split_k(L.g_wv.M, L.g_wv.K / 32u, L.g_wv.qtype);
                uint64_t p2_va = gpu.y1_va + (((uint64_t)sk1 * L.g_wk.M * 4ull + 255ull) & ~255ull);
                gpu.rec_gemv(L.g_wq, gpu.xb_va, gpu.y0_va, sk0, l > 0);
                gpu.rec_gemv(L.g_wk, gpu.xb_va, gpu.y1_va, sk1, false);
                gpu.rec_gemv(L.g_wv, gpu.xb_va, p2_va, sk2, false);
                gpu.rec_splitk_reduce_bias(gpu.y0_va, gpu.q_va, L.bq_va ? L.bq_va : gpu.q_va,
                                           cfg.n_embd, sk0, true);
                gpu.rec_splitk_reduce_bias(gpu.y1_va, gpu.k_va, L.bk_va ? L.bk_va : gpu.k_va,
                                           cfg.kv_dim, sk1, false);
                gpu.rec_splitk_reduce_bias(p2_va, L.v_cache_va + kv_off,
                                           L.bv_va ? L.bv_va : gpu.v_va, cfg.kv_dim, sk2, false);
            }
            double s = now_ms();

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            t_qkv += now_ms() - s;

            /* 2. 28x RoPE + FlashGQA (seq=49) */
            gpu.batch_begin();
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                const auto &L = layers[l];
                gpu.rec_rope_neox(gpu.q_va, gpu.q_va, rc_va, rs_va, cfg.n_heads, cfg.head_dim,
                                  l > 0);
                gpu.rec_rope_neox(gpu.k_va, L.k_cache_va + kv_off, rc_va, rs_va, cfg.n_kv_heads,
                                  cfg.head_dim, false);
                gpu.rec_flash_gqa(gpu.q_va, L.k_cache_va, L.v_cache_va, gpu.xb_va, pos + 1u,
                                  cfg.kv_dim, cfg.n_kv_heads, kv_mul, inv_sqrt_hd, true);
            }
            s = now_ms();

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            t_attn += now_ms() - s;

            /* 3. 28x Wo + Fused SplitK-Add-RMSNorm */
            gpu.batch_begin();
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                const auto &L = layers[l];
                uint32_t sk_o = gpu.choose_split_k(L.g_wo.M, L.g_wo.K / 32u, L.g_wo.qtype);
                gpu.rec_gemv(L.g_wo, gpu.xb_va, gpu.y1_va, sk_o, l > 0);
                gpu.rec_splitk_add_rmsnorm(gpu.x_va, gpu.y1_va, L.ffn_norm_va, gpu.xb_va,
                                           cfg.n_embd, cfg.rms_eps, sk_o, true);
            }
            s = now_ms();

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            t_wo += now_ms() - s;

            /* 4. 28x FFN Gate + Up + SwiGLU */
            gpu.batch_begin();
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                const auto &L = layers[l];
                gpu.rec_gemv(L.g_wgate, gpu.xb_va, gpu.y0_va, 1u, l > 0);
                gpu.rec_gemv(L.g_wup, gpu.xb_va, gpu.y1_va, 1u, false);
                gpu.rec_swiglu(gpu.y0_va, gpu.y1_va, cfg.n_ff, true);
            }
            s = now_ms();

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            t_ffn_gu += now_ms() - s;

            /* 5. 28x FFN Down + Fused SplitK-Add-RMSNorm */
            gpu.batch_begin();
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                const auto &L = layers[l];
                uint32_t sk_d = gpu.choose_split_k(L.g_wdown.M, L.g_wdown.K / 32u, L.g_wdown.qtype);
                gpu.rec_gemv(L.g_wdown, gpu.y0_va, gpu.y1_va, sk_d, l > 0);
                gpu.rec_splitk_add_rmsnorm(gpu.x_va, gpu.y1_va, L.attn_norm_va, gpu.xb_va,
                                           cfg.n_embd, cfg.rms_eps, sk_d, true);
            }
            s = now_ms();

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            t_ffn_dn += now_ms() - s;

            /* 6. LM-head GEMV */
            gpu.batch_begin();
            gpu.rec_gemv(g_output, gpu.xb_va, gpu.y0_va, 1u, false);
            s = now_ms();

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            t_lm += now_ms() - s;

            /* 7. 2-Stage Parallel Argmax */
            gpu.batch_begin();
            gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, v_pad, false);
            s = now_ms();

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            t_am += now_ms() - s;

            /* 8. Full 28-layer + LM + Argmax 1-Batch */
            s = now_ms();
            gpu.batch_begin();
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                uint64_t next_norm =
                    (l + 1u < cfg.n_layers) ? layers[l + 1u].attn_norm_va : out_norm_va;
                rec_gpu_layer(l, pos, l > 0u, next_norm);
            }
            gpu.rec_gemv(g_output, gpu.xb_va, gpu.y0_va, 1u, true);
            gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, v_pad, true);

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            t_full += prof_now_ms() - s;
        }
        double inv = 1.0 / (double)ITERS;
        log_printf(
            "petrallm: --profile (ms/tok, avg of %d): QKV=%.2f RoPE+GQA=%.2f Wo+Norm=%.2f "
            "FFN_GU=%.2f FFN_Dn+Norm=%.2f LM=%.2f Argmax=%.2f | 1-Batch=%.2f ms (%.1f tok/s)\n",
            ITERS, t_qkv * inv, t_attn * inv, t_wo * inv, t_ffn_gu * inv, t_ffn_dn * inv,
            t_lm * inv, t_am * inv, t_full * inv, t_full > 0 ? (1000.0 / (t_full * inv)) : 0.0);
    }

    /* 100% GPU-resident 28-layer token forward: ONE batch submission, ONE fence, 4-byte greedy
     * download! */
    const float *forward_gpu_resident(int token, uint32_t pos, bool compute_logits,
                                      bool greedy_argmax, int *out_tok)
    {
        if (gpu.gpu_err) {
            if (out_tok) {
                *out_tok = -1;
            }

            return nullptr;
        }

        dequant_embd_row(token, x.data());
        double t0 = prof_now_ms();

        if (!gpu.upload_bytes(gpu.x_va, x.data(), (uint64_t)cfg.n_embd * 4ull)) {
            if (out_tok) {
                *out_tok = -1;
            }

            return nullptr;
        }

        double t1 = prof_now_ms();

        gpu.batch_begin();
        for (uint32_t l = 0; l < cfg.n_layers; l++) {
            uint64_t next_norm = (l + 1u < cfg.n_layers) ? layers[l + 1u].attn_norm_va
                                                         : (compute_logits ? out_norm_va : 0ull);
            rec_gpu_layer(l, pos, l > 0u, next_norm);
        }

        if (compute_logits) {
            /* xb_va already contains rmsnorm(x, out_norm) from the last layer's fused add_rmsnorm!
             */
            if (!(greedy_argmax && g_lm_fused_argmax &&
                  gpu.rec_lm_head_argmax(g_output, gpu.xb_va, gpu.argmax_va, true))) {
                gpu.rec_gemv(g_output, gpu.xb_va, gpu.y0_va, 1u, true);

                if (greedy_argmax) {
                    gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, v_pad, true);
                }
            }
        }

        if (!gpu.batch_flush_and_wait()) {
            if (out_tok) {
                *out_tok = -1;
            }

            return nullptr;
        }

        double t2 = prof_now_ms();

        if (compute_logits) {
            if (greedy_argmax && out_tok) {
                uint32_t best = 0;
                if (!gpu.download_bytes(&best, gpu.argmax_va, 4ull)) {
                    *out_tok = -1;
                    return nullptr;
                }

                if (cfg.vocab_size == 0u) {
                    *out_tok = 0;
                } else if (best >= cfg.vocab_size) {
                    log_printf("petrallm: warning: GPU argmax returned out-of-range token %u "
                               "(vocab_size=%u), clamping\n",
                               best, cfg.vocab_size);
                    *out_tok = (int)(cfg.vocab_size - 1u);
                } else {
                    *out_tok = (int)best;
                }
            } else {
                if (!gpu.download_bytes(logits.data(), gpu.y0_va,
                                        (uint64_t)cfg.vocab_size * 4ull)) {
                    if (out_tok) {
                        *out_tok = -1;
                    }

                    return nullptr;
                }
            }
        }

        double t3 = prof_now_ms();
        gpu.gpu_dma_ms += (t1 - t0) + (t3 - t2);
        gpu.gpu_gemv_ms += (t2 - t1);
        return (compute_logits && !greedy_argmax) ? logits.data() : nullptr;
    }

    /* Record 1 complete batched transformer layer (B tokens, B_pad = (B+3)&~3) into gpu.batch. */
    void rec_gpu_layer_batch(uint32_t l, uint32_t pos0, uint32_t B, uint32_t B_pad, bool xb_ready,
                             uint64_t next_norm_va, bool kv_only)
    {
        const auto &L = layers[l];
        uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
        float inv_sqrt_hd = 1.0f / sqrtf((float)cfg.head_dim);
        uint64_t kv_off = (uint64_t)pos0 * (uint64_t)cfg.kv_dim * 4ull;
        uint64_t v_dst = L.v_cache_va + kv_off;

        /* 1. Attention RMSNorm across B_pad rows (padding rows hold finite 0.0f) */
        if (!xb_ready) {
            gpu.rec_rmsnorm_batch(pf_x_va, L.attn_norm_va, pf_xb_va, cfg.n_embd, cfg.rms_eps, B_pad,
                                  false);
        }

        /* 2. Concurrent Q, K, V 4-token GEMM (FP32 gemm4 preserves verified non-Qwen4 parity) */
        gpu.rec_gemm4_only(L.g_wq, pf_xb_va, pf_q_va, B_pad, true);
        gpu.rec_gemm4_only(L.g_wk, pf_xb_va, pf_k_va, B_pad, false);
        gpu.rec_gemm4_only(L.g_wv, pf_xb_va, v_dst, B_pad, false);

        /* 3. Optional concurrent Q, K, V biases */
        if (L.bq_va || L.bk_va || L.bv_va) {
            bool first_bar = true;

            if (L.bq_va) {
                gpu.rec_add_bias_batch(pf_q_va, L.bq_va, cfg.q_dim, B, first_bar);
                first_bar = false;
            }

            if (L.bk_va) {
                gpu.rec_add_bias_batch(pf_k_va, L.bk_va, cfg.kv_dim, B, first_bar);
                first_bar = false;
            }

            if (L.bv_va) {
                gpu.rec_add_bias_batch(v_dst, L.bv_va, cfg.kv_dim, B, first_bar);
            }
        }

        /* 4. Concurrent NeoX RoPE for Q (in-place) and K (straight into k_cache[pos0..pos0+B-1]) */
        uint64_t rc_va = rope_cos_va + (uint64_t)pos0 * (cfg.head_dim / 2u) * 4ull;
        uint64_t rs_va = rope_sin_va + (uint64_t)pos0 * (cfg.head_dim / 2u) * 4ull;
        gpu.rec_rope_neox_batch(pf_q_va, pf_q_va, rc_va, rs_va, cfg.n_heads, cfg.head_dim, B, true);
        gpu.rec_rope_neox_batch(pf_k_va, L.k_cache_va + kv_off, rc_va, rs_va, cfg.n_kv_heads,
                                cfg.head_dim, B, false);

        if (kv_only) {
            return;
        }

        /* 5. Batched Causal Flash-GQA Attention -> pf_xb_va[0..B-1] */
        gpu.rec_flash_gqa_batch(pf_q_va, L.k_cache_va, L.v_cache_va, pf_xb_va, pos0, cfg.kv_dim,
                                cfg.n_heads, kv_mul, inv_sqrt_hd, B, true);

        /* 6. Output projection Wo (GEMM4) + Fused Residual Add + FFN RMSNorm */
        gpu.rec_gemm4_only(L.g_wo, pf_xb_va, pf_ff1_va, B_pad, true);
        gpu.rec_add_rmsnorm_batch(pf_x_va, pf_ff1_va, L.ffn_norm_va, pf_xb_va, cfg.n_embd,
                                  cfg.rms_eps, B, true);

        /* 7. FFN Gate & Up (GEMM4) + SwiGLU + Down (GEMM4) + Fused Residual Add + Next RMSNorm */
        gpu.rec_gemm4_only(L.g_wgate, pf_xb_va, pf_ff0_va, B_pad, true);
        gpu.rec_gemm4_only(L.g_wup, pf_xb_va, pf_ff1_va, B_pad, false);
        gpu.rec_swiglu(pf_ff0_va, pf_ff1_va, B_pad * cfg.n_ff, true);
        gpu.rec_gemm4_only(L.g_wdown, pf_ff0_va, pf_ff1_va, B_pad, true);

        if (next_norm_va) {
            gpu.rec_add_rmsnorm_batch(pf_x_va, pf_ff1_va, next_norm_va, pf_xb_va, cfg.n_embd,
                                      cfg.rms_eps, B, true);
        } else {
            gpu.rec_add(pf_x_va, pf_ff1_va, B * cfg.n_embd, true);
        }
    }

    /* 100% GPU-resident batched GEMM4 prefill: ONE MEC batch per chunk of up to prefill_max_B
     * tokens! */
    const float *prefill_gpu_resident(const int *tokens, uint32_t n_tok, uint32_t pos0,
                                      bool compute_logits, bool greedy_argmax, int *out_tok)
    {
        if (gpu.gpu_err || n_tok == 0u) {
            if (out_tok) {
                *out_tok = -1;
            }

            return nullptr;
        }

        if (prefill_max_B < 4u || n_tok < 4u) {
            const float *res = nullptr;
            for (uint32_t i = 0; i < n_tok; i++) {
                bool last = (i + 1u == n_tok);
                res = forward_gpu_resident(tokens[i], pos0 + i, last && compute_logits,
                                           last && compute_logits && greedy_argmax, out_tok);

                if (gpu.gpu_err) {
                    return nullptr;
                }
            }
            return res;
        }

        std::vector<float> X_host((size_t)prefill_max_B * cfg.n_embd, 0.0f);
        uint32_t off = 0;
        while (off < n_tok) {
            uint32_t pos_cur = pos0 + off;
            uint32_t rem = n_tok - off;
            uint32_t B = std::min(prefill_max_B, rem);
            uint32_t B_pad = (B + 3u) & ~3u;

            /* Ensure v_cache direct write for B_pad rows stays strictly within n_ctx */
            if (pos_cur + B_pad > cfg.n_ctx) {
                uint32_t max_aligned = (cfg.n_ctx > pos_cur) ? ((cfg.n_ctx - pos_cur) & ~3u) : 0u;
                if (max_aligned < 4u) {
                    const float *res = nullptr;
                    for (uint32_t i = off; i < n_tok && pos0 + i < cfg.n_ctx; i++) {
                        bool last = (i + 1u == n_tok);
                        res =
                            forward_gpu_resident(tokens[i], pos0 + i, last && compute_logits,
                                                 last && compute_logits && greedy_argmax, out_tok);

                        if (gpu.gpu_err) {
                            return nullptr;
                        }
                    }
                    return res;
                }

                B = std::min(B, max_aligned);
                B_pad = B;
            }

            bool last_chunk = (off + B == n_tok);

            for (uint32_t t = 0; t < B; t++) {
                dequant_embd_row(tokens[off + t], X_host.data() + (size_t)t * cfg.n_embd);
            }

            if (B_pad > B) {
                memset(X_host.data() + (size_t)B * cfg.n_embd, 0,
                       (size_t)(B_pad - B) * cfg.n_embd * sizeof(float));
            }

            double t0 = prof_now_ms();

            if (!gpu.upload_bytes(pf_x_va, X_host.data(), (uint64_t)B_pad * cfg.n_embd * 4ull)) {
                if (out_tok) {
                    *out_tok = -1;
                }

                return nullptr;
            }

            double t1 = prof_now_ms();

            gpu.batch_begin();
            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                bool is_last_layer = (l + 1u == cfg.n_layers);
                bool kv_only = is_last_layer && (!compute_logits || !last_chunk);
                uint64_t next_norm = !is_last_layer
                                         ? layers[l + 1u].attn_norm_va
                                         : ((compute_logits && last_chunk) ? out_norm_va : 0ull);
                rec_gpu_layer_batch(l, pos_cur, B, B_pad, l > 0u, next_norm, kv_only);
            }

            if (compute_logits && last_chunk) {
                uint64_t last_xb = pf_xb_va + (uint64_t)(B - 1u) * cfg.n_embd * 4ull;
                if (!(greedy_argmax && g_lm_fused_argmax &&
                      gpu.rec_lm_head_argmax(g_output, last_xb, gpu.argmax_va, true))) {
                    gpu.rec_gemv(g_output, last_xb, gpu.y0_va, 1u, true);

                    if (greedy_argmax) {
                        gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, v_pad, true);
                    }
                }
            }

            if (!gpu.batch_flush_and_wait()) {
                if (out_tok) {
                    *out_tok = -1;
                }

                return nullptr;
            }

            double t2 = prof_now_ms();

            if (compute_logits && last_chunk) {
                if (greedy_argmax && out_tok) {
                    uint32_t best = 0;
                    if (!gpu.download_bytes(&best, gpu.argmax_va, 4ull)) {
                        *out_tok = -1;
                        return nullptr;
                    }

                    if (cfg.vocab_size == 0u) {
                        *out_tok = 0;
                    } else if (best >= cfg.vocab_size) {
                        *out_tok = (int)(cfg.vocab_size - 1u);
                    } else {
                        *out_tok = (int)best;
                    }
                } else {
                    if (!gpu.download_bytes(logits.data(), gpu.y0_va,
                                            (uint64_t)cfg.vocab_size * 4ull)) {
                        if (out_tok) {
                            *out_tok = -1;
                        }

                        return nullptr;
                    }
                }
            }

            double t3 = prof_now_ms();
            gpu.gpu_dma_ms += (t1 - t0) + (t3 - t2);
            gpu.gpu_gemv_ms += (t2 - t1);
            off += B;
        }
        return (compute_logits && !greedy_argmax) ? logits.data() : nullptr;
    }

    void verify_layer0_gpu()
    {
        if (use_gpu && gpu.live) {
            gpu.selftest_kernels();
        }

        if (is_qwen4exp) {
            if (!use_gpu || layers.empty() || !layers[0].gdn_on_gpu ||
                layers[0].c_qkv_gate.empty() || layers[0].c_hc_attn_di.empty()) {
                return;
            }

            auto &L = layers[0];
            uint32_t D = cfg.n_embd;
            uint32_t hc = cfg.hc_count ? cfg.hc_count : 4u;
            uint32_t hc_dim = hc * D;
            uint32_t lr = cfg.hc_low_rank ? cfg.hc_low_rank : 256u;
            uint32_t S_v = cfg.ssm_state_size;
            uint32_t H_k = cfg.ssm_group_count;
            uint32_t H_v = cfg.ssm_dt_rank;
            uint32_t key_dim = H_k * S_v;
            uint32_t val_dim = H_v * S_v;
            uint32_t conv_dim = 2u * key_dim + val_dim;
            uint32_t qkvz_dim = conv_dim + val_dim;
            uint32_t d_conv = cfg.ssm_conv_kernel;
            int test_toks[2] = {cfg.im_start_id >= 0 ? cfg.im_start_id : 1, 2};
            float max_diff = 0.0f;
            for (int step = 0; step < 2; step++) {
                dequant_embd_row(test_toks[step], x.data());
                std::vector<float> rhc_cpu(hc_dim), rhc_gpu(hc_dim);
                for (uint32_t s = 0; s < hc; s++) {
                    memcpy(rhc_cpu.data() + (size_t)s * D, x.data(), (size_t)D * 4);
                }

                /* GPU: hc_attn_mix + GDN (qkv_gate/ba + conv_silu + gdn_step + norm_gate + ssm_out)
                 * + hc_combine */
                if (!gpu.upload_bytes(gpu.res_hc_va, rhc_cpu.data(), (uint64_t)hc_dim * 4ull)) {
                    return;
                }

                gpu.batch_begin();
                gpu.rec_hc_mix_gpu(gpu.res_hc_va, L.hc_attn_norm_va, L.g_hc_attn_di, L.g_hc_attn_up,
                                   gpu.xb_va, hc, D, lr, cfg.rms_eps, false);
                uint32_t Mp_qkv = L.g_qkv_gate.M_pad ? L.g_qkv_gate.M_pad : L.g_qkv_gate.M;
                uint32_t Mp_ba = L.g_ssm_ba.M_pad ? L.g_ssm_ba.M_pad : L.g_ssm_ba.M;
                uint32_t sk_qkv =
                    gpu.choose_split_k(Mp_qkv, L.g_qkv_gate.K / 32u, L.g_qkv_gate.qtype);
                uint32_t sk_ba = gpu.choose_split_k(Mp_ba, L.g_ssm_ba.K / 32u, L.g_ssm_ba.qtype);
                gpu.rec_gemv(L.g_qkv_gate, gpu.xb_va, sk_qkv > 1u ? gpu.y0_va : gpu.gdn_qkvz_va,
                             sk_qkv, true);
                gpu.rec_gemv(L.g_ssm_ba, gpu.xb_va, sk_ba > 1u ? gpu.y1_va : gpu.gdn_ba_va, sk_ba,
                             false);

                if (sk_qkv > 1u || sk_ba > 1u) {
                    bool fb = true;

                    if (sk_qkv > 1u) {
                        gpu.rec_splitk_reduce(gpu.y0_va, gpu.gdn_qkvz_va, Mp_qkv, sk_qkv, fb);
                        fb = false;
                    }

                    if (sk_ba > 1u) {
                        gpu.rec_splitk_reduce(gpu.y1_va, gpu.gdn_ba_va, Mp_ba, sk_ba, fb);
                    }
                }

                gpu.rec_gdn_conv_silu(L.ssm_conv_state_va, L.ssm_conv_w_va, gpu.gdn_qkvz_va,
                                      gpu.gdn_conv_va, conv_dim, true);
                gpu.rec_gdn_step(L.ssm_state_va, gpu.gdn_conv_va, gpu.gdn_ba_va, L.ssm_meta_va,
                                 gpu.gdn_out_va, H_k, H_v, key_dim, cfg.rms_eps,
                                 1.0f / sqrtf((float)S_v), true);
                gpu.rec_gdn_norm_gate(gpu.gdn_out_va, L.ssm_norm_va,
                                      gpu.gdn_qkvz_va + (uint64_t)conv_dim * 4ull, H_v, cfg.rms_eps,
                                      true);
                uint32_t Mp_so = L.g_ssm_out.M_pad ? L.g_ssm_out.M_pad : L.g_ssm_out.M;
                uint32_t sk_so = gpu.choose_split_k(Mp_so, L.g_ssm_out.K / 32u, L.g_ssm_out.qtype);
                gpu.rec_gemv(L.g_ssm_out, gpu.gdn_out_va, sk_so > 1u ? gpu.y0_va : gpu.q_va, sk_so,
                             true);
                gpu.rec_hc_combine_rmsnorm(gpu.res_hc_va, sk_so > 1u ? gpu.y0_va : gpu.q_va,
                                           gpu.hc_lo_va + (uint64_t)lr * 4ull, L.hc_ffn_norm_va,
                                           gpu.hc_xn_va, hc, D, cfg.rms_eps, sk_so, Mp_so * 4u,
                                           true);

                if (!gpu.batch_flush_and_wait()) {
                    return;
                }

                std::vector<float> hxn_gpu(hc_dim), hxn_cpu(hc_dim);

                if (!gpu.download_bytes(rhc_gpu.data(), gpu.res_hc_va, (uint64_t)hc_dim * 4ull) ||
                    !gpu.download_bytes(hxn_gpu.data(), gpu.hc_xn_va, (uint64_t)hc_dim * 4ull)) {
                    return;
                }

                /* CPU reference */
                float attn_inj[8] = {};
                run_hc_mix(rhc_cpu.data(), L.hc_attn_norm, false, L.g_hc_attn_di, L.c_hc_attn_di,
                           L.g_hc_attn_up, L.c_hc_attn_up, true, xb.data(), attn_inj, true);
                cpu_gemv_any(L.c_qkv_gate, 0, qkvz_dim, D, xb.data(), sc_gdn_qkvz.data(), n_threads,
                             true);
                cpu_gemv_any(L.c_ssm_ba, 0, 2u * H_v, D, xb.data(), sc_gdn_ba.data(), n_threads,
                             true);
                const float *qkv_cur = sc_gdn_qkvz.data();
                const float *z_cur = sc_gdn_qkvz.data() + conv_dim;
                for (uint32_t h = 0; h < H_v; h++) {
                    sc_gdn_beta[h] = 1.0f / (1.0f + expf(-sc_gdn_ba[h]));
                    float ab = sc_gdn_ba[H_v + h] + L.ssm_dt_bias[h];
                    float sp = (ab > 20.0f) ? ab : log1pf(expf(ab));
                    sc_gdn_g[h] = sp * L.ssm_a[h];
                }
                for (uint32_t c = 0; c < conv_dim; c++) {
                    const float *w = L.ssm_conv1d_w.data() + (size_t)c * d_conv;
                    float acc = 0.0f;
                    for (uint32_t k_i = 0; k_i + 1u < d_conv; k_i++) {
                        acc += w[k_i] * L.ssm_conv_state[(size_t)k_i * conv_dim + c];
                    }
                    acc += w[d_conv - 1u] * qkv_cur[c];
                    sc_gdn_conv[c] = acc;
                }
                silu_inplace_avx2(sc_gdn_conv.data(), conv_dim);

                if (d_conv > 2u) {
                    memmove(L.ssm_conv_state.data(), L.ssm_conv_state.data() + conv_dim,
                            (size_t)(d_conv - 2u) * conv_dim * 4);
                }

                memcpy(L.ssm_conv_state.data() + (size_t)(d_conv - 2u) * conv_dim, qkv_cur,
                       (size_t)conv_dim * 4);
                float *qc = sc_gdn_conv.data();
                float *kc = sc_gdn_conv.data() + key_dim;
                float *vc = sc_gdn_conv.data() + 2u * key_dim;
                for (uint32_t h = 0; h < H_k; h++) {
                    l2norm_inplace(qc + (size_t)h * S_v, S_v, cfg.rms_eps);
                    l2norm_inplace(kc + (size_t)h * S_v, S_v, cfg.rms_eps);
                }
                gdn_step_avx2(L.ssm_state.data(), qc, kc, vc, sc_gdn_g.data(), sc_gdn_beta.data(),
                              sc_gdn_out.data(), H_k, H_v, S_v, n_threads);
                for (uint32_t h = 0; h < H_v; h++) {
                    float *oh = sc_gdn_out.data() + (size_t)h * S_v;
                    rmsnorm(oh, oh, L.ssm_norm.data(), S_v, cfg.rms_eps);
                }
                sigmoid_mul_inplace_avx2(sc_gdn_out.data(), z_cur, val_dim);
                cpu_gemv_any(L.c_ssm_out, 0, D, val_dim, sc_gdn_out.data(), xb2.data(), n_threads,
                             true);
                run_hc_combine(rhc_cpu.data(), xb2.data(), attn_inj);
                for (uint32_t s = 0; s < hc; s++) {
                    rmsnorm(hxn_cpu.data() + (size_t)s * D, rhc_cpu.data() + (size_t)s * D,
                            L.hc_ffn_norm.data() + (size_t)s * D, D, cfg.rms_eps);
                }

                for (uint32_t i = 0; i < hc_dim; i++) {
                    max_diff = std::max(max_diff, fabsf(rhc_gpu[i] - rhc_cpu[i]));
                    max_diff = std::max(max_diff, fabsf(hxn_gpu[i] - hxn_cpu[i]));
                }
            }
            log_printf(
                "petrallm: --verify layer0 Qwen4-GDN+HC (2 steps) max_abs_diff = %.6e (%s)\n",
                max_diff, max_diff < 2e-2f ? "PASS" : "MISMATCH");

            /* Zero-reset Layer 0 GDN state in both VRAM (FP16) and RAM before normal generation */
            if (!L.ssm_conv_state.empty()) {
                std::fill(L.ssm_conv_state.begin(), L.ssm_conv_state.end(), 0.0f);
            }

            if (!L.ssm_state.empty()) {
                std::fill(L.ssm_state.begin(), L.ssm_state.end(), 0.0f);
            }

            {
                uint32_t kd0 = cfg.ssm_group_count * cfg.ssm_state_size;
                uint32_t vd0 = cfg.ssm_dt_rank * cfg.ssm_state_size;
                uint32_t cd0 = 2u * kd0 + vd0;
                uint64_t conv_bytes0 = (uint64_t)(cfg.ssm_conv_kernel - 1u) * cd0 * 4ull;
                uint64_t ssm_elems0 =
                    (uint64_t)cfg.ssm_dt_rank * cfg.ssm_state_size * cfg.ssm_state_size;
                std::vector<uint8_t> conv_z0((size_t)conv_bytes0, 0u);
                std::vector<uint16_t> ssm_z0((size_t)ssm_elems0, 0u);

                if (L.ssm_conv_state_va) {
                    gpu.upload_bytes(L.ssm_conv_state_va, conv_z0.data(), conv_bytes0);
                }

                if (L.ssm_state_va) {
                    gpu.upload_bytes(L.ssm_state_va, ssm_z0.data(), ssm_elems0 * 2ull);
                }
            }

            if (L.is_moe && L.moe_on_gpu && !L.g_moe_gate.empty() && !L.moe_gate_exps.empty()) {
                uint32_t Fexp = cfg.n_ff_exp;
                dequant_embd_row(test_toks[0], xb.data());
                std::vector<float> g_mo(Fexp, 0.0f), c_mo(Fexp, 0.0f);

                if (gpu.run_gemv1(L.g_moe_gate[0], xb.data(), g_mo.data())) {
                    cpu_gemv_any(L.moe_gate_exps, 0, Fexp, D, xb.data(), c_mo.data(), n_threads,
                                 true);
                    float moe_diff = 0.0f;
                    for (uint32_t i = 0; i < Fexp; i++) {
                        moe_diff = std::max(moe_diff, fabsf(g_mo[i] - c_mo[i]));
                    }
                    log_printf("petrallm: --verify layer0 Qwen4-MoE-IQ4_XS (%s, %ux%u) "
                               "max_abs_diff = %.6e (%s)\n",
                               ggml_type_name(L.moe_gate_exps.type), Fexp, D, moe_diff,
                               moe_diff < 1e-3f ? "PASS" : "MISMATCH");
                }

                L.moe_gate_exps.data.clear();
                L.moe_gate_exps.data.shrink_to_fit();
            }

            if (L.is_moe && L.router_on_gpu) {
                uint32_t E = cfg.n_experts;
                uint32_t r_rows = E + (L.router_has_shexp_row ? 1u : 0u);
                uint32_t Mp_r = L.g_moe_router.M_pad ? L.g_moe_router.M_pad : L.g_moe_router.M;
                uint32_t sk_r =
                    gpu.choose_split_k(Mp_r, L.g_moe_router.K / 32u, L.g_moe_router.qtype);
                dequant_embd_row(test_toks[0], xb.data());

                if (!gpu.upload_bytes(gpu.xb_va, xb.data(), (uint64_t)D * 4ull)) {
                    return;
                }

                gpu.batch_begin();

                if (sk_r > 1u) {
                    gpu.rec_gemv(L.g_moe_router, gpu.xb_va, gpu.y0_va, sk_r, false);
                    gpu.rec_splitk_reduce(gpu.y0_va, gpu.y2_va, Mp_r, sk_r, true);
                } else {
                    gpu.rec_gemv(L.g_moe_router, gpu.xb_va, gpu.y2_va, 1u, false);
                }

                if (!gpu.batch_flush_and_wait()) {
                    return;
                }

                std::vector<float> gr(r_rows, 0.0f);

                if (!gpu.download_bytes(gr.data(), gpu.y2_va, (uint64_t)r_rows * 4ull)) {
                    return;
                }

                float r_diff = 0.0f;
                for (uint32_t e = 0; e < E; e++) {
                    float cr = dot_f32_avx2(L.moe_router.data() + (size_t)e * D, xb.data(), D);
                    r_diff = std::max(r_diff, fabsf(gr[e] - cr));
                }

                if (L.router_has_shexp_row) {
                    float cs = dot_f32_avx2(L.shexp_gate_inp.data(), xb.data(), D);
                    r_diff = std::max(r_diff, fabsf(gr[E] - cs));
                }

                /* Also verify moe_reduce_f32 shader on silicon (K=9 experts, D) */
                const uint32_t Ktest = 9u;
                std::vector<float> test_outs((size_t)Ktest * D), test_wts(Ktest), test_ref(D, 0.0f),
                    test_got(D, 0.0f);
                for (uint32_t k_i = 0; k_i < Ktest; k_i++) {
                    test_wts[k_i] = 0.05f + 0.02f * (float)k_i;
                    for (uint32_t i = 0; i < D; i++) {
                        float v = sinf((float)(k_i * 37u + i + 1u) * 0.07f);
                        test_outs[(size_t)k_i * D + i] = v;
                        test_ref[i] += test_wts[k_i] * v;
                    }
                }

                if (!gpu.upload_bytes(gpu.y2_va, test_outs.data(), (uint64_t)Ktest * D * 4ull) ||
                    !gpu.upload_bytes(gpu.gdn_ba_va, test_wts.data(), (uint64_t)Ktest * 4ull)) {
                    return;
                }

                gpu.batch_begin();
                gpu.rec_moe_reduce(gpu.y2_va, gpu.gdn_ba_va, gpu.q_va, Ktest, D, false);

                if (!gpu.batch_flush_and_wait()) {
                    return;
                }

                if (!gpu.download_bytes(test_got.data(), gpu.q_va, (uint64_t)D * 4ull)) {
                    return;
                }

                float m_diff = 0.0f;
                for (uint32_t i = 0; i < D; i++) {
                    m_diff = std::max(m_diff, fabsf(test_got[i] - test_ref[i]));
                }
                log_printf("petrallm: --verify Qwen4-Router+MoEReduce router_diff=%.6e "
                           "reduce_diff=%.6e (%s)\n",
                           r_diff, m_diff,
                           (r_diff < 5e-2f && m_diff < 1e-5f) ? "PASS" : "MISMATCH");

                /* Verify Stage 21 GPU Top-K router + 2D indirect IQ4_XS/Q4_K MoE stack vs
                 * per-expert reference */
                if (L.moe_on_gpu && L.g_moe_gate_stack.valid() && L.g_moe_up_stack.valid() &&
                    L.g_moe_down_stack.valid() && (!L.has_shexp || L.attn_on_gpu) &&
                    (L.shexp_gate_inp.empty() || L.router_has_shexp_row)) {
                    uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;
                    uint32_t shexp_flag = !L.has_shexp ? 0u : (L.shexp_gate_inp.empty() ? 1u : 2u);

                    uint32_t cnt = Kexp + (shexp_flag ? 1u : 0u);
                    if (cnt <= 16u &&
                        gpu.upload_bytes(gpu.y2_va, gr.data(), (uint64_t)r_rows * 4ull)) {
                        gpu.batch_begin();

                        bool ind_ok = gpu.rec_moe_indirect_vram(
                            gpu.y2_va, E, Kexp, L.g_moe_gate_stack, L.g_moe_up_stack,
                            L.g_moe_down_stack, L.has_shexp ? &L.g_shexp_gate : nullptr,
                            L.has_shexp ? &L.g_shexp_up : nullptr,
                            L.has_shexp ? &L.g_shexp_down : nullptr, shexp_flag, gpu.xb_va,
                            gpu.q_va, false);
                        if (ind_ok && gpu.batch_flush_and_wait()) {
                            std::vector<uint32_t> gpu_idx(Kexp, 0u);
                            std::vector<float> gpu_wts(cnt, 0.0f);
                            std::vector<float> ind_out(D, 0.0f), ref_out(D, 0.0f);

                            if (gpu.download_bytes(gpu_idx.data(), gpu.gdn_ba_va + 256ull,
                                                   (uint64_t)Kexp * 4ull) &&
                                gpu.download_bytes(gpu_wts.data(), gpu.gdn_ba_va,
                                                   (uint64_t)cnt * 4ull) &&
                                gpu.download_bytes(ind_out.data(), gpu.q_va, (uint64_t)D * 4ull)) {
                                std::vector<float> cr_sm(gr.begin(), gr.begin() + E);
                                softmax_inplace(cr_sm.data(), E);
                                std::vector<uint32_t> ref_idx(Kexp, 0u);
                                std::vector<float> ref_wts(cnt, -1.0f);
                                for (uint32_t e = 0; e < E; e++) {
                                    if (cr_sm[e] > ref_wts[Kexp - 1u]) {
                                        uint32_t j = Kexp - 1u;
                                        while (j > 0 && cr_sm[e] > ref_wts[j - 1u]) {
                                            ref_wts[j] = ref_wts[j - 1u];
                                            ref_idx[j] = ref_idx[j - 1u];
                                            j--;
                                        }
                                        ref_wts[j] = cr_sm[e];
                                        ref_idx[j] = e;
                                    }
                                }
                                float ws = 0.0f;
                                for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                                    ws += ref_wts[k_i];
                                }

                                if (ws > 0.0f) {
                                    for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                                        ref_wts[k_i] /= ws;
                                    }
                                }

                                if (shexp_flag == 1u) {
                                    ref_wts[Kexp] = 1.0f;
                                } else if (shexp_flag == 2u) {
                                    ref_wts[Kexp] = 1.0f / (1.0f + expf(-gr[E]));
                                }

                                bool idx_ok = true;
                                for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                                    if (gpu_idx[k_i] != ref_idx[k_i]) {
                                        idx_ok = false;
                                    }
                                }
                                float w_diff = 0.0f;
                                for (uint32_t k_i = 0; k_i < cnt; k_i++) {
                                    w_diff = std::max(w_diff, fabsf(gpu_wts[k_i] - ref_wts[k_i]));
                                }

                                const GpuMatrix *gp[16], *up[16], *dp[16];
                                for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                                    gp[k_i] = &L.g_moe_gate[ref_idx[k_i]];
                                    up[k_i] = &L.g_moe_up[ref_idx[k_i]];
                                    dp[k_i] = &L.g_moe_down[ref_idx[k_i]];
                                }

                                if (shexp_flag) {
                                    gp[Kexp] = &L.g_shexp_gate;
                                    up[Kexp] = &L.g_shexp_up;
                                    dp[Kexp] = &L.g_shexp_down;
                                }

                                float out_diff = 1e9f;

                                if (gpu.upload_bytes(gpu.gdn_ba_va, ref_wts.data(),
                                                     (uint64_t)cnt * 4ull)) {
                                    gpu.batch_begin();

                                    if (gpu.rec_moe_batch_vram(gp, up, dp, cnt, gpu.xb_va,
                                                               gpu.gdn_ba_va, gpu.k_va, false) &&
                                        gpu.batch_flush_and_wait() &&
                                        gpu.download_bytes(ref_out.data(), gpu.k_va,
                                                           (uint64_t)D * 4ull)) {
                                        out_diff = 0.0f;
                                        for (uint32_t i = 0; i < D; i++) {
                                            out_diff =
                                                std::max(out_diff, fabsf(ind_out[i] - ref_out[i]));
                                        }
                                    }
                                }

                                log_printf("petrallm: --verify Qwen4-GPU-TopK-IndirectMoE "
                                           "idx_ok=%d w_diff=%.6e out_diff=%.6e (%s)\n",
                                           idx_ok ? 1 : 0, w_diff, out_diff,
                                           (idx_ok && w_diff < 1e-4f && out_diff < 2e-3f)
                                               ? "PASS"
                                               : "MISMATCH");
                            }
                        } else {
                            gpu.batch.clear();
                        }
                    }
                }
            }

            if (output_on_gpu && q4_v_pad > 0u) {
                std::vector<float> test_log(q4_v_pad, -10.0f);
                for (uint32_t i = 0; i < cfg.vocab_size; i++) {
                    test_log[i] = -5.0f + (float)(i & 1023u) * 0.004f;
                }
                for (uint32_t i = cfg.vocab_size; i < q4_v_pad; i++) {
                    test_log[i] = -1e30f;
                }
                uint32_t exp_tok = 198765u % cfg.vocab_size;
                test_log[exp_tok] = 42.5f;

                if (!gpu.upload_bytes(gpu.y0_va, test_log.data(), (uint64_t)q4_v_pad * 4ull)) {
                    return;
                }

                gpu.batch_begin();
                gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, q4_v_pad, false);

                if (!gpu.batch_flush_and_wait()) {
                    return;
                }

                uint32_t got_tok = 0xFFFFFFFFu;
                if (!gpu.download_bytes(&got_tok, gpu.argmax_va, 4ull)) {
                    return;
                }

                log_printf("petrallm: --verify Qwen4-GPU-Argmax (V=%u) got=%u exp=%u (%s)\n",
                           cfg.vocab_size, got_tok, exp_tok,
                           got_tok == exp_tok ? "PASS" : "MISMATCH");

                if (q4_v_pad > cfg.vocab_size) {
                    std::vector<float> pad_neg(q4_v_pad - cfg.vocab_size, -1e30f);
                    gpu.upload_bytes(gpu.y0_va + (uint64_t)cfg.vocab_size * 4ull, pad_neg.data(),
                                     (uint64_t)pad_neg.size() * 4ull);
                }

                /* Greedy LM head on the loaded output.weight: rec_lm_head_argmax vs rec_gemv +
                 * rec_argmax */
                if (PetraGpuEngine::lm_argmax_supported(g_output)) {
                    uint32_t De = cfg.n_embd, same = 0, t_old = 0, t_new = 0;
                    std::vector<float> xr(De);
                    for (uint32_t t = 0; t < 3u; t++) {
                        for (uint32_t i = 0; i < De; i++) {
                            xr[i] = sinf((float)(i * (t + 3u) + 1u) * 0.37f);
                        }

                        if (!gpu.upload_bytes(gpu.xb_va, xr.data(), (uint64_t)De * 4ull)) {
                            return;
                        }

                        gpu.batch_begin();
                        gpu.rec_gemv(g_output, gpu.xb_va, gpu.y0_va, 1u, false);
                        gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, q4_v_pad, true);

                        if (!gpu.batch_flush_and_wait() ||
                            !gpu.download_bytes(&t_old, gpu.argmax_va, 4ull)) {
                            return;
                        }

                        gpu.batch_begin();
                        gpu.rec_lm_head_argmax(g_output, gpu.xb_va, gpu.argmax_va, false);

                        if (!gpu.batch_flush_and_wait() ||
                            !gpu.download_bytes(&t_new, gpu.argmax_va, 4ull)) {
                            return;
                        }

                        if (t_old == t_new) {
                            same++;
                        }
                    }
                    log_printf("petrallm: --verify Qwen4-LM-Head-FusedArgmax (%s, V=%u) %u of 3 "
                               "tokens equal GEMV+argmax, last %u/%u (%s)\n",
                               g_output.qtype == GPU_QT_Q6_BF16 ? "Q6_BF16" : "Q8_BF16",
                               cfg.vocab_size, same, t_new, t_old,
                               same == 3u ? "PASS" : "MISMATCH");
                }
            }

            /* Verify batched Qwen4-Exp GPU+CPU prefill across 2 chunks (5 + 4 = 9 tok: tests B_pad
               > B, pos0 > 0, non-last-chunk Layer 39 skip, and last-token tail) vs 9x sequential
               forward_qwen4exp. */
            if (q4_pf_max_B >= 8u && qsa_gpu_kv_cap >= 9u && cfg.n_ctx >= 9u) {
                const uint32_t Bv = 9u;
                int btoks[Bv];
                for (uint32_t i = 0; i < Bv; i++) {
                    btoks[i] = (int)((17u + i * 31u) % std::max(1u, cfg.vocab_size));
                }
                std::vector<float> seq_log(cfg.vocab_size), bat_log(cfg.vocab_size);
                bool rst_ok = reset_qwen4exp_state();
                const float *lp = nullptr;
                for (uint32_t i = 0; i < Bv && rst_ok; i++) {
                    lp = forward_qwen4exp(btoks[i], i, i + 1u == Bv, false, nullptr);
                }

                if (rst_ok && lp && !gpu.gpu_err) {
                    memcpy(seq_log.data(), lp, (size_t)cfg.vocab_size * sizeof(float));

                    if (reset_qwen4exp_state()) {
                        (void)prefill_qwen4exp(btoks, 5u, 0u, false, false, nullptr);

                        lp = prefill_qwen4exp(btoks + 5u, 4u, 5u, true, false, nullptr);
                        if (lp && !gpu.gpu_err) {
                            memcpy(bat_log.data(), lp, (size_t)cfg.vocab_size * sizeof(float));
                            float pf_diff = 0.0f;
                            int seq_best = 0, bat_best = 0;
                            for (uint32_t i = 0; i < cfg.vocab_size; i++) {
                                pf_diff = std::max(pf_diff, fabsf(bat_log[i] - seq_log[i]));

                                if (seq_log[i] > seq_log[seq_best]) {
                                    seq_best = (int)i;
                                }

                                if (bat_log[i] > bat_log[bat_best]) {
                                    bat_best = (int)i;
                                }
                            }
                            log_printf("petrallm: --verify Qwen4-PREFILL-BATCH (5+4=%u tok, %u "
                                       "layers) max_logit_diff=%.6e top1=%d/%d (%s)\n",
                                       Bv, cfg.n_layers, pf_diff, bat_best, seq_best,
                                       (pf_diff < 1.5e-1f && bat_best == seq_best) ? "PASS"
                                                                                   : "MISMATCH");
                        }
                    }
                }

                (void)reset_qwen4exp_state();
            }

            /* Verify GPU-resident QSA Attention (QKV + QK-RMSNorm + RoPE + BF16 KV + Flash GQA +
             * Sigmoid Gate + Wo) */
            for (uint32_t ql = 0; ql < cfg.n_layers; ql++) {
                auto &QL = layers[ql];

                if (QL.is_recr || !QL.qsa_kv_on_gpu || !qsa_rope_cs_va || QL.c_wq.empty()) {
                    continue;
                }

                uint32_t Mp_q = QL.g_wq.M_pad ? QL.g_wq.M_pad : QL.g_wq.M;
                uint32_t Mp_k = QL.g_wk.M_pad ? QL.g_wk.M_pad : QL.g_wk.M;
                uint32_t Mp_v = QL.g_wv.M_pad ? QL.g_wv.M_pad : QL.g_wv.M;
                uint32_t Mp_o = QL.g_wo.M_pad ? QL.g_wo.M_pad : QL.g_wo.M;
                uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
                uint32_t kv_mul_shift = 0u;
                for (uint32_t km = kv_mul; km > 1u; km >>= 1u) {
                    kv_mul_shift++;
                }
                uint32_t rdim = cfg.rope_dim ? cfg.rope_dim : cfg.head_dim;
                float inv_sqrt_hd = 1.0f / sqrtf((float)cfg.head_dim);
                std::vector<uint16_t> ref_kc((size_t)2u * cfg.kv_dim, 0u),
                    ref_vc((size_t)2u * cfg.kv_dim, 0u);
                std::vector<float> g_out(D, 0.0f), c_out(D, 0.0f);
                float qsa_diff = 0.0f;
                auto qsa_step = [&](uint32_t pos, int32_t tok, std::vector<uint16_t> &rk,
                                    std::vector<uint16_t> &rv, std::vector<float> &av,
                                    float &diff) -> bool {
                    dequant_embd_row(tok, xb.data());

                    if (!gpu.upload_bytes(gpu.xb_va, xb.data(), (uint64_t)D * 4ull)) {
                        return false;
                    }

                    uint64_t dq_va = gpu.y2_va;
                    uint64_t dk_va = dq_va + (uint64_t)Mp_q * 4ull;
                    uint64_t dv_va = dk_va + (uint64_t)Mp_k * 4ull;
                    uint32_t sk_q = gpu.choose_split_k(Mp_q, QL.g_wq.K / 32u, QL.g_wq.qtype);
                    bool q_sat = (sk_q == 1u && Mp_q >= 4096u);
                    uint32_t sk_k =
                        q_sat ? 1u : gpu.choose_split_k(Mp_k, QL.g_wk.K / 32u, QL.g_wk.qtype);
                    uint32_t sk_v =
                        q_sat ? 1u : gpu.choose_split_k(Mp_v, QL.g_wv.K / 32u, QL.g_wv.qtype);
                    uint64_t pv_off = (((uint64_t)sk_k * Mp_k * 4ull) + 255ull) & ~255ull;
                    uint64_t pv_va = gpu.y1_va + pv_off;
                    uint32_t sk_o = gpu.choose_split_k(Mp_o, QL.g_wo.K / 32u, QL.g_wo.qtype);
                    gpu.batch_begin();
                    gpu.rec_gemv(QL.g_wq, gpu.xb_va, sk_q > 1u ? gpu.y0_va : dq_va, sk_q, false);
                    gpu.rec_gemv(QL.g_wk, gpu.xb_va, sk_k > 1u ? gpu.y1_va : dk_va, sk_k, false);
                    gpu.rec_gemv(QL.g_wv, gpu.xb_va, sk_v > 1u ? pv_va : dv_va, sk_v, false);

                    if (sk_q > 1u || sk_k > 1u || sk_v > 1u) {
                        bool fb = true;

                        if (sk_q > 1u) {
                            gpu.rec_splitk_reduce(gpu.y0_va, dq_va, Mp_q, sk_q, fb);
                            fb = false;
                        }

                        if (sk_k > 1u) {
                            gpu.rec_splitk_reduce(gpu.y1_va, dk_va, Mp_k, sk_k, fb);
                            fb = false;
                        }

                        if (sk_v > 1u) {
                            gpu.rec_splitk_reduce(pv_va, dv_va, Mp_v, sk_v, fb);
                        }
                    }

                    gpu.rec_qsa_qk_norm_rope_kv_bf16(
                        dq_va, dk_va, QL.qk_norm_va, qsa_rope_cs_va + (uint64_t)pos * 64ull * 4ull,
                        QL.k_cache_va + (uint64_t)pos * cfg.kv_dim * 2ull,
                        QL.v_cache_va + (uint64_t)pos * cfg.kv_dim * 2ull, cfg.n_heads,
                        cfg.n_kv_heads, cfg.rms_eps, true);
                    gpu.rec_qsa_flash_gqa_bf16_gate(dq_va, QL.k_cache_va, QL.v_cache_va, gpu.xb_va,
                                                    pos + 1u, cfg.kv_dim, kv_mul_shift, inv_sqrt_hd,
                                                    cfg.n_heads, true);
                    gpu.rec_gemv(QL.g_wo, gpu.xb_va, sk_o > 1u ? gpu.y0_va : gpu.q_va, sk_o, true);

                    if (sk_o > 1u) {
                        gpu.rec_splitk_reduce(gpu.y0_va, gpu.q_va, Mp_o, sk_o, true);
                    }

                    if (!gpu.batch_flush_and_wait() ||
                        !gpu.download_bytes(g_out.data(), gpu.q_va, (uint64_t)D * 4ull)) {
                        return false;
                    }

                    /* Exact CPU BF16 reference */
                    cpu_gemv_any(QL.c_wq, 0, QL.g_wq.M, D, xb.data(), sc_q_full.data(), n_threads,
                                 true);
                    cpu_gemv_any(QL.c_wk, 0, QL.g_wk.M, D, xb.data(), k.data(), n_threads, true);
                    cpu_gemv_any(QL.c_wv, 0, QL.g_wv.M, D, xb.data(), v.data(), n_threads, true);
                    for (uint32_t h = 0; h < cfg.n_heads; h++) {
                        memcpy(q.data() + (size_t)h * cfg.head_dim,
                               sc_q_full.data() + (size_t)(2u * h) * cfg.head_dim,
                               (size_t)cfg.head_dim * 4);
                        memcpy(sc_q_gate.data() + (size_t)h * cfg.head_dim,
                               sc_q_full.data() + (size_t)(2u * h + 1u) * cfg.head_dim,
                               (size_t)cfg.head_dim * 4);
                        rmsnorm(q.data() + (size_t)h * cfg.head_dim,
                                q.data() + (size_t)h * cfg.head_dim, QL.q_norm.data(), cfg.head_dim,
                                cfg.rms_eps);
                    }
                    for (uint32_t h = 0; h < cfg.n_kv_heads; h++) {
                        rmsnorm(k.data() + (size_t)h * cfg.head_dim,
                                k.data() + (size_t)h * cfg.head_dim, QL.k_norm.data(), cfg.head_dim,
                                cfg.rms_eps);
                    }
                    const float *rc = rope_cos.data() + (size_t)pos * (rdim / 2);
                    const float *rs = rope_sin.data() + (size_t)pos * (rdim / 2);
                    apply_rope_partial_cached(q.data(), cfg.n_heads, cfg.head_dim, rdim, rc, rs,
                                              true);
                    apply_rope_partial_cached(k.data(), cfg.n_kv_heads, cfg.head_dim, rdim, rc, rs,
                                              true);
                    copy_f32_to_bf16_avx2(rk.data() + (size_t)pos * cfg.kv_dim, k.data(),
                                          cfg.kv_dim);
                    copy_f32_to_bf16_avx2(rv.data() + (size_t)pos * cfg.kv_dim, v.data(),
                                          cfg.kv_dim);
                    for (uint32_t h = 0; h < cfg.n_heads; h++) {
                        const float *qh = q.data() + (size_t)h * cfg.head_dim;
                        uint32_t kvh = h / kv_mul;
                        for (uint32_t t = 0; t <= pos; t++) {
                            const uint16_t *kh =
                                rk.data() + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                            av[t] = dot_f32_bf16_avx2(qh, kh, cfg.head_dim) * inv_sqrt_hd;
                        }
                        softmax_inplace(av.data(), pos + 1u);
                        float *oh = xb.data() + (size_t)h * cfg.head_dim;
                        memset(oh, 0, (size_t)cfg.head_dim * 4);
                        for (uint32_t t = 0; t <= pos; t++) {
                            const uint16_t *vh =
                                rv.data() + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                            fmadd_f32_bf16_avx2(oh, vh, av[t], cfg.head_dim);
                        }
                    }
                    sigmoid_mul_inplace_avx2(xb.data(), sc_q_gate.data(), cfg.q_dim);
                    cpu_gemv_any(QL.c_wo, 0, D, cfg.q_dim, xb.data(), c_out.data(), n_threads,
                                 true);
                    for (uint32_t i = 0; i < D; i++) {
                        diff = std::max(diff, fabsf(g_out[i] - c_out[i]));
                    }
                    return true;
                };
                for (int step = 0; step < 2; step++) {
                    if (!qsa_step((uint32_t)step, test_toks[step], ref_kc, ref_vc, att, qsa_diff)) {
                        break;
                    }
                }
                log_printf("petrallm: --verify layer%u Qwen4-QSA-BF16 (2 steps) max_abs_diff = "
                           "%.6e (%s)\n",
                           ql, qsa_diff, qsa_diff < 2e-2f ? "PASS" : "MISMATCH");

                /* The same step at the last position the GPU cache holds. Every earlier key and
                   value is pseudo-random and equal on both sides, so the sum over a long sequence
                   is compared. One token has a weight of about 1/position here, hence the limit
                   below that of the 2 steps. */
                if (qsa_gpu_kv_cap > 64u && rope_cached_len >= qsa_gpu_kv_cap) {
                    uint32_t last = qsa_gpu_kv_cap - 1u;
                    std::vector<uint16_t> lk((size_t)qsa_gpu_kv_cap * cfg.kv_dim, 0u),
                        lv((size_t)qsa_gpu_kv_cap * cfg.kv_dim, 0u);
                    std::vector<float> rnd(cfg.kv_dim), lav(qsa_gpu_kv_cap);
                    uint32_t seed = 0x2545F491u;
                    for (uint32_t t = 0; t < last; t++) {
                        for (int w = 0; w < 2; w++) {
                            for (uint32_t i = 0; i < cfg.kv_dim; i++) {
                                seed = seed * 1664525u + 1013904223u;
                                rnd[i] = (float)(seed >> 8) * (1.0f / 8388608.0f) - 1.0f;
                            }
                            copy_f32_to_bf16_avx2((w ? lv : lk).data() + (size_t)t * cfg.kv_dim,
                                                  rnd.data(), cfg.kv_dim);
                        }
                    }
                    float long_diff = 0.0f;
                    uint64_t fill = (uint64_t)last * cfg.kv_dim * 2ull;
                    bool ran = gpu.upload_bytes(QL.k_cache_va, lk.data(), fill) &&
                               gpu.upload_bytes(QL.v_cache_va, lv.data(), fill) &&
                               qsa_step(last, test_toks[0], lk, lv, lav, long_diff);
                    log_printf("petrallm: --verify layer%u Qwen4-QSA-BF16-Long (position %u) "
                               "max_abs_diff = %.6e (%s)\n",
                               ql, last, long_diff,
                               !ran                ? "NOT RUN"
                               : long_diff < 1e-3f ? "PASS"
                                                   : "MISMATCH");
                    std::fill(lk.begin(), lk.end(), (uint16_t)0u);
                    gpu.upload_bytes(QL.k_cache_va, lk.data(), (uint64_t)lk.size() * 2ull);
                    gpu.upload_bytes(QL.v_cache_va, lk.data(), (uint64_t)lk.size() * 2ull);
                }

                std::vector<uint16_t> zkv((size_t)2u * cfg.kv_dim, 0u);
                gpu.upload_bytes(QL.k_cache_va, zkv.data(), (uint64_t)zkv.size() * 2ull);
                gpu.upload_bytes(QL.v_cache_va, zkv.data(), (uint64_t)zkv.size() * 2ull);
                QL.c_wq.data.clear();
                QL.c_wq.data.shrink_to_fit();
                QL.c_wk.data.clear();
                QL.c_wk.data.shrink_to_fit();
                QL.c_wv.data.clear();
                QL.c_wv.data.shrink_to_fit();
                QL.c_wo.data.clear();
                QL.c_wo.data.shrink_to_fit();
                break;
            }
            return;
        }

        if (!use_gpu || layers.empty() || layers[0].c_wq.empty() || !layers[0].attn_on_gpu) {
            return;
        }

        dequant_embd_row(cfg.im_start_id >= 0 ? cfg.im_start_id : 1, x.data());
        rmsnorm(xb.data(), x.data(), layers[0].attn_norm.data(), cfg.n_embd, cfg.rms_eps);
        /* Verify chained GPU QKV(SplitK+Barrier+Reduce) vs CPU */
        std::vector<float> gq(cfg.q_dim), gk(cfg.kv_dim), gv(cfg.kv_dim);
        std::vector<float> cq(cfg.q_dim), ck(cfg.kv_dim), cv(cfg.kv_dim);

        if (!gpu.run_gemv3(layers[0].g_wq, layers[0].g_wk, layers[0].g_wv, xb.data(), gq.data(),
                           gk.data(), gv.data())) {
            return;
        }

        cpu_gemv_any(layers[0].c_wq, 0, cfg.q_dim, cfg.n_embd, xb.data(), cq.data(), n_threads);
        cpu_gemv_any(layers[0].c_wk, 0, cfg.kv_dim, cfg.n_embd, xb.data(), ck.data(), n_threads);
        cpu_gemv_any(layers[0].c_wv, 0, cfg.kv_dim, cfg.n_embd, xb.data(), cv.data(), n_threads);
        float max_diff = 0.0f;
        for (uint32_t i = 0; i < cfg.q_dim; i++) {
            max_diff = std::max(max_diff, fabsf(gq[i] - cq[i]));
        }
        for (uint32_t i = 0; i < cfg.kv_dim; i++) {
            max_diff = std::max(max_diff, std::max(fabsf(gk[i] - ck[i]), fabsf(gv[i] - cv[i])));
        }
        log_printf("petrallm: --verify layer0 GPU-QKV(Barrier+Reduce) max_abs_diff = %.6e (%s)\n",
                   max_diff, max_diff < 1e-3f ? "PASS" : "MISMATCH");

        /* Verify full GPU-resident FFN (gate + up + GPU SwiGLU + down + SplitK reduce) vs CPU */
        if (!layers[0].is_moe && layers[0].ffn_on_gpu && !layers[0].c_wgate.empty()) {
            std::vector<float> g_ffn(cfg.n_embd), c_ffn(cfg.n_embd), chb(cfg.n_ff), chb2(cfg.n_ff);

            if (!gpu.run_ffn_gpu(layers[0].g_wgate, layers[0].g_wup, layers[0].g_wdown, xb.data(),
                                 g_ffn.data())) {
                return;
            }

            cpu_gemv_any(layers[0].c_wgate, 0, cfg.n_ff, cfg.n_embd, xb.data(), chb.data(),
                         n_threads);
            cpu_gemv_any(layers[0].c_wup, 0, cfg.n_ff, cfg.n_embd, xb.data(), chb2.data(),
                         n_threads);
            for (uint32_t i = 0; i < cfg.n_ff; i++) {
                float g = chb[i];
                chb[i] = (g / (1.0f + expf(-g))) * chb2[i];
            }
            cpu_gemv_any(layers[0].c_wdown, 0, cfg.n_embd, cfg.n_ff, chb.data(), c_ffn.data(),
                         n_threads);
            float ffn_diff = 0.0f;
            for (uint32_t i = 0; i < cfg.n_embd; i++) {
                float d = fabsf(g_ffn[i] - c_ffn[i]);
                if (d > ffn_diff) {
                    ffn_diff = d;
                }
            }
            log_printf(
                "petrallm: --verify layer0 GPU-FFN(SwiGLU+SplitK) max_abs_diff = %.6e (%s)\n",
                ffn_diff, ffn_diff < 5e-3f ? "PASS" : "MISMATCH");
        }

        /* Stage 5: Verify FULL GPU-resident Layer 0 (RMSNorm+QKV+Bias+RoPE+KV+FlashGQA+Wo+Res+FFN)
         * at pos=0 & pos=1 + Argmax! */
        if (gpu_full_resident) {
            const auto &L = layers[0];
            uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
            float inv_sqrt_hd = 1.0f / sqrtf((float)cfg.head_dim);
            int test_toks[2] = {cfg.im_start_id >= 0 ? cfg.im_start_id : 1, 2};
            float full_diff = 0.0f;
            for (uint32_t p = 0; p < 2u; p++) {
                dequant_embd_row(test_toks[p], x.data());
                std::vector<float> cx = x;

                /* GPU full layer 0 */
                if (!gpu.upload_bytes(gpu.x_va, x.data(), (uint64_t)cfg.n_embd * 4ull)) {
                    return;
                }

                gpu.batch_begin();
                rec_gpu_layer(0u, p, false, 0ull);

                if (!gpu.batch_flush_and_wait()) {
                    return;
                }

                std::vector<float> gx(cfg.n_embd);

                if (!gpu.download_bytes(gx.data(), gpu.x_va, (uint64_t)cfg.n_embd * 4ull)) {
                    return;
                }

                /* Exact CPU Layer 0 reference */
                rmsnorm(xb.data(), cx.data(), L.attn_norm.data(), cfg.n_embd, cfg.rms_eps);
                cpu_gemv_any(L.c_wq, 0, cfg.n_embd, cfg.n_embd, xb.data(), q.data(), n_threads);
                cpu_gemv_any(L.c_wk, 0, cfg.kv_dim, cfg.n_embd, xb.data(), k.data(), n_threads);
                cpu_gemv_any(L.c_wv, 0, cfg.kv_dim, cfg.n_embd, xb.data(), v.data(), n_threads);
                add_bias(q.data(), L.bq);
                add_bias(k.data(), L.bk);
                add_bias(v.data(), L.bv);
                const float *rc = rope_cos.data() + (size_t)p * (cfg.head_dim / 2);
                const float *rs = rope_sin.data() + (size_t)p * (cfg.head_dim / 2);
                apply_rope_cached(q.data(), cfg.n_heads, cfg.head_dim, rc, rs, cfg.rope_neox);
                apply_rope_cached(k.data(), cfg.n_kv_heads, cfg.head_dim, rc, rs, cfg.rope_neox);
                memcpy(k_cache[0].data() + (size_t)p * cfg.kv_dim, k.data(),
                       (size_t)cfg.kv_dim * 4);
                memcpy(v_cache[0].data() + (size_t)p * cfg.kv_dim, v.data(),
                       (size_t)cfg.kv_dim * 4);
                for (uint32_t h = 0; h < cfg.n_heads; h++) {
                    const float *qh = q.data() + (size_t)h * cfg.head_dim;
                    uint32_t kvh = h / kv_mul;
                    for (uint32_t t = 0; t <= p; t++) {
                        const float *kh =
                            k_cache[0].data() + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                        att[t] = dot_f32_avx2(qh, kh, cfg.head_dim) * inv_sqrt_hd;
                    }
                    softmax_inplace(att.data(), p + 1u);
                    float *oh = xb.data() + (size_t)h * cfg.head_dim;
                    memset(oh, 0, (size_t)cfg.head_dim * 4);
                    for (uint32_t t = 0; t <= p; t++) {
                        const float *vh =
                            v_cache[0].data() + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                        fmadd_f32_avx2(oh, vh, att[t], cfg.head_dim);
                    }
                }
                cpu_gemv_any(L.c_wo, 0, cfg.n_embd, cfg.n_embd, xb.data(), xb2.data(), n_threads);
                vec_add_inplace(cx.data(), xb2.data(), cfg.n_embd);
                rmsnorm(xb.data(), cx.data(), L.ffn_norm.data(), cfg.n_embd, cfg.rms_eps);
                cpu_gemv_any(L.c_wgate, 0, cfg.n_ff, cfg.n_embd, xb.data(), hb.data(), n_threads);
                cpu_gemv_any(L.c_wup, 0, cfg.n_ff, cfg.n_embd, xb.data(), hb2.data(), n_threads);
                for (uint32_t i = 0; i < cfg.n_ff; i++) {
                    float g = hb[i];
                    hb[i] = (g / (1.0f + expf(-g))) * hb2[i];
                }
                cpu_gemv_any(L.c_wdown, 0, cfg.n_embd, cfg.n_ff, hb.data(), xb2.data(), n_threads);
                vec_add_inplace(cx.data(), xb2.data(), cfg.n_embd);
                for (uint32_t i = 0; i < cfg.n_embd; i++) {
                    full_diff = std::max(full_diff, fabsf(gx[i] - cx[i]));
                }
            }
            log_printf("petrallm: --verify layer0 FULL-GPU-RESIDENT (pos 0..1, "
                       "FlashGQA+RoPE+RMSNorm) max_abs_diff = %.6e (%s)\n",
                       full_diff, full_diff < 2e-2f ? "PASS" : "MISMATCH");

            /* Verify GPU argmax_f32 over full padded vocab */
            std::vector<float> test_log(v_pad, -10.0f);
            for (uint32_t i = 0; i < cfg.vocab_size; i++) {
                test_log[i] = -5.0f + (float)(i & 1023u) * 0.004f;
            }
            for (uint32_t i = cfg.vocab_size; i < v_pad; i++) {
                test_log[i] = -1e30f;
            }
            uint32_t exp_tok = 123457u % cfg.vocab_size;
            test_log[exp_tok] = 42.5f;

            if (!gpu.upload_bytes(gpu.y0_va, test_log.data(), (uint64_t)v_pad * 4ull)) {
                return;
            }

            gpu.batch_begin();
            gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, v_pad, false);

            if (!gpu.batch_flush_and_wait()) {
                return;
            }

            uint32_t got_tok = 0xFFFFFFFFu;
            if (!gpu.download_bytes(&got_tok, gpu.argmax_va, 4ull)) {
                return;
            }

            log_printf("petrallm: --verify GPU-Argmax (V=%u) got=%u exp=%u (%s)\n", cfg.vocab_size,
                       got_tok, exp_tok, got_tok == exp_tok ? "PASS" : "MISMATCH");

            if (v_pad > cfg.vocab_size) {
                std::vector<float> pad_neg(v_pad - cfg.vocab_size, -1e30f);
                gpu.upload_bytes(gpu.y0_va + (uint64_t)cfg.vocab_size * 4ull, pad_neg.data(),
                                 (uint64_t)pad_neg.size() * 4ull);
            }

            /* Verify batched GPU GEMM4 prefill (B=8) vs 8x sequential forward_gpu_resident */
            if (prefill_max_B >= 8u && cfg.n_ctx >= 8u) {
                const uint32_t Bv = 8u;
                int btoks[Bv];
                for (uint32_t i = 0; i < Bv; i++) {
                    btoks[i] = (int)((17u + i * 31u) % std::max(1u, cfg.vocab_size));
                }
                std::vector<float> seq_log(cfg.vocab_size), bat_log(cfg.vocab_size);
                const float *lp = nullptr;
                for (uint32_t i = 0; i < Bv; i++) {
                    lp = forward_gpu_resident(btoks[i], i, i + 1u == Bv, false, nullptr);
                }

                if (!lp || gpu.gpu_err) {
                    return;
                }

                memcpy(seq_log.data(), lp, (size_t)cfg.vocab_size * sizeof(float));

                lp = prefill_gpu_resident(btoks, Bv, 0u, true, false, nullptr);
                if (!lp || gpu.gpu_err) {
                    return;
                }

                memcpy(bat_log.data(), lp, (size_t)cfg.vocab_size * sizeof(float));
                float pf_diff = 0.0f;
                int seq_best = 0, bat_best = 0;
                for (uint32_t i = 0; i < cfg.vocab_size; i++) {
                    pf_diff = std::max(pf_diff, fabsf(bat_log[i] - seq_log[i]));

                    if (seq_log[i] > seq_log[seq_best]) {
                        seq_best = (int)i;
                    }

                    if (bat_log[i] > bat_log[bat_best]) {
                        bat_best = (int)i;
                    }
                }
                log_printf("petrallm: --verify GPU-PREFILL-BATCH (B=%u, %u layers) "
                           "max_logit_diff=%.6e top1=%d/%d (%s)\n",
                           Bv, cfg.n_layers, pf_diff, bat_best, seq_best,
                           (pf_diff < 5e-2f && bat_best == seq_best) ? "PASS" : "MISMATCH");
            }
        }
    }

    /* Batched GPU + compact native-quant CPU Sparse MoE + Shared Expert block */
    void run_moe_block(const LayerWeights &L, const float *in_x, float *out_y,
                       bool precomputed_router = false)
    {
        double tr0 = prof_now_ms();
        uint32_t E = cfg.n_experts;
        uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;
        uint32_t Fexp = cfg.n_ff_exp ? cfg.n_ff_exp : cfg.n_ff;

        if (sc_moe_r.size() < E + 1u) {
            sc_moe_r.resize(E + 1u);
        }

        if (sc_moe_top_e.size() < Kexp) {
            sc_moe_top_e.resize(Kexp);
            sc_moe_top_w.resize(Kexp);
        }

        float *r_sc = sc_moe_r.data();

        if (!precomputed_router) {
            if (E >= 64u && n_threads > 1) {
                struct RouterJob {
                    const float *w, *x;
                    float *out;
                    uint32_t E, D;
                } rj = {L.moe_router.data(), in_x, r_sc, E, cfg.n_embd};
                int nt = std::min(n_threads, (int)std::max(1u, E / 16u));
                worker_pool().run(
                    nt,
                    [](void *vp, int tid, int n) {
                        auto *j = (const RouterJob *)vp;
                        uint32_t e0 = (uint32_t)((uint64_t)tid * j->E / n);
                        uint32_t e1 = (uint32_t)((uint64_t)(tid + 1) * j->E / n);
                        uint32_t e = e0;
                        for (; e + 1 < e1; e += 2) {
                            dot_f32_2rows_avx2(j->w + (size_t)e * j->D,
                                               j->w + (size_t)(e + 1) * j->D, j->x, j->D, j->out[e],
                                               j->out[e + 1]);
                        }

                        if (e < e1) {
                            j->out[e] = dot_f32_avx2(j->w + (size_t)e * j->D, j->x, j->D);
                        }
                    },
                    &rj);
            } else {
                for (uint32_t e = 0; e < E; e++) {
                    r_sc[e] = dot_f32_avx2(L.moe_router.data() + (size_t)e * cfg.n_embd, in_x,
                                           cfg.n_embd);
                }
            }
        }

        softmax_inplace(r_sc, E);
        uint32_t *top_e = sc_moe_top_e.data();
        float *top_w = sc_moe_top_w.data();
        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
            top_e[k_i] = 0;
            top_w[k_i] = -1.0f;
        }
        for (uint32_t e = 0; e < E; e++) {
            if (r_sc[e] > top_w[Kexp - 1]) {
                uint32_t j = Kexp - 1;
                while (j > 0 && r_sc[e] > top_w[j - 1]) {
                    top_w[j] = top_w[j - 1];
                    top_e[j] = top_e[j - 1];
                    j--;
                }
                top_w[j] = r_sc[e];
                top_e[j] = e;
            }
        }
        float wsum = 0.0f;
        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
            wsum += top_w[k_i];
        }

        if (wsum > 0.0f) {
            for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                top_w[k_i] /= wsum;
            }
        }

        q4_prof.router_ms += prof_now_ms() - tr0;

        auto eval_sh_scale = [&]() -> float {
            if (L.shexp_gate_inp.empty()) {
                return 1.0f;
            }

            float gs = (precomputed_router && L.router_has_shexp_row)
                           ? sc_moe_r[E]
                           : dot_f32_avx2(L.shexp_gate_inp.data(), in_x, cfg.n_embd);
            return 1.0f / (1.0f + expf(-gs));
        };

        bool batch_shexp = L.has_shexp && L.attn_on_gpu && L.moe_on_gpu;

        if (L.moe_on_gpu) {
            double tm0 = prof_now_ms();
            memset(out_y, 0, (size_t)cfg.n_embd * 4);
            uint32_t cnt = Kexp + (batch_shexp ? 1u : 0u);
            const GpuMatrix *g_ptrs[16], *u_ptrs[16], *d_ptrs[16];

            if (sc_moe_outs.size() < (size_t)cnt * cfg.n_embd) {
                sc_moe_outs.resize((size_t)cnt * cfg.n_embd);
            }

            float *outs = sc_moe_outs.data();

            if (cnt <= 16u) {
                for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                    uint32_t e = top_e[k_i];
                    g_ptrs[k_i] = &L.g_moe_gate[e];
                    u_ptrs[k_i] = &L.g_moe_up[e];
                    d_ptrs[k_i] = &L.g_moe_down[e];
                }

                if (batch_shexp) {
                    g_ptrs[Kexp] = &L.g_shexp_gate;
                    u_ptrs[Kexp] = &L.g_shexp_up;
                    d_ptrs[Kexp] = &L.g_shexp_down;
                }

                if (!gpu.run_moe_batch_gpu(g_ptrs, u_ptrs, d_ptrs, cnt, in_x, outs)) {
                    return;
                }

                for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                    fmadd_f32_avx2(out_y, outs + (size_t)k_i * cfg.n_embd, top_w[k_i], cfg.n_embd);
                }

                if (batch_shexp) {
                    fmadd_f32_avx2(out_y, outs + (size_t)Kexp * cfg.n_embd, eval_sh_scale(),
                                   cfg.n_embd);
                    q4_prof.moe_gpu_ms += prof_now_ms() - tm0;
                    return;
                }
            } else {
                if (sc_moe_eout.size() < cfg.n_embd) {
                    sc_moe_eout.resize(cfg.n_embd);
                }

                for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                    uint32_t e = top_e[k_i];
                    if (!gpu.run_ffn_gpu(L.g_moe_gate[e], L.g_moe_up[e], L.g_moe_down[e], in_x,
                                         sc_moe_eout.data())) {
                        return;
                    }

                    fmadd_f32_avx2(out_y, sc_moe_eout.data(), top_w[k_i], cfg.n_embd);
                }
            }

            q4_prof.moe_gpu_ms += prof_now_ms() - tm0;
        } else if (L.moe_vram_count > 0u) {
            /* Partial-layer hybrid MoE: run VRAM-resident experts + shared expert on GPU
             * concurrently with CPU experts! */
            uint32_t gpu_cnt = 0u, cpu_cnt = 0u;
            const GpuMatrix *g_ptrs[16], *u_ptrs[16], *d_ptrs[16];
            float gpu_wts[16];
            uint32_t cpu_e[16];
            float cpu_w[16];
            for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                uint32_t e = top_e[k_i];
                if (e < L.moe_vram_count && gpu_cnt < 15u) {
                    g_ptrs[gpu_cnt] = &L.g_moe_gate[e];
                    u_ptrs[gpu_cnt] = &L.g_moe_up[e];
                    d_ptrs[gpu_cnt] = &L.g_moe_down[e];
                    gpu_wts[gpu_cnt] = top_w[k_i];
                    gpu_cnt++;
                } else {
                    cpu_e[cpu_cnt] = e;
                    cpu_w[cpu_cnt] = top_w[k_i];
                    cpu_cnt++;
                }
            }

            bool include_sh = L.has_shexp && L.attn_on_gpu && (gpu_cnt < 16u);
            if (include_sh) {
                g_ptrs[gpu_cnt] = &L.g_shexp_gate;
                u_ptrs[gpu_cnt] = &L.g_shexp_up;
                d_ptrs[gpu_cnt] = &L.g_shexp_down;
                gpu_wts[gpu_cnt] = eval_sh_scale();
                gpu_cnt++;
            }

            PetraGpuEngine::AsyncMoeBatchJob mjob;
            bool gpu_started = false;

            if (gpu_cnt > 0u) {
                double ts0 = prof_now_ms();
                gpu_started =
                    gpu.start_moe_batch_gpu_async(g_ptrs, u_ptrs, d_ptrs, gpu_cnt, in_x, mjob);
                q4_prof.moe_gpu_ms += prof_now_ms() - ts0;

                if (!gpu_started && gpu.gpu_err) {
                    return;
                }

                if (!gpu_started) {
                    /* Fallback if scratch exceeded: run all on CPU */
                    cpu_cnt = Kexp;
                    for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                        cpu_e[k_i] = top_e[k_i];
                        cpu_w[k_i] = top_w[k_i];
                    }
                    include_sh = false;
                }
            }

            double tc0 = prof_now_ms();

            if (cpu_cnt > 0u) {
                if (sc_moe_hb.size() < (size_t)cpu_cnt * Fexp) {
                    sc_moe_hb.resize((size_t)cpu_cnt * Fexp);
                }

                run_moe_cpu_fused(L.moe_gate_exps, L.moe_up_exps, L.moe_down_exps, cpu_e, cpu_w,
                                  cpu_cnt, Fexp, cfg.n_embd, in_x, sc_moe_hb.data(), out_y,
                                  n_threads);
            } else {
                memset(out_y, 0, (size_t)cfg.n_embd * 4);
            }

            q4_prof.moe_cpu_ms += prof_now_ms() - tc0;

            if (gpu_started) {
                double ts1 = prof_now_ms();

                if (sc_moe_outs.size() < (size_t)gpu_cnt * cfg.n_embd) {
                    sc_moe_outs.resize((size_t)gpu_cnt * cfg.n_embd);
                }

                if (!gpu.finish_moe_batch_gpu_async(mjob, sc_moe_outs.data())) {
                    return;
                }

                for (uint32_t i = 0; i < gpu_cnt; i++) {
                    fmadd_f32_avx2(out_y, sc_moe_outs.data() + (size_t)i * cfg.n_embd, gpu_wts[i],
                                   cfg.n_embd);
                }
                q4_prof.moe_gpu_ms += prof_now_ms() - ts1;

                if (include_sh) {
                    return;
                }
            }
        } else {
            /* Overlap GPU shared expert concurrently while 12 CPU threads run fused Top-K MoE! */
            PetraGpuEngine::AsyncFfnJob sh_job;

            bool overlap_sh = L.has_shexp && L.attn_on_gpu;
            if (overlap_sh) {
                double ts0 = prof_now_ms();

                if (!gpu.start_ffn_gpu_async(L.g_shexp_gate, L.g_shexp_up, L.g_shexp_down, in_x,
                                             sh_job)) {
                    return;
                }

                q4_prof.shexp_ms += prof_now_ms() - ts0;
            }

            double tc0 = prof_now_ms();

            if (sc_moe_hb.size() < (size_t)Kexp * Fexp) {
                sc_moe_hb.resize((size_t)Kexp * Fexp);
            }

            run_moe_cpu_fused(L.moe_gate_exps, L.moe_up_exps, L.moe_down_exps, top_e, top_w, Kexp,
                              Fexp, cfg.n_embd, in_x, sc_moe_hb.data(), out_y, n_threads);
            q4_prof.moe_cpu_ms += prof_now_ms() - tc0;

            if (overlap_sh) {
                double ts1 = prof_now_ms();

                if (sc_moe_eout.size() < cfg.n_embd) {
                    sc_moe_eout.resize(cfg.n_embd);
                }

                if (!gpu.finish_ffn_gpu_async(sh_job, sc_moe_eout.data())) {
                    return;
                }

                fmadd_f32_avx2(out_y, sc_moe_eout.data(), eval_sh_scale(), cfg.n_embd);
                q4_prof.shexp_ms += prof_now_ms() - ts1;
                return;
            }
        }

        if (L.has_shexp) {
            double ts0 = prof_now_ms();

            if (sc_moe_eout.size() < cfg.n_embd) {
                sc_moe_eout.resize(cfg.n_embd);
            }

            float sh_scale = eval_sh_scale();

            if (L.attn_on_gpu) {
                if (!gpu.run_ffn_gpu(L.g_shexp_gate, L.g_shexp_up, L.g_shexp_down, in_x,
                                     sc_moe_eout.data())) {
                    return;
                }
            } else {
                uint32_t Fsh = L.shexp_ff;
                if (hb.size() < Fsh) {
                    hb.resize(Fsh);
                    hb2.resize(Fsh);
                }

                cpu_gemv_any(L.c_shexp_gate, 0, Fsh, cfg.n_embd, in_x, hb.data(), n_threads);
                cpu_gemv_any(L.c_shexp_up, 0, Fsh, cfg.n_embd, in_x, hb2.data(), n_threads);
                silu_inplace_avx2(hb.data(), Fsh);
                for (uint32_t i = 0; i < Fsh; i++) {
                    hb[i] *= hb2[i];
                }
                cpu_gemv_any(L.c_shexp_down, 0, cfg.n_embd, Fsh, hb.data(), sc_moe_eout.data(),
                             n_threads);
            }

            fmadd_f32_avx2(out_y, sc_moe_eout.data(), sh_scale, cfg.n_embd);
            q4_prof.shexp_ms += prof_now_ms() - ts0;
        }
    }

    /* Batched MoE block for B tokens (uses expert-grouped GEMM on CPU MoE layers) */
    void run_moe_block_batch(const LayerWeights &L, const float *X, float *Y, uint32_t B)
    {
        if (B == 0u) {
            return;
        }

        if (B == 1u || L.moe_on_gpu || L.moe_vram_count > 0u) {
            for (uint32_t t = 0; t < B; t++) {
                run_moe_block(L, X + (size_t)t * cfg.n_embd, Y + (size_t)t * cfg.n_embd);

                if (gpu.gpu_err) {
                    return;
                }
            }
            return;
        }

        uint32_t E = cfg.n_experts;
        uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;
        uint32_t Fexp = cfg.n_ff_exp ? cfg.n_ff_exp : cfg.n_ff;
        uint32_t D = cfg.n_embd;

        std::vector<float> r_all((size_t)B * E);
        for (uint32_t e = 0; e < E; e++) {
            const float *wr = L.moe_router.data() + (size_t)e * D;
            uint32_t t = 0;
            for (; t + 3u < B; t += 4u) {
                float o[4];
                dot_f32_1row_4tok_avx2(wr, X + (size_t)t * D, X + (size_t)(t + 1u) * D,
                                       X + (size_t)(t + 2u) * D, X + (size_t)(t + 3u) * D, D, o);
                r_all[(size_t)t * E + e] = o[0];
                r_all[(size_t)(t + 1u) * E + e] = o[1];
                r_all[(size_t)(t + 2u) * E + e] = o[2];
                r_all[(size_t)(t + 3u) * E + e] = o[3];
            }
            for (; t < B; t++) {
                r_all[(size_t)t * E + e] = dot_f32_avx2(wr, X + (size_t)t * D, D);
            }
        }

        std::vector<uint32_t> top_e((size_t)B * Kexp);
        std::vector<float> top_w((size_t)B * Kexp);
        for (uint32_t t = 0; t < B; t++) {
            float *r_sc = r_all.data() + (size_t)t * E;
            softmax_inplace(r_sc, E);
            uint32_t *te = top_e.data() + (size_t)t * Kexp;
            float *tw = top_w.data() + (size_t)t * Kexp;
            for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                te[k_i] = 0;
                tw[k_i] = -1.0f;
            }
            for (uint32_t e = 0; e < E; e++) {
                if (r_sc[e] > tw[Kexp - 1u]) {
                    uint32_t j = Kexp - 1u;
                    while (j > 0u && r_sc[e] > tw[j - 1u]) {
                        tw[j] = tw[j - 1u];
                        te[j] = te[j - 1u];
                        j--;
                    }
                    tw[j] = r_sc[e];
                    te[j] = e;
                }
            }
            float wsum = 0.0f;
            for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                wsum += tw[k_i];
            }

            if (wsum > 0.0f) {
                for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                    tw[k_i] /= wsum;
                }
            }
        }

        run_moe_cpu_batch(L.moe_gate_exps, L.moe_up_exps, L.moe_down_exps, E, top_e.data(),
                          top_w.data(), Kexp, Fexp, D, X, D, Y, D, B, n_threads);

        if (L.has_shexp) {
            std::vector<float> sh_out((size_t)B * D);

            if (L.attn_on_gpu) {
                for (uint32_t t = 0; t < B; t++) {
                    if (!gpu.run_ffn_gpu(L.g_shexp_gate, L.g_shexp_up, L.g_shexp_down,
                                         X + (size_t)t * D, sh_out.data() + (size_t)t * D)) {
                        return;
                    }
                }
            } else {
                uint32_t Fsh = L.shexp_ff;
                std::vector<float> sh_g((size_t)B * Fsh), sh_u((size_t)B * Fsh);
                cpu_gemm_any(L.c_shexp_gate, 0, Fsh, D, X, D, sh_g.data(), Fsh, B, n_threads);
                cpu_gemm_any(L.c_shexp_up, 0, Fsh, D, X, D, sh_u.data(), Fsh, B, n_threads);
                swiglu_inplace_avx2(sh_g.data(), sh_u.data(), B * Fsh);
                cpu_gemm_any(L.c_shexp_down, 0, D, Fsh, sh_g.data(), Fsh, sh_out.data(), D, B,
                             n_threads);
            }

            for (uint32_t t = 0; t < B; t++) {
                float sc = 1.0f;

                if (!L.shexp_gate_inp.empty()) {
                    float gs = dot_f32_avx2(L.shexp_gate_inp.data(), X + (size_t)t * D, D);
                    sc = 1.0f / (1.0f + expf(-gs));
                }

                fmadd_f32_avx2(Y + (size_t)t * D, sh_out.data() + (size_t)t * D, sc, D);
            }
        }
    }

    /* Qwen4-Exp Hyper-Connection Mixer (zero per-token heap allocs + AVX2 sigmoid collapse) */
    void run_hc_mix(const float *rhc, const std::vector<float> &w_norm, bool on_gpu,
                    const GpuMatrix &g_di, const CpuTensor &c_di, const GpuMatrix &g_up,
                    const CpuTensor &c_up, bool has_inject, float *out_cur, float *out_inject,
                    bool exact_f32 = false)
    {
        double th0 = prof_now_ms();
        uint32_t D = cfg.n_embd;
        uint32_t hc = cfg.hc_count ? cfg.hc_count : 4u;
        uint32_t hc_dim = hc * D;
        uint32_t lr = cfg.hc_low_rank ? cfg.hc_low_rank : 256u;
        float inv_hc = 1.0f / (float)hc;

        if (sc_hc_xn.size() < hc_dim) {
            sc_hc_xn.resize(hc_dim);
        }

        uint32_t di_rows = has_inject ? (lr + hc) : lr;
        if (sc_hc_lo.size() < di_rows) {
            sc_hc_lo.resize(di_rows);
        }

        if (sc_hc_gate.size() < hc_dim) {
            sc_hc_gate.resize(hc_dim);
        }

        /* Grouped RMSNorm per stream [D, hc] */
        for (uint32_t s = 0; s < hc; s++) {
            rmsnorm(sc_hc_xn.data() + (size_t)s * D, rhc + (size_t)s * D,
                    w_norm.data() + (size_t)s * D, D, cfg.rms_eps);
        }

        /* Down (+ Inject) projection scaled by 1/hc */
        if (on_gpu) {
            if (!gpu.run_gemv1(g_di, sc_hc_xn.data(), sc_hc_lo.data())) {
                return;
            }
        } else {
            cpu_gemv_any(c_di, 0, di_rows, hc_dim, sc_hc_xn.data(), sc_hc_lo.data(), n_threads,
                         exact_f32);
        }

        for (uint32_t i = 0; i < di_rows; i++) {
            sc_hc_lo[i] *= inv_hc;
        }

        if (has_inject && out_inject) {
            for (uint32_t s = 0; s < hc; s++) {
                out_inject[s] = sc_hc_lo[lr + s];
            }
        }

        /* SiLU on low-rank bottleneck */
        silu_inplace_avx2(sc_hc_lo.data(), lr);

        /* Up projection -> gate [hc_dim] */
        if (on_gpu) {
            if (!gpu.run_gemv1(g_up, sc_hc_lo.data(), sc_hc_gate.data())) {
                return;
            }
        } else {
            cpu_gemv_any(c_up, 0, hc_dim, lr, sc_hc_lo.data(), sc_hc_gate.data(), n_threads,
                         exact_f32);
        }

        /* Gated mean collapse over hc streams via AVX2 exp256_ps */
        hc_collapse_avx2(out_cur, sc_hc_xn.data(), sc_hc_gate.data(), hc, D);
        q4_prof.hc_ms += prof_now_ms() - th0;
    }

    void run_hc_combine(float *rhc, const float *block_out, const float *inject)
    {
        uint32_t D = cfg.n_embd;
        uint32_t hc = cfg.hc_count ? cfg.hc_count : 4u;
        for (uint32_t s = 0; s < hc; s++) {
            float w = 2.0f / (1.0f + expf(-inject[s]));
            fmadd_f32_avx2(rhc + (size_t)s * D, block_out, w, D);
        }
    }

    /* Streamed on-demand NVMe PLE hashed n-gram lookup (zero per-token heap allocs) */
    void ple_lookup_nvme(int token)
    {
        uint32_t n_gram = cfg.ple_ngram_size;
        uint32_t per_gram = cfg.ple_heads_per_ngram;
        uint32_t n_heads = (n_gram >= 2) ? (n_gram - 1u) * per_gram : 0u;

        uint32_t hd = cfg.ple_head_dim;
        if (!ple_open || !n_heads || !hd) {
            return;
        }

        size_t total = (size_t)n_heads * hd;
        if (sc_ple_emb.size() < total) {
            sc_ple_emb.resize(total);
        }

        memset(sc_ple_emb.data(), 0, total * sizeof(float));

        int32_t eos = cfg.ple_eos_token_id;

        if (sc_ple_wctx.size() < n_gram) {
            sc_ple_wctx.resize(n_gram);
        }

        sc_ple_wctx[0] = (int64_t)token;
        bool cut = false;
        for (uint32_t s = 1; s < n_gram; s++) {
            int t = (cut || s > tok_hist.size()) ? -1 : tok_hist[tok_hist.size() - s];
            cut = cut || (t < 0) || (t == eos);
            sc_ple_wctx[s] = cut ? (int64_t)eos : (int64_t)t;
        }

        sc_ple_tmp.type = ple_type;

        if (sc_ple_tmp.data.size() < ple_row_bytes) {
            sc_ple_tmp.data.resize(ple_row_bytes);
        }

        bool use_cache = (ple_cache_keys.size() == PLE_CACHE_SIZE) &&
                         (ple_cache_vals.size() >= (size_t)PLE_CACHE_SIZE * ple_row_bytes);
        for (uint32_t n = 2; n <= n_gram; n++) {
            uint64_t mixed = (uint64_t)sc_ple_wctx[0] * cfg.ple_layer_multipliers[0];
            for (uint32_t j = 1; j < n; j++) {
                mixed ^= (uint64_t)sc_ple_wctx[j] * cfg.ple_layer_multipliers[j];
            }
            uint32_t base = (n - 2u) * per_gram;
            for (uint32_t g = 0; g < per_gram; g++) {
                uint32_t hi = base + g;
                uint64_t row = (mixed % cfg.ple_head_vocab_sizes[hi]) + cfg.ple_head_offsets[hi];

                if (!ple_ram_chunks.empty()) {
                    uint64_t boff = row * (uint64_t)ple_row_bytes;
                    if (boff + ple_row_bytes <= ple_ram_bytes) {
                        uint64_t ci = boff / PLE_CHUNK_BYTES;

                        uint64_t co = boff % PLE_CHUNK_BYTES;
                        if (co + ple_row_bytes <= PLE_CHUNK_BYTES) {
                            memcpy(sc_ple_tmp.data.data(), ple_ram_chunks[(size_t)ci] + co,
                                   ple_row_bytes);
                        } else {
                            size_t n1 = (size_t)(PLE_CHUNK_BYTES - co);
                            memcpy(sc_ple_tmp.data.data(), ple_ram_chunks[(size_t)ci] + co, n1);
                            memcpy(sc_ple_tmp.data.data() + n1, ple_ram_chunks[(size_t)(ci + 1u)],
                                   ple_row_bytes - n1);
                        }

                        sc_ple_tmp.dequant_row(0, hd, sc_ple_emb.data() + (size_t)hi * hd);
                    }

                    continue;
                }

                if (use_cache) {
                    uint32_t slot = (uint32_t)(row & (PLE_CACHE_SIZE - 1u));
                    uint8_t *cptr = ple_cache_vals.data() + (size_t)slot * ple_row_bytes;

                    if (ple_cache_keys[slot] == row + 1ull) {
                        memcpy(sc_ple_tmp.data.data(), cptr, ple_row_bytes);
                        sc_ple_tmp.dequant_row(0, hd, sc_ple_emb.data() + (size_t)hi * hd);
                        continue;
                    }

                    if (ple_reader.read_unbuffered(ple_abs_off + row * (uint64_t)ple_row_bytes,
                                                   sc_ple_tmp.data.data(), ple_row_bytes)) {
                        memcpy(cptr, sc_ple_tmp.data.data(), ple_row_bytes);
                        ple_cache_keys[slot] = row + 1ull;
                        sc_ple_tmp.dequant_row(0, hd, sc_ple_emb.data() + (size_t)hi * hd);
                    }
                } else if (ple_reader.read_unbuffered(ple_abs_off + row * (uint64_t)ple_row_bytes,
                                                      sc_ple_tmp.data.data(), ple_row_bytes)) {
                    sc_ple_tmp.dequant_row(0, hd, sc_ple_emb.data() + (size_t)hi * hd);
                }
            }
        }
    }

    /* Bit-exact Qwen4-Exp forward pass (VRAM-resident HC + GPU GDN + persistent pool + async MoE)
     */
    const float *forward_qwen4exp(int token, uint32_t pos, bool compute_logits,
                                  bool use_gpu_argmax = false, int *argmax_out = nullptr)
    {
        if (gpu.gpu_err) {
            if (argmax_out) {
                *argmax_out = -1;
            }

            return nullptr;
        }

        if (pos == 0u) {
            qsa_kv_synced_cpu = false;
        }

        ensure_kv_cap(pos + 1u);
        ensure_rope_pos(pos);
        uint32_t D = cfg.n_embd;
        uint32_t hc = cfg.hc_count ? cfg.hc_count : 4u;
        uint32_t hc_dim = hc * D;
        uint32_t lr = cfg.hc_low_rank ? cfg.hc_low_rank : 256u;
        uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
        uint32_t rdim = cfg.rope_dim ? cfg.rope_dim : cfg.head_dim;
        float inv_sqrt_hd = 1.0f / sqrtf((float)cfg.head_dim);

        /* 0. PLE lookup (GPU-batched with Layer 0 when ple_on_gpu, or CPU-overlapped) + Token
         * embedding -> hc streams */
        bool ple_gpu_l0 = ple_open && (cfg.n_layers >= 2u) && layers[0].is_recr &&
                          layers[0].gdn_on_gpu && layers[0].hc_attn_norm_va &&
                          layers[0].hc_ffn_norm_va && layers[1].is_ple && layers[1].ple_on_gpu;
        bool overlap_ple_l0 = !ple_gpu_l0 && ple_open && (cfg.n_layers >= 2u) &&
                              layers[0].is_recr && layers[0].gdn_on_gpu &&
                              layers[0].hc_attn_norm_va && layers[0].hc_ffn_norm_va &&
                              layers[1].is_ple;
        bool ple_precomputed = false;

        if (!overlap_ple_l0) {
            if (ple_open) {
                double tp0 = prof_now_ms();
                ple_lookup_nvme(token);

                if (ple_gpu_l0 && !sc_ple_emb.empty()) {
                    if (!gpu.upload_bytes(gpu.ple_emb_va, sc_ple_emb.data(),
                                          (uint64_t)sc_ple_emb.size() * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    gpu.gpu_dma_ms += (prof_now_ms() - tp0);
                }

                q4_prof.ple_ms += prof_now_ms() - tp0;
            }

            tok_hist.push_back(token);
        }

        dequant_embd_row(token, x.data());
        for (uint32_t s = 0; s < hc; s++) {
            memcpy(res_hc.data() + (size_t)s * D, x.data(), (size_t)D * 4);
        }

        bool res_hc_in_vram = false;
        bool pending_hc_comb = false;
        uint64_t pending_hc_comb_va = gpu.q_va;
        bool pending_gpu_add_k = false;
        bool batch_open = false;
        uint32_t tok_promos = 0u;

        auto prep_pending_hc = [&]() {
            if (pending_gpu_add_k) {
                if (!batch_open) {
                    gpu.batch_begin();
                }

                gpu.rec_add(gpu.q_va, gpu.k_va, D, batch_open);
                batch_open = true;
                pending_gpu_add_k = false;
            }
        };

        auto sync_res_hc_to_cpu = [&]() -> bool {
            if (!res_hc_in_vram) {
                return true;
            }

            double th0 = prof_now_ms();

            if (batch_open || pending_hc_comb || pending_gpu_add_k) {
                prep_pending_hc();

                if (!batch_open) {
                    gpu.batch_begin();
                }

                if (pending_hc_comb) {
                    gpu.rec_hc_combine(gpu.res_hc_va, pending_hc_comb_va,
                                       gpu.hc_lo_va + (uint64_t)lr * 4ull, hc, D, batch_open);
                    pending_hc_comb = false;
                    pending_hc_comb_va = gpu.q_va;
                }

                if (!gpu.batch_flush_and_wait()) {
                    return false;
                }

                batch_open = false;
            }

            double th1 = prof_now_ms();

            if (!gpu.download_bytes(res_hc.data(), gpu.res_hc_va, (uint64_t)hc_dim * 4ull)) {
                return false;
            }

            double th2 = prof_now_ms();
            gpu.gpu_gemv_ms += (th1 - th0);
            gpu.gpu_dma_ms += (th2 - th1);
            q4_prof.hc_ms += (th2 - th0);
            res_hc_in_vram = false;
            return true;
        };

        auto ensure_res_hc_in_vram = [&]() -> bool {
            if (res_hc_in_vram) {
                return true;
            }

            double td0 = prof_now_ms();

            if (!gpu.upload_bytes(gpu.res_hc_va, res_hc.data(), (uint64_t)hc_dim * 4ull)) {
                return false;
            }

            double td1 = prof_now_ms();
            gpu.gpu_dma_ms += (td1 - td0);
            q4_prof.hc_ms += (td1 - td0);
            res_hc_in_vram = true;
            return true;
        };

        auto rec_gpu_router = [&](const LayerWeights &L) -> bool {
            if (!L.is_moe || !L.router_on_gpu) {
                return false;
            }

            uint32_t Mp_r = L.g_moe_router.M_pad ? L.g_moe_router.M_pad : L.g_moe_router.M;

            uint32_t sk_r = gpu.choose_split_k(Mp_r, L.g_moe_router.K / 32u, L.g_moe_router.qtype);
            if (sk_r > 1u) {
                gpu.rec_gemv(L.g_moe_router, gpu.xb_va, gpu.y0_va, sk_r, true);
                gpu.rec_splitk_reduce(gpu.y0_va, gpu.y2_va, Mp_r, sk_r, true);
            } else {
                gpu.rec_gemv(L.g_moe_router, gpu.xb_va, gpu.y2_va, 1u, true);
            }

            return true;
        };

        /* Stage 21: Chain full VRAM MoE layer (GPU Top-K + 2D indirect IQ4_XS/Q4_K + shared expert
           + moe_reduce) directly into the open MEC batch with zero host sync or SDMA transfers. */
        auto try_chain_vram_moe = [&](const LayerWeights &L, bool do_gpu_router) -> bool {
            if (!do_gpu_router || !L.moe_on_gpu) {
                return false;
            }

            if (L.has_shexp && !L.attn_on_gpu) {
                return false;
            }

            if (!L.shexp_gate_inp.empty() && !L.router_has_shexp_row) {
                return false;
            }

            uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;

            uint32_t shexp_flag = !L.has_shexp ? 0u : (L.shexp_gate_inp.empty() ? 1u : 2u);
            if (!gpu.rec_moe_indirect_vram(
                    gpu.y2_va, cfg.n_experts, Kexp, L.g_moe_gate_stack, L.g_moe_up_stack,
                    L.g_moe_down_stack, L.has_shexp ? &L.g_shexp_gate : nullptr,
                    L.has_shexp ? &L.g_shexp_up : nullptr, L.has_shexp ? &L.g_shexp_down : nullptr,
                    shexp_flag, gpu.xb_va, gpu.q_va, true)) {
                return false;
            }

            batch_open = true;
            pending_hc_comb = true;
            pending_hc_comb_va = gpu.q_va;
            pending_gpu_add_k = false;

            if (gpu.batch.size() >= 1600u) {
                double tf0 = prof_now_ms();

                if (!gpu.batch_flush_and_wait()) {
                    return false;
                }

                double tf1 = prof_now_ms();
                gpu.gpu_gemv_ms += (tf1 - tf0);
                q4_prof.moe_gpu_ms += (tf1 - tf0);
                batch_open = false;
            }

            return true;
        };

        auto finish_vram_moe_or_ffn = [&](const LayerWeights &L, uint32_t layer_idx,
                                          bool do_gpu_router, bool xb_packed) -> bool {
            if (do_gpu_router) {
                double tr0 = prof_now_ms();
                uint32_t E = cfg.n_experts;
                uint32_t r_rows = E + (L.router_has_shexp_row ? 1u : 0u);

                if (sc_moe_r.size() < E + 1u) {
                    sc_moe_r.resize(E + 1u);
                }

                if (xb_packed) {
                    size_t need_f = 512u + D;
                    if (sc_qkv_pack.size() < need_f) {
                        sc_qkv_pack.resize(need_f);
                    }

                    if (!gpu.download_bytes(sc_qkv_pack.data(), gpu.y2_va,
                                            (uint64_t)need_f * 4ull)) {
                        return false;
                    }

                    memcpy(sc_moe_r.data(), sc_qkv_pack.data(), (size_t)r_rows * 4u);
                    memcpy(xb.data(), sc_qkv_pack.data() + 512u, (size_t)D * 4u);
                } else {
                    if (!gpu.download_bytes(sc_moe_r.data(), gpu.y2_va, (uint64_t)r_rows * 4ull)) {
                        return false;
                    }
                }

                double tr1 = prof_now_ms();
                gpu.gpu_dma_ms += (tr1 - tr0);

                if (L.moe_on_gpu) {
                    uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;
                    bool batch_shexp = L.has_shexp && L.attn_on_gpu;
                    uint32_t cnt = Kexp + (batch_shexp ? 1u : 0u);

                    bool can_vram_moe = (!L.has_shexp || L.attn_on_gpu) &&
                                        (L.shexp_gate_inp.empty() || L.router_has_shexp_row) &&
                                        (cnt <= 16u);
                    if (can_vram_moe) {
                        if (sc_moe_top_e.size() < Kexp) {
                            sc_moe_top_e.resize(Kexp);
                            sc_moe_top_w.resize(Kexp);
                        }

                        float *r_sc = sc_moe_r.data();
                        softmax_inplace(r_sc, E);
                        uint32_t *top_e = sc_moe_top_e.data();
                        float *top_w = sc_moe_top_w.data();
                        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                            top_e[k_i] = 0;
                            top_w[k_i] = -1.0f;
                        }
                        for (uint32_t e = 0; e < E; e++) {
                            if (r_sc[e] > top_w[Kexp - 1]) {
                                uint32_t j = Kexp - 1;
                                while (j > 0 && r_sc[e] > top_w[j - 1]) {
                                    top_w[j] = top_w[j - 1];
                                    top_e[j] = top_e[j - 1];
                                    j--;
                                }
                                top_w[j] = r_sc[e];
                                top_e[j] = e;
                            }
                        }
                        float wsum = 0.0f;
                        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                            wsum += top_w[k_i];
                        }

                        if (wsum > 0.0f) {
                            for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                                top_w[k_i] /= wsum;
                            }
                        }

                        const GpuMatrix *g_ptrs[16], *u_ptrs[16], *d_ptrs[16];
                        float wts_buf[16];
                        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                            uint32_t e = top_e[k_i];
                            g_ptrs[k_i] = &L.g_moe_gate[e];
                            u_ptrs[k_i] = &L.g_moe_up[e];
                            d_ptrs[k_i] = &L.g_moe_down[e];
                            wts_buf[k_i] = top_w[k_i];
                        }

                        if (batch_shexp) {
                            g_ptrs[Kexp] = &L.g_shexp_gate;
                            u_ptrs[Kexp] = &L.g_shexp_up;
                            d_ptrs[Kexp] = &L.g_shexp_down;
                            wts_buf[Kexp] =
                                L.shexp_gate_inp.empty() ? 1.0f : (1.0f / (1.0f + expf(-r_sc[E])));
                        }

                        double tm0 = prof_now_ms();
                        q4_prof.router_ms += (tm0 - tr0);

                        if (!gpu.upload_bytes(gpu.gdn_ba_va, wts_buf, (uint64_t)cnt * 4ull)) {
                            return false;
                        }

                        double tm1 = prof_now_ms();
                        gpu.gpu_dma_ms += (tm1 - tm0);
                        gpu.batch_begin();

                        if (gpu.rec_moe_batch_vram(g_ptrs, u_ptrs, d_ptrs, cnt, gpu.xb_va,
                                                   gpu.gdn_ba_va, gpu.q_va, false)) {
                            q4_prof.moe_gpu_ms += (prof_now_ms() - tm0);
                            batch_open = true;
                            pending_hc_comb = true;
                            pending_hc_comb_va = gpu.q_va;
                            pending_gpu_add_k = false;
                            return true;
                        }

                        gpu.batch.clear();

                        if (!xb_packed &&
                            !gpu.download_bytes(xb.data(), gpu.xb_va, (uint64_t)D * 4ull)) {
                            return false;
                        }

                        run_moe_block(L, xb.data(), xb2.data(), false);

                        if (gpu.gpu_err) {
                            return false;
                        }

                        if (!gpu.upload_bytes(gpu.q_va, xb2.data(), (uint64_t)D * 4ull)) {
                            return false;
                        }

                        pending_hc_comb = true;
                        pending_hc_comb_va = gpu.q_va;
                        pending_gpu_add_k = false;
                        return true;
                    }
                } else {
                    /* Stage 21: CPU MoE layer with Dynamic Hot-Expert VRAM Cache +
                       zero-upload/zero-download GPU shared/cached expert overlap (reduces into k_va
                       and fuses with q_va on GPU). */
                    bool can_gpu_fused = xb_packed && (D % 32u == 0u) &&
                                         ((uint64_t)D * 4ull <= 65536ull) &&
                                         (!L.has_shexp || L.attn_on_gpu) &&
                                         (L.shexp_gate_inp.empty() || L.router_has_shexp_row) &&
                                         (moe_cache.enabled() || L.moe_vram_count > 0u ||
                                          (L.has_shexp && L.attn_on_gpu));
                    if (can_gpu_fused) {
                        uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;
                        uint32_t Fexp = cfg.n_ff_exp ? cfg.n_ff_exp : cfg.n_ff;

                        if (sc_moe_top_e.size() < Kexp) {
                            sc_moe_top_e.resize(Kexp);
                            sc_moe_top_w.resize(Kexp);
                        }

                        float *r_sc = sc_moe_r.data();
                        softmax_inplace(r_sc, E);
                        uint32_t *top_e = sc_moe_top_e.data();
                        float *top_w = sc_moe_top_w.data();
                        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                            top_e[k_i] = 0;
                            top_w[k_i] = -1.0f;
                        }
                        for (uint32_t e = 0; e < E; e++) {
                            if (r_sc[e] > top_w[Kexp - 1u]) {
                                uint32_t j = Kexp - 1u;
                                while (j > 0 && r_sc[e] > top_w[j - 1u]) {
                                    top_w[j] = top_w[j - 1u];
                                    top_e[j] = top_e[j - 1u];
                                    j--;
                                }
                                top_w[j] = r_sc[e];
                                top_e[j] = e;
                            }
                        }
                        float wsum = 0.0f;
                        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                            wsum += top_w[k_i];
                        }

                        if (wsum > 0.0f) {
                            for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                                top_w[k_i] /= wsum;
                            }
                        }

                        uint32_t gpu_cnt = 0u, cpu_cnt = 0u;
                        const GpuMatrix *g_ptrs[16], *u_ptrs[16], *d_ptrs[16];
                        float gpu_wts[16];
                        uint32_t cpu_e[16];
                        float cpu_w[16];

                        bool use_dyn_cache = moe_cache.enabled() &&
                                             (layer_idx < moe_cache.n_layers) && (E == moe_cache.E);
                        if (use_dyn_cache) {
                            moe_cache.clock++;
                        }

                        for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                            uint32_t e = top_e[k_i];

                            if (use_dyn_cache) {
                                size_t key = (size_t)layer_idx * E + e;
                                moe_cache.freq[key]++;
                                moe_cache.lookups++;

                                int32_t slot = moe_cache.slot_of[key];
                                if (slot >= 0 && gpu_cnt < 15u) {
                                    auto &sl = moe_cache.slots[(size_t)slot];
                                    sl.last_use = moe_cache.clock;
                                    moe_cache.hits++;
                                    g_ptrs[gpu_cnt] = &sl.gate;
                                    u_ptrs[gpu_cnt] = &sl.up;
                                    d_ptrs[gpu_cnt] = &sl.down;
                                    gpu_wts[gpu_cnt] = top_w[k_i];
                                    gpu_cnt++;
                                    continue;
                                }
                            } else if (e < L.moe_vram_count && gpu_cnt < 15u) {
                                g_ptrs[gpu_cnt] = &L.g_moe_gate[e];
                                u_ptrs[gpu_cnt] = &L.g_moe_up[e];
                                d_ptrs[gpu_cnt] = &L.g_moe_down[e];
                                gpu_wts[gpu_cnt] = top_w[k_i];
                                gpu_cnt++;
                                continue;
                            }

                            cpu_e[cpu_cnt] = e;
                            cpu_w[cpu_cnt] = top_w[k_i];
                            cpu_cnt++;
                        }

                        if (L.has_shexp && L.attn_on_gpu && gpu_cnt < 16u) {
                            g_ptrs[gpu_cnt] = &L.g_shexp_gate;
                            u_ptrs[gpu_cnt] = &L.g_shexp_up;
                            d_ptrs[gpu_cnt] = &L.g_shexp_down;
                            gpu_wts[gpu_cnt] =
                                L.shexp_gate_inp.empty() ? 1.0f : (1.0f / (1.0f + expf(-r_sc[E])));
                            gpu_cnt++;
                        }

                        double tr2 = prof_now_ms();
                        q4_prof.router_ms += (tr2 - tr0);

                        uint64_t gpu_f = 0;
                        bool gpu_started = false;

                        if (gpu_cnt > 0u) {
                            gpu_started = gpu.start_moe_vram_reduce_async(
                                g_ptrs, u_ptrs, d_ptrs, gpu_wts, gpu_cnt, gpu.xb_va, gpu.k_va,
                                gpu_f);
                            if (!gpu_started) {
                                if (gpu.gpu_err) {
                                    return false;
                                }

                                run_moe_block(L, xb.data(), xb2.data(), true);

                                if (gpu.gpu_err) {
                                    return false;
                                }

                                if (!gpu.upload_bytes(gpu.q_va, xb2.data(), (uint64_t)D * 4ull)) {
                                    return false;
                                }

                                pending_hc_comb = true;
                                pending_hc_comb_va = gpu.q_va;
                                pending_gpu_add_k = false;
                                return true;
                            }
                        }

                        double tc0 = prof_now_ms();

                        if (cpu_cnt > 0u) {
                            if (sc_moe_hb.size() < (size_t)cpu_cnt * Fexp) {
                                sc_moe_hb.resize((size_t)cpu_cnt * Fexp);
                            }

                            run_moe_cpu_fused(L.moe_gate_exps, L.moe_up_exps, L.moe_down_exps,
                                              cpu_e, cpu_w, cpu_cnt, Fexp, D, xb.data(),
                                              sc_moe_hb.data(), xb2.data(), n_threads);
                        }

                        double tc1 = prof_now_ms();
                        q4_prof.moe_cpu_ms += (tc1 - tc0);

                        if (gpu_started) {
                            double tw0 = prof_now_ms();

                            if (!gpu.wait_batch_fence(gpu_f)) {
                                return false;
                            }

                            double tw1 = prof_now_ms();
                            gpu.gpu_gemv_ms += (tw1 - tw0);

                            if (gpu_cnt == 1u && L.has_shexp && L.attn_on_gpu) {
                                q4_prof.shexp_ms += (tw1 - tw0);
                            } else {
                                q4_prof.moe_gpu_ms += (tw1 - tw0);
                            }
                        }

                        if (cpu_cnt > 0u) {
                            double tu0 = prof_now_ms();

                            if (!gpu.upload_bytes(gpu.q_va, xb2.data(), (uint64_t)D * 4ull)) {
                                return false;
                            }

                            double tu1 = prof_now_ms();
                            gpu.gpu_dma_ms += (tu1 - tu0);
                            q4_prof.hc_ms += (tu1 - tu0);
                            pending_hc_comb = true;
                            pending_hc_comb_va = gpu.q_va;
                            pending_gpu_add_k = gpu_started;
                        } else {
                            pending_hc_comb = true;
                            pending_hc_comb_va = gpu.k_va;
                            pending_gpu_add_k = false;
                        }

                        if (use_dyn_cache && cpu_cnt > 0u && tok_promos < 2u) {
                            uint32_t best_e = cpu_e[0];
                            uint32_t best_f = moe_cache.freq[(size_t)layer_idx * E + best_e];
                            for (uint32_t ci = 1u; ci < cpu_cnt; ci++) {
                                uint32_t f = moe_cache.freq[(size_t)layer_idx * E + cpu_e[ci]];
                                if (f > best_f) {
                                    best_f = f;
                                    best_e = cpu_e[ci];
                                }
                            }

                            if (best_f >= 2u && promote_moe_cache_expert(layer_idx, best_e, L)) {
                                tok_promos++;
                            }
                        }

                        return true;
                    }
                }

                q4_prof.router_ms += (tr1 - tr0);

                if (!xb_packed) {
                    double td0 = prof_now_ms();

                    if (!gpu.download_bytes(xb.data(), gpu.xb_va, (uint64_t)D * 4ull)) {
                        return false;
                    }

                    double td1 = prof_now_ms();
                    gpu.gpu_dma_ms += (td1 - td0);
                    q4_prof.hc_ms += (td1 - td0);
                }

                run_moe_block(L, xb.data(), xb2.data(), true);

                if (gpu.gpu_err) {
                    return false;
                }

                double tu0 = prof_now_ms();

                if (!gpu.upload_bytes(gpu.q_va, xb2.data(), (uint64_t)D * 4ull)) {
                    return false;
                }

                double tu1 = prof_now_ms();
                gpu.gpu_dma_ms += (tu1 - tu0);
                q4_prof.hc_ms += (tu1 - tu0);
                pending_hc_comb = true;
                pending_hc_comb_va = gpu.q_va;
                pending_gpu_add_k = false;
                return true;
            }

            double td0 = prof_now_ms();

            if (!gpu.download_bytes(xb.data(), gpu.xb_va, (uint64_t)D * 4ull)) {
                return false;
            }

            double td1 = prof_now_ms();
            gpu.gpu_dma_ms += (td1 - td0);
            q4_prof.hc_ms += (td1 - td0);

            if (L.is_moe) {
                run_moe_block(L, xb.data(), xb2.data(), false);

                if (gpu.gpu_err) {
                    return false;
                }
            } else if (L.ffn_on_gpu) {
                if (!gpu.run_ffn_gpu(L.g_wgate, L.g_wup, L.g_wdown, xb.data(), xb2.data())) {
                    return false;
                }
            } else {
                cpu_gemv_any(L.c_wgate, 0, cfg.n_ff, D, xb.data(), hb.data(), n_threads);
                cpu_gemv_any(L.c_wup, 0, cfg.n_ff, D, xb.data(), hb2.data(), n_threads);
                silu_inplace_avx2(hb.data(), cfg.n_ff);
                for (uint32_t i = 0; i < cfg.n_ff; i++) {
                    hb[i] *= hb2[i];
                }
                cpu_gemv_any(L.c_wdown, 0, D, cfg.n_ff, hb.data(), xb2.data(), n_threads);
            }

            double tu0 = prof_now_ms();

            if (!gpu.upload_bytes(gpu.q_va, xb2.data(), (uint64_t)D * 4ull)) {
                return false;
            }

            double tu1 = prof_now_ms();
            gpu.gpu_dma_ms += (tu1 - tu0);
            q4_prof.hc_ms += (tu1 - tu0);
            pending_hc_comb = true;
            pending_hc_comb_va = gpu.q_va;
            pending_gpu_add_k = false;
            return true;
        };

        for (uint32_t l = 0; l < cfg.n_layers; l++) {
            auto &L = layers[l];

            /* 1. Optional Per-Layer Embedding (PLE, layer 1) */
            if (L.is_ple && ple_open && !sc_ple_emb.empty()) {
                if (!sync_res_hc_to_cpu()) {
                    if (argmax_out) {
                        *argmax_out = -1;
                    }

                    return nullptr;
                }

                double tp1 = prof_now_ms();

                if (ple_gpu_l0 && l == 1u) {
                    if (!gpu.download_bytes(sc_ple_pk.data(), gpu.ple_pk_va,
                                            (uint64_t)hc_dim * 4ull) ||
                        !gpu.download_bytes(sc_ple_pv.data(), gpu.ple_pv_va, (uint64_t)D * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    gpu.gpu_dma_ms += (prof_now_ms() - tp1);
                } else if (L.ple_on_gpu && !ple_precomputed) {
                    if (!gpu.upload_bytes(gpu.ple_emb_va, sc_ple_emb.data(),
                                          (uint64_t)sc_ple_emb.size() * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    gpu.batch_begin();
                    gpu.rec_gemv(L.g_ple_key, gpu.ple_emb_va, gpu.ple_pk_va, 1u, false);
                    gpu.rec_gemv(L.g_ple_value, gpu.ple_emb_va, gpu.ple_pv_va, 1u, false);

                    if (!gpu.batch_flush_and_wait() ||
                        !gpu.download_bytes(sc_ple_pk.data(), gpu.ple_pk_va,
                                            (uint64_t)hc_dim * 4ull) ||
                        !gpu.download_bytes(sc_ple_pv.data(), gpu.ple_pv_va, (uint64_t)D * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }
                } else if (!ple_precomputed) {
                    uint32_t ple_dim = (uint32_t)sc_ple_emb.size();
                    cpu_gemv_any(L.c_ple_key, 0, hc_dim, ple_dim, sc_ple_emb.data(),
                                 sc_ple_pk.data(), n_threads);
                    cpu_gemv_any(L.c_ple_value, 0, D, ple_dim, sc_ple_emb.data(), sc_ple_pv.data(),
                                 n_threads);
                }

                for (uint32_t s = 0; s < hc; s++) {
                    rmsnorm(sc_ple_pk.data() + (size_t)s * D, sc_ple_pk.data() + (size_t)s * D,
                            L.ple_norm_key.data() + (size_t)s * D, D, cfg.rms_eps);
                    rmsnorm(sc_ple_pq.data() + (size_t)s * D, res_hc.data() + (size_t)s * D,
                            L.ple_norm_query.data() + (size_t)s * D, D, cfg.rms_eps);
                    float sc = dot_f32_avx2(sc_ple_pk.data() + (size_t)s * D,
                                            sc_ple_pq.data() + (size_t)s * D, D) /
                               sqrtf((float)D);
                    float sg = (sc > 0.0f) ? 1.0f : ((sc < 0.0f) ? -1.0f : 0.0f);
                    float g = 1.0f / (1.0f + expf(-(sg * sqrtf(fmaxf(fabsf(sc), 1e-6f)))));
                    float *gd = sc_ple_gated.data() + (size_t)s * D;
                    for (uint32_t i = 0; i < D; i++) {
                        gd[i] = sc_ple_pv[i] * g;
                    }
                    rmsnorm(sc_ple_normed.data() + (size_t)s * D, gd,
                            L.ple_norm_conv.data() + (size_t)s * D, D, cfg.rms_eps);
                }
                /* Dilated causal depthwise conv1d (kern=4, dil=3, hist=9) via transposed AVX2 +
                 * AVX2 SiLU */
                uint32_t kern = cfg.ple_conv_kernel;
                uint32_t dil = cfg.ple_ngram_size;
                uint32_t hist = (kern - 1u) * dil;

                if (L.ple_conv1d_wt.size() >= (size_t)kern * hc_dim) {
                    const float *wt_last = L.ple_conv1d_wt.data() + (size_t)(kern - 1u) * hc_dim;
                    const float *cur_in = sc_ple_normed.data();
                    float *out_c = sc_ple_conv.data();
                    uint32_t c = 0;
                    for (; c + 8u <= hc_dim; c += 8u) {
                        __m256 acc = _mm256_mul_ps(_mm256_loadu_ps(wt_last + c),
                                                   _mm256_loadu_ps(cur_in + c));
                        for (uint32_t k_i = 0; k_i + 1u < kern; k_i++) {
                            const float *wt = L.ple_conv1d_wt.data() + (size_t)k_i * hc_dim + c;
                            const float *st =
                                L.ple_conv_state.data() + (size_t)(k_i * dil) * hc_dim + c;
                            acc = _mm256_fmadd_ps(_mm256_loadu_ps(wt), _mm256_loadu_ps(st), acc);
                        }
                        _mm256_storeu_ps(out_c + c, acc);
                    }
                    for (; c < hc_dim; c++) {
                        float acc = wt_last[c] * cur_in[c];
                        for (uint32_t k_i = 0; k_i + 1u < kern; k_i++) {
                            acc += L.ple_conv1d_wt[(size_t)k_i * hc_dim + c] *
                                   L.ple_conv_state[(size_t)(k_i * dil) * hc_dim + c];
                        }
                        out_c[c] = acc;
                    }
                } else {
                    for (uint32_t c = 0; c < hc_dim; c++) {
                        const float *w = L.ple_conv1d_w.data() + (size_t)c * kern;
                        float acc = 0.0f;
                        for (uint32_t k_i = 0; k_i + 1u < kern; k_i++) {
                            acc += w[k_i] * L.ple_conv_state[(size_t)(k_i * dil) * hc_dim + c];
                        }
                        acc += w[kern - 1u] * sc_ple_normed[c];
                        sc_ple_conv[c] = acc;
                    }
                }

                silu_inplace_avx2(sc_ple_conv.data(), hc_dim);

                if (hist > 1u) {
                    memmove(L.ple_conv_state.data(), L.ple_conv_state.data() + hc_dim,
                            (size_t)(hist - 1u) * hc_dim * 4);
                }

                memcpy(L.ple_conv_state.data() + (size_t)(hist - 1u) * hc_dim, sc_ple_normed.data(),
                       (size_t)hc_dim * 4);
                vec_add_inplace(res_hc.data(), sc_ple_gated.data(), hc_dim);
                vec_add_inplace(res_hc.data(), sc_ple_conv.data(), hc_dim);
                q4_prof.ple_ms += prof_now_ms() - tp1;
            }

            /* Path A: Full GPU-resident HC + Gated DeltaNet + HC in ONE batched submission (30
             * layers) */
            if (L.is_recr && L.gdn_on_gpu && L.hc_attn_norm_va && L.hc_ffn_norm_va) {
                if (!ensure_res_hc_in_vram()) {
                    if (argmax_out) {
                        *argmax_out = -1;
                    }

                    return nullptr;
                }

                uint32_t S_v = cfg.ssm_state_size;
                uint32_t H_k = cfg.ssm_group_count;
                uint32_t H_v = cfg.ssm_dt_rank;
                uint32_t key_dim = H_k * S_v;
                uint32_t val_dim = H_v * S_v;
                uint32_t conv_dim = 2u * key_dim + val_dim;

                double tb0 = prof_now_ms();
                prep_pending_hc();

                if (!batch_open) {
                    gpu.batch_begin();
                }

                gpu.rec_hc_mix_gpu(gpu.res_hc_va, L.hc_attn_norm_va, L.g_hc_attn_di, L.g_hc_attn_up,
                                   gpu.xb_va, hc, D, lr, cfg.rms_eps, batch_open,
                                   pending_hc_comb ? pending_hc_comb_va : 0ull,
                                   pending_hc_comb ? (gpu.hc_lo_va + (uint64_t)lr * 4ull) : 0ull);
                pending_hc_comb = false;
                pending_hc_comb_va = gpu.q_va;
                batch_open = false;

                uint32_t Mp_qkv = L.g_qkv_gate.M_pad ? L.g_qkv_gate.M_pad : L.g_qkv_gate.M;
                uint32_t Mp_ba = L.g_ssm_ba.M_pad ? L.g_ssm_ba.M_pad : L.g_ssm_ba.M;
                uint32_t sk_qkv =
                    gpu.choose_split_k(Mp_qkv, L.g_qkv_gate.K / 32u, L.g_qkv_gate.qtype);
                uint32_t sk_ba =
                    (sk_qkv == 1u && Mp_qkv >= 4096u)
                        ? 1u
                        : gpu.choose_split_k(Mp_ba, L.g_ssm_ba.K / 32u, L.g_ssm_ba.qtype);
                gpu.rec_gemv(L.g_qkv_gate, gpu.xb_va, sk_qkv > 1u ? gpu.y0_va : gpu.gdn_qkvz_va,
                             sk_qkv, true);
                gpu.rec_gemv(L.g_ssm_ba, gpu.xb_va, sk_ba > 1u ? gpu.y1_va : gpu.gdn_ba_va, sk_ba,
                             false);

                if (sk_qkv > 1u || sk_ba > 1u) {
                    bool fb = true;

                    if (sk_qkv > 1u) {
                        gpu.rec_splitk_reduce(gpu.y0_va, gpu.gdn_qkvz_va, Mp_qkv, sk_qkv, fb);
                        fb = false;
                    }

                    if (sk_ba > 1u) {
                        gpu.rec_splitk_reduce(gpu.y1_va, gpu.gdn_ba_va, Mp_ba, sk_ba, fb);
                    }
                }

                gpu.rec_gdn_conv_silu(L.ssm_conv_state_va, L.ssm_conv_w_va, gpu.gdn_qkvz_va,
                                      gpu.gdn_conv_va, conv_dim, true);
                gpu.rec_gdn_step(L.ssm_state_va, gpu.gdn_conv_va, gpu.gdn_ba_va, L.ssm_meta_va,
                                 gpu.gdn_out_va, H_k, H_v, key_dim, cfg.rms_eps,
                                 1.0f / sqrtf((float)S_v), true);

                /* When !compute_logits on the last layer, res_hc is discarded at the next token;
                   GDN state is already updated above, so skip norm_gate, ssm_out, hc_ffn and MoE.
                 */
                if (!compute_logits && l + 1u == cfg.n_layers) {
                    batch_open = true;
                    continue;
                }

                gpu.rec_gdn_norm_gate(gpu.gdn_out_va, L.ssm_norm_va,
                                      gpu.gdn_qkvz_va + (uint64_t)conv_dim * 4ull, H_v, cfg.rms_eps,
                                      true);
                uint32_t Mp_so = L.g_ssm_out.M_pad ? L.g_ssm_out.M_pad : L.g_ssm_out.M;
                uint32_t sk_so = gpu.choose_split_k(Mp_so, L.g_ssm_out.K / 32u, L.g_ssm_out.qtype);
                gpu.rec_gemv(L.g_ssm_out, gpu.gdn_out_va, sk_so > 1u ? gpu.y0_va : gpu.q_va, sk_so,
                             true);
                gpu.rec_hc_mix_gpu(gpu.res_hc_va, L.hc_ffn_norm_va, L.g_hc_ffn_di, L.g_hc_ffn_up,
                                   gpu.xb_va, hc, D, lr, cfg.rms_eps, true,
                                   sk_so > 1u ? gpu.y0_va : gpu.q_va,
                                   gpu.hc_lo_va + (uint64_t)lr * 4ull, sk_so, Mp_so * 4u);
                bool do_gpu_router = rec_gpu_router(L);

                if (ple_gpu_l0 && l == 0u) {
                    gpu.rec_gemv(layers[1].g_ple_key, gpu.ple_emb_va, gpu.ple_pk_va, 1u, false);
                    gpu.rec_gemv(layers[1].g_ple_value, gpu.ple_emb_va, gpu.ple_pv_va, 1u, false);
                }

                if (!(overlap_ple_l0 && l == 0u)) {
                    if (try_chain_vram_moe(L, do_gpu_router)) {
                        continue;
                    }

                    if (gpu.gpu_err) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }
                }

                uint32_t Mp_r =
                    do_gpu_router ? (L.g_moe_router.M_pad ? L.g_moe_router.M_pad : L.g_moe_router.M)
                                  : 0u;

                bool pack_xb = do_gpu_router && !L.moe_on_gpu && (D % 32u == 0u) &&
                               ((uint64_t)Mp_r * 4ull <= 2048ull) &&
                               (2048ull + (uint64_t)D * 4ull <= 256ull * 1024ull);
                if (pack_xb) {
                    gpu.rec_splitk_reduce(gpu.xb_va, gpu.y2_va + 2048ull, D, 1u, false);
                }

                if (overlap_ple_l0 && l == 0u) {
                    uint64_t f0 = 0;
                    if (!gpu.batch_flush_async(f0)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    double tp0 = prof_now_ms();
                    ple_lookup_nvme(token);
                    tok_hist.push_back(token);
                    uint32_t ple_dim = (uint32_t)sc_ple_emb.size();
                    cpu_gemv_any(layers[1].c_ple_key, 0, hc_dim, ple_dim, sc_ple_emb.data(),
                                 sc_ple_pk.data(), n_threads);
                    cpu_gemv_any(layers[1].c_ple_value, 0, D, ple_dim, sc_ple_emb.data(),
                                 sc_ple_pv.data(), n_threads);
                    ple_precomputed = true;
                    double tp1 = prof_now_ms();

                    if (!gpu.wait_batch_fence(f0)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    double tb1 = prof_now_ms();
                    gpu.gpu_gemv_ms += (tb1 - tb0);
                    q4_prof.ple_ms += (tp1 - tp0);
                    q4_prof.gdn_gpu_ms += (tb1 - tp1);
                } else {
                    if (!gpu.batch_flush_and_wait()) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    double tb1 = prof_now_ms();
                    gpu.gpu_gemv_ms += (tb1 - tb0);
                    q4_prof.gdn_gpu_ms += (tb1 - tb0);
                }

                if (!finish_vram_moe_or_ffn(L, l, do_gpu_router, pack_xb)) {
                    if (argmax_out) {
                        *argmax_out = -1;
                    }

                    return nullptr;
                }

                continue;
            }

            /* Path B: GPU-resident HC + QKV / Wo + HC for Full/QSA Attention layers (10 layers) */
            if (!L.is_recr && L.attn_on_gpu && L.hc_attn_norm_va && L.hc_ffn_norm_va &&
                ((uint64_t)cfg.q_dim * 4ull <= 65536ull)) {
                uint32_t Mp_q = L.g_wq.M_pad ? L.g_wq.M_pad : L.g_wq.M;
                uint32_t Mp_k = L.g_wk.M_pad ? L.g_wk.M_pad : L.g_wk.M;
                uint32_t Mp_v = L.g_wv.M_pad ? L.g_wv.M_pad : L.g_wv.M;
                uint32_t sk_q = gpu.choose_split_k(Mp_q, L.g_wq.K / 32u, L.g_wq.qtype);
                bool q_sat = (sk_q == 1u && Mp_q >= 4096u);
                uint32_t sk_k = q_sat ? 1u : gpu.choose_split_k(Mp_k, L.g_wk.K / 32u, L.g_wk.qtype);
                uint32_t sk_v = q_sat ? 1u : gpu.choose_split_k(Mp_v, L.g_wv.K / 32u, L.g_wv.qtype);
                uint64_t pv_off = (((uint64_t)sk_k * Mp_k * 4ull) + 255ull) & ~255ull;

                bool qkv_fits = ((uint64_t)sk_q * Mp_q * 4ull <= 2048ull * 1024ull) &&
                                (pv_off + (uint64_t)sk_v * Mp_v * 4ull <= 512ull * 1024ull) &&
                                ((uint64_t)(Mp_q + Mp_k + Mp_v) * 4ull <= 256ull * 1024ull);
                if (qkv_fits) {
                    if (!ensure_res_hc_in_vram()) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    uint64_t dq_va = gpu.y2_va;
                    uint64_t dk_va = dq_va + (uint64_t)Mp_q * 4ull;
                    uint64_t dv_va = dk_va + (uint64_t)Mp_k * 4ull;
                    uint64_t pv_va = gpu.y1_va + pv_off;

                    /* Single-batch 100% GPU-resident QSA attention (QKV + QK-Norm/RoPE/BF16-KV +
                     * Flash GQA + Gate + Wo + HC) */
                    bool use_gpu_qsa = L.qsa_kv_on_gpu && (qsa_rope_cs_va != 0ull) &&
                                       (pos < qsa_gpu_kv_cap) && (Mp_k == cfg.kv_dim) &&
                                       (Mp_v == cfg.kv_dim);
                    if (use_gpu_qsa) {
                        uint32_t kv_mul_shift = 0u;
                        for (uint32_t km = kv_mul; km > 1u; km >>= 1u) {
                            kv_mul_shift++;
                        }
                        uint64_t rcs_pos_va = qsa_rope_cs_va + (uint64_t)pos * 64ull * 4ull;
                        uint64_t kc_pos_va = L.k_cache_va + (uint64_t)pos * cfg.kv_dim * 2ull;
                        uint64_t vc_pos_va = L.v_cache_va + (uint64_t)pos * cfg.kv_dim * 2ull;
                        uint32_t Mp_o = L.g_wo.M_pad ? L.g_wo.M_pad : L.g_wo.M;
                        uint32_t sk_o = gpu.choose_split_k(Mp_o, L.g_wo.K / 32u, L.g_wo.qtype);

                        double ta0 = prof_now_ms();
                        prep_pending_hc();

                        if (!batch_open) {
                            gpu.batch_begin();
                        }

                        gpu.rec_hc_mix_gpu(gpu.res_hc_va, L.hc_attn_norm_va, L.g_hc_attn_di,
                                           L.g_hc_attn_up, gpu.xb_va, hc, D, lr, cfg.rms_eps,
                                           batch_open, pending_hc_comb ? pending_hc_comb_va : 0ull,
                                           pending_hc_comb ? (gpu.hc_lo_va + (uint64_t)lr * 4ull)
                                                           : 0ull);
                        pending_hc_comb = false;
                        pending_hc_comb_va = gpu.q_va;
                        batch_open = false;
                        gpu.rec_gemv(L.g_wq, gpu.xb_va, sk_q > 1u ? gpu.y0_va : dq_va, sk_q, true);
                        gpu.rec_gemv(L.g_wk, gpu.xb_va, sk_k > 1u ? gpu.y1_va : dk_va, sk_k, false);
                        gpu.rec_gemv(L.g_wv, gpu.xb_va, sk_v > 1u ? pv_va : dv_va, sk_v, false);

                        if (sk_q > 1u || sk_k > 1u || sk_v > 1u) {
                            bool fb = true;

                            if (sk_q > 1u) {
                                gpu.rec_splitk_reduce(gpu.y0_va, dq_va, Mp_q, sk_q, fb);
                                fb = false;
                            }

                            if (sk_k > 1u) {
                                gpu.rec_splitk_reduce(gpu.y1_va, dk_va, Mp_k, sk_k, fb);
                                fb = false;
                            }

                            if (sk_v > 1u) {
                                gpu.rec_splitk_reduce(pv_va, dv_va, Mp_v, sk_v, fb);
                            }
                        }

                        gpu.rec_qsa_qk_norm_rope_kv_bf16(dq_va, dk_va, L.qk_norm_va, rcs_pos_va,
                                                         kc_pos_va, vc_pos_va, cfg.n_heads,
                                                         cfg.n_kv_heads, cfg.rms_eps, true);

                        /* Last layer with !compute_logits: KV cache is already updated above; skip
                         * attention + MoE. */
                        if (!compute_logits && l + 1u == cfg.n_layers) {
                            batch_open = true;
                            continue;
                        }

                        gpu.rec_qsa_flash_gqa_bf16_gate(
                            dq_va, L.k_cache_va, L.v_cache_va, gpu.xb_va, pos + 1u, cfg.kv_dim,
                            kv_mul_shift, inv_sqrt_hd, cfg.n_heads, true);
                        gpu.rec_gemv(L.g_wo, gpu.xb_va, sk_o > 1u ? gpu.y0_va : gpu.q_va, sk_o,
                                     true);
                        gpu.rec_hc_mix_gpu(gpu.res_hc_va, L.hc_ffn_norm_va, L.g_hc_ffn_di,
                                           L.g_hc_ffn_up, gpu.xb_va, hc, D, lr, cfg.rms_eps, true,
                                           sk_o > 1u ? gpu.y0_va : gpu.q_va,
                                           gpu.hc_lo_va + (uint64_t)lr * 4ull, sk_o, Mp_o * 4u);

                        bool do_gpu_router = rec_gpu_router(L);
                        if (try_chain_vram_moe(L, do_gpu_router)) {
                            continue;
                        }

                        if (gpu.gpu_err) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }

                        uint32_t Mp_r = do_gpu_router ? (L.g_moe_router.M_pad ? L.g_moe_router.M_pad
                                                                              : L.g_moe_router.M)
                                                      : 0u;

                        bool pack_xb = do_gpu_router && !L.moe_on_gpu && (D % 32u == 0u) &&
                                       ((uint64_t)Mp_r * 4ull <= 2048ull) &&
                                       (2048ull + (uint64_t)D * 4ull <= 256ull * 1024ull);
                        if (pack_xb) {
                            gpu.rec_splitk_reduce(gpu.xb_va, gpu.y2_va + 2048ull, D, 1u, false);
                        }

                        if (!gpu.batch_flush_and_wait()) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }

                        double ta1 = prof_now_ms();
                        gpu.gpu_gemv_ms += (ta1 - ta0);
                        q4_prof.attn_gpu_ms += (ta1 - ta0);

                        if (!finish_vram_moe_or_ffn(L, l, do_gpu_router, pack_xb)) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }

                        continue;
                    }

                    /* One-time GPU->CPU BF16 KV sync if sequence length crosses qsa_gpu_kv_cap */
                    if (L.qsa_kv_on_gpu && pos >= qsa_gpu_kv_cap && !qsa_kv_synced_cpu) {
                        uint64_t sync_bytes = (uint64_t)qsa_gpu_kv_cap * cfg.kv_dim * 2ull;
                        for (uint32_t j = 0; j < cfg.n_layers; j++) {
                            if (layers[j].qsa_kv_on_gpu && layers[j].k_cache_va &&
                                layers[j].v_cache_va) {
                                if (!gpu.download_bytes(k_cache_bf16[j].data(),
                                                        layers[j].k_cache_va, sync_bytes) ||
                                    !gpu.download_bytes(v_cache_bf16[j].data(),
                                                        layers[j].v_cache_va, sync_bytes)) {
                                    if (argmax_out) {
                                        *argmax_out = -1;
                                    }

                                    return nullptr;
                                }
                            }
                        }
                        qsa_kv_synced_cpu = true;
                    }

                    double ta0 = prof_now_ms();
                    prep_pending_hc();

                    if (!batch_open) {
                        gpu.batch_begin();
                    }

                    gpu.rec_hc_mix_gpu(gpu.res_hc_va, L.hc_attn_norm_va, L.g_hc_attn_di,
                                       L.g_hc_attn_up, gpu.xb_va, hc, D, lr, cfg.rms_eps,
                                       batch_open, pending_hc_comb ? pending_hc_comb_va : 0ull,
                                       pending_hc_comb ? (gpu.hc_lo_va + (uint64_t)lr * 4ull)
                                                       : 0ull);
                    pending_hc_comb = false;
                    pending_hc_comb_va = gpu.q_va;
                    batch_open = false;
                    gpu.rec_gemv(L.g_wq, gpu.xb_va, sk_q > 1u ? gpu.y0_va : dq_va, sk_q, true);
                    gpu.rec_gemv(L.g_wk, gpu.xb_va, sk_k > 1u ? gpu.y1_va : dk_va, sk_k, false);
                    gpu.rec_gemv(L.g_wv, gpu.xb_va, sk_v > 1u ? pv_va : dv_va, sk_v, false);

                    if (sk_q > 1u || sk_k > 1u || sk_v > 1u) {
                        bool fb = true;

                        if (sk_q > 1u) {
                            gpu.rec_splitk_reduce(gpu.y0_va, dq_va, Mp_q, sk_q, fb);
                            fb = false;
                        }

                        if (sk_k > 1u) {
                            gpu.rec_splitk_reduce(gpu.y1_va, dk_va, Mp_k, sk_k, fb);
                            fb = false;
                        }

                        if (sk_v > 1u) {
                            gpu.rec_splitk_reduce(pv_va, dv_va, Mp_v, sk_v, fb);
                        }
                    }

                    if (!gpu.batch_flush_and_wait()) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    double ta1 = prof_now_ms();

                    if (sc_qkv_pack.size() < (size_t)(Mp_q + Mp_k + Mp_v)) {
                        sc_qkv_pack.resize((size_t)(Mp_q + Mp_k + Mp_v));
                    }

                    if (!gpu.download_bytes(sc_qkv_pack.data(), dq_va,
                                            (uint64_t)(Mp_q + Mp_k + Mp_v) * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    memcpy(sc_q_full.data(), sc_qkv_pack.data(), (size_t)L.g_wq.M * 4);
                    memcpy(k.data(), sc_qkv_pack.data() + Mp_q, (size_t)L.g_wk.M * 4);
                    memcpy(v.data(), sc_qkv_pack.data() + Mp_q + Mp_k, (size_t)L.g_wv.M * 4);

                    if (L.has_indexer && !qsa_kv_synced_cpu) {
                        if (!gpu.download_bytes(xb.data(), gpu.xb_va, (uint64_t)D * 4ull)) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }
                    }

                    double ta2 = prof_now_ms();
                    gpu.gpu_gemv_ms += (ta1 - ta0);
                    gpu.gpu_dma_ms += (ta2 - ta1);
                    q4_prof.attn_gpu_ms += (ta2 - ta0);

                    for (uint32_t h = 0; h < cfg.n_heads; h++) {
                        memcpy(q.data() + (size_t)h * cfg.head_dim,
                               sc_q_full.data() + (size_t)(2u * h) * cfg.head_dim,
                               (size_t)cfg.head_dim * 4);
                        memcpy(sc_q_gate.data() + (size_t)h * cfg.head_dim,
                               sc_q_full.data() + (size_t)(2u * h + 1u) * cfg.head_dim,
                               (size_t)cfg.head_dim * 4);
                        rmsnorm(q.data() + (size_t)h * cfg.head_dim,
                                q.data() + (size_t)h * cfg.head_dim, L.q_norm.data(), cfg.head_dim,
                                cfg.rms_eps);
                    }
                    for (uint32_t h = 0; h < cfg.n_kv_heads; h++) {
                        rmsnorm(k.data() + (size_t)h * cfg.head_dim,
                                k.data() + (size_t)h * cfg.head_dim, L.k_norm.data(), cfg.head_dim,
                                cfg.rms_eps);
                    }

                    const float *rc = rope_cos.data() + (size_t)pos * (rdim / 2);
                    const float *rs = rope_sin.data() + (size_t)pos * (rdim / 2);
                    apply_rope_partial_cached(q.data(), cfg.n_heads, cfg.head_dim, rdim, rc, rs,
                                              true);
                    apply_rope_partial_cached(k.data(), cfg.n_kv_heads, cfg.head_dim, rdim, rc, rs,
                                              true);
                    copy_f32_to_bf16_avx2(k_cache_bf16[l].data() + (size_t)pos * cfg.kv_dim,
                                          k.data(), cfg.kv_dim);
                    copy_f32_to_bf16_avx2(v_cache_bf16[l].data() + (size_t)pos * cfg.kv_dim,
                                          v.data(), cfg.kv_dim);

                    bool use_mask = false;

                    if (L.has_indexer && !qsa_kv_synced_cpu) {
                        uint32_t idim = cfg.indexer_head_size;
                        uint32_t in_h = cfg.indexer_n_head;
                        uint32_t kpool =
                            (l < cfg.compress_ratios.size() && cfg.compress_ratios[l] > 1)
                                ? cfg.compress_ratios[l]
                                : 4u;
                        float *kraw_p = L.idx_k_raw.data() + (size_t)pos * idim;
                        cpu_gemv_any(L.c_idx_k, 0, idim, D, xb.data(), kraw_p, n_threads);

                        if (((pos + 1u) % kpool) == 0u) {
                            uint32_t pb = pos / kpool;
                            float *kp = L.idx_k_pool.data() + (size_t)pb * idim;
                            memset(kp, 0, (size_t)idim * 4);
                            for (uint32_t m = 0; m < kpool; m++) {
                                vec_add_inplace(
                                    kp, L.idx_k_raw.data() + (size_t)(pb * kpool + m) * idim, idim);
                            }
                            float inv_p = 1.0f / (float)kpool;
                            for (uint32_t i = 0; i < idim; i++) {
                                kp[i] *= inv_p;
                            }
                            rmsnorm(kp, kp, L.idx_k_norm.data(), idim, cfg.rms_eps);
                            uint32_t p0 = pb * kpool;
                            apply_rope_partial_cached(
                                kp, 1u, idim, rdim, rope_cos.data() + (size_t)p0 * (rdim / 2),
                                rope_sin.data() + (size_t)p0 * (rdim / 2), true);
                        }

                        if (pos + 1u > cfg.indexer_top_k) {
                            cpu_gemv_any(L.c_idx_q, 0, in_h * idim, D, xb.data(), sc_idx_q.data(),
                                         n_threads);
                            for (uint32_t h = 0; h < in_h; h++) {
                                rmsnorm(sc_idx_q.data() + (size_t)h * idim,
                                        sc_idx_q.data() + (size_t)h * idim, L.idx_q_norm.data(),
                                        idim, cfg.rms_eps);
                            }
                            apply_rope_partial_cached(sc_idx_q.data(), in_h, idim, rdim, rc, rs,
                                                      true);
                            uint32_t n_full_pools = (pos + 1u) / kpool;

                            uint32_t n_top = cfg.indexer_top_k / kpool;
                            if (n_full_pools > n_top) {
                                float w_sc = 1.0f / sqrtf((float)idim);
                                for (uint32_t pb = 0; pb < n_full_pools; pb++) {
                                    const float *kp = L.idx_k_pool.data() + (size_t)pb * idim;
                                    float tot = 0.0f;
                                    for (uint32_t h = 0; h < in_h; h++) {
                                        float d = dot_f32_avx2(sc_idx_q.data() + (size_t)h * idim,
                                                               kp, idim);
                                        if (d > 0.0f) {
                                            tot += d * w_sc;
                                        }
                                    }
                                    sc_idx_psc[pb] = {tot, pb};
                                }
                                std::nth_element(
                                    sc_idx_psc.begin(), sc_idx_psc.begin() + n_top,
                                    sc_idx_psc.begin() + n_full_pools,
                                    [](const auto &a, const auto &b) { return a.first > b.first; });
                                memset(sc_idx_keep.data(), 0, pos + 1u);
                                for (uint32_t i = 0; i < n_top; i++) {
                                    uint32_t base_t = sc_idx_psc[i].second * kpool;
                                    for (uint32_t m = 0; m < kpool; m++) {
                                        sc_idx_keep[base_t + m] = 1u;
                                    }
                                }
                                for (uint32_t t = n_full_pools * kpool; t <= pos; t++) {
                                    sc_idx_keep[t] = 1u;
                                }
                                use_mask = true;
                            }
                        }
                    }

                    const uint16_t *kc = k_cache_bf16[l].data();
                    const uint16_t *vc = v_cache_bf16[l].data();

                    if (cfg.n_heads >= 4u && n_threads > 1 && pos >= 8u &&
                        att_heads_stride >= (pos + 1u) &&
                        sc_att_heads.size() >= (size_t)cfg.n_heads * att_heads_stride) {
                        struct GqaJob {
                            const float *q;
                            const uint16_t *kc, *vc;
                            const uint8_t *keep;
                            float *xb, *att_h;
                            uint32_t n_heads, head_dim, kv_dim, kv_mul, pos, stride;
                            float inv_sqrt_hd;
                            bool use_mask;
                        } gj = {q.data(),    kc,
                                vc,          sc_idx_keep.data(),
                                xb.data(),   sc_att_heads.data(),
                                cfg.n_heads, cfg.head_dim,
                                cfg.kv_dim,  kv_mul,
                                pos,         att_heads_stride,
                                inv_sqrt_hd, use_mask};
                        int nt = std::min(n_threads, (int)cfg.n_heads);
                        worker_pool().run(
                            nt,
                            [](void *vp, int tid, int n) {
                                auto *j = (const GqaJob *)vp;
                                uint32_t h0 = (uint32_t)((uint64_t)tid * j->n_heads / n);
                                uint32_t h1 = (uint32_t)((uint64_t)(tid + 1) * j->n_heads / n);
                                for (uint32_t h = h0; h < h1; h++) {
                                    const float *qh = j->q + (size_t)h * j->head_dim;
                                    float *ah = j->att_h + (size_t)h * j->stride;
                                    uint32_t kvh = h / j->kv_mul;
                                    for (uint32_t t = 0; t <= j->pos; t++) {
                                        if (j->use_mask && !j->keep[t]) {
                                            ah[t] = -1e30f;
                                            continue;
                                        }

                                        const uint16_t *kh = j->kc + (size_t)t * j->kv_dim +
                                                             (size_t)kvh * j->head_dim;
                                        ah[t] =
                                            dot_f32_bf16_avx2(qh, kh, j->head_dim) * j->inv_sqrt_hd;
                                    }
                                    softmax_inplace(ah, j->pos + 1u);
                                    float *oh = j->xb + (size_t)h * j->head_dim;
                                    memset(oh, 0, (size_t)j->head_dim * 4);
                                    for (uint32_t t = 0; t <= j->pos; t++) {
                                        if (j->use_mask && !j->keep[t]) {
                                            continue;
                                        }

                                        const uint16_t *vh = j->vc + (size_t)t * j->kv_dim +
                                                             (size_t)kvh * j->head_dim;
                                        fmadd_f32_bf16_avx2(oh, vh, ah[t], j->head_dim);
                                    }
                                }
                            },
                            &gj);
                    } else {
                        for (uint32_t h = 0; h < cfg.n_heads; h++) {
                            const float *qh = q.data() + (size_t)h * cfg.head_dim;
                            uint32_t kvh = h / kv_mul;
                            for (uint32_t t = 0; t <= pos; t++) {
                                if (use_mask && !sc_idx_keep[t]) {
                                    att[t] = -1e30f;
                                    continue;
                                }

                                const uint16_t *kh =
                                    kc + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                                att[t] = dot_f32_bf16_avx2(qh, kh, cfg.head_dim) * inv_sqrt_hd;
                            }
                            softmax_inplace(att.data(), pos + 1u);
                            float *oh = xb.data() + (size_t)h * cfg.head_dim;
                            memset(oh, 0, (size_t)cfg.head_dim * 4);
                            for (uint32_t t = 0; t <= pos; t++) {
                                if (use_mask && !sc_idx_keep[t]) {
                                    continue;
                                }

                                const uint16_t *vh =
                                    vc + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                                fmadd_f32_bf16_avx2(oh, vh, att[t], cfg.head_dim);
                            }
                        }
                    }

                    sigmoid_mul_inplace_avx2(xb.data(), sc_q_gate.data(), cfg.q_dim);
                    double ta3 = prof_now_ms();
                    q4_prof.attn_cpu_ms += (ta3 - ta2);

                    /* Batch 2: upload xb -> Wo -> hc_combine -> hc_ffn_mix (+ optional GPU router)
                     */
                    if (!compute_logits && l + 1u == cfg.n_layers) {
                        continue;
                    }

                    if (!gpu.upload_bytes(gpu.xb_va, xb.data(), (uint64_t)cfg.q_dim * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    double ta4 = prof_now_ms();
                    gpu.batch_begin();
                    uint32_t Mp_o = L.g_wo.M_pad ? L.g_wo.M_pad : L.g_wo.M;
                    uint32_t sk_o = gpu.choose_split_k(Mp_o, L.g_wo.K / 32u, L.g_wo.qtype);
                    gpu.rec_gemv(L.g_wo, gpu.xb_va, sk_o > 1u ? gpu.y0_va : gpu.q_va, sk_o, false);
                    gpu.rec_hc_mix_gpu(gpu.res_hc_va, L.hc_ffn_norm_va, L.g_hc_ffn_di,
                                       L.g_hc_ffn_up, gpu.xb_va, hc, D, lr, cfg.rms_eps, true,
                                       sk_o > 1u ? gpu.y0_va : gpu.q_va,
                                       gpu.hc_lo_va + (uint64_t)lr * 4ull, sk_o, Mp_o * 4u);
                    bool do_gpu_router = rec_gpu_router(L);
                    gpu.gpu_dma_ms += (ta4 - ta3);
                    q4_prof.attn_gpu_ms += (ta4 - ta3);

                    if (try_chain_vram_moe(L, do_gpu_router)) {
                        continue;
                    }

                    if (gpu.gpu_err) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    uint32_t Mp_r = do_gpu_router ? (L.g_moe_router.M_pad ? L.g_moe_router.M_pad
                                                                          : L.g_moe_router.M)
                                                  : 0u;

                    bool pack_xb = do_gpu_router && !L.moe_on_gpu && (D % 32u == 0u) &&
                                   ((uint64_t)Mp_r * 4ull <= 2048ull) &&
                                   (2048ull + (uint64_t)D * 4ull <= 256ull * 1024ull);
                    if (pack_xb) {
                        gpu.rec_splitk_reduce(gpu.xb_va, gpu.y2_va + 2048ull, D, 1u, false);
                    }

                    if (!gpu.batch_flush_and_wait()) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    double ta5 = prof_now_ms();
                    gpu.gpu_gemv_ms += (ta5 - ta4);
                    q4_prof.attn_gpu_ms += (ta5 - ta4);

                    if (!finish_vram_moe_or_ffn(L, l, do_gpu_router, pack_xb)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    continue;
                }
            }

            /* CPU / hybrid fallback path when layer is not GPU-resident */
            if (!sync_res_hc_to_cpu()) {
                if (argmax_out) {
                    *argmax_out = -1;
                }

                return nullptr;
            }

            /* 2. Pre-Attention Hyper-Connection Mix */
            float attn_inj[8] = {};
            run_hc_mix(res_hc.data(), L.hc_attn_norm, L.attn_on_gpu, L.g_hc_attn_di, L.c_hc_attn_di,
                       L.g_hc_attn_up, L.c_hc_attn_up, true, xb.data(), attn_inj);

            if (gpu.gpu_err) {
                return nullptr;
            }

            /* 3. Token Mixer: Gated DeltaNet (30 layers) OR Full/QSA Attention (10 layers) */
            if (L.is_recr) {
                uint32_t S_v = cfg.ssm_state_size;
                uint32_t H_k = cfg.ssm_group_count;
                uint32_t H_v = cfg.ssm_dt_rank;
                uint32_t key_dim = H_k * S_v;
                uint32_t val_dim = H_v * S_v;
                uint32_t conv_dim = 2u * key_dim + val_dim;
                uint32_t qkvz_dim = conv_dim + val_dim;
                uint32_t d_conv = cfg.ssm_conv_kernel;

                double tg0 = prof_now_ms();

                if (L.attn_on_gpu) {
                    if (!gpu.run_gemv2(L.g_qkv_gate, L.g_ssm_ba, xb.data(), sc_gdn_qkvz.data(),
                                       sc_gdn_ba.data())) {
                        return nullptr;
                    }
                } else {
                    cpu_gemv_any(L.c_qkv_gate, 0, qkvz_dim, D, xb.data(), sc_gdn_qkvz.data(),
                                 n_threads);
                    cpu_gemv_any(L.c_ssm_ba, 0, 2u * H_v, D, xb.data(), sc_gdn_ba.data(),
                                 n_threads);
                }

                double tg1 = prof_now_ms();
                q4_prof.gdn_gpu_ms += (tg1 - tg0);

                const float *qkv_cur = sc_gdn_qkvz.data();
                const float *z_cur = sc_gdn_qkvz.data() + conv_dim;

                for (uint32_t h = 0; h < H_v; h++) {
                    sc_gdn_beta[h] = 1.0f / (1.0f + expf(-sc_gdn_ba[h]));
                    float ab = sc_gdn_ba[H_v + h] + L.ssm_dt_bias[h];
                    float sp = (ab > 20.0f) ? ab : log1pf(expf(ab));
                    sc_gdn_g[h] = sp * L.ssm_a[h];
                }

                /* Depthwise causal conv1d + AVX2 SiLU */
                for (uint32_t c = 0; c < conv_dim; c++) {
                    const float *w = L.ssm_conv1d_w.data() + (size_t)c * d_conv;
                    float acc = 0.0f;
                    for (uint32_t k_i = 0; k_i + 1u < d_conv; k_i++) {
                        acc += w[k_i] * L.ssm_conv_state[(size_t)k_i * conv_dim + c];
                    }
                    acc += w[d_conv - 1u] * qkv_cur[c];
                    sc_gdn_conv[c] = acc;
                }
                silu_inplace_avx2(sc_gdn_conv.data(), conv_dim);

                if (d_conv > 2u) {
                    memmove(L.ssm_conv_state.data(), L.ssm_conv_state.data() + conv_dim,
                            (size_t)(d_conv - 2u) * conv_dim * 4);
                }

                memcpy(L.ssm_conv_state.data() + (size_t)(d_conv - 2u) * conv_dim, qkv_cur,
                       (size_t)conv_dim * 4);

                float *qc = sc_gdn_conv.data();
                float *kc = sc_gdn_conv.data() + key_dim;
                float *vc = sc_gdn_conv.data() + 2u * key_dim;
                for (uint32_t h = 0; h < H_k; h++) {
                    l2norm_inplace(qc + (size_t)h * S_v, S_v, cfg.rms_eps);
                    l2norm_inplace(kc + (size_t)h * S_v, S_v, cfg.rms_eps);
                }

                /* Single-pass persistent-pool AVX2 Gated DeltaNet */
                gdn_step_avx2(L.ssm_state.data(), qc, kc, vc, sc_gdn_g.data(), sc_gdn_beta.data(),
                              sc_gdn_out.data(), H_k, H_v, S_v, n_threads);

                /* Gated RMSNorm (qwen4exp uses SIGMOID gate on z) via AVX2 */
                for (uint32_t h = 0; h < H_v; h++) {
                    float *oh = sc_gdn_out.data() + (size_t)h * S_v;
                    rmsnorm(oh, oh, L.ssm_norm.data(), S_v, cfg.rms_eps);
                }
                sigmoid_mul_inplace_avx2(sc_gdn_out.data(), z_cur, val_dim);
                double tg2 = prof_now_ms();
                q4_prof.gdn_cpu_ms += (tg2 - tg1);

                /* Output projection */
                if (L.attn_on_gpu) {
                    if (!gpu.run_gemv1(L.g_ssm_out, sc_gdn_out.data(), xb2.data())) {
                        return nullptr;
                    }
                } else {
                    cpu_gemv_any(L.c_ssm_out, 0, D, val_dim, sc_gdn_out.data(), xb2.data(),
                                 n_threads);
                }

                q4_prof.gdn_gpu_ms += prof_now_ms() - tg2;
            } else {
                /* Full / QSA Attention: wq packs interleaved [q(head_dim) | gate(head_dim)] per
                 * head */
                double ta0 = prof_now_ms();

                if (L.attn_on_gpu) {
                    if (!gpu.run_gemv3(L.g_wq, L.g_wk, L.g_wv, xb.data(), sc_q_full.data(),
                                       k.data(), v.data())) {
                        return nullptr;
                    }
                } else {
                    cpu_gemv_any(L.c_wq, 0, 2u * cfg.q_dim, D, xb.data(), sc_q_full.data(),
                                 n_threads);
                    cpu_gemv_any(L.c_wk, 0, cfg.kv_dim, D, xb.data(), k.data(), n_threads);
                    cpu_gemv_any(L.c_wv, 0, cfg.kv_dim, D, xb.data(), v.data(), n_threads);
                }

                double ta1 = prof_now_ms();
                q4_prof.attn_gpu_ms += (ta1 - ta0);

                for (uint32_t h = 0; h < cfg.n_heads; h++) {
                    memcpy(q.data() + (size_t)h * cfg.head_dim,
                           sc_q_full.data() + (size_t)(2u * h) * cfg.head_dim,
                           (size_t)cfg.head_dim * 4);
                    memcpy(sc_q_gate.data() + (size_t)h * cfg.head_dim,
                           sc_q_full.data() + (size_t)(2u * h + 1u) * cfg.head_dim,
                           (size_t)cfg.head_dim * 4);
                    rmsnorm(q.data() + (size_t)h * cfg.head_dim,
                            q.data() + (size_t)h * cfg.head_dim, L.q_norm.data(), cfg.head_dim,
                            cfg.rms_eps);
                }
                for (uint32_t h = 0; h < cfg.n_kv_heads; h++) {
                    rmsnorm(k.data() + (size_t)h * cfg.head_dim,
                            k.data() + (size_t)h * cfg.head_dim, L.k_norm.data(), cfg.head_dim,
                            cfg.rms_eps);
                }

                const float *rc = rope_cos.data() + (size_t)pos * (rdim / 2);
                const float *rs = rope_sin.data() + (size_t)pos * (rdim / 2);
                apply_rope_partial_cached(q.data(), cfg.n_heads, cfg.head_dim, rdim, rc, rs, true);
                apply_rope_partial_cached(k.data(), cfg.n_kv_heads, cfg.head_dim, rdim, rc, rs,
                                          true);
                copy_f32_to_bf16_avx2(k_cache_bf16[l].data() + (size_t)pos * cfg.kv_dim, k.data(),
                                      cfg.kv_dim);
                copy_f32_to_bf16_avx2(v_cache_bf16[l].data() + (size_t)pos * cfg.kv_dim, v.data(),
                                      cfg.kv_dim);

                /* Optional QSA sparse indexer mask when pos + 1 > indexer_top_k */
                bool use_mask = false;

                if (L.has_indexer) {
                    uint32_t idim = cfg.indexer_head_size;
                    uint32_t in_h = cfg.indexer_n_head;
                    uint32_t kpool = (l < cfg.compress_ratios.size() && cfg.compress_ratios[l] > 1)
                                         ? cfg.compress_ratios[l]
                                         : 4u;
                    float *kraw_p = L.idx_k_raw.data() + (size_t)pos * idim;
                    cpu_gemv_any(L.c_idx_k, 0, idim, D, xb.data(), kraw_p, n_threads);

                    if (((pos + 1u) % kpool) == 0u) {
                        uint32_t pb = pos / kpool;
                        float *kp = L.idx_k_pool.data() + (size_t)pb * idim;
                        memset(kp, 0, (size_t)idim * 4);
                        for (uint32_t m = 0; m < kpool; m++) {
                            vec_add_inplace(
                                kp, L.idx_k_raw.data() + (size_t)(pb * kpool + m) * idim, idim);
                        }
                        float inv_p = 1.0f / (float)kpool;
                        for (uint32_t i = 0; i < idim; i++) {
                            kp[i] *= inv_p;
                        }
                        rmsnorm(kp, kp, L.idx_k_norm.data(), idim, cfg.rms_eps);
                        uint32_t p0 = pb * kpool;
                        apply_rope_partial_cached(kp, 1u, idim, rdim,
                                                  rope_cos.data() + (size_t)p0 * (rdim / 2),
                                                  rope_sin.data() + (size_t)p0 * (rdim / 2), true);
                    }

                    if (pos + 1u > cfg.indexer_top_k) {
                        cpu_gemv_any(L.c_idx_q, 0, in_h * idim, D, xb.data(), sc_idx_q.data(),
                                     n_threads);
                        for (uint32_t h = 0; h < in_h; h++) {
                            rmsnorm(sc_idx_q.data() + (size_t)h * idim,
                                    sc_idx_q.data() + (size_t)h * idim, L.idx_q_norm.data(), idim,
                                    cfg.rms_eps);
                        }
                        apply_rope_partial_cached(sc_idx_q.data(), in_h, idim, rdim, rc, rs, true);
                        uint32_t n_full_pools = (pos + 1u) / kpool;

                        uint32_t n_top = cfg.indexer_top_k / kpool;
                        if (n_full_pools > n_top) {
                            float w_sc = 1.0f / sqrtf((float)idim);
                            for (uint32_t pb = 0; pb < n_full_pools; pb++) {
                                const float *kp = L.idx_k_pool.data() + (size_t)pb * idim;
                                float tot = 0.0f;
                                for (uint32_t h = 0; h < in_h; h++) {
                                    float d =
                                        dot_f32_avx2(sc_idx_q.data() + (size_t)h * idim, kp, idim);
                                    if (d > 0.0f) {
                                        tot += d * w_sc;
                                    }
                                }
                                sc_idx_psc[pb] = {tot, pb};
                            }
                            std::nth_element(
                                sc_idx_psc.begin(), sc_idx_psc.begin() + n_top,
                                sc_idx_psc.begin() + n_full_pools,
                                [](const auto &a, const auto &b) { return a.first > b.first; });
                            memset(sc_idx_keep.data(), 0, pos + 1u);
                            for (uint32_t i = 0; i < n_top; i++) {
                                uint32_t base_t = sc_idx_psc[i].second * kpool;
                                for (uint32_t m = 0; m < kpool; m++) {
                                    sc_idx_keep[base_t + m] = 1u;
                                }
                            }
                            for (uint32_t t = n_full_pools * kpool; t <= pos; t++) {
                                sc_idx_keep[t] = 1u;
                            }
                            use_mask = true;
                        }
                    }
                }

                const uint16_t *kc = k_cache_bf16[l].data();
                const uint16_t *vc = v_cache_bf16[l].data();
                for (uint32_t h = 0; h < cfg.n_heads; h++) {
                    const float *qh = q.data() + (size_t)h * cfg.head_dim;
                    uint32_t kvh = h / kv_mul;
                    for (uint32_t t = 0; t <= pos; t++) {
                        if (use_mask && !sc_idx_keep[t]) {
                            att[t] = -1e30f;
                            continue;
                        }

                        const uint16_t *kh =
                            kc + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                        att[t] = dot_f32_bf16_avx2(qh, kh, cfg.head_dim) * inv_sqrt_hd;
                    }
                    softmax_inplace(att.data(), pos + 1u);
                    float *oh = xb.data() + (size_t)h * cfg.head_dim;
                    memset(oh, 0, (size_t)cfg.head_dim * 4);
                    for (uint32_t t = 0; t <= pos; t++) {
                        if (use_mask && !sc_idx_keep[t]) {
                            continue;
                        }

                        const uint16_t *vh =
                            vc + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                        fmadd_f32_bf16_avx2(oh, vh, att[t], cfg.head_dim);
                    }
                }
                /* Sigmoid output gate from interleaved wq via AVX2 */
                sigmoid_mul_inplace_avx2(xb.data(), sc_q_gate.data(), cfg.q_dim);
                double ta2 = prof_now_ms();
                q4_prof.attn_cpu_ms += (ta2 - ta1);

                if (L.attn_on_gpu) {
                    if (!gpu.run_gemv1(L.g_wo, xb.data(), xb2.data())) {
                        return nullptr;
                    }
                } else {
                    cpu_gemv_any(L.c_wo, 0, D, cfg.q_dim, xb.data(), xb2.data(), n_threads);
                }

                q4_prof.attn_gpu_ms += prof_now_ms() - ta2;
            }

            /* Last layer with !compute_logits: GDN/KV state is updated; res_hc is rebuilt next
             * token. */
            if (!compute_logits && l + 1u == cfg.n_layers) {
                break;
            }

            /* 4. Post-Attention Hyper-Connection Combine */
            run_hc_combine(res_hc.data(), xb2.data(), attn_inj);

            /* 5. Pre-FFN Hyper-Connection Mix */
            float ffn_inj[8] = {};
            run_hc_mix(res_hc.data(), L.hc_ffn_norm, L.attn_on_gpu, L.g_hc_ffn_di, L.c_hc_ffn_di,
                       L.g_hc_ffn_up, L.c_hc_ffn_up, true, xb.data(), ffn_inj);

            if (gpu.gpu_err) {
                return nullptr;
            }

            /* 6. Sparse MoE (256 experts Top-8 + Gated Shared Expert) */
            if (L.is_moe) {
                run_moe_block(L, xb.data(), xb2.data());

                if (gpu.gpu_err) {
                    return nullptr;
                }
            } else if (L.ffn_on_gpu) {
                if (!gpu.run_ffn_gpu(L.g_wgate, L.g_wup, L.g_wdown, xb.data(), xb2.data())) {
                    return nullptr;
                }
            } else {
                cpu_gemv_any(L.c_wgate, 0, cfg.n_ff, D, xb.data(), hb.data(), n_threads);
                cpu_gemv_any(L.c_wup, 0, cfg.n_ff, D, xb.data(), hb2.data(), n_threads);
                silu_inplace_avx2(hb.data(), cfg.n_ff);
                for (uint32_t i = 0; i < cfg.n_ff; i++) {
                    hb[i] *= hb2[i];
                }
                cpu_gemv_any(L.c_wdown, 0, D, cfg.n_ff, hb.data(), xb2.data(), n_threads);
            }

            /* 7. Post-FFN Hyper-Connection Combine */
            run_hc_combine(res_hc.data(), xb2.data(), ffn_inj);
        }

        q4_prof.toks++;

        if (!compute_logits) {
            if (batch_open) {
                double tf0 = prof_now_ms();

                if (!gpu.batch_flush_and_wait()) {
                    return nullptr;
                }

                gpu.gpu_gemv_ms += (prof_now_ms() - tf0);
                batch_open = false;
            }

            return nullptr;
        }

        /* 8. Final Output Hyper-Connection Mixer (no output_norm) + LM Head (+ optional GPU Argmax)
         */
        if (output_on_gpu && out_hc_norm_va) {
            if (!ensure_res_hc_in_vram()) {
                if (argmax_out) {
                    *argmax_out = -1;
                }

                return nullptr;
            }

            bool do_gpu_argmax = use_gpu_argmax && (argmax_out != nullptr) && (q4_v_pad > 0u);
            double tl0 = prof_now_ms();
            prep_pending_hc();

            if (!batch_open) {
                gpu.batch_begin();
            }

            gpu.rec_hc_mix_gpu(gpu.res_hc_va, out_hc_norm_va, g_out_hc_down, g_out_hc_up, gpu.xb_va,
                               hc, D, lr, cfg.rms_eps, batch_open,
                               pending_hc_comb ? pending_hc_comb_va : 0ull,
                               pending_hc_comb ? (gpu.hc_lo_va + (uint64_t)lr * 4ull) : 0ull);
            pending_hc_comb = false;
            pending_hc_comb_va = gpu.q_va;
            batch_open = false;

            if (!(do_gpu_argmax && g_lm_fused_argmax &&
                  gpu.rec_lm_head_argmax(g_output, gpu.xb_va, gpu.argmax_va, true))) {
                gpu.rec_gemv(g_output, gpu.xb_va, gpu.y0_va, 1u, true);

                if (do_gpu_argmax) {
                    gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, q4_v_pad, true);
                }
            }

            if (!gpu.batch_flush_and_wait()) {
                if (argmax_out) {
                    *argmax_out = -1;
                }

                return nullptr;
            }

            double tl1 = prof_now_ms();

            if (do_gpu_argmax) {
                uint32_t best = 0;
                if (!gpu.download_bytes(&best, gpu.argmax_va, 4ull)) {
                    *argmax_out = -1;
                    return nullptr;
                }

                if (cfg.vocab_size == 0u) {
                    *argmax_out = 0;
                } else if (best >= cfg.vocab_size) {
                    *argmax_out = (int)(cfg.vocab_size - 1u);
                } else {
                    *argmax_out = (int)best;
                }

                double tl2 = prof_now_ms();
                gpu.gpu_gemv_ms += (tl1 - tl0);
                gpu.gpu_dma_ms += (tl2 - tl1);
                q4_prof.lm_ms += (tl2 - tl0);
                return nullptr;
            }

            if (!gpu.download_bytes(logits.data(), gpu.y0_va, (uint64_t)cfg.vocab_size * 4ull)) {
                return nullptr;
            }

            double tl2 = prof_now_ms();
            gpu.gpu_gemv_ms += (tl1 - tl0);
            gpu.gpu_dma_ms += (tl2 - tl1);
            q4_prof.lm_ms += (tl2 - tl0);
            return logits.data();
        }

        if (!sync_res_hc_to_cpu()) {
            if (argmax_out) {
                *argmax_out = -1;
            }

            return nullptr;
        }

        run_hc_mix(res_hc.data(), out_hc_norm, output_on_gpu, g_out_hc_down, c_out_hc_down,
                   g_out_hc_up, c_out_hc_up, false, xb.data(), nullptr);

        if (gpu.gpu_err) {
            return nullptr;
        }

        double tl0 = prof_now_ms();

        if (output_on_gpu) {
            if (!gpu.run_gemv1(g_output, xb.data(), logits.data())) {
                return nullptr;
            }
        } else {
            cpu_gemv_any(c_output, 0, cfg.vocab_size, D, xb.data(), logits.data(), n_threads);
        }

        q4_prof.lm_ms += prof_now_ms() - tl0;
        return logits.data();
    }

    /* Zero-reset all recurrent GDN, PLE conv, and history state for clean Qwen4-Exp verification.
     */
    bool reset_qwen4exp_state()
    {
        tok_hist.clear();
        qsa_kv_synced_cpu = false;
        const uint32_t key_dim = cfg.ssm_group_count * cfg.ssm_state_size;
        const uint32_t val_dim = cfg.ssm_dt_rank * cfg.ssm_state_size;
        const uint32_t conv_dim = 2u * key_dim + val_dim;
        const uint64_t conv_bytes = (cfg.ssm_conv_kernel > 1u && conv_dim > 0u)
                                        ? (uint64_t)(cfg.ssm_conv_kernel - 1u) * conv_dim * 4ull
                                        : 0ull;
        const uint64_t ssm_elems =
            (uint64_t)cfg.ssm_dt_rank * cfg.ssm_state_size * cfg.ssm_state_size;
        std::vector<uint8_t> conv_zero;
        std::vector<uint16_t> ssm_zero;
        for (uint32_t l = 0; l < cfg.n_layers; l++) {
            auto &L = layers[l];

            if (!L.ple_conv_state.empty()) {
                std::fill(L.ple_conv_state.begin(), L.ple_conv_state.end(), 0.0f);
            }

            if (L.is_recr) {
                if (!L.ssm_conv_state.empty()) {
                    std::fill(L.ssm_conv_state.begin(), L.ssm_conv_state.end(), 0.0f);
                }

                if (L.gdn_on_gpu && L.ssm_conv_state_va && conv_bytes > 0ull) {
                    if (conv_zero.size() < conv_bytes) {
                        conv_zero.assign((size_t)conv_bytes, 0u);
                    }

                    if (!gpu.upload_bytes(L.ssm_conv_state_va, conv_zero.data(), conv_bytes)) {
                        return false;
                    }
                }

                if (!L.ssm_state.empty()) {
                    std::fill(L.ssm_state.begin(), L.ssm_state.end(), 0.0f);
                }

                if (L.gdn_on_gpu && L.ssm_state_va && ssm_elems > 0ull) {
                    if (ssm_zero.size() < ssm_elems) {
                        ssm_zero.assign((size_t)ssm_elems, 0u);
                    }

                    if (!gpu.upload_bytes(L.ssm_state_va, ssm_zero.data(), ssm_elems * 2ull)) {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    /* Batched Qwen4-Exp prefill: processes chunks of up to q4_pf_max_B (64) tokens using:
     *  - GPU GEMM4 for all dense projections (HC, GDN qkv/ba/out, QSA q/k/v/o, PLE, routers, shared
     * experts)
     *  - 1-dispatch in-register GDN conv + FP32-accumulator GDN scan (64x less state bandwidth;
     * keeps S in FP32 across each chunk and quantizes to FP16 once per chunk rather than per token,
     * ~2e-5 output delta vs seq)
     *  - 2D causal BF16 Flash-GQA across (n_heads, B)
     *  - Expert-grouped GPU MoE (rec_moe_gather + rec_gemm4/gemv + rec_moe_scatter_add, zero host
     * X/Y copies)
     *  - Concurrent GPU-cached/ShExp + single-barrier 4-tok-tiled CPU MoE on host-offloaded MoE
     * layers. */
    const float *prefill_qwen4exp(const int *tokens, uint32_t n_tok, uint32_t pos0,
                                  bool compute_logits, bool use_gpu_argmax = false,
                                  int *argmax_out = nullptr)
    {
        if (gpu.gpu_err || n_tok == 0u) {
            if (argmax_out) {
                *argmax_out = -1;
            }

            return nullptr;
        }

        auto fallback_seq = [&](uint32_t start_i) -> const float * {
            const float *res = nullptr;
            for (uint32_t i = start_i; i < n_tok && pos0 + i < cfg.n_ctx; i++) {
                bool last = (i + 1u == n_tok);
                res = forward_qwen4exp(tokens[i], pos0 + i, last && compute_logits,
                                       last && compute_logits && use_gpu_argmax, argmax_out);

                if (gpu.gpu_err) {
                    return nullptr;
                }
            }
            return res;
        };

        if (q4_pf_max_B < 4u || n_tok < 4u || pos0 >= qsa_gpu_kv_cap) {
            return fallback_seq(0u);
        }

        const uint32_t D = cfg.n_embd;
        const uint32_t hc = cfg.hc_count ? cfg.hc_count : 4u;
        const uint32_t hc_dim = hc * D;
        const uint32_t lr = cfg.hc_low_rank ? cfg.hc_low_rank : 256u;
        const uint32_t S_v = cfg.ssm_state_size;
        const uint32_t H_k = cfg.ssm_group_count;
        const uint32_t H_v = cfg.ssm_dt_rank;
        const uint32_t key_dim = H_k * S_v;
        const uint32_t val_dim = H_v * S_v;
        const uint32_t conv_dim = 2u * key_dim + val_dim;
        const uint32_t E = cfg.n_experts;
        const uint32_t Kexp = cfg.n_experts_used ? cfg.n_experts_used : 2u;
        const uint32_t Fexp = cfg.n_ff_exp ? cfg.n_ff_exp : cfg.n_ff;
        const uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
        uint32_t kv_mul_shift = 0u;
        for (uint32_t km = kv_mul; km > 1u; km >>= 1u) {
            kv_mul_shift++;
        }
        const float inv_sqrt_hd = 1.0f / sqrtf((float)cfg.head_dim);
        const uint32_t ple_dim = (uint32_t)sc_ple_emb.size();
        auto al4k = [](uint64_t b) { return (b + 4095ull) & ~4095ull; };

        std::vector<float> rhc_host((size_t)q4_pf_max_B * hc_dim, 0.0f);
        std::vector<float> ple_emb_host, ple_pk_host, ple_pv_host;

        if (ple_open && ple_dim > 0u) {
            ple_emb_host.resize((size_t)q4_pf_max_B * ple_dim, 0.0f);
            ple_pk_host.resize((size_t)q4_pf_max_B * hc_dim, 0.0f);
            ple_pv_host.resize((size_t)q4_pf_max_B * D, 0.0f);
        }

        std::vector<float> rtr_host((size_t)q4_pf_max_B * q4_pf_mp_r_max, 0.0f);
        std::vector<float> xb_host((size_t)q4_pf_max_B * D, 0.0f);
        std::vector<float> y_cpu_host((size_t)q4_pf_max_B * D, 0.0f);
        std::vector<uint32_t> top_e((size_t)q4_pf_max_B * Kexp);
        std::vector<float> top_w((size_t)q4_pf_max_B * Kexp);
        std::vector<uint32_t> cpu_top_e((size_t)q4_pf_max_B * Kexp);
        std::vector<uint32_t> gpu_slots((size_t)q4_pf_max_B * Kexp);
        std::vector<float> gpu_wts((size_t)q4_pf_max_B * Kexp);
        std::vector<float> sh_wts((size_t)q4_pf_max_B, 1.0f);
        std::vector<uint32_t> gather_tok;
        gather_tok.reserve(q4_pf_max_slots);
        std::vector<uint8_t> meta_pack;

        struct GpuExpGrp {
            const GpuMatrix *g, *u, *d;
            uint32_t slot_base, ntok_pad;
        };
        std::vector<GpuExpGrp> gpu_grps;
        gpu_grps.reserve(E);
        std::vector<uint32_t> exp_cnt(E, 0u);
        std::vector<uint32_t> exp_off(E + 1u, 0u);
        std::vector<uint32_t> exp_cur(E, 0u);
        std::vector<uint32_t> exp_tok((size_t)q4_pf_max_B * Kexp);
        std::vector<uint32_t> exp_kidx((size_t)q4_pf_max_B * Kexp);
        std::vector<int32_t> exp_cslot(E, -1);

        uint32_t off = 0u;
        while (off < n_tok) {
            uint32_t pos_cur = pos0 + off;
            if (pos_cur >= cfg.n_ctx) {
                break;
            }

            if (pos_cur >= qsa_gpu_kv_cap) {
                return fallback_seq(off);
            }

            uint32_t rem =
                std::min(n_tok - off, std::min(cfg.n_ctx - pos_cur, qsa_gpu_kv_cap - pos_cur));
            if (rem < 4u) {
                return fallback_seq(off);
            }

            uint32_t B = std::min(q4_pf_max_B, rem);
            /* Align B>=5 to 8 so every dense GEMM uses 2x-rate dot2 gemm8 with zero slow 4-tok
             * gemm4 tail */
            uint32_t B_pad = (B >= 5u) ? ((B + 7u) & ~7u) : ((B + 3u) & ~3u);
            bool last_chunk = (off + B == n_tok);

            if (pos_cur == 0u) {
                qsa_kv_synced_cpu = false;
            }

            ensure_kv_cap(pos_cur + B);
            ensure_rope_pos(pos_cur + B - 1u);

            /* 0. Dequantize B token embeddings -> replicate across hc streams; lookup B PLE rows */
            double t_emb0 = prof_now_ms();
            for (uint32_t t = 0u; t < B; t++) {
                int tok_id = tokens[off + t];
                dequant_embd_row(tok_id, x.data());
                float *dst_t = rhc_host.data() + (size_t)t * hc_dim;
                for (uint32_t s = 0u; s < hc; s++) {
                    memcpy(dst_t + (size_t)s * D, x.data(), (size_t)D * 4u);
                }

                if (ple_open && ple_dim > 0u) {
                    ple_lookup_nvme(tok_id);
                    memcpy(ple_emb_host.data() + (size_t)t * ple_dim, sc_ple_emb.data(),
                           (size_t)ple_dim * 4u);
                }

                tok_hist.push_back(tok_id);
            }

            if (B_pad > B) {
                memset(rhc_host.data() + (size_t)B * hc_dim, 0, (size_t)(B_pad - B) * hc_dim * 4u);

                if (ple_open && ple_dim > 0u) {
                    memset(ple_emb_host.data() + (size_t)B * ple_dim, 0,
                           (size_t)(B_pad - B) * ple_dim * 4u);
                }
            }

            double t_u0 = prof_now_ms();

            if (!gpu.upload_bytes(q4_pf_rhc_va, rhc_host.data(), (uint64_t)B_pad * hc_dim * 4ull)) {
                if (argmax_out) {
                    *argmax_out = -1;
                }

                return nullptr;
            }

            double t_emb1 = prof_now_ms();
            gpu.gpu_dma_ms += (t_emb1 - t_u0);
            q4_pf_prof.emb_ms += (t_emb1 - t_emb0);
            q4_pf_prof.chunks++;
            q4_pf_prof.toks += B;

            /* Precompute overlay addresses for this chunk's B_pad */
            const uint64_t xn_va = q4_pf_ovr_va;
            const uint64_t gate_va = xn_va + al4k((uint64_t)B_pad * hc_dim * 4ull);
            const uint64_t rtr_va = q4_pf_ovr_va;
            const uint64_t sh_g_va = rtr_va + al4k((uint64_t)B_pad * q4_pf_mp_r_max * 4ull);
            const uint64_t sh_u_va = sh_g_va + al4k((uint64_t)B_pad * q4_pf_fsh_max * 4ull);
            const uint64_t sh_o_va = sh_u_va + al4k((uint64_t)B_pad * q4_pf_fsh_max * 4ull);
            const uint64_t mx_va = sh_o_va + al4k((uint64_t)B_pad * D * 4ull);
            const uint64_t mg_va = mx_va + al4k((uint64_t)q4_pf_max_slots * D * 4ull);
            const uint64_t mu_va = mg_va + al4k((uint64_t)q4_pf_max_slots * Fexp * 4ull);
            const uint64_t mo_va = mu_va + al4k((uint64_t)q4_pf_max_slots * Fexp * 4ull);
            const uint64_t meta_va = mo_va + al4k((uint64_t)q4_pf_max_slots * D * 4ull);

            bool batch_open = false;
            bool batch_has_prev_moe = false;
            bool pending_hc_comb = false;
            uint32_t pending_lo_stride = 0u;
            bool finished_last_tok = false;

            for (uint32_t l = 0u; l < cfg.n_layers; l++) {
                auto &L = layers[l];

                /* 1. Optional Per-Layer Embedding (PLE, layer 1) */
                if (L.is_ple && ple_open && ple_dim > 0u) {
                    if (batch_open || pending_hc_comb) {
                        if (!batch_open) {
                            gpu.batch_begin();
                        }

                        if (pending_hc_comb) {
                            gpu.rec_hc_combine_batch(q4_pf_rhc_va, q4_pf_out_va,
                                                     q4_pf_lo_va + (uint64_t)lr * 4ull, hc, D,
                                                     pending_lo_stride, B, batch_open);
                            pending_hc_comb = false;
                        }

                        double tp_f0 = prof_now_ms();

                        if (!gpu.batch_flush_and_wait()) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }

                        q4_pf_prof.moe_gpu_ms += (prof_now_ms() - tp_f0);
                        batch_open = false;
                        batch_has_prev_moe = false;
                    }

                    double tp0 = prof_now_ms();

                    if (!gpu.download_bytes(rhc_host.data(), q4_pf_rhc_va,
                                            (uint64_t)B * hc_dim * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    if (L.ple_on_gpu) {
                        uint64_t ple_e_va = q4_pf_ovr_va;
                        uint64_t ple_pk_va = ple_e_va + al4k((uint64_t)B_pad * ple_dim * 4ull);
                        uint64_t ple_pv_va = ple_pk_va + al4k((uint64_t)B_pad * hc_dim * 4ull);

                        if (!gpu.upload_bytes(ple_e_va, ple_emb_host.data(),
                                              (uint64_t)B_pad * ple_dim * 4ull)) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }

                        gpu.batch_begin();
                        gpu.rec_gemm4(L.g_ple_key, ple_e_va, ple_pk_va, B_pad, false);
                        gpu.rec_gemm4(L.g_ple_value, ple_e_va, ple_pv_va, B_pad, false);

                        if (!gpu.batch_flush_and_wait() ||
                            !gpu.download_bytes(ple_pk_host.data(), ple_pk_va,
                                                (uint64_t)B * hc_dim * 4ull) ||
                            !gpu.download_bytes(ple_pv_host.data(), ple_pv_va,
                                                (uint64_t)B * D * 4ull)) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }
                    } else {
                        cpu_gemm_any(L.c_ple_key, 0, hc_dim, ple_dim, ple_emb_host.data(), ple_dim,
                                     ple_pk_host.data(), hc_dim, B, n_threads);
                        cpu_gemm_any(L.c_ple_value, 0, D, ple_dim, ple_emb_host.data(), ple_dim,
                                     ple_pv_host.data(), D, B, n_threads);
                    }

                    uint32_t kern = cfg.ple_conv_kernel;
                    uint32_t dil = cfg.ple_ngram_size;

                    uint32_t hist = (kern - 1u) * dil;
                    if (n_threads > 1 && B >= 8u && hist > 0u) {
                        std::vector<float> ple_norm_all((size_t)(hist + B) * hc_dim);
                        std::vector<float> ple_gated_all((size_t)B * hc_dim);
                        memcpy(ple_norm_all.data(), L.ple_conv_state.data(),
                               (size_t)hist * hc_dim * 4u);
                        int nt_p = std::min(n_threads, (int)B);
                        struct PleStep1 {
                            float *rhc, *pk, *gated, *norm_all;
                            const float *pv, *n_key, *n_qry, *n_cnv;
                            uint32_t B, hc, D, hc_dim, hist;
                            float eps;
                        } ps1 = {rhc_host.data(),
                                 ple_pk_host.data(),
                                 ple_gated_all.data(),
                                 ple_norm_all.data(),
                                 ple_pv_host.data(),
                                 L.ple_norm_key.data(),
                                 L.ple_norm_query.data(),
                                 L.ple_norm_conv.data(),
                                 B,
                                 hc,
                                 D,
                                 hc_dim,
                                 hist,
                                 cfg.rms_eps};
                        worker_pool().run(
                            nt_p,
                            [](void *vp, int tid, int n) {
                                auto *j = (const PleStep1 *)vp;
                                uint32_t t0 = (uint32_t)((uint64_t)tid * j->B / n);
                                uint32_t t1 = (uint32_t)((uint64_t)(tid + 1) * j->B / n);
                                std::vector<float> pq(j->D);
                                float inv_sd = 1.0f / sqrtf((float)j->D);
                                for (uint32_t t = t0; t < t1; t++) {
                                    const float *rhc_t = j->rhc + (size_t)t * j->hc_dim;
                                    float *pk_t = j->pk + (size_t)t * j->hc_dim;
                                    const float *pv_t = j->pv + (size_t)t * j->D;
                                    float *gd_t = j->gated + (size_t)t * j->hc_dim;
                                    float *nm_t = j->norm_all + (size_t)(j->hist + t) * j->hc_dim;
                                    for (uint32_t s = 0u; s < j->hc; s++) {
                                        rmsnorm(pk_t + (size_t)s * j->D, pk_t + (size_t)s * j->D,
                                                j->n_key + (size_t)s * j->D, j->D, j->eps);
                                        rmsnorm(pq.data(), rhc_t + (size_t)s * j->D,
                                                j->n_qry + (size_t)s * j->D, j->D, j->eps);
                                        float sc =
                                            dot_f32_avx2(pk_t + (size_t)s * j->D, pq.data(), j->D) *
                                            inv_sd;
                                        float sg =
                                            (sc > 0.0f) ? 1.0f : ((sc < 0.0f) ? -1.0f : 0.0f);
                                        float g =
                                            1.0f /
                                            (1.0f + expf(-(sg * sqrtf(fmaxf(fabsf(sc), 1e-6f)))));
                                        float *gd = gd_t + (size_t)s * j->D;
                                        __m256 gv = _mm256_set1_ps(g);
                                        uint32_t i = 0u;
                                        for (; i + 8u <= j->D; i += 8u) {
                                            _mm256_storeu_ps(
                                                gd + i,
                                                _mm256_mul_ps(_mm256_loadu_ps(pv_t + i), gv));
                                        }
                                        for (; i < j->D; i++) {
                                            gd[i] = pv_t[i] * g;
                                        }
                                        rmsnorm(nm_t + (size_t)s * j->D, gd,
                                                j->n_cnv + (size_t)s * j->D, j->D, j->eps);
                                    }
                                }
                            },
                            &ps1);
                        struct PleStep2 {
                            float *rhc;
                            const float *gated, *norm_all, *wt, *w_orig;
                            bool has_wt;
                            uint32_t B, hc_dim, kern, dil, hist;
                        } ps2 = {rhc_host.data(),
                                 ple_gated_all.data(),
                                 ple_norm_all.data(),
                                 L.ple_conv1d_wt.data(),
                                 L.ple_conv1d_w.data(),
                                 L.ple_conv1d_wt.size() >= (size_t)kern * hc_dim,
                                 B,
                                 hc_dim,
                                 kern,
                                 dil,
                                 hist};
                        worker_pool().run(
                            nt_p,
                            [](void *vp, int tid, int n) {
                                auto *j = (const PleStep2 *)vp;
                                uint32_t t0 = (uint32_t)((uint64_t)tid * j->B / n);
                                uint32_t t1 = (uint32_t)((uint64_t)(tid + 1) * j->B / n);
                                std::vector<float> conv_t(j->hc_dim);
                                for (uint32_t t = t0; t < t1; t++) {
                                    if (j->has_wt) {
                                        const float *wt_last =
                                            j->wt + (size_t)(j->kern - 1u) * j->hc_dim;
                                        const float *cur_in =
                                            j->norm_all + (size_t)(j->hist + t) * j->hc_dim;
                                        uint32_t c = 0u;
                                        for (; c + 8u <= j->hc_dim; c += 8u) {
                                            __m256 acc = _mm256_mul_ps(_mm256_loadu_ps(wt_last + c),
                                                                       _mm256_loadu_ps(cur_in + c));
                                            for (uint32_t k_i = 0u; k_i + 1u < j->kern; k_i++) {
                                                const float *wt =
                                                    j->wt + (size_t)k_i * j->hc_dim + c;
                                                const float *st =
                                                    j->norm_all +
                                                    (size_t)(t + k_i * j->dil) * j->hc_dim + c;
                                                acc = _mm256_fmadd_ps(_mm256_loadu_ps(wt),
                                                                      _mm256_loadu_ps(st), acc);
                                            }
                                            _mm256_storeu_ps(conv_t.data() + c, acc);
                                        }
                                        for (; c < j->hc_dim; c++) {
                                            float acc = wt_last[c] * cur_in[c];
                                            for (uint32_t k_i = 0u; k_i + 1u < j->kern; k_i++) {
                                                acc += j->wt[(size_t)k_i * j->hc_dim + c] *
                                                       j->norm_all[(size_t)(t + k_i * j->dil) *
                                                                       j->hc_dim +
                                                                   c];
                                            }
                                            conv_t[c] = acc;
                                        }
                                    } else {
                                        for (uint32_t c = 0u; c < j->hc_dim; c++) {
                                            const float *w = j->w_orig + (size_t)c * j->kern;
                                            float acc = 0.0f;
                                            for (uint32_t k_i = 0u; k_i + 1u < j->kern; k_i++) {
                                                acc += w[k_i] *
                                                       j->norm_all[(size_t)(t + k_i * j->dil) *
                                                                       j->hc_dim +
                                                                   c];
                                            }
                                            acc +=
                                                w[j->kern - 1u] *
                                                j->norm_all[(size_t)(j->hist + t) * j->hc_dim + c];
                                            conv_t[c] = acc;
                                        }
                                    }

                                    silu_inplace_avx2(conv_t.data(), j->hc_dim);
                                    float *rhc_t = j->rhc + (size_t)t * j->hc_dim;
                                    vec_add_inplace(rhc_t, j->gated + (size_t)t * j->hc_dim,
                                                    j->hc_dim);
                                    vec_add_inplace(rhc_t, conv_t.data(), j->hc_dim);
                                }
                            },
                            &ps2);
                        memcpy(L.ple_conv_state.data(), ple_norm_all.data() + (size_t)B * hc_dim,
                               (size_t)hist * hc_dim * 4u);
                    } else {
                        for (uint32_t t = 0u; t < B; t++) {
                            float *rhc_t = rhc_host.data() + (size_t)t * hc_dim;
                            float *pk_t = ple_pk_host.data() + (size_t)t * hc_dim;
                            const float *pv_t = ple_pv_host.data() + (size_t)t * D;
                            for (uint32_t s = 0u; s < hc; s++) {
                                rmsnorm(pk_t + (size_t)s * D, pk_t + (size_t)s * D,
                                        L.ple_norm_key.data() + (size_t)s * D, D, cfg.rms_eps);
                                rmsnorm(sc_ple_pq.data() + (size_t)s * D, rhc_t + (size_t)s * D,
                                        L.ple_norm_query.data() + (size_t)s * D, D, cfg.rms_eps);
                                float sc = dot_f32_avx2(pk_t + (size_t)s * D,
                                                        sc_ple_pq.data() + (size_t)s * D, D) /
                                           sqrtf((float)D);
                                float sg = (sc > 0.0f) ? 1.0f : ((sc < 0.0f) ? -1.0f : 0.0f);
                                float g =
                                    1.0f / (1.0f + expf(-(sg * sqrtf(fmaxf(fabsf(sc), 1e-6f)))));
                                float *gd = sc_ple_gated.data() + (size_t)s * D;
                                for (uint32_t i = 0u; i < D; i++) {
                                    gd[i] = pv_t[i] * g;
                                }
                                rmsnorm(sc_ple_normed.data() + (size_t)s * D, gd,
                                        L.ple_norm_conv.data() + (size_t)s * D, D, cfg.rms_eps);
                            }

                            if (L.ple_conv1d_wt.size() >= (size_t)kern * hc_dim) {
                                const float *wt_last =
                                    L.ple_conv1d_wt.data() + (size_t)(kern - 1u) * hc_dim;
                                const float *cur_in = sc_ple_normed.data();
                                float *out_c = sc_ple_conv.data();
                                uint32_t c = 0u;
                                for (; c + 8u <= hc_dim; c += 8u) {
                                    __m256 acc = _mm256_mul_ps(_mm256_loadu_ps(wt_last + c),
                                                               _mm256_loadu_ps(cur_in + c));
                                    for (uint32_t k_i = 0u; k_i + 1u < kern; k_i++) {
                                        const float *wt =
                                            L.ple_conv1d_wt.data() + (size_t)k_i * hc_dim + c;
                                        const float *st = L.ple_conv_state.data() +
                                                          (size_t)(k_i * dil) * hc_dim + c;
                                        acc = _mm256_fmadd_ps(_mm256_loadu_ps(wt),
                                                              _mm256_loadu_ps(st), acc);
                                    }
                                    _mm256_storeu_ps(out_c + c, acc);
                                }
                                for (; c < hc_dim; c++) {
                                    float acc = wt_last[c] * cur_in[c];
                                    for (uint32_t k_i = 0u; k_i + 1u < kern; k_i++) {
                                        acc += L.ple_conv1d_wt[(size_t)k_i * hc_dim + c] *
                                               L.ple_conv_state[(size_t)(k_i * dil) * hc_dim + c];
                                    }
                                    out_c[c] = acc;
                                }
                            } else {
                                for (uint32_t c = 0u; c < hc_dim; c++) {
                                    const float *w = L.ple_conv1d_w.data() + (size_t)c * kern;
                                    float acc = 0.0f;
                                    for (uint32_t k_i = 0u; k_i + 1u < kern; k_i++) {
                                        acc += w[k_i] *
                                               L.ple_conv_state[(size_t)(k_i * dil) * hc_dim + c];
                                    }
                                    acc += w[kern - 1u] * sc_ple_normed[c];
                                    sc_ple_conv[c] = acc;
                                }
                            }

                            silu_inplace_avx2(sc_ple_conv.data(), hc_dim);

                            if (hist > 1u) {
                                memmove(L.ple_conv_state.data(), L.ple_conv_state.data() + hc_dim,
                                        (size_t)(hist - 1u) * hc_dim * 4u);
                            }

                            memcpy(L.ple_conv_state.data() + (size_t)(hist - 1u) * hc_dim,
                                   sc_ple_normed.data(), (size_t)hc_dim * 4u);
                            vec_add_inplace(rhc_t, sc_ple_gated.data(), hc_dim);
                            vec_add_inplace(rhc_t, sc_ple_conv.data(), hc_dim);
                        }
                    }

                    if (B_pad > B) {
                        memset(rhc_host.data() + (size_t)B * hc_dim, 0,
                               (size_t)(B_pad - B) * hc_dim * 4u);
                    }

                    if (!gpu.upload_bytes(q4_pf_rhc_va, rhc_host.data(),
                                          (uint64_t)B_pad * hc_dim * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    q4_pf_prof.ple_ms += (prof_now_ms() - tp0);
                }

                /* 2. Pending FFN hc_combine + Pre-Attention hc_attn_mix */
                if (!batch_open) {
                    gpu.batch_begin();
                }

                if (pending_hc_comb) {
                    gpu.rec_hc_combine_batch(q4_pf_rhc_va, q4_pf_out_va,
                                             q4_pf_lo_va + (uint64_t)lr * 4ull, hc, D,
                                             pending_lo_stride, B, batch_open);
                    batch_open = true;
                    pending_hc_comb = false;
                }

                gpu.rec_hc_mix_batch_gpu(q4_pf_rhc_va, L.hc_attn_norm_va, L.g_hc_attn_di,
                                         L.g_hc_attn_up, xn_va, q4_pf_lo_va, gate_va, q4_pf_xb_va,
                                         hc, D, lr, cfg.rms_eps, B_pad, batch_open);
                batch_open = true;
                uint32_t attn_lo_stride =
                    (L.g_hc_attn_di.M_pad ? L.g_hc_attn_di.M_pad : L.g_hc_attn_di.M) * 4u;

                bool is_last_layer = (l + 1u == cfg.n_layers);
                bool last_skip_all = is_last_layer && (!compute_logits || !last_chunk);
                bool last_tok_only = is_last_layer && compute_logits && last_chunk;

                /* 3. Batched Token Mixer: GDN (30 layers) OR QSA BF16 Attention (10 layers) */
                if (L.is_recr) {
                    uint32_t Mp_qkv = L.g_qkv_gate.M_pad ? L.g_qkv_gate.M_pad : L.g_qkv_gate.M;
                    uint32_t Mp_ba = L.g_ssm_ba.M_pad ? L.g_ssm_ba.M_pad : L.g_ssm_ba.M;
                    uint64_t qkvz_va = q4_pf_ovr_va;
                    uint64_t ba_va = qkvz_va + al4k((uint64_t)B_pad * Mp_qkv * 4ull);
                    uint64_t conv_va = ba_va + al4k((uint64_t)B_pad * Mp_ba * 4ull);
                    uint64_t gout_va = conv_va + al4k((uint64_t)B_pad * conv_dim * 4ull);

                    gpu.rec_gemm4(L.g_qkv_gate, q4_pf_xb_va, qkvz_va, B_pad, true);
                    gpu.rec_gemm4_only(L.g_ssm_ba, q4_pf_xb_va, ba_va, B_pad, false);
                    gpu.rec_gdn_conv_silu_batch(L.ssm_conv_state_va, L.ssm_conv_w_va, qkvz_va,
                                                conv_va, conv_dim, Mp_qkv * 4u, B, true);
                    gpu.rec_gdn_step_batch(L.ssm_state_va, conv_va, ba_va, L.ssm_meta_va, gout_va,
                                           H_k, H_v, key_dim, cfg.rms_eps, 1.0f / sqrtf((float)S_v),
                                           B, Mp_ba, true);

                    if (last_skip_all) {
                        break;
                    }

                    if (last_tok_only) {
                        uint64_t gout_last = gout_va + (uint64_t)(B - 1u) * val_dim * 4ull;
                        uint64_t z_last = qkvz_va + (uint64_t)(B - 1u) * Mp_qkv * 4ull +
                                          (uint64_t)conv_dim * 4ull;
                        gpu.rec_gdn_norm_gate(gout_last, L.ssm_norm_va, z_last, H_v, cfg.rms_eps,
                                              true);
                        gpu.rec_gemv(L.g_ssm_out, gout_last, gpu.q_va, 1u, true);
                    } else {
                        gpu.rec_gdn_norm_gate_batch(gout_va, L.ssm_norm_va,
                                                    qkvz_va + (uint64_t)conv_dim * 4ull, H_v,
                                                    cfg.rms_eps, Mp_qkv * 4u, B, true);
                        gpu.rec_gemm4(L.g_ssm_out, gout_va, q4_pf_out_va, B_pad, true);
                    }
                } else {
                    uint64_t qfull_va = q4_pf_ovr_va;
                    uint64_t kin_va = qfull_va + al4k((uint64_t)B_pad * 2u * cfg.q_dim * 4ull);
                    uint64_t vin_va = kin_va + (uint64_t)B_pad * cfg.kv_dim * 4ull;

                    gpu.rec_gemm4(L.g_wq, q4_pf_xb_va, qfull_va, B_pad, true);
                    gpu.rec_gemm4(L.g_wk, q4_pf_xb_va, kin_va, B_pad, false);
                    gpu.rec_gemm4(L.g_wv, q4_pf_xb_va, vin_va, B_pad, false);
                    gpu.rec_qsa_qk_norm_rope_kv_bf16_batch(
                        qfull_va, kin_va, L.qk_norm_va, qsa_rope_cs_va + (uint64_t)pos_cur * 256ull,
                        L.k_cache_va + (uint64_t)pos_cur * cfg.kv_dim * 2ull,
                        L.v_cache_va + (uint64_t)pos_cur * cfg.kv_dim * 2ull, cfg.n_heads,
                        cfg.n_kv_heads, cfg.rms_eps, B_pad * cfg.kv_dim * 4u, B, true);

                    if (last_skip_all) {
                        break;
                    }

                    if (last_tok_only) {
                        uint64_t qfull_last = qfull_va + (uint64_t)(B - 1u) * cfg.n_heads * 2048ull;
                        gpu.rec_qsa_flash_gqa_bf16_gate(
                            qfull_last, L.k_cache_va, L.v_cache_va, gpu.xb_va, pos_cur + B,
                            cfg.kv_dim, kv_mul_shift, inv_sqrt_hd, cfg.n_heads, true);
                        gpu.rec_gemv(L.g_wo, gpu.xb_va, gpu.q_va, 1u, true);
                    } else {
                        gpu.rec_qsa_flash_gqa_bf16_gate_batch(
                            qfull_va, L.k_cache_va, L.v_cache_va, q4_pf_xb_va, pos_cur, cfg.kv_dim,
                            kv_mul_shift, inv_sqrt_hd, cfg.n_heads, B, true);
                        gpu.rec_gemm4(L.g_wo, q4_pf_xb_va, q4_pf_out_va, B_pad, true);
                    }
                }

                /* Final layer with compute_logits: finish ONLY the last prompt token (saves ~B-1
                 * tokens of MoE!) */
                if (last_tok_only) {
                    double t_tail0 = prof_now_ms();
                    uint64_t rhc_last = q4_pf_rhc_va + (uint64_t)(B - 1u) * hc_dim * 4ull;
                    uint64_t lo_last = q4_pf_lo_va + (uint64_t)(B - 1u) * attn_lo_stride;
                    gpu.rec_hc_mix_gpu(rhc_last, L.hc_ffn_norm_va, L.g_hc_ffn_di, L.g_hc_ffn_up,
                                       gpu.xb_va, hc, D, lr, cfg.rms_eps, true, gpu.q_va,
                                       lo_last + (uint64_t)lr * 4ull);
                    uint32_t Mp_r = L.g_moe_router.M_pad ? L.g_moe_router.M_pad : L.g_moe_router.M;

                    uint32_t sk_r =
                        gpu.choose_split_k(Mp_r, L.g_moe_router.K / 32u, L.g_moe_router.qtype);
                    if (sk_r > 1u) {
                        gpu.rec_gemv(L.g_moe_router, gpu.xb_va, gpu.y0_va, sk_r, true);
                        gpu.rec_splitk_reduce(gpu.y0_va, gpu.y2_va, Mp_r, sk_r, true);
                    } else {
                        gpu.rec_gemv(L.g_moe_router, gpu.xb_va, gpu.y2_va, 1u, true);
                    }

                    double tl0 = prof_now_ms();

                    if (!gpu.batch_flush_and_wait()) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    gpu.gpu_gemv_ms += (prof_now_ms() - tl0);
                    batch_open = false;

                    uint32_t r_rows = E + (L.router_has_shexp_row ? 1u : 0u);

                    if (sc_moe_r.size() < E + 1u) {
                        sc_moe_r.resize(E + 1u);
                    }

                    if (!gpu.download_bytes(sc_moe_r.data(), gpu.y2_va, (uint64_t)r_rows * 4ull) ||
                        !gpu.download_bytes(xb.data(), gpu.xb_va, (uint64_t)D * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    run_moe_block(L, xb.data(), xb2.data(), true);

                    if (gpu.gpu_err) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    if (!gpu.upload_bytes(gpu.q_va, xb2.data(), (uint64_t)D * 4ull)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    bool do_gpu_argmax =
                        use_gpu_argmax && (argmax_out != nullptr) && (q4_v_pad > 0u);
                    double tm0 = prof_now_ms();
                    gpu.batch_begin();
                    gpu.rec_hc_mix_gpu(rhc_last, out_hc_norm_va, g_out_hc_down, g_out_hc_up,
                                       gpu.xb_va, hc, D, lr, cfg.rms_eps, false, gpu.q_va,
                                       gpu.hc_lo_va + (uint64_t)lr * 4ull);

                    if (!(do_gpu_argmax && g_lm_fused_argmax &&
                          gpu.rec_lm_head_argmax(g_output, gpu.xb_va, gpu.argmax_va, true))) {
                        gpu.rec_gemv(g_output, gpu.xb_va, gpu.y0_va, 1u, true);

                        if (do_gpu_argmax) {
                            gpu.rec_argmax(gpu.y0_va, gpu.argmax_va, q4_v_pad, true);
                        }
                    }

                    if (!gpu.batch_flush_and_wait()) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    double tm1 = prof_now_ms();
                    gpu.gpu_gemv_ms += (tm1 - tm0);

                    if (do_gpu_argmax) {
                        uint32_t best = 0u;
                        if (!gpu.download_bytes(&best, gpu.argmax_va, 4ull)) {
                            *argmax_out = -1;
                            return nullptr;
                        }

                        if (cfg.vocab_size == 0u) {
                            *argmax_out = 0;
                        } else if (best >= cfg.vocab_size) {
                            *argmax_out = (int)(cfg.vocab_size - 1u);
                        } else {
                            *argmax_out = (int)best;
                        }
                    } else {
                        if (!gpu.download_bytes(logits.data(), gpu.y0_va,
                                                (uint64_t)cfg.vocab_size * 4ull)) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }
                    }

                    q4_pf_prof.tail_ms += (prof_now_ms() - t_tail0);
                    finished_last_tok = true;
                    break;
                }

                /* 4. Post-Attention hc_combine + Pre-FFN hc_ffn_mix + Batched GPU Router */
                gpu.rec_hc_combine_batch(q4_pf_rhc_va, q4_pf_out_va,
                                         q4_pf_lo_va + (uint64_t)lr * 4ull, hc, D, attn_lo_stride,
                                         B, true);
                gpu.rec_hc_mix_batch_gpu(q4_pf_rhc_va, L.hc_ffn_norm_va, L.g_hc_ffn_di,
                                         L.g_hc_ffn_up, xn_va, q4_pf_lo_va, gate_va, q4_pf_xb_va,
                                         hc, D, lr, cfg.rms_eps, B_pad, true);
                uint32_t ffn_lo_stride =
                    (L.g_hc_ffn_di.M_pad ? L.g_hc_ffn_di.M_pad : L.g_hc_ffn_di.M) * 4u;
                uint32_t Mp_r = L.g_moe_router.M_pad ? L.g_moe_router.M_pad : L.g_moe_router.M;
                gpu.rec_gemm4_only(L.g_moe_router, q4_pf_xb_va, rtr_va, B_pad, true);

                double tf0 = prof_now_ms();

                if (!gpu.batch_flush_and_wait()) {
                    if (argmax_out) {
                        *argmax_out = -1;
                    }

                    return nullptr;
                }

                double tf1 = prof_now_ms();
                gpu.gpu_gemv_ms += (tf1 - tf0);

                if (batch_has_prev_moe) {
                    q4_pf_prof.attn_chained_ms += (tf1 - tf0);
                    q4_pf_prof.attn_chained_cnt++;
                } else {
                    q4_pf_prof.attn_pure_ms += (tf1 - tf0);
                    q4_pf_prof.attn_pure_cnt++;
                }

                batch_open = false;
                batch_has_prev_moe = false;

                /* 5. Batched MoE + Shared Expert (Unified GPU Expert-Grouped + Concurrent Fast CPU
                 * MoE) */
                bool need_xb_host = !L.moe_on_gpu || (L.has_shexp && !L.shexp_gate_inp.empty() &&
                                                      !L.router_has_shexp_row);
                double td0 = prof_now_ms();

                if (!gpu.download_bytes(rtr_host.data(), rtr_va, (uint64_t)B * Mp_r * 4ull)) {
                    if (argmax_out) {
                        *argmax_out = -1;
                    }

                    return nullptr;
                }

                double td1 = prof_now_ms();

                if (need_xb_host &&
                    !gpu.download_bytes(xb_host.data(), q4_pf_xb_va, (uint64_t)B * D * 4ull)) {
                    if (argmax_out) {
                        *argmax_out = -1;
                    }

                    return nullptr;
                }

                double td2 = prof_now_ms();
                gpu.gpu_dma_ms += (td2 - td0);
                q4_pf_prof.rtr_ms += (td1 - td0);
                q4_pf_prof.moe_dma_ms += (td2 - td1);

                bool use_dyn_cache = !L.moe_on_gpu && moe_cache.enabled() &&
                                     (l < moe_cache.n_layers) && (E == moe_cache.E);
                if (use_dyn_cache) {
                    moe_cache.clock++;
                }

                std::fill(exp_cnt.begin(), exp_cnt.end(), 0u);
                std::fill(exp_cslot.begin(), exp_cslot.end(), -1);
                bool cpu_has_work = false;
                uint32_t n_gpu_assign = 0u;

                for (uint32_t t = 0u; t < B; t++) {
                    float *r_sc = rtr_host.data() + (size_t)t * Mp_r;
                    float sh_logit = L.router_has_shexp_row ? r_sc[E] : 0.0f;
                    softmax_inplace(r_sc, E);
                    uint32_t *te = top_e.data() + (size_t)t * Kexp;
                    float *tw = top_w.data() + (size_t)t * Kexp;
                    for (uint32_t k_i = 0u; k_i < Kexp; k_i++) {
                        te[k_i] = 0u;
                        tw[k_i] = -1.0f;
                    }
                    for (uint32_t e = 0u; e < E; e++) {
                        if (r_sc[e] > tw[Kexp - 1u]) {
                            uint32_t j = Kexp - 1u;
                            while (j > 0u && r_sc[e] > tw[j - 1u]) {
                                tw[j] = tw[j - 1u];
                                te[j] = te[j - 1u];
                                j--;
                            }
                            tw[j] = r_sc[e];
                            te[j] = e;
                        }
                    }
                    float wsum = 0.0f;
                    for (uint32_t k_i = 0u; k_i < Kexp; k_i++) {
                        wsum += tw[k_i];
                    }

                    if (wsum > 0.0f) {
                        for (uint32_t k_i = 0u; k_i < Kexp; k_i++) {
                            tw[k_i] /= wsum;
                        }
                    }

                    if (L.has_shexp) {
                        if (L.shexp_gate_inp.empty()) {
                            sh_wts[t] = 1.0f;
                        } else if (L.router_has_shexp_row) {
                            sh_wts[t] = 1.0f / (1.0f + expf(-sh_logit));
                        } else {
                            float gs = dot_f32_avx2(L.shexp_gate_inp.data(),
                                                    xb_host.data() + (size_t)t * D, D);
                            sh_wts[t] = 1.0f / (1.0f + expf(-gs));
                        }
                    }

                    for (uint32_t k_i = 0u; k_i < Kexp; k_i++) {
                        uint32_t idx = t * Kexp + k_i;
                        uint32_t e = te[k_i];
                        gpu_slots[idx] = 0xFFFFFFFFu;
                        gpu_wts[idx] = tw[k_i];

                        if (L.moe_on_gpu) {
                            exp_cnt[e]++;
                            n_gpu_assign++;
                            cpu_top_e[idx] = 0xFFFFFFFFu;
                        } else if (use_dyn_cache) {
                            size_t key = (size_t)l * E + e;
                            moe_cache.freq[key]++;
                            moe_cache.lookups++;

                            int32_t slot = moe_cache.slot_of[key];
                            if (slot >= 0) {
                                moe_cache.slots[(size_t)slot].last_use = moe_cache.clock;
                                moe_cache.hits++;
                                exp_cslot[e] = slot;
                                exp_cnt[e]++;
                                n_gpu_assign++;
                                cpu_top_e[idx] = 0xFFFFFFFFu;
                            } else {
                                cpu_top_e[idx] = e;
                                cpu_has_work = true;
                            }
                        } else if (e < L.moe_vram_count) {
                            exp_cnt[e]++;
                            n_gpu_assign++;
                            cpu_top_e[idx] = 0xFFFFFFFFu;
                        } else {
                            cpu_top_e[idx] = e;
                            cpu_has_work = true;
                        }
                    }
                }

                /* Group GPU-assigned tokens by expert into packed slots (1 slot for ntok==1, mult
                 * of 4 for ntok>=2) */
                gather_tok.clear();
                gpu_grps.clear();
                uint32_t S_tot = 0u;

                if (n_gpu_assign > 0u) {
                    exp_off[0] = 0u;
                    for (uint32_t e = 0u; e < E; e++) {
                        exp_off[e + 1u] = exp_off[e] + exp_cnt[e];
                    }
                    memcpy(exp_cur.data(), exp_off.data(), (size_t)E * sizeof(uint32_t));
                    for (uint32_t t = 0u; t < B; t++) {
                        for (uint32_t k_i = 0u; k_i < Kexp; k_i++) {
                            uint32_t idx = t * Kexp + k_i;
                            if (cpu_top_e[idx] == 0xFFFFFFFFu) {
                                uint32_t e = top_e[idx];
                                uint32_t p = exp_cur[e]++;
                                exp_tok[p] = t;
                                exp_kidx[p] = idx;
                            }
                        }
                    }
                    uint32_t assigned_so_far = 0u;
                    for (uint32_t e = 0u; e < E; e++) {
                        uint32_t ntok = exp_cnt[e];
                        if (!ntok) {
                            continue;
                        }

                        uint32_t ntok_pad = (ntok == 1u) ? 1u : ((ntok + 3u) & ~3u);
                        if (ntok >= 5u && (ntok_pad & 7u) != 0u) {
                            uint32_t p8 = (ntok + 7u) & ~7u;

                            uint32_t rem_after = n_gpu_assign - assigned_so_far - ntok;
                            if (S_tot + p8 + 2u * rem_after <= q4_pf_max_slots) {
                                ntok_pad = p8;
                            }
                        }

                        assigned_so_far += ntok;
                        uint32_t sb = S_tot;
                        uint32_t o0 = exp_off[e];
                        for (uint32_t i = 0u; i < ntok; i++) {
                            gather_tok.push_back(exp_tok[o0 + i]);
                            gpu_slots[exp_kidx[o0 + i]] = sb + i;
                        }
                        for (uint32_t i = ntok; i < ntok_pad; i++) {
                            gather_tok.push_back(exp_tok[o0 + ntok - 1u]);
                        }
                        const GpuMatrix *gm, *um, *dm;

                        if (use_dyn_cache) {
                            const auto &sl = moe_cache.slots[(size_t)exp_cslot[e]];
                            gm = &sl.gate;
                            um = &sl.up;
                            dm = &sl.down;
                        } else {
                            gm = &L.g_moe_gate[e];
                            um = &L.g_moe_up[e];
                            dm = &L.g_moe_down[e];
                        }

                        gpu_grps.push_back({gm, um, dm, sb, ntok_pad});

                        if (ntok == 1u) {
                            q4_pf_prof.grp_1tok++;
                        } else {
                            q4_pf_prof.grp_multi++;
                        }

                        S_tot += ntok_pad;
                    }
                }

                q4_pf_prof.gpu_assign += n_gpu_assign;
                q4_pf_prof.cpu_assign += ((uint64_t)B * Kexp - n_gpu_assign);
                q4_pf_prof.rtr_ms += (prof_now_ms() - td2);

                bool has_gpu_sh = L.has_shexp && L.attn_on_gpu;

                bool run_gpu_moe = (S_tot > 0u) || has_gpu_sh;
                if (run_gpu_moe) {
                    auto al256 = [](size_t b) { return (b + 255u) & ~255u; };
                    size_t off_gtok = 0u;
                    size_t off_slots = al256((size_t)S_tot * 4u);
                    size_t off_wts = off_slots + al256((size_t)B * Kexp * 4u);
                    size_t off_shw = off_wts + al256((size_t)B * Kexp * 4u);

                    size_t tot_meta = off_shw + al256((size_t)B * 4u);
                    if (meta_pack.size() < tot_meta) {
                        meta_pack.resize(tot_meta);
                    }

                    if (S_tot > 0u) {
                        memcpy(meta_pack.data() + off_gtok, gather_tok.data(), (size_t)S_tot * 4u);
                    }

                    memcpy(meta_pack.data() + off_slots, gpu_slots.data(), (size_t)B * Kexp * 4u);
                    memcpy(meta_pack.data() + off_wts, gpu_wts.data(), (size_t)B * Kexp * 4u);
                    memcpy(meta_pack.data() + off_shw, sh_wts.data(), (size_t)B * 4u);
                    double tm0 = prof_now_ms();

                    if (!gpu.upload_bytes(meta_va, meta_pack.data(), (uint64_t)tot_meta)) {
                        if (argmax_out) {
                            *argmax_out = -1;
                        }

                        return nullptr;
                    }

                    double tm1 = prof_now_ms();
                    gpu.gpu_dma_ms += (tm1 - tm0);
                    q4_pf_prof.rtr_ms += (tm1 - tm0);

                    uint64_t gtok_va = meta_va + off_gtok;
                    uint64_t slots_va = meta_va + off_slots;
                    uint64_t wts_va = meta_va + off_wts;
                    uint64_t shw_va = meta_va + off_shw;
                    uint32_t Fsh_p = has_gpu_sh ? (L.g_shexp_gate.M_pad ? L.g_shexp_gate.M_pad
                                                                        : L.g_shexp_gate.M)
                                                : 0u;

                    gpu.batch_begin();
                    bool have_moe_dot2 =
                        (gpu.shader_pack_f16_va != 0ull) && (gpu.pf_xf16_va != 0ull);
                    uint64_t mx_f16_va = mo_va; /* unused during gate/up (S_tot*D*2 <= S_max*D*4) */
                    uint64_t mx_xsum_va =
                        mx_f16_va + (((uint64_t)S_tot * D * 2ull + 255ull) & ~255ull);
                    uint64_t sh_x_f16_va = gpu.pf_xf16_va;
                    uint64_t sh_x_xs_va =
                        sh_x_f16_va + (((uint64_t)B_pad * D * 2ull + 255ull) & ~255ull);
                    bool pack_mx_done = false, pack_shx_done = false;

                    if (S_tot > 0u) {
                        gpu.rec_moe_gather(q4_pf_xb_va, mx_va, gtok_va, S_tot, D, false);

                        if (have_moe_dot2 && S_tot >= 4u) {
                            bool any_gdot = false;
                            for (const auto &gr : gpu_grps) {
                                if (gr.ntok_pad >= 4u && (gpu.gemm8_dot2_shader_for(gr.g->qtype) ||
                                                          gpu.gemm4_dot2_shader_for(gr.g->qtype))) {
                                    any_gdot = true;
                                    break;
                                }
                            }

                            if (any_gdot) {
                                gpu.rec_pack_f16_xsum(mx_va, mx_f16_va, mx_xsum_va, S_tot, D,
                                                      D * 4u, true);
                                pack_mx_done = true;
                            }
                        }
                    }

                    if (has_gpu_sh && have_moe_dot2 && B_pad >= 8u &&
                        gpu.gemm8_dot2_shader_for(L.g_shexp_gate.qtype) &&
                        (((uint64_t)B_pad * D * 2ull + 255ull) & ~255ull) +
                                (uint64_t)(D / 32u) * B_pad * 4ull <=
                            gpu.pf_xf16_bytes) {
                        gpu.rec_pack_f16_xsum(q4_pf_xb_va, sh_x_f16_va, sh_x_xs_va, B_pad, D,
                                              D * 4u, false);
                        gpu.pack_x_va = 0;
                        pack_shx_done = true;
                    }

                    bool first_gu = (S_tot > 0u) || pack_shx_done;
                    for (const auto &gr : gpu_grps) {
                        uint64_t xe = mx_va + (uint64_t)gr.slot_base * D * 4ull;
                        uint64_t ge = mg_va + (uint64_t)gr.slot_base * Fexp * 4ull;
                        uint64_t ue = mu_va + (uint64_t)gr.slot_base * Fexp * 4ull;

                        if (gr.ntok_pad == 1u) {
                            gpu.rec_gemv(*gr.g, xe, ge, 1u, first_gu);
                            first_gu = false;
                            gpu.rec_gemv(*gr.u, xe, ue, 1u, false);
                        } else if (pack_mx_done && gr.ntok_pad >= 4u &&
                                   gpu.gemm8_dot2_shader_for(gr.g->qtype) &&
                                   gpu.gemm8_dot2_shader_for(gr.u->qtype)) {
                            uint32_t b8 = gr.ntok_pad & ~7u, b4 = gr.ntok_pad - b8;
                            uint64_t xf = mx_f16_va + (uint64_t)gr.slot_base * D * 2ull;
                            uint64_t xs = mx_xsum_va + (uint64_t)gr.slot_base * 4ull;

                            if (b8 > 0u) {
                                gpu.rec_gemm8_dot2_packed(*gr.g, xf, xs, S_tot * 4u, ge, b8,
                                                          first_gu);
                                first_gu = false;
                                gpu.rec_gemm8_dot2_packed(*gr.u, xf, xs, S_tot * 4u, ue, b8, false);
                            }

                            if (b4 > 0u) {
                                if (gpu.gemm4_dot2_shader_for(gr.g->qtype) &&
                                    gpu.gemm4_dot2_shader_for(gr.u->qtype)) {
                                    gpu.rec_gemm4_dot2_packed(*gr.g, xf + (uint64_t)b8 * D * 2ull,
                                                              xs + (uint64_t)b8 * 4ull, S_tot * 4u,
                                                              ge + (uint64_t)b8 * Fexp * 4ull, b4,
                                                              first_gu);
                                    first_gu = false;
                                    gpu.rec_gemm4_dot2_packed(*gr.u, xf + (uint64_t)b8 * D * 2ull,
                                                              xs + (uint64_t)b8 * 4ull, S_tot * 4u,
                                                              ue + (uint64_t)b8 * Fexp * 4ull, b4,
                                                              false);
                                } else {
                                    gpu.rec_gemm4_only(*gr.g, xe + (uint64_t)b8 * D * 4ull,
                                                       ge + (uint64_t)b8 * Fexp * 4ull, b4,
                                                       first_gu);
                                    first_gu = false;
                                    gpu.rec_gemm4_only(*gr.u, xe + (uint64_t)b8 * D * 4ull,
                                                       ue + (uint64_t)b8 * Fexp * 4ull, b4, false);
                                }
                            }
                        } else {
                            gpu.rec_gemm4_only(*gr.g, xe, ge, gr.ntok_pad, first_gu);
                            first_gu = false;
                            gpu.rec_gemm4_only(*gr.u, xe, ue, gr.ntok_pad, false);
                        }
                    }

                    if (has_gpu_sh) {
                        if (pack_shx_done && gpu.gemm8_dot2_shader_for(L.g_shexp_up.qtype)) {
                            uint32_t b8 = B_pad & ~7u, b4 = B_pad - b8;
                            gpu.rec_gemm8_dot2_packed(L.g_shexp_gate, sh_x_f16_va, sh_x_xs_va,
                                                      B_pad * 4u, sh_g_va, b8, first_gu);
                            first_gu = false;
                            gpu.rec_gemm8_dot2_packed(L.g_shexp_up, sh_x_f16_va, sh_x_xs_va,
                                                      B_pad * 4u, sh_u_va, b8, false);

                            if (b4 > 0u) {
                                gpu.rec_gemm4_only(
                                    L.g_shexp_gate, q4_pf_xb_va + (uint64_t)b8 * D * 4ull,
                                    sh_g_va + (uint64_t)b8 * Fsh_p * 4ull, b4, false);
                                gpu.rec_gemm4_only(
                                    L.g_shexp_up, q4_pf_xb_va + (uint64_t)b8 * D * 4ull,
                                    sh_u_va + (uint64_t)b8 * Fsh_p * 4ull, b4, false);
                            }
                        } else {
                            gpu.rec_gemm4_only(L.g_shexp_gate, q4_pf_xb_va, sh_g_va, B_pad,
                                               first_gu);
                            gpu.rec_gemm4_only(L.g_shexp_up, q4_pf_xb_va, sh_u_va, B_pad, false);
                        }
                    }

                    if (S_tot > 0u) {
                        gpu.rec_swiglu(mg_va, mu_va, S_tot * Fexp, true);
                    }

                    if (has_gpu_sh) {
                        gpu.rec_swiglu(sh_g_va, sh_u_va, B_pad * Fsh_p, S_tot == 0u);
                    }

                    uint64_t mg_f16_va =
                        mx_va; /* unused after gate/up (S_tot*Fexp*2 <= S_max*D*4) */
                    uint64_t mg_xsum_va =
                        mg_f16_va + (((uint64_t)S_tot * Fexp * 2ull + 255ull) & ~255ull);
                    uint64_t sh_g_f16_va = gpu.pf_xf16_va;
                    uint64_t sh_g_xs_va =
                        sh_g_f16_va + (((uint64_t)B_pad * Fsh_p * 2ull + 255ull) & ~255ull);
                    bool pack_mg_done = false, pack_shg_done = false;

                    if (S_tot >= 4u && have_moe_dot2 &&
                        (((uint64_t)S_tot * Fexp * 2ull + 255ull) & ~255ull) +
                                (uint64_t)(Fexp / 32u) * S_tot * 4ull <=
                            (uint64_t)q4_pf_max_slots * D * 4ull) {
                        bool any_ddot = false;
                        for (const auto &gr : gpu_grps) {
                            if (gr.ntok_pad >= 4u && (gpu.gemm8_dot2_shader_for(gr.d->qtype) ||
                                                      gpu.gemm4_dot2_shader_for(gr.d->qtype))) {
                                any_ddot = true;
                                break;
                            }
                        }

                        if (any_ddot) {
                            gpu.rec_pack_f16_xsum(mg_va, mg_f16_va, mg_xsum_va, S_tot, Fexp,
                                                  Fexp * 4u, true);
                            pack_mg_done = true;
                        }
                    }

                    if (has_gpu_sh && have_moe_dot2 && B_pad >= 8u &&
                        gpu.gemm8_dot2_shader_for(L.g_shexp_down.qtype) &&
                        (((uint64_t)B_pad * Fsh_p * 2ull + 255ull) & ~255ull) +
                                (uint64_t)(Fsh_p / 32u) * B_pad * 4ull <=
                            gpu.pf_xf16_bytes) {
                        gpu.rec_pack_f16_xsum(sh_g_va, sh_g_f16_va, sh_g_xs_va, B_pad, Fsh_p,
                                              Fsh_p * 4u, !pack_mg_done);
                        gpu.pack_x_va = 0;
                        pack_shg_done = true;
                    }

                    bool first_dn = true;
                    for (const auto &gr : gpu_grps) {
                        uint64_t ge = mg_va + (uint64_t)gr.slot_base * Fexp * 4ull;
                        uint64_t oe = mo_va + (uint64_t)gr.slot_base * D * 4ull;

                        if (gr.ntok_pad == 1u) {
                            gpu.rec_gemv(*gr.d, ge, oe, 1u, first_dn);
                        } else if (pack_mg_done && gr.ntok_pad >= 4u &&
                                   gpu.gemm8_dot2_shader_for(gr.d->qtype)) {
                            uint32_t b8 = gr.ntok_pad & ~7u, b4 = gr.ntok_pad - b8;
                            uint64_t gf = mg_f16_va + (uint64_t)gr.slot_base * Fexp * 2ull;
                            uint64_t gs = mg_xsum_va + (uint64_t)gr.slot_base * 4ull;

                            if (b8 > 0u) {
                                gpu.rec_gemm8_dot2_packed(*gr.d, gf, gs, S_tot * 4u, oe, b8,
                                                          first_dn);
                                first_dn = false;
                            }

                            if (b4 > 0u) {
                                if (gpu.gemm4_dot2_shader_for(gr.d->qtype)) {
                                    gpu.rec_gemm4_dot2_packed(
                                        *gr.d, gf + (uint64_t)b8 * Fexp * 2ull,
                                        gs + (uint64_t)b8 * 4ull, S_tot * 4u,
                                        oe + (uint64_t)b8 * D * 4ull, b4, first_dn);
                                } else {
                                    gpu.rec_gemm4_only(*gr.d, ge + (uint64_t)b8 * Fexp * 4ull,
                                                       oe + (uint64_t)b8 * D * 4ull, b4, first_dn);
                                }
                            }
                        } else {
                            gpu.rec_gemm4_only(*gr.d, ge, oe, gr.ntok_pad, first_dn);
                        }

                        first_dn = false;
                    }

                    if (has_gpu_sh) {
                        if (pack_shg_done) {
                            uint32_t b8 = B_pad & ~7u, b4 = B_pad - b8;
                            gpu.rec_gemm8_dot2_packed(L.g_shexp_down, sh_g_f16_va, sh_g_xs_va,
                                                      B_pad * 4u, sh_o_va, b8, first_dn);

                            if (b4 > 0u) {
                                gpu.rec_gemm4_only(L.g_shexp_down,
                                                   sh_g_va + (uint64_t)b8 * Fsh_p * 4ull,
                                                   sh_o_va + (uint64_t)b8 * D * 4ull, b4, false);
                            }
                        } else {
                            gpu.rec_gemm4_only(L.g_shexp_down, sh_g_va, sh_o_va, B_pad, first_dn);
                        }
                    }

                    gpu.rec_moe_scatter_add(mo_va, has_gpu_sh ? sh_o_va : 0ull, slots_va, wts_va,
                                            shw_va, q4_pf_out_va, D, S_tot > 0u ? Kexp : 0u, B,
                                            true);
                }

                if (L.moe_on_gpu) {
                    /* Full VRAM MoE: chain directly into next layer's hc_combine + hc_attn_mix with
                     * ZERO host sync! */
                    batch_open = true;
                    batch_has_prev_moe = true;
                    pending_hc_comb = true;
                    pending_lo_stride = ffn_lo_stride;

                    if (gpu.batch.size() >= 1400u) {
                        double tf2 = prof_now_ms();

                        if (!gpu.batch_flush_and_wait()) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }

                        double tf2e = prof_now_ms();
                        gpu.gpu_gemv_ms += (tf2e - tf2);
                        q4_pf_prof.moe_gpu_ms += (tf2e - tf2);
                        batch_open = false;
                        batch_has_prev_moe = false;
                    }
                } else {
                    /* Hybrid CPU+GPU MoE: run GPU shared/cached experts ASYNC concurrently with
                     * 12-thread CPU MoE! */
                    uint64_t gpu_f = 0ull;
                    bool gpu_async = false;

                    if (run_gpu_moe) {
                        if (!gpu.batch_flush_async(gpu_f)) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }

                        gpu_async = true;
                    }

                    if (cpu_has_work) {
                        double tc0 = prof_now_ms();
                        run_moe_cpu_batch(L.moe_gate_exps, L.moe_up_exps, L.moe_down_exps, E,
                                          cpu_top_e.data(), top_w.data(), Kexp, Fexp, D,
                                          xb_host.data(), D, y_cpu_host.data(), D, B, n_threads,
                                          &sc_moe_batch);
                        q4_pf_prof.moe_cpu_ms += (prof_now_ms() - tc0);
                    }

                    if (gpu_async) {
                        double tw0 = prof_now_ms();

                        if (!gpu.wait_batch_fence(gpu_f)) {
                            if (argmax_out) {
                                *argmax_out = -1;
                            }

                            return nullptr;
                        }

                        double tw1 = prof_now_ms();
                        gpu.gpu_gemv_ms += (tw1 - tw0);
                        q4_pf_prof.moe_gpu_ms += (tw1 - tw0);
                    }

                    if (cpu_has_work) {
                        double tu0 = prof_now_ms();

                        if (run_gpu_moe) {
                            if (!gpu.upload_bytes(mx_va, y_cpu_host.data(),
                                                  (uint64_t)B * D * 4ull)) {
                                if (argmax_out) {
                                    *argmax_out = -1;
                                }

                                return nullptr;
                            }

                            double tu1 = prof_now_ms();
                            gpu.gpu_dma_ms += (tu1 - tu0);
                            q4_pf_prof.moe_dma_ms += (tu1 - tu0);
                            gpu.batch_begin();
                            gpu.rec_add(q4_pf_out_va, mx_va, B * D, false);
                            batch_open = true;
                        } else {
                            if (!gpu.upload_bytes(q4_pf_out_va, y_cpu_host.data(),
                                                  (uint64_t)B * D * 4ull)) {
                                if (argmax_out) {
                                    *argmax_out = -1;
                                }

                                return nullptr;
                            }

                            double tu1 = prof_now_ms();
                            gpu.gpu_dma_ms += (tu1 - tu0);
                            q4_pf_prof.moe_dma_ms += (tu1 - tu0);
                            batch_open = false;
                        }
                    } else {
                        batch_open = false;
                    }

                    pending_hc_comb = true;
                    pending_lo_stride = ffn_lo_stride;

                    /* Warm dynamic hot-expert VRAM cache only when remaining tokens profitably
                     * amortize ~1.6 ms upload */
                    uint32_t rem_after_pf = n_tok - (off + B);
                    if (use_dyn_cache && cpu_has_work && !last_chunk &&
                        rem_after_pf >= 2u * q4_pf_max_B) {
                        double tpr0 = prof_now_ms();
                        uint32_t min_f = std::max(8u, (40u * (off + B)) / rem_after_pf);
                        uint32_t best_e[4] = {E, E, E, E};
                        uint32_t best_f[4] = {min_f - 1u, min_f - 1u, min_f - 1u, min_f - 1u};
                        for (uint32_t e = 0u; e < E; e++) {
                            size_t key = (size_t)l * E + e;
                            if (moe_cache.slot_of[key] >= 0) {
                                continue;
                            }

                            uint32_t f = moe_cache.freq[key];
                            if (f > best_f[3]) {
                                int pos_i = 3;
                                while (pos_i > 0 && f > best_f[pos_i - 1]) {
                                    best_f[pos_i] = best_f[pos_i - 1];
                                    best_e[pos_i] = best_e[pos_i - 1];
                                    pos_i--;
                                }
                                best_f[pos_i] = f;
                                best_e[pos_i] = e;
                            }
                        }
                        for (int pi = 0; pi < 4; pi++) {
                            if (best_e[pi] < E) {
                                promote_moe_cache_expert(l, best_e[pi], L);
                            }
                        }
                        q4_pf_prof.promo_ms += (prof_now_ms() - tpr0);
                    }
                }
            }

            if (batch_open) {
                double tf3 = prof_now_ms();

                if (!gpu.batch_flush_and_wait()) {
                    if (argmax_out) {
                        *argmax_out = -1;
                    }

                    return nullptr;
                }

                double tf3e = prof_now_ms();
                gpu.gpu_gemv_ms += (tf3e - tf3);
                q4_pf_prof.moe_gpu_ms += (tf3e - tf3);
                batch_open = false;
            }

            off += B;

            if (finished_last_tok) {
                break;
            }
        }
        bool did_gpu_argmax = use_gpu_argmax && (argmax_out != nullptr) && (q4_v_pad > 0u);
        return (compute_logits && !did_gpu_argmax) ? logits.data() : nullptr;
    }

    const float *forward(int token, uint32_t pos, bool compute_logits)
    {
        if (gpu.gpu_err) {
            return nullptr;
        }

        if (is_qwen4exp) {
            return forward_qwen4exp(token, pos, compute_logits);
        }

        ensure_kv_cap(pos + 1u);
        ensure_rope_pos(pos);
        dequant_embd_row(token, x.data());
        uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
        float inv_sqrt_hd = 1.0f / sqrtf((float)cfg.head_dim);

        for (uint32_t l = 0; l < cfg.n_layers; l++) {
            const auto &L = layers[l];

            /* 1. Attention RMSNorm + Q/K/V projections */
            rmsnorm(xb.data(), x.data(), L.attn_norm.data(), cfg.n_embd, cfg.rms_eps);

            if (L.attn_on_gpu) {
                if (!gpu.run_gemv3(L.g_wq, L.g_wk, L.g_wv, xb.data(), q.data(), k.data(),
                                   v.data())) {
                    return nullptr;
                }
            } else {
                cpu_gemv_any(L.c_wq, 0, cfg.q_dim, cfg.n_embd, xb.data(), q.data(), n_threads);
                cpu_gemv_any(L.c_wk, 0, cfg.kv_dim, cfg.n_embd, xb.data(), k.data(), n_threads);
                cpu_gemv_any(L.c_wv, 0, cfg.kv_dim, cfg.n_embd, xb.data(), v.data(), n_threads);
            }

            add_bias(q.data(), L.bq);
            add_bias(k.data(), L.bk);
            add_bias(v.data(), L.bv);

            /* Optional Qwen3 per-head Q/K RMSNorm before RoPE */
            if (!L.q_norm.empty()) {
                for (uint32_t h = 0; h < cfg.n_heads; h++) {
                    rmsnorm(q.data() + (size_t)h * cfg.head_dim,
                            q.data() + (size_t)h * cfg.head_dim, L.q_norm.data(), cfg.head_dim,
                            cfg.rms_eps);
                }
            }

            if (!L.k_norm.empty()) {
                for (uint32_t h = 0; h < cfg.n_kv_heads; h++) {
                    rmsnorm(k.data() + (size_t)h * cfg.head_dim,
                            k.data() + (size_t)h * cfg.head_dim, L.k_norm.data(), cfg.head_dim,
                            cfg.rms_eps);
                }
            }

            /* 2. RoPE (precomputed AVX2 table) + store K/V in chunked BF16 cache */
            const float *rc = rope_cos.data() + (size_t)pos * (cfg.head_dim / 2);
            const float *rs = rope_sin.data() + (size_t)pos * (cfg.head_dim / 2);
            apply_rope_cached(q.data(), cfg.n_heads, cfg.head_dim, rc, rs, cfg.rope_neox);
            apply_rope_cached(k.data(), cfg.n_kv_heads, cfg.head_dim, rc, rs, cfg.rope_neox);
            copy_f32_to_bf16_avx2(k_cache_bf16[l].data() + (size_t)pos * cfg.kv_dim, k.data(),
                                  cfg.kv_dim);
            copy_f32_to_bf16_avx2(v_cache_bf16[l].data() + (size_t)pos * cfg.kv_dim, v.data(),
                                  cfg.kv_dim);

            if (!compute_logits && l + 1u == cfg.n_layers) {
                break;
            }

            /* 3. Grouped-Query Causal Attention (AVX2 BF16 FMA) */
            const uint16_t *kc = k_cache_bf16[l].data();
            const uint16_t *vc = v_cache_bf16[l].data();
            for (uint32_t h = 0; h < cfg.n_heads; h++) {
                const float *qh = q.data() + (size_t)h * cfg.head_dim;
                uint32_t kvh = h / kv_mul;
                for (uint32_t t = 0; t <= pos; t++) {
                    const uint16_t *kh = kc + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                    att[t] = dot_f32_bf16_avx2(qh, kh, cfg.head_dim) * inv_sqrt_hd;
                }
                softmax_inplace(att.data(), pos + 1);
                float *oh = xb.data() + (size_t)h * cfg.head_dim;
                memset(oh, 0, (size_t)cfg.head_dim * 4);
                for (uint32_t t = 0; t <= pos; t++) {
                    const uint16_t *vh = vc + (size_t)t * cfg.kv_dim + (size_t)kvh * cfg.head_dim;
                    fmadd_f32_bf16_avx2(oh, vh, att[t], cfg.head_dim);
                }
            }

            /* 4. Output projection + residual */
            if (L.attn_on_gpu) {
                if (!gpu.run_gemv1(L.g_wo, xb.data(), xb2.data())) {
                    return nullptr;
                }
            } else {
                cpu_gemv_any(L.c_wo, 0, cfg.n_embd, cfg.q_dim, xb.data(), xb2.data(), n_threads);
            }

            vec_add_inplace(x.data(), xb2.data(), cfg.n_embd);

            /* 5. FFN RMSNorm + SwiGLU (or Sparse Top-K MoE!) + residual */
            rmsnorm(xb.data(), x.data(), L.ffn_norm.data(), cfg.n_embd, cfg.rms_eps);

            if (L.is_moe) {
                run_moe_block(L, xb.data(), xb2.data());

                if (gpu.gpu_err) {
                    return nullptr;
                }
            } else if (L.ffn_on_gpu) {
                if (!gpu.run_ffn_gpu(L.g_wgate, L.g_wup, L.g_wdown, xb.data(), xb2.data())) {
                    return nullptr;
                }
            } else {
                cpu_gemv_any(L.c_wgate, 0, cfg.n_ff, cfg.n_embd, xb.data(), hb.data(), n_threads);
                cpu_gemv_any(L.c_wup, 0, cfg.n_ff, cfg.n_embd, xb.data(), hb2.data(), n_threads);
                for (uint32_t i = 0; i < cfg.n_ff; i++) {
                    float g = hb[i];
                    hb[i] = (g / (1.0f + expf(-g))) * hb2[i];
                }
                cpu_gemv_any(L.c_wdown, 0, cfg.n_embd, cfg.n_ff, hb.data(), xb2.data(), n_threads);
            }

            vec_add_inplace(x.data(), xb2.data(), cfg.n_embd);
        }

        if (!compute_logits) {
            return nullptr;
        }

        /* 6. Final RMSNorm + LM Head */
        rmsnorm(xb.data(), x.data(), out_norm.data(), cfg.n_embd, cfg.rms_eps);

        if (output_on_gpu) {
            if (!gpu.run_gemv1(g_output, xb.data(), logits.data())) {
                return nullptr;
            }
        } else {
            cpu_gemv_any(c_output, 0, cfg.vocab_size, cfg.n_embd, xb.data(), logits.data(),
                         n_threads);
        }

        return logits.data();
    }

    /* Batched GEMM prefill for standard (CPU & hybrid) dense/MoE transformer models.
     * Processes chunks of up to 32 tokens with 4-token-per-weight-load GEMM,
     * parallel causal GQA across (token, head), and expert-grouped batched CPU MoE. */
    const float *prefill_standard(const int *tokens, uint32_t n_tok, uint32_t pos0,
                                  bool compute_logits)
    {
        if (gpu.gpu_err || n_tok == 0u) {
            return nullptr;
        }

        if (n_tok == 1u) {
            return forward(tokens[0], pos0, compute_logits);
        }

        ensure_kv_cap(pos0 + n_tok);
        ensure_rope_pos(pos0 + n_tok - 1u);

        const uint32_t D = cfg.n_embd;
        const uint32_t q_dim = cfg.q_dim;
        const uint32_t kv_dim = cfg.kv_dim;
        const uint32_t hd = cfg.head_dim;
        const uint32_t kv_mul = cfg.n_heads / cfg.n_kv_heads;
        const float inv_sqrt_hd = 1.0f / sqrtf((float)hd);
        const uint32_t chunk_max = std::min<uint32_t>(32u, n_tok);

        bool need_dense_cpu_hb = false;
        for (uint32_t l = 0; l < cfg.n_layers; l++) {
            if (!layers[l].is_moe && !layers[l].ffn_on_gpu) {
                need_dense_cpu_hb = true;
                break;
            }
        }

        std::vector<float> X_b((size_t)chunk_max * D);
        std::vector<float> XB_b((size_t)chunk_max * std::max(D, q_dim));
        std::vector<float> XB2_b((size_t)chunk_max * D);
        std::vector<float> Q_b((size_t)chunk_max * q_dim);
        std::vector<float> K_b((size_t)chunk_max * kv_dim);
        std::vector<float> V_b((size_t)chunk_max * kv_dim);
        std::vector<float> HB_b, HB2_b;

        if (need_dense_cpu_hb) {
            HB_b.resize((size_t)chunk_max * cfg.n_ff);
            HB2_b.resize((size_t)chunk_max * cfg.n_ff);
        }

        uint32_t max_seq = pos0 + n_tok;
        int gqa_nt = std::max(1, n_threads);
        std::vector<float> att_scratch((size_t)gqa_nt * max_seq);

        for (uint32_t off = 0; off < n_tok; off += chunk_max) {
            uint32_t B = std::min(chunk_max, n_tok - off);
            bool last_chunk = (off + B == n_tok);
            for (uint32_t t = 0; t < B; t++) {
                dequant_embd_row(tokens[off + t], X_b.data() + (size_t)t * D);
            }

            for (uint32_t l = 0; l < cfg.n_layers; l++) {
                const auto &L = layers[l];

                /* 1. Attention RMSNorm + batched Q/K/V */
                for (uint32_t t = 0; t < B; t++) {
                    rmsnorm(XB_b.data() + (size_t)t * D, X_b.data() + (size_t)t * D,
                            L.attn_norm.data(), D, cfg.rms_eps);
                }

                if (L.attn_on_gpu) {
                    for (uint32_t t = 0; t < B; t++) {
                        if (!gpu.run_gemv3(L.g_wq, L.g_wk, L.g_wv, XB_b.data() + (size_t)t * D,
                                           Q_b.data() + (size_t)t * q_dim,
                                           K_b.data() + (size_t)t * kv_dim,
                                           V_b.data() + (size_t)t * kv_dim)) {
                            return nullptr;
                        }
                    }
                } else {
                    cpu_gemm_any(L.c_wq, 0, q_dim, D, XB_b.data(), D, Q_b.data(), q_dim, B,
                                 n_threads);
                    cpu_gemm_any(L.c_wk, 0, kv_dim, D, XB_b.data(), D, K_b.data(), kv_dim, B,
                                 n_threads);
                    cpu_gemm_any(L.c_wv, 0, kv_dim, D, XB_b.data(), D, V_b.data(), kv_dim, B,
                                 n_threads);
                }

                /* 2. Biases, optional Q/K norm, RoPE, and BF16 KV cache fill */
                for (uint32_t t = 0; t < B; t++) {
                    float *qt = Q_b.data() + (size_t)t * q_dim;
                    float *kt = K_b.data() + (size_t)t * kv_dim;
                    float *vt = V_b.data() + (size_t)t * kv_dim;
                    add_bias(qt, L.bq);
                    add_bias(kt, L.bk);
                    add_bias(vt, L.bv);

                    if (!L.q_norm.empty()) {
                        for (uint32_t h = 0; h < cfg.n_heads; h++) {
                            rmsnorm(qt + (size_t)h * hd, qt + (size_t)h * hd, L.q_norm.data(), hd,
                                    cfg.rms_eps);
                        }
                    }

                    if (!L.k_norm.empty()) {
                        for (uint32_t h = 0; h < cfg.n_kv_heads; h++) {
                            rmsnorm(kt + (size_t)h * hd, kt + (size_t)h * hd, L.k_norm.data(), hd,
                                    cfg.rms_eps);
                        }
                    }

                    uint32_t p = pos0 + off + t;
                    const float *rc = rope_cos.data() + (size_t)p * (hd / 2u);
                    const float *rs = rope_sin.data() + (size_t)p * (hd / 2u);
                    apply_rope_cached(qt, cfg.n_heads, hd, rc, rs, cfg.rope_neox);
                    apply_rope_cached(kt, cfg.n_kv_heads, hd, rc, rs, cfg.rope_neox);
                    copy_f32_to_bf16_avx2(k_cache_bf16[l].data() + (size_t)p * kv_dim, kt, kv_dim);
                    copy_f32_to_bf16_avx2(v_cache_bf16[l].data() + (size_t)p * kv_dim, vt, kv_dim);
                }

                /* Last layer: only the very last token needs attention + FFN when computing logits
                 */
                if (l + 1u == cfg.n_layers) {
                    if (!compute_logits || !last_chunk) {
                        break;
                    }

                    uint32_t tl = B - 1u;
                    uint32_t cur_pos = pos0 + off + tl;
                    const uint16_t *kc = k_cache_bf16[l].data();
                    const uint16_t *vc = v_cache_bf16[l].data();
                    const float *qt = Q_b.data() + (size_t)tl * q_dim;
                    for (uint32_t h = 0; h < cfg.n_heads; h++) {
                        const float *qh = qt + (size_t)h * hd;
                        uint32_t kvh = h / kv_mul;
                        for (uint32_t s = 0; s <= cur_pos; s++) {
                            att[s] = dot_f32_bf16_avx2(
                                         qh, kc + (size_t)s * kv_dim + (size_t)kvh * hd, hd) *
                                     inv_sqrt_hd;
                        }
                        softmax_inplace(att.data(), cur_pos + 1u);
                        float *oh = xb.data() + (size_t)h * hd;
                        memset(oh, 0, (size_t)hd * sizeof(float));
                        for (uint32_t s = 0; s <= cur_pos; s++) {
                            fmadd_f32_bf16_avx2(oh, vc + (size_t)s * kv_dim + (size_t)kvh * hd,
                                                att[s], hd);
                        }
                    }
                    memcpy(x.data(), X_b.data() + (size_t)tl * D, (size_t)D * sizeof(float));

                    if (L.attn_on_gpu) {
                        if (!gpu.run_gemv1(L.g_wo, xb.data(), xb2.data())) {
                            return nullptr;
                        }
                    } else {
                        cpu_gemv_any(L.c_wo, 0, D, q_dim, xb.data(), xb2.data(), n_threads);
                    }

                    vec_add_inplace(x.data(), xb2.data(), D);
                    rmsnorm(xb.data(), x.data(), L.ffn_norm.data(), D, cfg.rms_eps);

                    if (L.is_moe) {
                        run_moe_block(L, xb.data(), xb2.data());

                        if (gpu.gpu_err) {
                            return nullptr;
                        }
                    } else if (L.ffn_on_gpu) {
                        if (!gpu.run_ffn_gpu(L.g_wgate, L.g_wup, L.g_wdown, xb.data(),
                                             xb2.data())) {
                            return nullptr;
                        }
                    } else {
                        cpu_gemv_any(L.c_wgate, 0, cfg.n_ff, D, xb.data(), hb.data(), n_threads);
                        cpu_gemv_any(L.c_wup, 0, cfg.n_ff, D, xb.data(), hb2.data(), n_threads);
                        swiglu_inplace_avx2(hb.data(), hb2.data(), cfg.n_ff);
                        cpu_gemv_any(L.c_wdown, 0, D, cfg.n_ff, hb.data(), xb2.data(), n_threads);
                    }

                    vec_add_inplace(x.data(), xb2.data(), D);
                    break;
                }

                /* 3. Parallel Causal Grouped-Query Attention across (token, head) */
                struct GqaJob {
                    const float *Q;
                    const uint16_t *kc, *vc;
                    float *O, *att_buf;
                    uint32_t B, pos_base, n_heads, q_dim, kv_dim, hd, kv_mul, max_seq;
                    float inv_sqrt_hd;
                } gj = {Q_b.data(),
                        k_cache_bf16[l].data(),
                        v_cache_bf16[l].data(),
                        XB_b.data(),
                        att_scratch.data(),
                        B,
                        pos0 + off,
                        cfg.n_heads,
                        q_dim,
                        kv_dim,
                        hd,
                        kv_mul,
                        max_seq,
                        inv_sqrt_hd};
                uint32_t total_th = B * cfg.n_heads;
                int nt = std::min(gqa_nt, (int)total_th);
                auto gqa_fn = [](void *vp, int tid, int n) {
                    const auto *j = (const GqaJob *)vp;
                    uint32_t total = j->B * j->n_heads;
                    uint32_t i0 = (uint32_t)((uint64_t)tid * total / n);
                    uint32_t i1 = (uint32_t)((uint64_t)(tid + 1) * total / n);
                    float *ab = j->att_buf + (size_t)tid * j->max_seq;
                    for (uint32_t idx = i0; idx < i1; idx++) {
                        uint32_t t = idx / j->n_heads;
                        uint32_t h = idx - t * j->n_heads;
                        uint32_t cur_pos = j->pos_base + t;
                        uint32_t kvh = h / j->kv_mul;
                        const float *qh = j->Q + (size_t)t * j->q_dim + (size_t)h * j->hd;
                        for (uint32_t s = 0; s <= cur_pos; s++) {
                            ab[s] = dot_f32_bf16_avx2(
                                        qh, j->kc + (size_t)s * j->kv_dim + (size_t)kvh * j->hd,
                                        j->hd) *
                                    j->inv_sqrt_hd;
                        }
                        softmax_inplace(ab, cur_pos + 1u);
                        float *oh = j->O + (size_t)t * j->q_dim + (size_t)h * j->hd;
                        memset(oh, 0, (size_t)j->hd * sizeof(float));
                        for (uint32_t s = 0; s <= cur_pos; s++) {
                            fmadd_f32_bf16_avx2(oh,
                                                j->vc + (size_t)s * j->kv_dim + (size_t)kvh * j->hd,
                                                ab[s], j->hd);
                        }
                    }
                };

                if (nt <= 1) {
                    gqa_fn(&gj, 0, 1);
                } else {
                    worker_pool().run(nt, gqa_fn, &gj);
                }

                /* 4. Batched output projection + residual */
                if (L.attn_on_gpu) {
                    for (uint32_t t = 0; t < B; t++) {
                        if (!gpu.run_gemv1(L.g_wo, XB_b.data() + (size_t)t * q_dim,
                                           XB2_b.data() + (size_t)t * D)) {
                            return nullptr;
                        }
                    }
                } else {
                    cpu_gemm_any(L.c_wo, 0, D, q_dim, XB_b.data(), q_dim, XB2_b.data(), D, B,
                                 n_threads);
                }

                vec_add_inplace(X_b.data(), XB2_b.data(), B * D);

                /* 5. Batched FFN RMSNorm + SwiGLU / MoE + residual */
                for (uint32_t t = 0; t < B; t++) {
                    rmsnorm(XB_b.data() + (size_t)t * D, X_b.data() + (size_t)t * D,
                            L.ffn_norm.data(), D, cfg.rms_eps);
                }

                if (L.is_moe) {
                    run_moe_block_batch(L, XB_b.data(), XB2_b.data(), B);

                    if (gpu.gpu_err) {
                        return nullptr;
                    }
                } else if (L.ffn_on_gpu) {
                    for (uint32_t t = 0; t < B; t++) {
                        if (!gpu.run_ffn_gpu(L.g_wgate, L.g_wup, L.g_wdown,
                                             XB_b.data() + (size_t)t * D,
                                             XB2_b.data() + (size_t)t * D)) {
                            return nullptr;
                        }
                    }
                } else {
                    cpu_gemm_any(L.c_wgate, 0, cfg.n_ff, D, XB_b.data(), D, HB_b.data(), cfg.n_ff,
                                 B, n_threads);
                    cpu_gemm_any(L.c_wup, 0, cfg.n_ff, D, XB_b.data(), D, HB2_b.data(), cfg.n_ff, B,
                                 n_threads);
                    swiglu_inplace_avx2(HB_b.data(), HB2_b.data(), B * cfg.n_ff);
                    cpu_gemm_any(L.c_wdown, 0, D, cfg.n_ff, HB_b.data(), cfg.n_ff, XB2_b.data(), D,
                                 B, n_threads);
                }

                vec_add_inplace(X_b.data(), XB2_b.data(), B * D);
            }
        }

        if (!compute_logits) {
            return nullptr;
        }

        /* 6. Final RMSNorm + LM Head on last token */
        rmsnorm(xb.data(), x.data(), out_norm.data(), D, cfg.rms_eps);

        if (output_on_gpu) {
            if (!gpu.run_gemv1(g_output, xb.data(), logits.data())) {
                return nullptr;
            }
        } else {
            cpu_gemv_any(c_output, 0, cfg.vocab_size, D, xb.data(), logits.data(), n_threads);
        }

        return logits.data();
    }
};
