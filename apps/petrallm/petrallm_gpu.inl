/* petrallm_gpu.inl -- the GPU engine on petragpu.dll.
   Part of petrallm.cpp, which includes it once, inside its namespace. */

/* ------------------------------------------- GPU Engine (petragpu.dll) */

static constexpr uint32_t GPU_QT_Q8_BF16 =
    0x100u; /* GPU-only: Q6_K -> int8 weights + BF16 half-block scales (d * scale rounded to BF16)
             */
static constexpr uint32_t GPU_QT_Q6_BF16 =
    0x101u; /* GPU-only: the Q8_BF16 weights in 6 bits, 896-byte tile per wave and block */
static constexpr uint64_t PETRALLM_ARENA_GVA =
    0x0000010000000000ull; /* 2 MB-aligned isolated GPUVM base */

/* RDNA2 (gfx1030) COMPUTE_PGM_RSRC1 / COMPUTE_PGM_RSRC2 fields */
static constexpr uint32_t COMPUTE_PGM_RSRC1__SGPRS__SHIFT = 6u;
static constexpr uint32_t COMPUTE_PGM_RSRC1__WGP_MODE_MASK = (1u << 29);
static constexpr uint32_t COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK = (1u << 30);
static constexpr uint32_t COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK = (1u << 31);
static constexpr uint32_t COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT = 1u;
static constexpr uint32_t COMPUTE_PGM_RSRC2__TGID_X_EN_MASK = (1u << 7);
static constexpr uint32_t COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK = (1u << 8);
static constexpr uint32_t COMPUTE_PGM_RSRC2__TGID_Z_EN_MASK = (1u << 9);
static constexpr uint32_t COMPUTE_PGM_RSRC2__LDS_SIZE__SHIFT = 15u;

typedef uint64_t (*FnGpuCreateVmCtx)(uint64_t);
typedef int (*FnGpuVmMapVram)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef int (*FnGpuVmUnmap)(uint64_t, uint64_t, uint64_t);

struct GpuMatrix {
    uint64_t qs4_va = 0;
    uint64_t sc_va = 0;
    uint32_t M = 0, M_pad = 0, K = 0;
    uint32_t qtype =
        GGML_Q8_0; /* GGML_Q8_0, Q4_0, Q4_K, Q5_K, Q6_K, IQ4_XS, IQ4_NL, GPU_QT_Q8_BF16 */
};

struct GpuMoeStack {
    uint64_t qs4_va = 0;
    uint64_t sc_va = 0;
    uint32_t qs_stride = 0; /* per-expert qs4 stride in bytes (<= 4 GB total) */
    uint32_t sc_stride = 0; /* per-expert sc stride in bytes */
    uint32_t M = 0, M_pad = 0, K = 0;
    uint32_t qtype = 0, E = 0;
    bool valid() const { return qs4_va != 0 && sc_va != 0 && E > 0; }
};

struct PetraGpuEngine {
    HMODULE mod = nullptr;
    FnGpuGetInfo get_info = nullptr;
    FnGpuCreateVmCtx create_vm_ctx = nullptr;
    FnGpuDestroyCtx destroy_ctx = nullptr;
    FnGpuAllocVram alloc_vram = nullptr;
    FnGpuFreeVram free_vram = nullptr;
    FnGpuVmMapVram vm_map_vram = nullptr;
    FnGpuVmUnmap vm_unmap = nullptr;
    FnGpuPinHost pin_host = nullptr;
    FnGpuUnpinHost unpin_host = nullptr;
    FnGpuSubmitCopy submit_copy = nullptr;
    FnGpuSubmitDispatch submit_dispatch = nullptr;
    FnGpuSubmitBatch submit_batch = nullptr;
    FnGpuWaitFence wait_fence = nullptr;
    FnGpuMapFence map_fence = nullptr;

    PetraGpuInfoAbi info = {};
    uint64_t ctx = 0;
    const volatile uint8_t *fence_page = nullptr;
    bool live = false;
    bool gpu_err = false;
    bool gpu_err_reported = false;

    void record_gpu_err(const char *where)
    {
        gpu_err = true;

        if (!gpu_err_reported) {
            gpu_err_reported = true;
            log_printf("\npetrallm: ERROR: GPU command failed in %s (aborting GPU execution)\n",
                       where);
        }
    }

    /* Single VRAM arena + single pinned 16 MB Host staging buffer */
    uint64_t arena_vpa = 0;
    uint64_t arena_va = 0;
    uint64_t arena_size = 0;
    uint64_t arena_cur = 0;

    uint8_t *stage_cpu = nullptr;
    uint64_t stage_gva = 0;
    uint64_t stage_size = 16ull << 20; /* 16 MB pinned DMA staging */

    /* Fixed GPU VA slots inside arena (16 KB shader table, 256B-aligned slots) */
    uint64_t shader_va = 0;                   /* +0x0000: Q8_0_x4 */
    uint64_t shader_q4_va = 0;                /* +0x0400: Q4_0_x4 */
    uint64_t shader_swiglu_va = 0;            /* +0x0800: SwiGLU  */
    uint64_t shader_reduce_va = 0;            /* +0x0900: SplitK  */
    uint64_t shader_add_va = 0;               /* +0x0A00: add_f32 */
    uint64_t shader_rmsnorm_va = 0;           /* +0x0C00: rmsnorm_f32 x4 */
    uint64_t shader_add_rmsnorm_va = 0;       /* +0x0E00: add_rmsnorm_f32 x4 */
    uint64_t shader_rope_va = 0;              /* +0x1000: rope_neox_f32 io */
    uint64_t shader_gqa_va = 0;               /* +0x1100: flash_gqa_f32 */
    uint64_t shader_argmax_p1_va = 0;         /* +0x1300: argmax_p1_f32 (128 WGs) */
    uint64_t shader_argmax_p2_va = 0;         /* +0x1500: argmax_p2_f32 (1 WG) */
    uint64_t shader_reduce_bias_va = 0;       /* +0x1700: splitk_reduce_bias_f32 */
    uint64_t shader_sk_add_rmsnorm_va = 0;    /* +0x1800: splitk_add_rmsnorm_f32 */
    uint64_t shader_rmsnorm_wg_va = 0;        /* multi-wave rmsnorm_wg_f32 */
    uint64_t shader_q4k_va = 0;               /* +0x1C00: q4_k32_gemv_x4 */
    uint64_t shader_iq4_va = 0;               /* +0x2000: iq4_xs_gemv_x4 (IQ4_XS & IQ4_NL) */
    uint64_t shader_gdn_conv_va = 0;          /* +0x2900: gdn_conv_silu_f32 */
    uint64_t shader_gdn_step_va = 0;          /* +0x2A00: gdn_step_f32 */
    uint64_t shader_gdn_norm_va = 0;          /* +0x2E00: gdn_norm_gate_f32 */
    uint64_t shader_hc_silu_va = 0;           /* +0x3000: hc_silu_scale_f32 */
    uint64_t shader_hc_collapse_va = 0;       /* +0x3100: hc_collapse_f32 */
    uint64_t shader_hc_combine_va = 0;        /* +0x3200: hc_combine_f32 */
    uint64_t shader_q5k_va = 0;               /* +0x3400: q5_k32_gemv_x4 */
    uint64_t shader_q6k_va = 0;               /* +0x3A00: q6_k32_gemv_x4 */
    uint64_t shader_moe_reduce_va = 0;        /* +0x4000: moe_reduce_f32 */
    uint64_t shader_q8_bf16_va = 0;           /* +0x4200: q8_bf16_gemv_x4 */
    uint64_t shader_q6_bf16_va = 0;           /* q6_bf16_gemv_x4 */
    uint64_t shader_q8_bf16_am_va = 0;        /* q8_bf16_gemv_x4_argmax */
    uint64_t shader_q6_bf16_am_va = 0;        /* q6_bf16_gemv_x4_argmax */
    uint64_t shader_argmax_pairs_va = 0;      /* argmax_pairs_f32 */
    uint64_t shader_hc_comb_rms_va = 0;       /* +0x4500: hc_combine_rmsnorm_f32 (sk>=1) */
    uint64_t shader_sk_hc_silu_va = 0;        /* +0x4800: splitk_hc_silu_scale_f32 */
    uint64_t shader_qsa_prep_va = 0;          /* qsa_qk_norm_rope_kv_bf16 */
    uint64_t shader_qsa_gqa_va = 0;           /* qsa_flash_gqa_bf16_gate */
    uint64_t shader_qsa_split_va = 0;         /* qsa_flash_gqa_split_bf16 */
    uint64_t shader_qsa_comb_va = 0;          /* qsa_flash_gqa_combine_gate */
    uint64_t shader_moe_topk_va = 0;          /* moe_topk_route_f32 */
    uint64_t shader_iq4_moe_va = 0;           /* iq4_xs_moe_gemv_x4 */
    uint64_t shader_q4k_moe_va = 0;           /* q4_k32_moe_gemv_x4 */
    uint64_t shader_q8_0_gemm4_va = 0;        /* q8_0_gemm4 */
    uint64_t shader_q8_bf16_gemm4_va = 0;     /* q8_bf16_gemm4 */
    uint64_t shader_q4_0_gemm4_va = 0;        /* q4_0_gemm4 */
    uint64_t shader_q4k_gemm4_va = 0;         /* q4_k32_gemm4 */
    uint64_t shader_iq4_gemm4_va = 0;         /* iq4_xs_gemm4 */
    uint64_t shader_q5k_gemm4_va = 0;         /* q5_k32_gemm4 */
    uint64_t shader_q6k_gemm4_va = 0;         /* q6_k32_gemm4 */
    uint64_t shader_rmsnorm_batch_va = 0;     /* rmsnorm_batch_f32 */
    uint64_t shader_add_rmsnorm_batch_va = 0; /* add_rmsnorm_batch_f32 */
    uint64_t shader_add_bias_batch_va = 0;    /* add_bias_batch_f32 */
    uint64_t shader_rope_batch_va = 0;        /* rope_neox_batch_f32 */
    uint64_t shader_gqa_batch_va = 0;         /* flash_gqa_batch_f32 */
    uint64_t shader_hc_rmsnorm_batch_va = 0;  /* hc_rmsnorm_batch_f32 */
    uint64_t shader_hc_combine_batch_va = 0;  /* hc_combine_batch_f32 */
    uint64_t shader_hc_silu_batch_va = 0;     /* hc_silu_scale_batch_f32 */
    uint64_t shader_hc_collapse_batch_va = 0; /* hc_collapse_batch_f32 */
    uint64_t shader_gdn_conv_batch_va = 0;    /* gdn_conv_silu_batch_f32 */
    uint64_t shader_gdn_step_batch_va = 0;    /* gdn_step_batch_f32 */
    uint64_t shader_gdn_norm_batch_va = 0;    /* gdn_norm_gate_batch_f32 */
    uint64_t shader_qsa_prep_batch_va = 0;    /* qsa_qk_norm_rope_kv_bf16_batch */
    uint64_t shader_qsa_gqa_batch_va = 0;     /* qsa_flash_gqa_bf16_gate_batch */
    uint64_t shader_moe_gather_va = 0;        /* moe_gather_f32 */
    uint64_t shader_moe_scatter_va = 0;       /* moe_scatter_add_f32 */
    uint64_t shader_pack_f16_va = 0;          /* pack_f16_xsum_batch_f32 */
    uint64_t shader_q8_0_gemm8_va = 0;        /* q8_0_gemm8_dot2 */
    uint64_t shader_q4k_gemm8_va = 0;         /* q4_k32_gemm8_dot2 */
    uint64_t shader_iq4_gemm8_va = 0;         /* iq4_xs_gemm8_dot2 */
    uint64_t shader_q5k_gemm8_va = 0;         /* q5_k32_gemm8_dot2 */
    uint64_t shader_q6k_gemm8_va = 0;         /* q6_k32_gemm8_dot2 */
    uint64_t shader_q4k_gemm4_dot2_va = 0;    /* q4_k32_gemm4_dot2 */
    uint64_t shader_iq4_gemm4_dot2_va = 0;    /* iq4_xs_gemm4_dot2 */
    uint64_t iq4_lut_va = 0;                  /* 256 B: float[16] kvalues_iq4nl LUT */
    uint64_t pf_xf16_va = 0; /* 2.5 MB: packed FP16x2 + X_xsum scratch for gemm8_dot2 */
    uint64_t pf_xf16_bytes = 0;
    uint64_t pack_x_va = 0; /* cached last packed X_va in current batch */
    uint32_t pack_B = 0, pack_K = 0, pack_stride = 0;
    uint64_t pack_xsum_va = 0;

    /* GPU-resident scratch activation buffers */
    uint64_t x_va = 0;                     /* hidden state x[D] (64 KB) */
    uint64_t xb_va = 0;                    /* normed / attn output xb[D] (64 KB) */
    uint64_t q_va = 0, k_va = 0, v_va = 0; /* Q[D], K[kv_dim], V[kv_dim] (64 KB each) */
    uint64_t y0_va = 0;                    /* 2 MB: logits (up to 512K vocab) / gate / Q partials */
    uint64_t y1_va = 0;                    /* 512 KB: up / K+V partials / O+down partials */
    uint64_t y2_va = 0;                    /* 256 KB: reduced O / down output / batched MoE */
    uint64_t argmax_va = 0;                /* 4 KB: 4-byte greedy next token ID */
    uint64_t lm_pairs_va = 0; /* 128 KB: per-wave argmax pairs, vals [16384] then idx [16384] */
    uint64_t res_hc_va = 0;   /* 64 KB: Qwen4-Exp Hyper-Connection residual streams */
    uint64_t hc_xn_va = 0;    /* 64 KB: grouped RMSNorm HC streams */
    uint64_t hc_lo_va = 0;    /* 16 KB: HC low-rank + inject[hc] */
    uint64_t gdn_qkvz_va = 0; /* 64 KB: GDN qkvz[12288] */
    uint64_t gdn_conv_va = 0; /* 64 KB: GDN conv_out[8192] */
    uint64_t gdn_ba_va = 0;   /* 4 KB: GDN ba[2*H_v] */
    uint64_t gdn_out_va = 0;  /* 64 KB: GDN out[val_dim] */
    uint64_t ple_emb_va = 0;  /* 16 KB: PLE embedding vector */
    uint64_t ple_pk_va = 0;   /* 64 KB: PLE key output [hc_dim] */
    uint64_t ple_pv_va = 0;   /* 16 KB: PLE value output [D] */

    std::vector<PetraGpuDispatchAbi> batch;

    double gpu_gemv_ms = 0.0;
    double gpu_dma_ms = 0.0;
    uint64_t gpu_bytes_read = 0;

    bool init(uint64_t required_vram)
    {
        mod = LoadLibraryA("petragpu.dll");
        if (!mod) {
            return false;
        }

        get_info = (FnGpuGetInfo)GetProcAddress(mod, "PetraGpuGetInfo");
        create_vm_ctx = (FnGpuCreateVmCtx)GetProcAddress(mod, "PetraGpuCreateVmContext");
        destroy_ctx = (FnGpuDestroyCtx)GetProcAddress(mod, "PetraGpuDestroyContext");
        alloc_vram = (FnGpuAllocVram)GetProcAddress(mod, "PetraGpuAllocVram");
        free_vram = (FnGpuFreeVram)GetProcAddress(mod, "PetraGpuFreeVram");
        vm_map_vram = (FnGpuVmMapVram)GetProcAddress(mod, "PetraGpuVmMapVram");
        vm_unmap = (FnGpuVmUnmap)GetProcAddress(mod, "PetraGpuVmUnmap");
        pin_host = (FnGpuPinHost)GetProcAddress(mod, "PetraGpuPinHost");
        unpin_host = (FnGpuUnpinHost)GetProcAddress(mod, "PetraGpuUnpinHost");
        submit_copy = (FnGpuSubmitCopy)GetProcAddress(mod, "PetraGpuSubmitCopy");
        submit_dispatch = (FnGpuSubmitDispatch)GetProcAddress(mod, "PetraGpuSubmitDispatch");
        submit_batch = (FnGpuSubmitBatch)GetProcAddress(mod, "PetraGpuSubmitBatch");
        wait_fence = (FnGpuWaitFence)GetProcAddress(mod, "PetraGpuWaitFence");
        map_fence = (FnGpuMapFence)GetProcAddress(mod, "PetraGpuMapFence");

        if (!get_info || !create_vm_ctx || !destroy_ctx || !alloc_vram || !free_vram ||
            !vm_map_vram || !vm_unmap || !pin_host || !unpin_host || !submit_copy ||
            !submit_dispatch || !wait_fence) {
            return false;
        }

        if (!get_info(&info, sizeof(info)) || !info.present) {
            return false;
        }

        ctx = create_vm_ctx(0);
        if (!ctx) {
            return false;
        }

        fence_page = nullptr;

        uint64_t fuva = 0;
        if (map_fence && map_fence(ctx, &fuva) && fuva) {
            fence_page = (const volatile uint8_t *)(uintptr_t)fuva;
        }

        arena_size = (required_vram + (2ull << 20) - 1) & ~((2ull << 20) - 1);
        arena_cur = 0;
        arena_vpa = 0;
        arena_va = 0;
        gpu_err = false;
        gpu_err_reported = false;

        if (!alloc_vram(ctx, arena_size, 2ull << 20, &arena_vpa) || !arena_vpa) {
            printf("petrallm: PetraGpuAllocVram(%llu MB) failed\n",
                   (unsigned long long)(arena_size >> 20));
            shutdown();
            return false;
        }

        if (!vm_map_vram(ctx, PETRALLM_ARENA_GVA, arena_vpa, arena_size,
                         PETRAGPU_VM_WRITE | PETRAGPU_VM_EXE)) {
            printf("petrallm: PetraGpuVmMapVram(%llu MB) failed\n",
                   (unsigned long long)(arena_size >> 20));
            shutdown();
            return false;
        }

        arena_va = PETRALLM_ARENA_GVA;

        stage_cpu = (uint8_t *)VirtualAlloc(nullptr, (SIZE_T)stage_size, MEM_COMMIT | MEM_RESERVE,
                                            PAGE_READWRITE);
        if (!stage_cpu) {
            shutdown();
            return false;
        }

        memset(stage_cpu, 0, (size_t)stage_size);

        if (!pin_host(ctx, stage_cpu, stage_size, &stage_gva) || !stage_gva) {
            printf("petrallm: PetraGpuPinHost(16 MB) failed\n");
            shutdown();
            return false;
        }

        /* Reserve 256 KB collision-free shader table (256B-aligned slots) + scratch activation
         * buffers */
        uint64_t shader_table_va = bump(262144, 4096);
        if (!shader_table_va) {
            shutdown();
            return false;
        }

        iq4_lut_va = bump(256, 256);
        x_va = bump(65536, 4096);
        xb_va = bump(65536, 4096);
        q_va = bump(65536, 4096);
        k_va = bump(65536, 4096);
        v_va = bump(65536, 4096);
        y0_va = bump(2048 * 1024, 4096); /* 2 MB: logits (up to 512K vocab) / gate / Q partials */
        y1_va = bump(512 * 1024, 4096);  /* 512 KB: up / K+V partials / O+down partials */
        y2_va = bump(256 * 1024, 4096);  /* 256 KB: reduced outputs & batched Top-K MoE results */
        argmax_va = bump(4096, 4096); /* 4 KB: +0x000 out_u32, +0x100 tmp_vals, +0x400 tmp_idxs */
        res_hc_va = bump(65536, 4096);
        hc_xn_va = bump(65536, 4096);
        hc_lo_va = bump(16384, 4096);
        gdn_qkvz_va = bump(65536, 4096);
        gdn_conv_va = bump(65536, 4096);
        gdn_ba_va = bump(4096, 4096);
        gdn_out_va = bump(65536, 4096);
        ple_emb_va = bump(16384, 4096);
        ple_pk_va = bump(65536, 4096);
        ple_pv_va = bump(16384, 4096);
        lm_pairs_va = bump(LM_PAIRS_MAX * 8ull, 4096);
        pf_xf16_va = 0;
        pf_xf16_bytes = 0;

        if (arena_size >= (32ull << 20)) {
            pf_xf16_bytes = 2621440ull; /* 2.5 MB: up to B=128 x K=8192 FP16x2 + X_xsum */
            pf_xf16_va = bump(pf_xf16_bytes, 4096);
        }

        if (!iq4_lut_va || !x_va || !xb_va || !q_va || !k_va || !v_va || !y0_va || !y1_va ||
            !y2_va || !argmax_va || !res_hc_va || !hc_xn_va || !hc_lo_va || !gdn_qkvz_va ||
            !gdn_conv_va || !gdn_ba_va || !gdn_out_va || !ple_emb_va || !ple_pk_va || !ple_pv_va ||
            !lm_pairs_va) {
            shutdown();
            return false;
        }

        float iq4_lut_f32[16];
        for (int i = 0; i < 16; i++) {
            iq4_lut_f32[i] = (float)kvalues_iq4nl[i];
        }

        uint64_t shader_cur = shader_table_va;
        auto upload_shader = [&](const uint32_t *code, size_t bytes, uint64_t &out_va) -> bool {
            uint64_t aligned = ((uint64_t)bytes + 255ull) & ~255ull;
            if ((shader_cur - shader_table_va) + aligned > 262144ull) {
                return false;
            }

            out_va = shader_cur;
            shader_cur += aligned;
            return upload_bytes(out_va, code, bytes);
        };

        if (!upload_bytes(iq4_lut_va, iq4_lut_f32, sizeof(iq4_lut_f32)) ||
            !upload_shader(k_gfx1030_q8_0_gemv_x4, sizeof(k_gfx1030_q8_0_gemv_x4), shader_va) ||
            !upload_shader(k_gfx1030_q4_0_gemv_x4, sizeof(k_gfx1030_q4_0_gemv_x4), shader_q4_va) ||
            !upload_shader(k_gfx1030_swiglu_f32, sizeof(k_gfx1030_swiglu_f32), shader_swiglu_va) ||
            !upload_shader(k_gfx1030_splitk_reduce_f32, sizeof(k_gfx1030_splitk_reduce_f32),
                           shader_reduce_va) ||
            !upload_shader(k_gfx1030_add_f32, sizeof(k_gfx1030_add_f32), shader_add_va) ||
            !upload_shader(k_gfx1030_rmsnorm_f32, sizeof(k_gfx1030_rmsnorm_f32),
                           shader_rmsnorm_va) ||
            !upload_shader(k_gfx1030_add_rmsnorm_f32, sizeof(k_gfx1030_add_rmsnorm_f32),
                           shader_add_rmsnorm_va) ||
            !upload_shader(k_gfx1030_rope_neox_f32, sizeof(k_gfx1030_rope_neox_f32),
                           shader_rope_va) ||
            !upload_shader(k_gfx1030_flash_gqa_f32, sizeof(k_gfx1030_flash_gqa_f32),
                           shader_gqa_va) ||
            !upload_shader(k_gfx1030_argmax_p1_f32, sizeof(k_gfx1030_argmax_p1_f32),
                           shader_argmax_p1_va) ||
            !upload_shader(k_gfx1030_argmax_p2_f32, sizeof(k_gfx1030_argmax_p2_f32),
                           shader_argmax_p2_va) ||
            !upload_shader(k_gfx1030_splitk_reduce_bias_f32,
                           sizeof(k_gfx1030_splitk_reduce_bias_f32), shader_reduce_bias_va) ||
            !upload_shader(k_gfx1030_splitk_add_rmsnorm_f32,
                           sizeof(k_gfx1030_splitk_add_rmsnorm_f32), shader_sk_add_rmsnorm_va) ||
            !upload_shader(k_gfx1030_rmsnorm_wg_f32, sizeof(k_gfx1030_rmsnorm_wg_f32),
                           shader_rmsnorm_wg_va) ||
            !upload_shader(k_gfx1030_q4_k32_gemv_x4, sizeof(k_gfx1030_q4_k32_gemv_x4),
                           shader_q4k_va) ||
            !upload_shader(k_gfx1030_iq4_xs_gemv_x4, sizeof(k_gfx1030_iq4_xs_gemv_x4),
                           shader_iq4_va) ||
            !upload_shader(k_gfx1030_gdn_conv_silu_f32, sizeof(k_gfx1030_gdn_conv_silu_f32),
                           shader_gdn_conv_va) ||
            !upload_shader(k_gfx1030_gdn_step_f32, sizeof(k_gfx1030_gdn_step_f32),
                           shader_gdn_step_va) ||
            !upload_shader(k_gfx1030_gdn_norm_gate_f32, sizeof(k_gfx1030_gdn_norm_gate_f32),
                           shader_gdn_norm_va) ||
            !upload_shader(k_gfx1030_hc_silu_scale_f32, sizeof(k_gfx1030_hc_silu_scale_f32),
                           shader_hc_silu_va) ||
            !upload_shader(k_gfx1030_hc_collapse_f32, sizeof(k_gfx1030_hc_collapse_f32),
                           shader_hc_collapse_va) ||
            !upload_shader(k_gfx1030_hc_combine_f32, sizeof(k_gfx1030_hc_combine_f32),
                           shader_hc_combine_va) ||
            !upload_shader(k_gfx1030_q5_k32_gemv_x4, sizeof(k_gfx1030_q5_k32_gemv_x4),
                           shader_q5k_va) ||
            !upload_shader(k_gfx1030_q6_k32_gemv_x4, sizeof(k_gfx1030_q6_k32_gemv_x4),
                           shader_q6k_va) ||
            !upload_shader(k_gfx1030_moe_reduce_f32, sizeof(k_gfx1030_moe_reduce_f32),
                           shader_moe_reduce_va) ||
            !upload_shader(k_gfx1030_q8_bf16_gemv_x4, sizeof(k_gfx1030_q8_bf16_gemv_x4),
                           shader_q8_bf16_va) ||
            !upload_shader(k_gfx1030_q6_bf16_gemv_x4, sizeof(k_gfx1030_q6_bf16_gemv_x4),
                           shader_q6_bf16_va) ||
            !upload_shader(k_gfx1030_q8_bf16_gemv_x4_argmax,
                           sizeof(k_gfx1030_q8_bf16_gemv_x4_argmax), shader_q8_bf16_am_va) ||
            !upload_shader(k_gfx1030_q6_bf16_gemv_x4_argmax,
                           sizeof(k_gfx1030_q6_bf16_gemv_x4_argmax), shader_q6_bf16_am_va) ||
            !upload_shader(k_gfx1030_argmax_pairs_f32, sizeof(k_gfx1030_argmax_pairs_f32),
                           shader_argmax_pairs_va) ||
            !upload_shader(k_gfx1030_hc_combine_rmsnorm_f32,
                           sizeof(k_gfx1030_hc_combine_rmsnorm_f32), shader_hc_comb_rms_va) ||
            !upload_shader(k_gfx1030_splitk_hc_silu_scale_f32,
                           sizeof(k_gfx1030_splitk_hc_silu_scale_f32), shader_sk_hc_silu_va) ||
            !upload_shader(k_gfx1030_qsa_qk_norm_rope_kv_bf16,
                           sizeof(k_gfx1030_qsa_qk_norm_rope_kv_bf16), shader_qsa_prep_va) ||
            !upload_shader(k_gfx1030_qsa_flash_gqa_bf16_gate,
                           sizeof(k_gfx1030_qsa_flash_gqa_bf16_gate), shader_qsa_gqa_va) ||
            !upload_shader(k_gfx1030_qsa_flash_gqa_split_bf16,
                           sizeof(k_gfx1030_qsa_flash_gqa_split_bf16), shader_qsa_split_va) ||
            !upload_shader(k_gfx1030_qsa_flash_gqa_combine_gate,
                           sizeof(k_gfx1030_qsa_flash_gqa_combine_gate), shader_qsa_comb_va) ||
            !upload_shader(k_gfx1030_moe_topk_route_f32, sizeof(k_gfx1030_moe_topk_route_f32),
                           shader_moe_topk_va) ||
            !upload_shader(k_gfx1030_iq4_xs_moe_gemv_x4, sizeof(k_gfx1030_iq4_xs_moe_gemv_x4),
                           shader_iq4_moe_va) ||
            !upload_shader(k_gfx1030_q4_k32_moe_gemv_x4, sizeof(k_gfx1030_q4_k32_moe_gemv_x4),
                           shader_q4k_moe_va) ||
            !upload_shader(k_gfx1030_q8_0_gemm4, sizeof(k_gfx1030_q8_0_gemm4),
                           shader_q8_0_gemm4_va) ||
            !upload_shader(k_gfx1030_q8_bf16_gemm4, sizeof(k_gfx1030_q8_bf16_gemm4),
                           shader_q8_bf16_gemm4_va) ||
            !upload_shader(k_gfx1030_q4_0_gemm4, sizeof(k_gfx1030_q4_0_gemm4),
                           shader_q4_0_gemm4_va) ||
            !upload_shader(k_gfx1030_q4_k32_gemm4, sizeof(k_gfx1030_q4_k32_gemm4),
                           shader_q4k_gemm4_va) ||
            !upload_shader(k_gfx1030_iq4_xs_gemm4, sizeof(k_gfx1030_iq4_xs_gemm4),
                           shader_iq4_gemm4_va) ||
            !upload_shader(k_gfx1030_q5_k32_gemm4, sizeof(k_gfx1030_q5_k32_gemm4),
                           shader_q5k_gemm4_va) ||
            !upload_shader(k_gfx1030_q6_k32_gemm4, sizeof(k_gfx1030_q6_k32_gemm4),
                           shader_q6k_gemm4_va) ||
            !upload_shader(k_gfx1030_rmsnorm_batch_f32, sizeof(k_gfx1030_rmsnorm_batch_f32),
                           shader_rmsnorm_batch_va) ||
            !upload_shader(k_gfx1030_add_rmsnorm_batch_f32, sizeof(k_gfx1030_add_rmsnorm_batch_f32),
                           shader_add_rmsnorm_batch_va) ||
            !upload_shader(k_gfx1030_add_bias_batch_f32, sizeof(k_gfx1030_add_bias_batch_f32),
                           shader_add_bias_batch_va) ||
            !upload_shader(k_gfx1030_rope_neox_batch_f32, sizeof(k_gfx1030_rope_neox_batch_f32),
                           shader_rope_batch_va) ||
            !upload_shader(k_gfx1030_flash_gqa_batch_f32, sizeof(k_gfx1030_flash_gqa_batch_f32),
                           shader_gqa_batch_va) ||
            !upload_shader(k_gfx1030_hc_rmsnorm_batch_f32, sizeof(k_gfx1030_hc_rmsnorm_batch_f32),
                           shader_hc_rmsnorm_batch_va) ||
            !upload_shader(k_gfx1030_hc_combine_batch_f32, sizeof(k_gfx1030_hc_combine_batch_f32),
                           shader_hc_combine_batch_va) ||
            !upload_shader(k_gfx1030_hc_silu_scale_batch_f32,
                           sizeof(k_gfx1030_hc_silu_scale_batch_f32), shader_hc_silu_batch_va) ||
            !upload_shader(k_gfx1030_hc_collapse_batch_f32, sizeof(k_gfx1030_hc_collapse_batch_f32),
                           shader_hc_collapse_batch_va) ||
            !upload_shader(k_gfx1030_gdn_conv_silu_batch_f32,
                           sizeof(k_gfx1030_gdn_conv_silu_batch_f32), shader_gdn_conv_batch_va) ||
            !upload_shader(k_gfx1030_gdn_step_batch_f32, sizeof(k_gfx1030_gdn_step_batch_f32),
                           shader_gdn_step_batch_va) ||
            !upload_shader(k_gfx1030_gdn_norm_gate_batch_f32,
                           sizeof(k_gfx1030_gdn_norm_gate_batch_f32), shader_gdn_norm_batch_va) ||
            !upload_shader(k_gfx1030_qsa_qk_norm_rope_kv_bf16_batch,
                           sizeof(k_gfx1030_qsa_qk_norm_rope_kv_bf16_batch),
                           shader_qsa_prep_batch_va) ||
            !upload_shader(k_gfx1030_qsa_flash_gqa_bf16_gate_batch,
                           sizeof(k_gfx1030_qsa_flash_gqa_bf16_gate_batch),
                           shader_qsa_gqa_batch_va) ||
            !upload_shader(k_gfx1030_moe_gather_f32, sizeof(k_gfx1030_moe_gather_f32),
                           shader_moe_gather_va) ||
            !upload_shader(k_gfx1030_moe_scatter_add_f32, sizeof(k_gfx1030_moe_scatter_add_f32),
                           shader_moe_scatter_va) ||
            !upload_shader(k_gfx1030_pack_f16_xsum_batch_f32,
                           sizeof(k_gfx1030_pack_f16_xsum_batch_f32), shader_pack_f16_va) ||
            !upload_shader(k_gfx1030_q8_0_gemm8_dot2, sizeof(k_gfx1030_q8_0_gemm8_dot2),
                           shader_q8_0_gemm8_va) ||
            !upload_shader(k_gfx1030_q4_k32_gemm8_dot2, sizeof(k_gfx1030_q4_k32_gemm8_dot2),
                           shader_q4k_gemm8_va) ||
            !upload_shader(k_gfx1030_iq4_xs_gemm8_dot2, sizeof(k_gfx1030_iq4_xs_gemm8_dot2),
                           shader_iq4_gemm8_va) ||
            !upload_shader(k_gfx1030_q5_k32_gemm8_dot2, sizeof(k_gfx1030_q5_k32_gemm8_dot2),
                           shader_q5k_gemm8_va) ||
            !upload_shader(k_gfx1030_q6_k32_gemm8_dot2, sizeof(k_gfx1030_q6_k32_gemm8_dot2),
                           shader_q6k_gemm8_va) ||
            !upload_shader(k_gfx1030_q4_k32_gemm4_dot2, sizeof(k_gfx1030_q4_k32_gemm4_dot2),
                           shader_q4k_gemm4_dot2_va) ||
            !upload_shader(k_gfx1030_iq4_xs_gemm4_dot2, sizeof(k_gfx1030_iq4_xs_gemm4_dot2),
                           shader_iq4_gemm4_dot2_va)) {
            shutdown();
            return false;
        }

        batch.reserve(2048);
        live = true;
        return true;
    }

    void shutdown()
    {
        fence_page = nullptr;

        if (ctx) {
            if (stage_gva) {
                unpin_host(ctx, stage_gva);
                stage_gva = 0;
            }

            if (arena_va) {
                vm_unmap(ctx, arena_va, arena_size);
                arena_va = 0;
            }

            if (arena_vpa) {
                free_vram(ctx, arena_vpa);
                arena_vpa = 0;
            }

            destroy_ctx(ctx);
            ctx = 0;
        }

        if (stage_cpu) {
            VirtualFree(stage_cpu, 0, MEM_RELEASE);
            stage_cpu = nullptr;
        }

        arena_size = 0;
        arena_cur = 0;
        live = false;
        gpu_err = false;
        gpu_err_reported = false;
    }

    uint64_t bump(uint64_t bytes, uint64_t align = 256)
    {
        if (align == 0) {
            align = 1;
        }

        uint64_t aligned = (arena_cur + align - 1) & ~(align - 1);
        if (aligned < arena_cur || bytes > arena_size || aligned > arena_size - bytes) {
            log_printf(
                "petrallm: VRAM arena overflow (requested %llu B align %llu, used %llu / %llu B)\n",
                (unsigned long long)bytes, (unsigned long long)align, (unsigned long long)aligned,
                (unsigned long long)arena_size);
            return 0;
        }

        uint64_t va = arena_va + aligned;
        arena_cur = aligned + bytes;
        return va;
    }

    /* User-mode spin poll on the read-only coherent Host-RAM fence page (0 syscalls,
     * 0 BKL hold, 0 HDP MMIO, 0 timer-tick sleep); falls back to PetraGpuWaitFence. */
    bool wait_fence_fast(uint64_t fence)
    {
        if (!fence) {
            return true;
        }

        if (fence_page) {
            if (fence & PETRAGPU_FENCE_MEC_FLAG) {
                uint64_t expect = fence & ~PETRAGPU_FENCE_MEC_FLAG;
                const volatile uint64_t *p =
                    (const volatile uint64_t *)(fence_page + PETRAGPU_FENCE_MEC_OFF);
                for (uint32_t it = 0; it < 20000000u; it++) {
                    _mm_lfence();

                    if (*p >= expect) {
                        return true;
                    }

                    _mm_pause();
                }
            } else {
                uint32_t expect = (uint32_t)fence;
                const volatile uint32_t *p =
                    (const volatile uint32_t *)(fence_page + PETRAGPU_FENCE_SDMA_OFF);
                for (uint32_t it = 0; it < 20000000u; it++) {
                    _mm_lfence();

                    if ((int32_t)(*p - expect) >= 0) {
                        return true;
                    }

                    _mm_pause();
                }
            }
        }

        return wait_fence(ctx, fence) != 0;
    }

    bool upload_bytes(uint64_t dst_vram, const void *src, uint64_t bytes)
    {
        if (gpu_err) {
            return false;
        }

        if (!dst_vram && bytes > 0) {
            return false;
        }

        const uint8_t *p = (const uint8_t *)src;
        uint64_t off = 0;
        while (off < bytes) {
            uint64_t chunk = std::min(bytes - off, stage_size);
            memcpy(stage_cpu, p + off, (size_t)chunk);

            uint64_t fence = 0;
            if (!submit_copy(ctx, dst_vram + off, stage_gva, chunk, &fence) ||
                !wait_fence_fast(fence)) {
                record_gpu_err("upload_bytes");
                return false;
            }

            off += chunk;
        }
        return true;
    }

    bool download_bytes(void *dst, uint64_t src_vram, uint64_t bytes)
    {
        if (gpu_err) {
            return false;
        }

        if (!src_vram && bytes > 0) {
            return false;
        }

        uint8_t *p = (uint8_t *)dst;
        uint64_t off = 0;
        while (off < bytes) {
            uint64_t chunk = std::min(bytes - off, stage_size);

            uint64_t fence = 0;
            if (!submit_copy(ctx, stage_gva, src_vram + off, chunk, &fence) ||
                !wait_fence_fast(fence)) {
                record_gpu_err("download_bytes");
                return false;
            }

            memcpy(p + off, stage_cpu, (size_t)chunk);
            off += chunk;
        }
        return true;
    }

    bool upload_f32_vec(const std::vector<float> &v, uint64_t &out_va)
    {
        if (v.empty()) {
            out_va = 0;
            return true;
        }

        uint64_t bytes = (uint64_t)v.size() * 4ull;

        out_va = bump(bytes, 256);
        if (!out_va) {
            return false;
        }

        return upload_bytes(out_va, v.data(), bytes);
    }

    bool upload_q8_matrix(const BlockQ8_0 *raw_rows, uint32_t M, uint32_t K, GpuMatrix &out,
                          std::vector<uint32_t> &tmp_qs4, std::vector<float> &tmp_sc,
                          uint64_t dst_qs_va = 0, uint64_t dst_sc_va = 0)
    {
        uint32_t nb = K / 32;
        uint32_t nbp = (nb + 1u) / 2u;
        uint32_t Mp = (M + 31u) & ~31u;
        uint64_t qs4_elems = (uint64_t)(K / 4) * Mp;
        uint64_t sc_elems = (uint64_t)nbp * Mp;
        tmp_qs4.assign((size_t)qs4_elems, 0u);
        tmp_sc.assign((size_t)sc_elems, 0.0f);

        /* Transpose row-major GGUF Q8_0 [M, nb] -> High-MLP dwordx4 coalesced GPU layout with
           lossless FP16 scale pairs: W_qs16[(b*2+h)*Mp*4 + m*4 + 0..3] = 16 contiguous int8 weights
           per half-block W_sc[(b>>1)*Mp + m]               = {lo16: fp16(d[b]), hi16:
           fp16(d[b+1])}. */
        uint32_t *qs16 = tmp_qs4.data();
        uint32_t *scu = (uint32_t *)tmp_sc.data();
        for (uint32_t m = 0; m < M; m++) {
            const BlockQ8_0 *row = raw_rows + (size_t)m * nb;
            for (uint32_t bp = 0; bp < nbp; bp++) {
                uint32_t b0 = bp * 2u;
                uint16_t d0 = row[b0].d;
                uint16_t d1 = (b0 + 1u < nb) ? row[b0 + 1u].d : 0u;
                scu[(size_t)bp * Mp + m] = (uint32_t)d0 | ((uint32_t)d1 << 16);
                const uint32_t *w4_0 = (const uint32_t *)row[b0].qs;
                size_t p0 = (size_t)(b0 * 2u) * Mp * 4u + (size_t)m * 4u;
                size_t p1 = (size_t)(b0 * 2u + 1u) * Mp * 4u + (size_t)m * 4u;
                qs16[p0 + 0] = w4_0[0];
                qs16[p0 + 1] = w4_0[1];
                qs16[p0 + 2] = w4_0[2];
                qs16[p0 + 3] = w4_0[3];
                qs16[p1 + 0] = w4_0[4];
                qs16[p1 + 1] = w4_0[5];
                qs16[p1 + 2] = w4_0[6];
                qs16[p1 + 3] = w4_0[7];

                if (b0 + 1u < nb) {
                    const uint32_t *w4_1 = (const uint32_t *)row[b0 + 1u].qs;
                    size_t p2 = (size_t)((b0 + 1u) * 2u) * Mp * 4u + (size_t)m * 4u;
                    size_t p3 = (size_t)((b0 + 1u) * 2u + 1u) * Mp * 4u + (size_t)m * 4u;
                    qs16[p2 + 0] = w4_1[0];
                    qs16[p2 + 1] = w4_1[1];
                    qs16[p2 + 2] = w4_1[2];
                    qs16[p2 + 3] = w4_1[3];
                    qs16[p3 + 0] = w4_1[4];
                    qs16[p3 + 1] = w4_1[5];
                    qs16[p3 + 2] = w4_1[6];
                    qs16[p3 + 3] = w4_1[7];
                }
            }
        }

        out.M = M;
        out.M_pad = Mp;
        out.K = K;
        out.qtype = GGML_Q8_0;
        out.qs4_va = dst_qs_va ? dst_qs_va : bump(qs4_elems * 4, 256);

        out.sc_va = dst_sc_va ? dst_sc_va : bump(sc_elems * 4, 256);
        if (!out.qs4_va || !out.sc_va) {
            return false;
        }

        if (!upload_bytes(out.qs4_va, qs16, qs4_elems * 4)) {
            return false;
        }

        if (!upload_bytes(out.sc_va, scu, sc_elems * 4)) {
            return false;
        }

        return true;
    }

    bool upload_q4_matrix(const BlockQ4_0 *raw_rows, uint32_t M, uint32_t K, GpuMatrix &out,
                          std::vector<uint32_t> &tmp_qs4, std::vector<float> &tmp_sc,
                          uint64_t dst_qs_va = 0, uint64_t dst_sc_va = 0)
    {
        uint32_t nb = K / 32;
        uint32_t Mp = (M + 31u) & ~31u;
        uint64_t q4_elems = (uint64_t)nb * Mp * 4;
        uint64_t sc_elems = (uint64_t)nb * Mp;
        tmp_qs4.assign((size_t)q4_elems, 0u);
        tmp_sc.assign((size_t)sc_elems, 0.0f);

        uint32_t *q4 = tmp_qs4.data();
        float *sc = tmp_sc.data();
        for (uint32_t m = 0; m < M; m++) {
            const BlockQ4_0 *row = raw_rows + (size_t)m * nb;
            for (uint32_t b = 0; b < nb; b++) {
                sc[(size_t)b * Mp + m] = fp16_to_f32(row[b].d);
                const uint32_t *w4 = (const uint32_t *)row[b].qs;
                size_t dst = (size_t)b * Mp * 4 + (size_t)m * 4;
                q4[dst + 0] = w4[0];
                q4[dst + 1] = w4[1];
                q4[dst + 2] = w4[2];
                q4[dst + 3] = w4[3];
            }
        }
        out.M = M;
        out.M_pad = Mp;
        out.K = K;
        out.qtype = GGML_Q4_0;
        out.qs4_va = dst_qs_va ? dst_qs_va : bump(q4_elems * 4, 256);

        out.sc_va = dst_sc_va ? dst_sc_va : bump(sc_elems * 4, 256);
        if (!out.qs4_va || !out.sc_va) {
            return false;
        }

        if (!upload_bytes(out.qs4_va, q4, q4_elems * 4)) {
            return false;
        }

        if (!upload_bytes(out.sc_va, sc, sc_elems * 4)) {
            return false;
        }

        return true;
    }

    /* Native Lossless Q4_K -> coalesced 32-weight asymmetric 4-bit with BF16 scales (0.625
     * B/weight) */
    bool upload_q4k_matrix(const BlockQ4_K *raw_rows, uint32_t M, uint32_t K, GpuMatrix &out,
                           std::vector<uint32_t> &tmp_qs4, std::vector<float> &tmp_sc,
                           uint64_t dst_qs_va = 0, uint64_t dst_sc_va = 0)
    {
        uint32_t nb = K / 32;
        uint32_t nsb = K / 256;
        uint32_t Mp = (M + 31u) & ~31u;
        uint64_t q4_elems = (uint64_t)nb * Mp * 4;
        uint64_t sc_elems = (uint64_t)nb * Mp;
        tmp_qs4.assign((size_t)q4_elems, 0u);
        tmp_sc.assign((size_t)sc_elems, 0.0f);

        uint32_t *q4 = tmp_qs4.data();
        uint32_t *scu = (uint32_t *)tmp_sc.data();
        for (uint32_t m = 0; m < M; m++) {
            const BlockQ4_K *row = raw_rows + (size_t)m * nsb;
            for (uint32_t sb = 0; sb < nsb; sb++) {
                const BlockQ4_K &bk = row[sb];
                float d = fp16_to_f32(bk.d), dmin = fp16_to_f32(bk.dmin);
                const uint8_t *q = bk.qs;
                int is = 0;
                for (uint32_t pair = 0; pair < 4; pair++) {
                    uint8_t sc0, m0, sc1, m1;

                    if (is < 4) {
                        sc0 = bk.scales[is] & 63;
                        m0 = bk.scales[is + 4] & 63;
                        sc1 = bk.scales[is + 1] & 63;
                        m1 = bk.scales[is + 5] & 63;
                    } else {
                        sc0 = (bk.scales[is + 4] & 0xF) | ((bk.scales[is - 4] >> 6) << 4);
                        m0 = (bk.scales[is + 4] >> 4) | ((bk.scales[is] >> 6) << 4);
                        sc1 = (bk.scales[is + 5] & 0xF) | ((bk.scales[is - 3] >> 6) << 4);
                        m1 = (bk.scales[is + 5] >> 4) | ((bk.scales[is + 1] >> 6) << 4);
                    }

                    uint32_t b0 = sb * 8u + pair * 2u;
                    uint32_t b1 = b0 + 1u;
                    scu[(size_t)b0 * Mp + m] = (uint32_t)f32_to_bf16(d * (float)sc0) |
                                               ((uint32_t)f32_to_bf16(-dmin * (float)m0) << 16);
                    scu[(size_t)b1 * Mp + m] = (uint32_t)f32_to_bf16(d * (float)sc1) |
                                               ((uint32_t)f32_to_bf16(-dmin * (float)m1) << 16);
                    size_t q_o0 = ((size_t)b0 * Mp + m) * 4u;
                    size_t q_o1 = ((size_t)b1 * Mp + m) * 4u;
                    for (uint32_t w = 0; w < 4; w++) {
                        uint32_t dw0 = 0, dw1 = 0;
                        for (uint32_t n = 0; n < 8; n++) {
                            uint8_t qb = q[w * 8 + n];
                            dw0 |= ((uint32_t)(qb & 0x0Fu) << (n * 4u));
                            dw1 |= ((uint32_t)(qb >> 4u) << (n * 4u));
                        }
                        q4[q_o0 + w] = dw0;
                        q4[q_o1 + w] = dw1;
                    }
                    q += 32;
                    is += 2;
                }
            }
        }
        out.M = M;
        out.M_pad = Mp;
        out.K = K;
        out.qtype = GGML_Q4_K;
        out.qs4_va = dst_qs_va ? dst_qs_va : bump(q4_elems * 4, 256);

        out.sc_va = dst_sc_va ? dst_sc_va : bump(sc_elems * 4, 256);
        if (!out.qs4_va || !out.sc_va) {
            return false;
        }

        if (!upload_bytes(out.qs4_va, q4, q4_elems * 4)) {
            return false;
        }

        if (!upload_bytes(out.sc_va, scu, sc_elems * 4)) {
            return false;
        }

        return true;
    }

    static inline void pack_iq4_sub32(const uint8_t *qs16, uint32_t *dst4)
    {
        uint32_t d0 = 0, d1 = 0, d2 = 0, d3 = 0;
        for (uint32_t i = 0; i < 8; i++) {
            d0 |= ((uint32_t)(qs16[i] & 0x0Fu) << (i * 4u));
            d1 |= ((uint32_t)(qs16[i + 8] & 0x0Fu) << (i * 4u));
            d2 |= ((uint32_t)(qs16[i] >> 4u) << (i * 4u));
            d3 |= ((uint32_t)(qs16[i + 8] >> 4u) << (i * 4u));
        }
        dst4[0] = d0;
        dst4[1] = d1;
        dst4[2] = d2;
        dst4[3] = d3;
    }

    /* Native IQ4_XS -> coalesced 32-weight 4-bit LUT with packed BF16 pair scales (0.5625 B/weight)
     */
    bool upload_iq4xs_matrix(const BlockIQ4_XS *raw_rows, uint32_t M, uint32_t K, GpuMatrix &out,
                             std::vector<uint32_t> &tmp_qs4, std::vector<float> &tmp_sc,
                             uint64_t dst_qs_va = 0, uint64_t dst_sc_va = 0)
    {
        uint32_t nb = K / 32;
        uint32_t nbp = (nb + 1u) / 2u;
        uint32_t nsb = K / 256;
        uint32_t Mp = (M + 31u) & ~31u;
        uint64_t q4_elems = (uint64_t)nb * Mp * 4;
        uint64_t sc_elems = (uint64_t)nbp * Mp;
        tmp_qs4.assign((size_t)q4_elems, 0u);
        tmp_sc.assign((size_t)sc_elems, 0.0f);
        uint32_t *q4 = tmp_qs4.data();
        uint32_t *scu = (uint32_t *)tmp_sc.data();
        for (uint32_t m = 0; m < M; m++) {
            const BlockIQ4_XS *row = raw_rows + (size_t)m * nsb;
            for (uint32_t sb = 0; sb < nsb; sb++) {
                const BlockIQ4_XS &B = row[sb];
                float d = fp16_to_f32(B.d);
                for (uint32_t ib = 0; ib < 8; ib += 2) {
                    int ls0 =
                        ((B.scales_l[ib >> 1]) & 0x0F) | (((B.scales_h >> (2 * ib)) & 0x03) << 4);
                    int ls1 = ((B.scales_l[ib >> 1] >> 4) & 0x0F) |
                              (((B.scales_h >> (2 * (ib + 1))) & 0x03) << 4);
                    uint32_t b0 = sb * 8u + ib;
                    uint32_t bp = b0 >> 1;
                    scu[(size_t)bp * Mp + m] = (uint32_t)f32_to_bf16(d * (float)(ls0 - 32)) |
                                               ((uint32_t)f32_to_bf16(d * (float)(ls1 - 32)) << 16);
                    pack_iq4_sub32(B.qs + ib * 16, q4 + (size_t)b0 * Mp * 4 + (size_t)m * 4);
                    pack_iq4_sub32(B.qs + (ib + 1) * 16,
                                   q4 + (size_t)(b0 + 1u) * Mp * 4 + (size_t)m * 4);
                }
            }
        }
        out.M = M;
        out.M_pad = Mp;
        out.K = K;
        out.qtype = GGML_IQ4_XS;
        out.qs4_va = dst_qs_va ? dst_qs_va : bump(q4_elems * 4, 256);

        out.sc_va = dst_sc_va ? dst_sc_va : bump(sc_elems * 4, 256);
        if (!out.qs4_va || !out.sc_va) {
            return false;
        }

        if (!upload_bytes(out.qs4_va, q4, q4_elems * 4)) {
            return false;
        }

        if (!upload_bytes(out.sc_va, scu, sc_elems * 4)) {
            return false;
        }

        return true;
    }

    bool upload_iq4nl_matrix(const BlockIQ4_NL *raw_rows, uint32_t M, uint32_t K, GpuMatrix &out,
                             std::vector<uint32_t> &tmp_qs4, std::vector<float> &tmp_sc,
                             uint64_t dst_qs_va = 0, uint64_t dst_sc_va = 0)
    {
        uint32_t nb = K / 32;
        uint32_t nbp = (nb + 1u) / 2u;
        uint32_t Mp = (M + 31u) & ~31u;
        uint64_t q4_elems = (uint64_t)nb * Mp * 4;
        uint64_t sc_elems = (uint64_t)nbp * Mp;
        tmp_qs4.assign((size_t)q4_elems, 0u);
        tmp_sc.assign((size_t)sc_elems, 0.0f);
        uint32_t *q4 = tmp_qs4.data();
        uint32_t *scu = (uint32_t *)tmp_sc.data();
        for (uint32_t m = 0; m < M; m++) {
            const BlockIQ4_NL *row = raw_rows + (size_t)m * nb;
            for (uint32_t bp = 0; bp < nbp; bp++) {
                uint32_t b0 = bp * 2u;
                uint16_t h0 = f32_to_bf16(fp16_to_f32(row[b0].d));
                uint16_t h1 = (b0 + 1u < nb) ? f32_to_bf16(fp16_to_f32(row[b0 + 1u].d)) : 0u;
                scu[(size_t)bp * Mp + m] = (uint32_t)h0 | ((uint32_t)h1 << 16);
                pack_iq4_sub32(row[b0].qs, q4 + (size_t)b0 * Mp * 4 + (size_t)m * 4);

                if (b0 + 1u < nb) {
                    pack_iq4_sub32(row[b0 + 1u].qs,
                                   q4 + (size_t)(b0 + 1u) * Mp * 4 + (size_t)m * 4);
                }
            }
        }
        out.M = M;
        out.M_pad = Mp;
        out.K = K;
        out.qtype = GGML_IQ4_NL;
        out.qs4_va = dst_qs_va ? dst_qs_va : bump(q4_elems * 4, 256);

        out.sc_va = dst_sc_va ? dst_sc_va : bump(sc_elems * 4, 256);
        if (!out.qs4_va || !out.sc_va) {
            return false;
        }

        if (!upload_bytes(out.qs4_va, q4, q4_elems * 4)) {
            return false;
        }

        if (!upload_bytes(out.sc_va, scu, sc_elems * 4)) {
            return false;
        }

        return true;
    }

    /* Native Q5_K -> 32-weight coalesced asymmetric 5-bit with BF16 scales (0.75 B/weight) */
    bool upload_q5k_matrix(const BlockQ5_K *raw_rows, uint32_t M, uint32_t K, GpuMatrix &out,
                           std::vector<uint32_t> &tmp_qs4, std::vector<float> &tmp_sc,
                           uint64_t dst_qs_va = 0, uint64_t dst_sc_va = 0)
    {
        uint32_t nb = K / 32;
        uint32_t nsb = K / 256;
        uint32_t Mp = (M + 31u) & ~31u;
        uint64_t q4_elems = (uint64_t)nb * Mp * 4;
        uint64_t sc_elems = (uint64_t)nb * Mp * 2;
        tmp_qs4.assign((size_t)q4_elems, 0u);
        tmp_sc.assign((size_t)sc_elems, 0.0f);
        uint32_t *q4 = tmp_qs4.data();
        uint32_t *scu = (uint32_t *)tmp_sc.data();
        for (uint32_t m = 0; m < M; m++) {
            const BlockQ5_K *row = raw_rows + (size_t)m * nsb;
            for (uint32_t sb = 0; sb < nsb; sb++) {
                const BlockQ5_K &bk = row[sb];
                float d = fp16_to_f32(bk.d), dmin = fp16_to_f32(bk.dmin);
                const uint8_t *q = bk.qs;
                int is = 0;
                uint8_t u1 = 1, u2 = 2;
                for (uint32_t pair = 0; pair < 4; pair++) {
                    uint8_t sc0, m0, sc1, m1;

                    if (is < 4) {
                        sc0 = bk.scales[is] & 63;
                        m0 = bk.scales[is + 4] & 63;
                        sc1 = bk.scales[is + 1] & 63;
                        m1 = bk.scales[is + 5] & 63;
                    } else {
                        sc0 = (bk.scales[is + 4] & 0xF) | ((bk.scales[is - 4] >> 6) << 4);
                        m0 = (bk.scales[is + 4] >> 4) | ((bk.scales[is] >> 6) << 4);
                        sc1 = (bk.scales[is + 5] & 0xF) | ((bk.scales[is - 3] >> 6) << 4);
                        m1 = (bk.scales[is + 5] >> 4) | ((bk.scales[is + 1] >> 6) << 4);
                    }

                    uint32_t b0 = sb * 8u + pair * 2u;
                    uint32_t b1 = b0 + 1u;
                    uint32_t qh0 = 0, qh1 = 0;
                    for (uint32_t l = 0; l < 32; l++) {
                        if (bk.qh[l] & u1) {
                            qh0 |= (1u << l);
                        }

                        if (bk.qh[l] & u2) {
                            qh1 |= (1u << l);
                        }
                    }
                    scu[(size_t)b0 * Mp * 2u + (size_t)m * 2u + 0u] = qh0;
                    scu[(size_t)b0 * Mp * 2u + (size_t)m * 2u + 1u] =
                        (uint32_t)f32_to_bf16(d * (float)sc0) |
                        ((uint32_t)f32_to_bf16(-dmin * (float)m0) << 16);
                    scu[(size_t)b1 * Mp * 2u + (size_t)m * 2u + 0u] = qh1;
                    scu[(size_t)b1 * Mp * 2u + (size_t)m * 2u + 1u] =
                        (uint32_t)f32_to_bf16(d * (float)sc1) |
                        ((uint32_t)f32_to_bf16(-dmin * (float)m1) << 16);
                    size_t q_o0 = ((size_t)b0 * Mp + m) * 4u;
                    size_t q_o1 = ((size_t)b1 * Mp + m) * 4u;
                    for (uint32_t w = 0; w < 4; w++) {
                        uint32_t dw0 = 0, dw1 = 0;
                        for (uint32_t n = 0; n < 8; n++) {
                            uint8_t qb = q[w * 8 + n];
                            dw0 |= ((uint32_t)(qb & 0x0Fu) << (n * 4u));
                            dw1 |= ((uint32_t)(qb >> 4u) << (n * 4u));
                        }
                        q4[q_o0 + w] = dw0;
                        q4[q_o1 + w] = dw1;
                    }
                    q += 32;
                    is += 2;
                    u1 <<= 2;
                    u2 <<= 2;
                }
            }
        }
        out.M = M;
        out.M_pad = Mp;
        out.K = K;
        out.qtype = GGML_Q5_K;
        out.qs4_va = dst_qs_va ? dst_qs_va : bump(q4_elems * 4, 256);

        out.sc_va = dst_sc_va ? dst_sc_va : bump(sc_elems * 4, 256);
        if (!out.qs4_va || !out.sc_va) {
            return false;
        }

        if (!upload_bytes(out.qs4_va, q4, q4_elems * 4)) {
            return false;
        }

        if (!upload_bytes(out.sc_va, scu, sc_elems * 4)) {
            return false;
        }

        return true;
    }

    /* Native Q6_K -> 32-weight coalesced 6-bit with BF16 scales (0.875 B/weight) */
    bool upload_q6k_matrix(const BlockQ6_K *raw_rows, uint32_t M, uint32_t K, GpuMatrix &out,
                           std::vector<uint32_t> &tmp_qs4, std::vector<float> &tmp_sc,
                           uint64_t dst_qs_va = 0, uint64_t dst_sc_va = 0)
    {
        uint32_t nb = K / 32;
        uint32_t nsb = K / 256;
        uint32_t Mp = (M + 31u) & ~31u;
        uint64_t q4_elems = (uint64_t)nb * Mp * 4;
        uint64_t sc_elems = (uint64_t)nb * Mp * 3;
        tmp_qs4.assign((size_t)q4_elems, 0u);
        tmp_sc.assign((size_t)sc_elems, 0.0f);
        uint32_t *q4 = tmp_qs4.data();
        uint32_t *scu = (uint32_t *)tmp_sc.data();
        for (uint32_t m = 0; m < M; m++) {
            const BlockQ6_K *row = raw_rows + (size_t)m * nsb;
            for (uint32_t sb = 0; sb < nsb; sb++) {
                const BlockQ6_K &bk = row[sb];
                float d = fp16_to_f32(bk.d);
                for (uint32_t half = 0; half < 2; half++) {
                    const uint8_t *ql = bk.ql + half * 64;
                    const uint8_t *qh = bk.qh + half * 32;
                    const int8_t *bs = bk.scales + half * 8;
                    for (uint32_t grp = 0; grp < 4; grp++) {
                        uint32_t b = sb * 8u + half * 4u + grp;
                        size_t qo = ((size_t)b * Mp + m) * 4u;
                        uint32_t dw[4] = {0, 0, 0, 0};
                        uint32_t qh0 = 0, qh1 = 0;
                        for (uint32_t l = 0; l < 32; l++) {
                            uint32_t lo4 = (grp == 0)   ? (ql[l] & 0xFu)
                                           : (grp == 1) ? (ql[l + 32] & 0xFu)
                                           : (grp == 2) ? (ql[l] >> 4u)
                                                        : (ql[l + 32] >> 4u);
                            uint32_t hi2 = (qh[l] >> (grp * 2u)) & 3u;
                            dw[l >> 3] |= (lo4 << ((l & 7u) * 4u));

                            if (l < 16u) {
                                qh0 |= (hi2 << (l * 2u));
                            } else {
                                qh1 |= (hi2 << ((l - 16u) * 2u));
                            }
                        }
                        uint32_t wg = m >> 5u, ln = m & 31u;
                        q4[qo + 0] = dw[0];
                        q4[qo + 1] = dw[1];
                        q4[qo + 2] = dw[2];
                        q4[qo + 3] = dw[3];
                        scu[(size_t)b * Mp * 3u + (size_t)wg * 96u + (size_t)ln * 2u + 0u] = qh0;
                        scu[(size_t)b * Mp * 3u + (size_t)wg * 96u + (size_t)ln * 2u + 1u] = qh1;
                        scu[(size_t)b * Mp * 3u + (size_t)wg * 96u + 64u + ln] =
                            (uint32_t)f32_to_bf16(d * (float)bs[grp * 2u + 0u]) |
                            ((uint32_t)f32_to_bf16(d * (float)bs[grp * 2u + 1u]) << 16);
                    }
                }
            }
        }
        out.M = M;
        out.M_pad = Mp;
        out.K = K;
        out.qtype = GGML_Q6_K;
        out.qs4_va = dst_qs_va ? dst_qs_va : bump(q4_elems * 4, 256);

        out.sc_va = dst_sc_va ? dst_sc_va : bump(sc_elems * 4, 256);
        if (!out.qs4_va || !out.sc_va) {
            return false;
        }

        if (!upload_bytes(out.qs4_va, q4, q4_elems * 4)) {
            return false;
        }

        if (!upload_bytes(out.sc_va, scu, sc_elems * 4)) {
            return false;
        }

        return true;
    }

    static void gpu_mat_bytes(uint32_t qtype, uint32_t M, uint32_t K, uint64_t &qs_bytes,
                              uint64_t &sc_bytes)
    {
        uint32_t nb = K / 32u;
        uint32_t nbp = (nb + 1u) / 2u;
        uint32_t Mp = (M + 31u) & ~31u;

        if (qtype == GGML_Q4_0 || qtype == GGML_Q4_K) {
            qs_bytes = (uint64_t)nb * Mp * 16ull;
            sc_bytes = (uint64_t)nb * Mp * 4ull;
        } else if (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) {
            qs_bytes = (uint64_t)nb * Mp * 16ull;
            sc_bytes = (uint64_t)nbp * Mp * 4ull;
        } else if (qtype == GGML_Q5_K) {
            qs_bytes = (uint64_t)nb * Mp * 16ull;
            sc_bytes = (uint64_t)nb * Mp * 8ull;
        } else if (qtype == GGML_Q6_K) {
            qs_bytes = (uint64_t)nb * Mp * 16ull;
            sc_bytes = (uint64_t)nb * Mp * 12ull;
        } else {
            /* Q8_0 (or fallback converted to Q8_0) */
            qs_bytes = (uint64_t)nb * Mp * 32ull;
            sc_bytes = (uint64_t)nbp * Mp * 4ull;
        }
    }

    /* Q6_BF16 encoding of the 32 weights t[0..31] (-32..31) of one row and block: 6 dwords. Weight
       i < 30 is bits 6*(i%5)..+5 of d[i/5]; weight 30 is split over bits 31:30 of d0 (weight bits
       5:4), d1 (3:2) and d2 (1:0), weight 31 over d3, d4, d5. Same as q6_bf16_pack() in
       tools/rdna2_asm.py. */
    static void q6_bf16_pack(const int8_t *t, uint32_t d[6])
    {
        for (int k = 0; k < 6; k++) {
            d[k] = 0u;
        }
        for (int i = 0; i < 30; i++) {
            d[i / 5] |= ((uint32_t)t[i] & 63u) << (6 * (i % 5));
        }
        for (int j = 0; j < 2; j++) {
            uint32_t f = (uint32_t)t[30 + j] & 63u;
            d[3 * j] |= (f >> 4) << 30;
            d[3 * j + 1] |= ((f >> 2) & 3u) << 30;
            d[3 * j + 2] |= (f & 3u) << 30;
        }
    }

    /* Byte offset of row m, block b in the GPU_QT_Q6_BF16 layout: one 896-byte tile per wave w = m
       / 32 and block b at (w * nb + b) * 896; lane l = m % 32 has d0..d3 at l*16, d4..d5 at 512 +
       l*8 and the BF16 scale pair at 768 + l*4. Same as q6_bf16_tile_offsets() in
       tools/rdna2_asm.py. */
    static size_t q6_bf16_tile(uint32_t nb, uint32_t m, uint32_t b)
    {
        return ((size_t)(m >> 5) * nb + b) * 896u;
    }

    /* Q6_K -> signed int8 weights (q - 32) + BF16 half-block scale pairs (d * scale rounded to
       BF16). pack6 = false: GPU_QT_Q8_BF16, 1 byte per weight, weights [nb*2][Mp][16 B], scales
       [nb][Mp][4 B]. pack6 = true:  GPU_QT_Q6_BF16, the same weights and scales in 28 bytes per row
       and block (q6_bf16_pack, q6_bf16_tile), one buffer at qs4_va; sc_va = qs4_va. */
    bool upload_q6k_bf16_matrix(const BlockQ6_K *raw_rows, uint32_t M, uint32_t K, GpuMatrix &out,
                                std::vector<uint32_t> &tmp_qs4, std::vector<float> &tmp_sc,
                                bool pack6)
    {
        uint32_t nb = K / 32;
        uint32_t nsb = K / 256;
        uint32_t Mp = (M + 31u) & ~31u;
        uint64_t qs4_elems = pack6 ? (uint64_t)nb * Mp * 7ull : (uint64_t)(K / 4) * Mp;
        uint64_t sc_elems = pack6 ? 0ull : (uint64_t)nb * Mp;
        tmp_qs4.assign((size_t)qs4_elems, 0u);
        tmp_sc.assign((size_t)sc_elems, 0.0f);
        uint32_t *qs16 = tmp_qs4.data();
        uint32_t *scu = (uint32_t *)tmp_sc.data();
        for (uint32_t m = 0; m < M; m++) {
            const BlockQ6_K *row = raw_rows + (size_t)m * nsb;
            for (uint32_t sb = 0; sb < nsb; sb++) {
                const BlockQ6_K &bk = row[sb];
                float d = fp16_to_f32(bk.d);
                for (uint32_t half = 0; half < 2; half++) {
                    const uint8_t *ql = bk.ql + half * 64;
                    const uint8_t *qh = bk.qh + half * 32;
                    const int8_t *bs = bk.scales + half * 8;
                    for (uint32_t grp = 0; grp < 4; grp++) {
                        uint32_t b = sb * 8u + half * 4u + grp;
                        int8_t w32[32];
                        for (uint32_t l = 0; l < 32; l++) {
                            uint32_t lo4 = (grp == 0)   ? (ql[l] & 0xFu)
                                           : (grp == 1) ? (ql[l + 32] & 0xFu)
                                           : (grp == 2) ? (ql[l] >> 4u)
                                                        : (ql[l + 32] >> 4u);
                            uint32_t hi2 = (qh[l] >> (grp * 2u)) & 3u;
                            w32[l] = (int8_t)((int32_t)(lo4 | (hi2 << 4u)) - 32);
                        }
                        uint32_t sc2 = (uint32_t)f32_to_bf16(d * (float)bs[grp * 2u + 0u]) |
                                       ((uint32_t)f32_to_bf16(d * (float)bs[grp * 2u + 1u]) << 16);

                        if (pack6) {
                            uint32_t d6[6];
                            q6_bf16_pack(w32, d6);
                            uint32_t *t = qs16 + q6_bf16_tile(nb, m, b) / 4u;
                            uint32_t ln = m & 31u;
                            memcpy(t + ln * 4u, d6, 16);
                            memcpy(t + 128u + ln * 2u, d6 + 4, 8);
                            t[192u + ln] = sc2;
                        } else {
                            uint32_t w4[8];
                            memcpy(w4, w32, sizeof w4);
                            size_t b0 = (size_t)(b * 2u) * Mp * 4u + (size_t)m * 4u;
                            size_t b1 = (size_t)(b * 2u + 1u) * Mp * 4u + (size_t)m * 4u;
                            qs16[b0 + 0] = w4[0];
                            qs16[b0 + 1] = w4[1];
                            qs16[b0 + 2] = w4[2];
                            qs16[b0 + 3] = w4[3];
                            qs16[b1 + 0] = w4[4];
                            qs16[b1 + 1] = w4[5];
                            qs16[b1 + 2] = w4[6];
                            qs16[b1 + 3] = w4[7];
                            scu[(size_t)b * Mp + m] = sc2;
                        }
                    }
                }
            }
        }
        out.M = M;
        out.M_pad = Mp;
        out.K = K;
        out.qtype = pack6 ? GPU_QT_Q6_BF16 : GPU_QT_Q8_BF16;
        out.qs4_va = bump(qs4_elems * 4, 256);

        out.sc_va = pack6 ? out.qs4_va : bump(sc_elems * 4, 256);
        if (!out.qs4_va || !out.sc_va) {
            return false;
        }

        if (!upload_bytes(out.qs4_va, qs16, qs4_elems * 4)) {
            return false;
        }

        if (!pack6 && !upload_bytes(out.sc_va, scu, sc_elems * 4)) {
            return false;
        }

        return true;
    }

    static uint64_t gpu_qs_bpb(uint32_t qtype)
    {
        if (qtype == GPU_QT_Q6_BF16) {
            return 24ull; /* + 4 scale bytes (gpu_sc_bpb) in the same tile */
        }

        if (qtype == GGML_Q4_0 || qtype == GGML_Q4_K || qtype == GGML_Q5_K || qtype == GGML_Q6_K ||
            qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) {
            return 16ull;
        }

        return 32ull;
    }

    static uint64_t gpu_sc_bpb(uint32_t qtype)
    {
        if (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL || qtype == GGML_Q8_0) {
            return 2ull;
        }

        if (qtype == GGML_Q4_K) {
            return 4ull;
        }

        if (qtype == GGML_Q5_K) {
            return 8ull;
        }

        if (qtype == GGML_Q6_K) {
            return 12ull;
        }

        return 4ull;
    }

    static bool is_q4_gpu(uint32_t qtype) { return gpu_qs_bpb(qtype) == 16ull; }

    static uint64_t probe_vram_size()
    {
        HMODULE m = LoadLibraryA("petragpu.dll");
        if (!m) {
            return 0;
        }

        auto fn = (FnGpuGetInfo)GetProcAddress(m, "PetraGpuGetInfo");
        if (!fn) {
            return 0;
        }

        PetraGpuInfoAbi gi = {};
        return (fn(&gi, sizeof(gi)) && gi.present) ? gi.vram_size : 0;
    }

    static uint64_t probe_vram_budget()
    {
        HMODULE m = LoadLibraryA("petragpu.dll");
        if (!m) {
            return 0;
        }

        typedef uint64_t (*FnGpuQueryMem)(PetraGpuMemStatAbi *, uint64_t);

        auto fn_q = (FnGpuQueryMem)GetProcAddress(m, "PetraGpuQueryMem");
        if (fn_q) {
            PetraGpuMemStatAbi gm = {};
            if (fn_q(&gm, sizeof(gm)) && gm.live) {
                const uint64_t safety = 16ull << 20;
                return (gm.vram_max_alloc > safety) ? (gm.vram_max_alloc - safety) : 0ull;
            }
        }

        uint64_t total = probe_vram_size();
        const uint64_t headroom = 160ull << 20;
        return (total > headroom) ? (total - headroom) : 0ull;
    }

    static uint32_t choose_split_k(uint32_t M, uint32_t nb, uint32_t qtype = GGML_Q8_0)
    {
        if (qtype == GPU_QT_Q6_BF16) {
            return 1u; /* tiles per wave: no split-K */
        }

        uint32_t mul =
            (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL || qtype == GGML_Q8_0) ? 2u : 1u;

        /* Target >= 640 waves with >= 6 blocks per shard while keeping partials within scratch
         * buffers */
        if (M <= 512u && nb >= 96u && (nb % (16u * mul)) == 0u) {
            return 16u;
        }

        if (M <= 512u && nb >= 12u * mul && (nb % (6u * mul)) == 0u) {
            return 6u;
        }

        if (M <= 2048u && nb >= 48u && (nb % (8u * mul)) == 0u) {
            return 8u;
        }

        if (M <= 8192u && nb >= 24u && (nb % (4u * mul)) == 0u) {
            return 4u;
        }

        if (M <= 16384u && nb >= 12u && (nb % (2u * mul)) == 0u) {
            return 2u;
        }

        return 1u;
    }

    uint64_t gemv_shader_for(uint32_t qtype) const
    {
        if (qtype == GPU_QT_Q8_BF16) {
            return shader_q8_bf16_va;
        }

        if (qtype == GPU_QT_Q6_BF16) {
            return shader_q6_bf16_va;
        }

        if (qtype == GGML_Q4_K) {
            return shader_q4k_va;
        }

        if (qtype == GGML_Q5_K) {
            return shader_q5k_va;
        }

        if (qtype == GGML_Q6_K) {
            return shader_q6k_va;
        }

        if (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) {
            return shader_iq4_va;
        }

        if (qtype == GGML_Q4_0) {
            return shader_q4_va;
        }

        return shader_va;
    }

    static constexpr uint32_t LM_PAIRS_MAX =
        16384u; /* lm_pairs_va capacity (pairs): vocab <= 524288 */
    static constexpr uint32_t LM_PAIRS_WAVES = 32u; /* argmax_pairs_f32 workgroup: 32 waves */
    /* COMPUTE_PGM_RSRC1.FLOAT_MODE = 0xC0: round-nearest-even, preserve IEEE-754 FP16 subnormals */
    static constexpr uint32_t RSRC1_FP16_DENORM = (0xC0u << 12);

    static uint32_t gemv_rsrc1_for(uint32_t qtype)
    {
        uint32_t vgprs = 1u, sgprs = 5u;

        if (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) {
            vgprs = 4u;
            sgprs = 9u; /* 2-stage pipelined: 40 VGPRs, 80 SGPRs */
        } else if (qtype == GGML_Q8_0 || qtype == GPU_QT_Q8_BF16 || qtype == GPU_QT_Q6_BF16) {
            vgprs = 3u;
            sgprs = 9u; /* 2-stage pipelined: 32 VGPRs, 80 SGPRs */
        } else if (qtype == GGML_Q4_K || qtype == GGML_Q5_K || qtype == GGML_Q6_K) {
            vgprs = 2u;
            sgprs = 9u; /* 2-stage pipelined: 24 VGPRs, 80 SGPRs */
        }

        return (vgprs << 0) | (sgprs << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
               COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
               COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
    }

    uint64_t dispatch_q8_shard(const GpuMatrix &mat, uint64_t qs_va, uint64_t sc_va, uint64_t x_gpu,
                               uint64_t y_gpu, uint32_t nb_part, bool barrier, bool emit_fence)
    {
        if (gpu_err) {
            return 0;
        }

        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        bool is_iq4 = (mat.qtype == GGML_IQ4_XS || mat.qtype == GGML_IQ4_NL);
        uint32_t n_user = is_iq4 ? 12u : 10u;
        PetraGpuDispatchAbi d = {};
        d.shader_va = gemv_shader_for(mat.qtype);
        d.rsrc1 = gemv_rsrc1_for(mat.qtype);
        d.rsrc2 =
            (n_user << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = Mp / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = n_user | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)qs_va;
        d.user_sgprs[1] = (uint32_t)(qs_va >> 32);
        d.user_sgprs[2] = (uint32_t)sc_va;
        d.user_sgprs[3] = (uint32_t)(sc_va >> 32);
        d.user_sgprs[4] = (uint32_t)x_gpu;
        d.user_sgprs[5] = (uint32_t)(x_gpu >> 32);
        d.user_sgprs[6] = (uint32_t)y_gpu;
        d.user_sgprs[7] = (uint32_t)(y_gpu >> 32);
        d.user_sgprs[8] = nb_part;
        d.user_sgprs[9] = Mp * 4u;

        if (is_iq4) {
            d.user_sgprs[10] = (uint32_t)iq4_lut_va;
            d.user_sgprs[11] = (uint32_t)(iq4_lut_va >> 32);
        }

        uint64_t fence = 0;
        if (!submit_dispatch(ctx, &d, emit_fence ? &fence : nullptr)) {
            record_gpu_err("dispatch_q8_shard");
            return 0;
        }

        return fence;
    }

    uint64_t dispatch_q8_gemv(const GpuMatrix &mat, uint64_t x_gpu, uint64_t y_gpu,
                              uint32_t split_k, bool barrier_first, bool emit_fence)
    {
        if (gpu_err) {
            return 0;
        }

        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        uint32_t nb = mat.K / 32u;
        uint32_t nb_part = nb / split_k;
        uint64_t qs_bpb = gpu_qs_bpb(mat.qtype);
        uint64_t sc_bpb = gpu_sc_bpb(mat.qtype);
        uint64_t qs_step = (uint64_t)nb_part * (uint64_t)Mp * qs_bpb;
        uint64_t sc_step = (uint64_t)nb_part * (uint64_t)Mp * sc_bpb;
        uint64_t x_step = (uint64_t)nb_part * 128ull;
        uint64_t y_step = (uint64_t)Mp * 4ull;
        uint64_t fence = 0;
        for (uint32_t s = 0; s < split_k; s++) {
            bool last = emit_fence && (s + 1u == split_k);
            fence = dispatch_q8_shard(mat, mat.qs4_va + s * qs_step, mat.sc_va + s * sc_step,
                                      x_gpu + s * x_step, y_gpu + s * y_step, nb_part,
                                      barrier_first && (s == 0u), last);

            if (gpu_err) {
                return 0;
            }
        }
        uint64_t qs_bytes = (uint64_t)Mp * nb * qs_bpb;
        uint64_t sc_bytes = (uint64_t)Mp * nb * sc_bpb;
        gpu_bytes_read += qs_bytes + sc_bytes;
        return fence;
    }

    uint64_t dispatch_swiglu(uint64_t gate_va, uint64_t up_va, uint32_t n, bool barrier,
                             bool emit_fence)
    {
        if (gpu_err) {
            return 0;
        }

        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_swiglu_va;
        d.rsrc1 = COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (4u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 4u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)gate_va;
        d.user_sgprs[1] = (uint32_t)(gate_va >> 32);
        d.user_sgprs[2] = (uint32_t)up_va;
        d.user_sgprs[3] = (uint32_t)(up_va >> 32);

        uint64_t fence = 0;
        if (!submit_dispatch(ctx, &d, emit_fence ? &fence : nullptr)) {
            record_gpu_err("dispatch_swiglu");
            return 0;
        }

        return fence;
    }

    uint64_t dispatch_splitk_reduce(uint64_t src_va, uint64_t dst_va, uint32_t M, uint32_t split_k,
                                    bool barrier, bool emit_fence)
    {
        if (gpu_err) {
            return 0;
        }

        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_reduce_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (6u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = M / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 6u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)src_va;
        d.user_sgprs[1] = (uint32_t)(src_va >> 32);
        d.user_sgprs[2] = (uint32_t)dst_va;
        d.user_sgprs[3] = (uint32_t)(dst_va >> 32);
        d.user_sgprs[4] = split_k;
        d.user_sgprs[5] = M * 4u;

        uint64_t fence = 0;
        if (!submit_dispatch(ctx, &d, emit_fence ? &fence : nullptr)) {
            record_gpu_err("dispatch_splitk_reduce");
            return 0;
        }

        return fence;
    }

    struct AsyncFfnJob {
        uint64_t fence = 0;
        uint64_t final_va = 0;
        uint32_t M = 0;
        double t_dispatch = 0.0;
        bool active = false;
    };

    /* Start GPU-resident FFN asynchronously (uploads xb_in, dispatches gate+up+SwiGLU+down, returns
     * fence without waiting). */
    bool start_ffn_gpu_async(const GpuMatrix &wgate, const GpuMatrix &wup, const GpuMatrix &wdown,
                             const float *xb_in, AsyncFfnJob &job)
    {
        job = {};

        if (gpu_err) {
            return false;
        }

        uint32_t Fp = wgate.M_pad ? wgate.M_pad : wgate.M;
        uint32_t Dp = wdown.M_pad ? wdown.M_pad : wdown.M;
        uint32_t sk_down = choose_split_k(Dp, wdown.K / 32u, wdown.qtype);
        double t0 = prof_now_ms();

        if (!upload_bytes(x_va, xb_in, (uint64_t)wgate.K * 4ull)) {
            return false;
        }

        double t1 = prof_now_ms();
        gpu_dma_ms += (t1 - t0);
        dispatch_q8_gemv(wgate, x_va, y0_va, 1u, false, false);
        dispatch_q8_gemv(wup, x_va, y1_va, 1u, false, false);
        dispatch_swiglu(y0_va, y1_va, Fp, true, false);
        uint64_t final_va = y1_va;
        uint64_t f = 0;

        if (sk_down > 1u) {
            dispatch_q8_gemv(wdown, y0_va, y1_va, sk_down, true, false);
            f = dispatch_splitk_reduce(y1_va, y2_va, Dp, sk_down, true, true);
            final_va = y2_va;
        } else {
            f = dispatch_q8_gemv(wdown, y0_va, y1_va, 1u, true, true);
        }

        if (gpu_err || !f) {
            record_gpu_err("start_ffn_gpu_async");
            return false;
        }

        job.fence = f;
        job.final_va = final_va;
        job.M = wdown.M;
        job.t_dispatch = t1;
        job.active = true;
        return true;
    }

    bool finish_ffn_gpu_async(AsyncFfnJob &job, float *xb2_out)
    {
        if (!job.active) {
            return true;
        }

        job.active = false;
        double t_wait0 = prof_now_ms();

        if (gpu_err || !wait_fence_fast(job.fence)) {
            record_gpu_err("finish_ffn_gpu_async(wait_fence)");
            return false;
        }

        double t2 = prof_now_ms();

        if (!download_bytes(xb2_out, job.final_va, (uint64_t)job.M * 4ull)) {
            return false;
        }

        double t3 = prof_now_ms();
        gpu_dma_ms += (t3 - t2);
        gpu_gemv_ms += (t2 - t_wait0);
        return true;
    }

    /* Full GPU-resident FFN chained via CS_PARTIAL_FLUSH into ONE doorbell & ONE fence! */
    bool run_ffn_gpu(const GpuMatrix &wgate, const GpuMatrix &wup, const GpuMatrix &wdown,
                     const float *xb_in, float *xb2_out)
    {
        AsyncFfnJob job;

        if (!start_ffn_gpu_async(wgate, wup, wdown, xb_in, job)) {
            return false;
        }

        return finish_ffn_gpu_async(job, xb2_out);
    }

    /* Run 2 GEMVs sharing the same input x in 1 H2D upload, 1 batched submit, 1 fence, and 1 D2H
     * download. */
    bool run_gemv2(const GpuMatrix &m0, const GpuMatrix &m1, const float *x, float *y0, float *y1)
    {
        if (gpu_err) {
            return false;
        }

        uint32_t Mp0 = m0.M_pad ? m0.M_pad : m0.M;
        uint32_t Mp1 = m1.M_pad ? m1.M_pad : m1.M;
        uint32_t sk0 = choose_split_k(Mp0, m0.K / 32u, m0.qtype);
        uint32_t sk1 = choose_split_k(Mp1, m1.K / 32u, m1.qtype);
        uint64_t p0_bytes = (uint64_t)sk0 * Mp0 * 4ull;
        uint64_t p1_bytes = (uint64_t)sk1 * Mp1 * 4ull;
        uint64_t d0_bytes = (uint64_t)Mp0 * 4ull;

        uint64_t d1_bytes = (uint64_t)Mp1 * 4ull;
        if (p0_bytes > 2048ull * 1024ull || p1_bytes > 512ull * 1024ull ||
            d0_bytes + d1_bytes > 256ull * 1024ull) {
            return run_gemv1(m0, x, y0) && run_gemv1(m1, x, y1);
        }

        uint64_t d0_va = y2_va;
        uint64_t d1_va = d0_va + d0_bytes;
        double t0 = prof_now_ms();

        if (!upload_bytes(x_va, x, (uint64_t)m0.K * 4ull)) {
            return false;
        }

        double t1 = prof_now_ms();
        batch_begin();
        rec_gemv(m0, x_va, sk0 > 1u ? y0_va : d0_va, sk0, false);
        rec_gemv(m1, x_va, sk1 > 1u ? y1_va : d1_va, sk1, false);
        bool first_bar = true;

        if (sk0 > 1u) {
            rec_splitk_reduce(y0_va, d0_va, Mp0, sk0, first_bar);
            first_bar = false;
        }

        if (sk1 > 1u) {
            rec_splitk_reduce(y1_va, d1_va, Mp1, sk1, first_bar);
        }

        if (!batch_flush_and_wait()) {
            return false;
        }

        double t2 = prof_now_ms();

        uint64_t df = 0;
        if (!submit_copy(ctx, stage_gva, d0_va, d0_bytes + d1_bytes, &df) || !wait_fence_fast(df)) {
            record_gpu_err("run_gemv2(download)");
            return false;
        }

        const float *res = (const float *)stage_cpu;
        memcpy(y0, res, (size_t)m0.M * 4);
        memcpy(y1, res + Mp0, (size_t)m1.M * 4);
        double t3 = prof_now_ms();
        gpu_dma_ms += (t1 - t0) + (t3 - t2);
        gpu_gemv_ms += (t2 - t1);
        return true;
    }

    /* Run 1 GEMV on GPU (chained Split-K reduce on GPU -> 1 fence, 1 minimal DMA download) */
    bool run_gemv1(const GpuMatrix &m0, const float *x, float *y0)
    {
        if (gpu_err) {
            return false;
        }

        uint32_t Mp = m0.M_pad ? m0.M_pad : m0.M;
        uint32_t sk0 = choose_split_k(Mp, m0.K / 32u, m0.qtype);
        double t0 = prof_now_ms();

        if (!upload_bytes(x_va, x, (uint64_t)m0.K * 4ull)) {
            return false;
        }

        double t1 = prof_now_ms();
        uint64_t out_va = y0_va;
        uint64_t f = 0;

        if (sk0 > 1u) {
            dispatch_q8_gemv(m0, x_va, y0_va, sk0, false, false);
            f = dispatch_splitk_reduce(y0_va, y2_va, Mp, sk0, true, true);
            out_va = y2_va;
        } else {
            f = dispatch_q8_gemv(m0, x_va, y0_va, 1u, false, true);
        }

        if (gpu_err || !f || !wait_fence_fast(f)) {
            record_gpu_err("run_gemv1(wait_fence)");
            return false;
        }

        double t2 = prof_now_ms();

        if (!download_bytes(y0, out_va, (uint64_t)m0.M * 4ull)) {
            return false;
        }

        double t3 = prof_now_ms();
        gpu_dma_ms += (t1 - t0) + (t3 - t2);
        gpu_gemv_ms += (t2 - t1);
        return true;
    }

    struct AsyncMoeBatchJob {
        uint64_t fence = 0;
        uint32_t count = 0;
        uint32_t D_out = 0;
        uint32_t D_pad = 0;
        bool active = false;
    };

    /* Launch a batch of VRAM experts + optional shared expert asynchronously (overlap with CPU
     * MoE). */
    bool start_moe_batch_gpu_async(const GpuMatrix *const *gates, const GpuMatrix *const *ups,
                                   const GpuMatrix *const *downs, uint32_t count,
                                   const float *xb_in, AsyncMoeBatchJob &job)
    {
        job = {};

        if (!count || gpu_err) {
            return false;
        }

        uint32_t K_in = gates[0]->K;
        uint32_t D_out = downs[0]->M;
        uint32_t D_pad = downs[0]->M_pad ? downs[0]->M_pad : D_out;
        uint64_t tot_ff_bytes = 0, tot_sk_bytes = 0;
        uint32_t sks[16] = {};
        uint64_t ff_off[16] = {}, sk_off[16] = {};
        bool fits = (count <= 16u) && ((uint64_t)count * D_pad * 4ull <= 256ull * 1024ull);
        for (uint32_t i = 0; i < count && fits; i++) {
            uint32_t Fp = gates[i]->M_pad ? gates[i]->M_pad : gates[i]->M;
            ff_off[i] = tot_ff_bytes;
            tot_ff_bytes += ((uint64_t)Fp * 4ull + 255ull) & ~255ull;
            sks[i] = choose_split_k(D_pad, downs[i]->K / 32u, downs[i]->qtype);
            sk_off[i] = tot_sk_bytes;
            tot_sk_bytes += ((uint64_t)sks[i] * D_pad * 4ull + 255ull) & ~255ull;
        }

        if (!fits || tot_ff_bytes > 512ull * 1024ull || tot_sk_bytes > 512ull * 1024ull) {
            return false;
        }

        double t0 = prof_now_ms();

        if (!upload_bytes(x_va, xb_in, (uint64_t)K_in * 4ull)) {
            return false;
        }

        gpu_dma_ms += (prof_now_ms() - t0);
        batch_begin();
        for (uint32_t i = 0; i < count; i++) {
            rec_gemv(*gates[i], x_va, y0_va + ff_off[i], 1u, false);
            rec_gemv(*ups[i], x_va, y1_va + ff_off[i], 1u, false);
        }
        for (uint32_t i = 0; i < count; i++) {
            uint32_t Fp = gates[i]->M_pad ? gates[i]->M_pad : gates[i]->M;
            rec_swiglu(y0_va + ff_off[i], y1_va + ff_off[i], Fp, i == 0u);
        }
        bool any_sk = false;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t dst =
                (sks[i] > 1u) ? (y1_va + sk_off[i]) : (y2_va + (uint64_t)i * D_pad * 4ull);
            rec_gemv(*downs[i], y0_va + ff_off[i], dst, sks[i], i == 0u);

            if (sks[i] > 1u) {
                any_sk = true;
            }
        }

        if (any_sk) {
            bool first = true;
            for (uint32_t i = 0; i < count; i++) {
                if (sks[i] > 1u) {
                    rec_splitk_reduce(y1_va + sk_off[i], y2_va + (uint64_t)i * D_pad * 4ull, D_pad,
                                      sks[i], first);
                    first = false;
                }
            }
        }

        uint64_t f = 0;
        if (!batch_flush_async(f)) {
            return false;
        }

        job.fence = f;
        job.count = count;
        job.D_out = D_out;
        job.D_pad = D_pad;
        job.active = true;
        return true;
    }

    bool finish_moe_batch_gpu_async(AsyncMoeBatchJob &job, float *outs_flat)
    {
        if (!job.active) {
            return true;
        }

        job.active = false;
        double tw0 = prof_now_ms();

        if (!wait_batch_fence(job.fence)) {
            return false;
        }

        double tw1 = prof_now_ms();

        if (!download_bytes(outs_flat, y2_va, (uint64_t)job.count * job.D_pad * 4ull)) {
            return false;
        }

        if (job.D_pad != job.D_out) {
            for (uint32_t i = 1; i < job.count; i++) {
                memmove(outs_flat + (size_t)i * job.D_out, outs_flat + (size_t)i * job.D_pad,
                        (size_t)job.D_out * 4ull);
            }
        }

        double tw2 = prof_now_ms();
        gpu_gemv_ms += (tw1 - tw0);
        gpu_dma_ms += (tw2 - tw1);
        return true;
    }

    /* Run ALL Top-K VRAM MoE experts + optional shared expert in ONE parallel batch, 3 barriers, 1
     * fence, 1 DMA! */
    bool run_moe_batch_gpu(const GpuMatrix *const *gates, const GpuMatrix *const *ups,
                           const GpuMatrix *const *downs, uint32_t count, const float *xb_in,
                           float *outs_flat)
    {
        if (!count) {
            return true;
        }

        if (gpu_err) {
            return false;
        }

        uint32_t K_in = gates[0]->K;
        uint32_t D_out = downs[0]->M;
        uint32_t D_pad = downs[0]->M_pad ? downs[0]->M_pad : D_out;
        /* Check scratch bounds (fallback to individual run_ffn_gpu if huge FFN/count) */
        uint64_t tot_ff_bytes = 0, tot_sk_bytes = 0;
        uint32_t sks[16] = {};
        uint64_t ff_off[16] = {}, sk_off[16] = {};
        bool fits = (count <= 16u) && ((uint64_t)count * D_pad * 4ull <= 256ull * 1024ull);
        for (uint32_t i = 0; i < count && fits; i++) {
            uint32_t Fp = gates[i]->M_pad ? gates[i]->M_pad : gates[i]->M;
            ff_off[i] = tot_ff_bytes;
            tot_ff_bytes += ((uint64_t)Fp * 4ull + 255ull) & ~255ull;
            sks[i] = choose_split_k(D_pad, downs[i]->K / 32u, downs[i]->qtype);
            sk_off[i] = tot_sk_bytes;
            tot_sk_bytes += ((uint64_t)sks[i] * D_pad * 4ull + 255ull) & ~255ull;
        }

        if (!fits || tot_ff_bytes > 512ull * 1024ull || tot_sk_bytes > 512ull * 1024ull) {
            for (uint32_t i = 0; i < count; i++) {
                if (!run_ffn_gpu(*gates[i], *ups[i], *downs[i], xb_in,
                                 outs_flat + (size_t)i * D_out)) {
                    return false;
                }
            }
            return true;
        }

        double t0 = prof_now_ms();

        if (!upload_bytes(x_va, xb_in, (uint64_t)K_in * 4ull)) {
            return false;
        }

        double t1 = prof_now_ms();
        batch_begin();
        /* Phase 1: ALL experts' gate & up GEMVs concurrently across all 80 CUs */
        for (uint32_t i = 0; i < count; i++) {
            rec_gemv(*gates[i], x_va, y0_va + ff_off[i], 1u, false);
            rec_gemv(*ups[i], x_va, y1_va + ff_off[i], 1u, false);
        }
        /* Phase 2: 1 barrier, then ALL experts' SwiGLU concurrently */
        for (uint32_t i = 0; i < count; i++) {
            uint32_t Fp = gates[i]->M_pad ? gates[i]->M_pad : gates[i]->M;
            rec_swiglu(y0_va + ff_off[i], y1_va + ff_off[i], Fp, i == 0u);
        }
        /* Phase 3: 1 barrier, then ALL experts' down GEMVs concurrently into y1_va (or directly
         * y2_va if sk==1) */
        bool any_sk = false;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t dst =
                (sks[i] > 1u) ? (y1_va + sk_off[i]) : (y2_va + (uint64_t)i * D_pad * 4ull);
            rec_gemv(*downs[i], y0_va + ff_off[i], dst, sks[i], i == 0u);

            if (sks[i] > 1u) {
                any_sk = true;
            }
        }

        /* Phase 4: 1 barrier, then ALL split-K reductions concurrently into y2_va */
        if (any_sk) {
            bool first = true;
            for (uint32_t i = 0; i < count; i++) {
                if (sks[i] > 1u) {
                    rec_splitk_reduce(y1_va + sk_off[i], y2_va + (uint64_t)i * D_pad * 4ull, D_pad,
                                      sks[i], first);
                    first = false;
                }
            }
        }

        if (!batch_flush_and_wait()) {
            return false;
        }

        double t2 = prof_now_ms();

        if (!download_bytes(outs_flat, y2_va, (uint64_t)count * D_pad * 4ull)) {
            return false;
        }

        if (D_pad != D_out) {
            for (uint32_t i = 1; i < count; i++) {
                memmove(outs_flat + (size_t)i * D_out, outs_flat + (size_t)i * D_pad,
                        (size_t)D_out * 4ull);
            }
        }

        double t3 = prof_now_ms();
        gpu_dma_ms += (t1 - t0) + (t3 - t2);
        gpu_gemv_ms += (t2 - t1);
        return true;
    }

    /* Run Q, K, V concurrently + chained GPU Split-K reduce into contiguous y2_va -> 1 fence, 1
     * DMA! */
    bool run_gemv3(const GpuMatrix &m0, const GpuMatrix &m1, const GpuMatrix &m2, const float *x,
                   float *y0, float *y1, float *y2)
    {
        if (gpu_err) {
            return false;
        }

        uint32_t Mp0 = m0.M_pad ? m0.M_pad : m0.M;
        uint32_t Mp1 = m1.M_pad ? m1.M_pad : m1.M;
        uint32_t Mp2 = m2.M_pad ? m2.M_pad : m2.M;
        uint32_t sk0 = choose_split_k(Mp0, m0.K / 32u, m0.qtype);
        uint32_t sk1 = choose_split_k(Mp1, m1.K / 32u, m1.qtype);
        uint32_t sk2 = choose_split_k(Mp2, m2.K / 32u, m2.qtype);
        uint64_t p0_va = y0_va;
        uint64_t p1_va = y1_va;
        uint64_t p2_va = y1_va + (((uint64_t)sk1 * Mp1 * 4ull + 255ull) & ~255ull);
        uint64_t d0_va = y2_va;
        uint64_t d1_va = d0_va + (uint64_t)Mp0 * 4ull;
        uint64_t d2_va = d1_va + (uint64_t)Mp1 * 4ull;
        double t0 = prof_now_ms();

        if (!upload_bytes(x_va, x, (uint64_t)m0.K * 4ull)) {
            return false;
        }

        double t1 = prof_now_ms();
        dispatch_q8_gemv(m0, x_va, sk0 > 1u ? p0_va : d0_va, sk0, false, false);
        dispatch_q8_gemv(m1, x_va, sk1 > 1u ? p1_va : d1_va, sk1, false, false);
        bool any_red = (sk0 > 1u || sk1 > 1u || sk2 > 1u);
        uint64_t f = dispatch_q8_gemv(m2, x_va, sk2 > 1u ? p2_va : d2_va, sk2, false, !any_red);

        if (any_red) {
            bool first_bar = true;

            if (sk0 > 1u) {
                bool last = (sk1 <= 1u && sk2 <= 1u);
                f = dispatch_splitk_reduce(p0_va, d0_va, Mp0, sk0, first_bar, last);
                first_bar = false;
            }

            if (sk1 > 1u) {
                bool last = (sk2 <= 1u);
                f = dispatch_splitk_reduce(p1_va, d1_va, Mp1, sk1, first_bar, last);
                first_bar = false;
            }

            if (sk2 > 1u) {
                f = dispatch_splitk_reduce(p2_va, d2_va, Mp2, sk2, first_bar, true);
            }
        }

        if (gpu_err || !f || !wait_fence_fast(f)) {
            record_gpu_err("run_gemv3(wait_fence)");
            return false;
        }

        double t2 = prof_now_ms();
        uint64_t tot_bytes = (uint64_t)(Mp0 + Mp1 + Mp2) * 4ull;

        uint64_t df = 0;
        if (!submit_copy(ctx, stage_gva, d0_va, tot_bytes, &df) || !wait_fence_fast(df)) {
            record_gpu_err("run_gemv3(download)");
            return false;
        }

        const float *res = (const float *)stage_cpu;
        memcpy(y0, res, (size_t)m0.M * 4);
        memcpy(y1, res + Mp0, (size_t)m1.M * 4);
        memcpy(y2, res + Mp0 + Mp1, (size_t)m2.M * 4);
        double t3 = prof_now_ms();
        gpu_dma_ms += (t1 - t0) + (t3 - t2);
        gpu_gemv_ms += (t2 - t1);
        return true;
    }

    /* ---------------- Stage 5 Batched GPU-Resident Command Recorder ---------------- */

    void batch_begin()
    {
        batch.clear();
        pack_x_va = 0;
        pack_B = 0;
        pack_K = 0;
        pack_stride = 0;
        pack_xsum_va = 0;
    }

    void batch_push(const PetraGpuDispatchAbi &d) { batch.push_back(d); }

    bool batch_flush_async(uint64_t &fence_out)
    {
        fence_out = 0;

        if (gpu_err) {
            batch.clear();
            return false;
        }

        if (batch.empty()) {
            return true;
        }

        uint64_t fence = 0;
        size_t off = 0, n = batch.size();

        if (submit_batch) {
            while (off < n) {
                size_t chunk = std::min(n - off, (size_t)1536);

                bool last = (off + chunk == n);
                if (!submit_batch(ctx, batch.data() + off, (uint32_t)chunk,
                                  last ? &fence : nullptr)) {
                    batch.clear();
                    record_gpu_err("batch_flush_async(submit_batch)");
                    return false;
                }

                off += chunk;
            }
        } else {
            for (size_t i = 0; i < n; i++) {
                bool last = (i + 1 == n);
                if (!submit_dispatch(ctx, &batch[i], last ? &fence : nullptr)) {
                    batch.clear();
                    record_gpu_err("batch_flush_async(submit_dispatch)");
                    return false;
                }
            }
        }

        batch.clear();
        pack_x_va = 0;
        pack_B = 0;
        pack_K = 0;
        pack_stride = 0;
        pack_xsum_va = 0;
        fence_out = fence;
        return true;
    }

    bool wait_batch_fence(uint64_t fence)
    {
        if (gpu_err) {
            return false;
        }

        if (fence && !wait_fence_fast(fence)) {
            record_gpu_err("wait_batch_fence");
            return false;
        }

        return true;
    }

    bool batch_flush_and_wait()
    {
        uint64_t fence = 0;
        if (!batch_flush_async(fence)) {
            return false;
        }

        return wait_batch_fence(fence);
    }

    void rec_gemv_shard(const GpuMatrix &mat, uint64_t qs_va, uint64_t sc_va, uint64_t x_gpu,
                        uint64_t y_gpu, uint32_t nb_part, bool barrier)
    {
        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        bool is_iq4 = (mat.qtype == GGML_IQ4_XS || mat.qtype == GGML_IQ4_NL);
        uint32_t n_user = is_iq4 ? 12u : 10u;
        PetraGpuDispatchAbi d = {};
        d.shader_va = gemv_shader_for(mat.qtype);
        d.rsrc1 = gemv_rsrc1_for(mat.qtype);
        d.rsrc2 =
            (n_user << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = Mp / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = n_user | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)qs_va;
        d.user_sgprs[1] = (uint32_t)(qs_va >> 32);
        d.user_sgprs[2] = (uint32_t)sc_va;
        d.user_sgprs[3] = (uint32_t)(sc_va >> 32);
        d.user_sgprs[4] = (uint32_t)x_gpu;
        d.user_sgprs[5] = (uint32_t)(x_gpu >> 32);
        d.user_sgprs[6] = (uint32_t)y_gpu;
        d.user_sgprs[7] = (uint32_t)(y_gpu >> 32);
        d.user_sgprs[8] = nb_part;
        d.user_sgprs[9] = Mp * 4u;

        if (is_iq4) {
            d.user_sgprs[10] = (uint32_t)iq4_lut_va;
            d.user_sgprs[11] = (uint32_t)(iq4_lut_va >> 32);
        }

        batch_push(d);
    }

    void rec_gemv(const GpuMatrix &mat, uint64_t x_gpu, uint64_t y_gpu, uint32_t split_k,
                  bool barrier_first)
    {
        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        uint32_t nb = mat.K / 32u;
        uint32_t nb_part = nb / split_k;
        uint64_t qs_bpb = gpu_qs_bpb(mat.qtype);
        uint64_t sc_bpb = gpu_sc_bpb(mat.qtype);
        uint64_t qs_step = (uint64_t)nb_part * (uint64_t)Mp * qs_bpb;
        uint64_t sc_step = (uint64_t)nb_part * (uint64_t)Mp * sc_bpb;
        uint64_t x_step = (uint64_t)nb_part * 128ull;
        uint64_t y_step = (uint64_t)Mp * 4ull;
        for (uint32_t s = 0; s < split_k; s++) {
            rec_gemv_shard(mat, mat.qs4_va + s * qs_step, mat.sc_va + s * sc_step,
                           x_gpu + s * x_step, y_gpu + s * y_step, nb_part,
                           barrier_first && (s == 0u));
        }
        uint64_t qs_bytes = (uint64_t)Mp * nb * qs_bpb;
        uint64_t sc_bytes = (uint64_t)Mp * nb * sc_bpb;
        gpu_bytes_read += qs_bytes + sc_bytes;
    }

    uint64_t gemm4_shader_for(uint32_t qtype) const
    {
        if (qtype == GGML_Q8_0) {
            return shader_q8_0_gemm4_va;
        }

        if (qtype == GPU_QT_Q8_BF16) {
            return shader_q8_bf16_gemm4_va;
        }

        if (qtype == GGML_Q4_0) {
            return shader_q4_0_gemm4_va;
        }

        if (qtype == GGML_Q4_K) {
            return shader_q4k_gemm4_va;
        }

        if (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) {
            return shader_iq4_gemm4_va;
        }

        if (qtype == GGML_Q5_K) {
            return shader_q5k_gemm4_va;
        }

        if (qtype == GGML_Q6_K) {
            return shader_q6k_gemm4_va;
        }

        return 0ull;
    }

    static uint32_t gemm4_rsrc1_for(uint32_t qtype)
    {
        uint32_t vgprs =
            (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) ? 4u : 2u; /* 40 or 24 VGPRs */
        uint32_t sgprs = 10u;                                         /* 88 SGPRs (s0..s87) */
        return (vgprs << 0) | (sgprs << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
               COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
               COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
    }

    uint64_t gemm8_dot2_shader_for(uint32_t qtype) const
    {
        if (qtype == GGML_Q8_0) {
            return shader_q8_0_gemm8_va;
        }

        if (qtype == GGML_Q4_K) {
            return shader_q4k_gemm8_va;
        }

        if (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) {
            return shader_iq4_gemm8_va;
        }

        if (qtype == GGML_Q5_K) {
            return shader_q5k_gemm8_va;
        }

        if (qtype == GGML_Q6_K) {
            return shader_q6k_gemm8_va;
        }

        return 0ull;
    }

    static uint32_t gemm8_dot2_rsrc1_for(uint32_t qtype)
    {
        uint32_t vgprs = (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) ? 5u
                         : (qtype == GGML_Q8_0 || qtype == GGML_Q5_K)
                             ? 4u
                             : 3u;                         /* 48, 40, or 32 VGPRs */
        uint32_t sgprs = (qtype == GGML_Q8_0) ? 12u : 11u; /* 104 or 96 SGPRs */
        return (vgprs << 0) | (sgprs << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
               COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
               COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
    }

    uint64_t gemm4_dot2_shader_for(uint32_t qtype) const
    {
        if (qtype == GGML_Q4_K) {
            return shader_q4k_gemm4_dot2_va;
        }

        if (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) {
            return shader_iq4_gemm4_dot2_va;
        }

        return 0ull;
    }

    static uint32_t gemm4_dot2_rsrc1_for(uint32_t qtype)
    {
        uint32_t vgprs =
            (qtype == GGML_IQ4_XS || qtype == GGML_IQ4_NL) ? 4u : 2u; /* 40 or 24 VGPRs */
        uint32_t sgprs = 11u;                                         /* 96 SGPRs (s0..s93) */
        return (vgprs << 0) | (sgprs << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
               COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
               COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
    }

    /* Record 4-token single-burst dot2 GEMM directly from pre-packed X_f16 (+ X_xsum for Q4_K). */
    void rec_gemm4_dot2_packed(const GpuMatrix &mat, uint64_t X_f16_va, uint64_t X_xsum_va,
                               uint32_t xsum_stride_bytes, uint64_t Y_va, uint32_t B4,
                               bool barrier_first)
    {
        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        uint32_t nb = mat.K / 32u;

        uint64_t sh4_va = gemm4_dot2_shader_for(mat.qtype);
        if (!sh4_va || (B4 & 3u) != 0u || B4 < 4u) {
            return;
        }

        bool is_iq4 = (mat.qtype == GGML_IQ4_XS || mat.qtype == GGML_IQ4_NL);
        bool has_xs = (mat.qtype == GGML_Q4_K);
        PetraGpuDispatchAbi d = {};
        d.shader_va = sh4_va;
        d.rsrc1 = gemm4_dot2_rsrc1_for(mat.qtype);
        d.rsrc2 = (14u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = Mp / 32u;
        d.grid_y = B4 / 4u;
        d.grid_z = 1u;
        d.num_user_sgprs = 14u | (barrier_first ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)mat.qs4_va;
        d.user_sgprs[1] = (uint32_t)(mat.qs4_va >> 32);
        d.user_sgprs[2] = (uint32_t)mat.sc_va;
        d.user_sgprs[3] = (uint32_t)(mat.sc_va >> 32);
        d.user_sgprs[4] = (uint32_t)X_f16_va;
        d.user_sgprs[5] = (uint32_t)(X_f16_va >> 32);
        d.user_sgprs[6] = (uint32_t)Y_va;
        d.user_sgprs[7] = (uint32_t)(Y_va >> 32);
        d.user_sgprs[8] = nb;
        d.user_sgprs[9] = Mp * 4u;
        d.user_sgprs[10] = nb * 64u;
        d.user_sgprs[11] = has_xs ? xsum_stride_bytes : 0u;

        if (is_iq4) {
            d.user_sgprs[12] = (uint32_t)iq4_lut_va;
            d.user_sgprs[13] = (uint32_t)(iq4_lut_va >> 32);
        } else {
            d.user_sgprs[12] = (uint32_t)X_xsum_va;
            d.user_sgprs[13] = (uint32_t)(X_xsum_va >> 32);
        }

        batch_push(d);
        uint64_t qs_bytes = (uint64_t)Mp * nb * gpu_qs_bpb(mat.qtype);
        uint64_t sc_bytes = (uint64_t)Mp * nb * gpu_sc_bpb(mat.qtype);
        gpu_bytes_read += (qs_bytes + sc_bytes) * (uint64_t)(B4 / 4u);
    }

    /* Pack FP32 X[B, K] -> FP16x2 X_f16[B, K/2] + optional transposed X_xsum[nb, B]. */
    void rec_pack_f16_xsum(uint64_t X_f32_va, uint64_t X_f16_va, uint64_t X_xsum_va, uint32_t B,
                           uint32_t K, uint32_t x_f32_stride, bool barrier_first)
    {
        uint32_t nb = K / 32u;
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_pack_f16_va;
        d.rsrc1 = (1u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = nb;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 10u | (barrier_first ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)X_f32_va;
        d.user_sgprs[1] = (uint32_t)(X_f32_va >> 32);
        d.user_sgprs[2] = (uint32_t)X_f16_va;
        d.user_sgprs[3] = (uint32_t)(X_f16_va >> 32);
        d.user_sgprs[4] = (uint32_t)X_xsum_va;
        d.user_sgprs[5] = (uint32_t)(X_xsum_va >> 32);
        d.user_sgprs[6] = x_f32_stride ? x_f32_stride : (K * 4u);
        d.user_sgprs[7] = nb * 64u;
        d.user_sgprs[8] = B * 4u;
        d.user_sgprs[9] = 0u;
        batch_push(d);
    }

    /* Record 8-token-per-weight-load dot2 GEMM directly from pre-packed X_f16 (+ X_xsum for
     * Q4_K/Q5_K). Supports Split-K (split_k > 1, even-aligned) for Q8_0 into Y_va (caller reduces S
     * slices). */
    void rec_gemm8_dot2_packed(const GpuMatrix &mat, uint64_t X_f16_va, uint64_t X_xsum_va,
                               uint32_t xsum_stride_bytes, uint64_t Y_va, uint32_t B8,
                               bool barrier_first, uint32_t split_k = 1u)
    {
        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        uint32_t nb = mat.K / 32u;

        uint64_t sh8_va = gemm8_dot2_shader_for(mat.qtype);
        if (!sh8_va || (B8 & 7u) != 0u || B8 < 8u) {
            return;
        }

        bool is_q8 = (mat.qtype == GGML_Q8_0);
        bool is_iq4 = (mat.qtype == GGML_IQ4_XS || mat.qtype == GGML_IQ4_NL);
        bool has_xs = (mat.qtype == GGML_Q4_K || mat.qtype == GGML_Q5_K);
        uint32_t S = (is_q8 && split_k > 1u) ? split_k : 1u;
        uint32_t n_user = (is_q8 || is_iq4 || has_xs) ? 14u : 12u;
        PetraGpuDispatchAbi d = {};
        d.shader_va = sh8_va;
        d.rsrc1 = gemm8_dot2_rsrc1_for(mat.qtype);
        d.rsrc2 = (n_user << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                  COMPUTE_PGM_RSRC2__TGID_X_EN_MASK | COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK |
                  (is_q8 ? COMPUTE_PGM_RSRC2__TGID_Z_EN_MASK : 0u);
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = Mp / 32u;
        d.grid_y = B8 / 8u;
        d.grid_z = S;
        d.num_user_sgprs = n_user | (barrier_first ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)mat.qs4_va;
        d.user_sgprs[1] = (uint32_t)(mat.qs4_va >> 32);
        d.user_sgprs[2] = (uint32_t)mat.sc_va;
        d.user_sgprs[3] = (uint32_t)(mat.sc_va >> 32);
        d.user_sgprs[4] = (uint32_t)X_f16_va;
        d.user_sgprs[5] = (uint32_t)(X_f16_va >> 32);
        d.user_sgprs[6] = (uint32_t)Y_va;
        d.user_sgprs[7] = (uint32_t)(Y_va >> 32);
        d.user_sgprs[8] = nb;
        d.user_sgprs[9] = Mp * 4u;
        d.user_sgprs[10] = nb * 64u;

        if (is_q8) {
            uint32_t split_nb = (S == 1u) ? nb : ((((nb + S - 1u) / S) + 1u) & ~1u);
            d.user_sgprs[11] = split_nb;
            d.user_sgprs[12] = (S > 1u) ? (B8 * Mp * 4u) : 0u;
            d.user_sgprs[13] = 0u;
        } else {
            d.user_sgprs[11] = has_xs ? xsum_stride_bytes : 0u;

            if (is_iq4) {
                d.user_sgprs[12] = (uint32_t)iq4_lut_va;
                d.user_sgprs[13] = (uint32_t)(iq4_lut_va >> 32);
            } else if (has_xs) {
                d.user_sgprs[12] = (uint32_t)X_xsum_va;
                d.user_sgprs[13] = (uint32_t)(X_xsum_va >> 32);
            }
        }

        batch_push(d);
        uint64_t qs_bytes = (uint64_t)Mp * nb * gpu_qs_bpb(mat.qtype);
        uint64_t sc_bytes = (uint64_t)Mp * nb * gpu_sc_bpb(mat.qtype);
        gpu_bytes_read += (qs_bytes + sc_bytes) * (uint64_t)(B8 / 8u);
    }

    /* Force 4-tok gemm4 dispatch (used by microbench & rec_gemm4 tail). */
    void rec_gemm4_only(const GpuMatrix &mat, uint64_t X_va, uint64_t Y_va, uint32_t B_pad,
                        bool barrier_first, uint32_t x_stride_bytes = 0u)
    {
        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        uint32_t nb = mat.K / 32u;
        uint32_t x_stride = x_stride_bytes ? x_stride_bytes : (mat.K * 4u);

        uint64_t sh4_va = gemm4_shader_for(mat.qtype);
        if (!sh4_va || (B_pad & 3u) != 0u || B_pad < 4u) {
            return;
        }

        bool is_iq4 = (mat.qtype == GGML_IQ4_XS || mat.qtype == GGML_IQ4_NL);
        uint32_t n_user = is_iq4 ? 14u : 12u;
        PetraGpuDispatchAbi d = {};
        d.shader_va = sh4_va;
        d.rsrc1 = gemm4_rsrc1_for(mat.qtype);
        d.rsrc2 = (n_user << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                  COMPUTE_PGM_RSRC2__TGID_X_EN_MASK | COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = Mp / 32u;
        d.grid_y = B_pad / 4u;
        d.grid_z = 1u;
        d.num_user_sgprs = n_user | (barrier_first ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)mat.qs4_va;
        d.user_sgprs[1] = (uint32_t)(mat.qs4_va >> 32);
        d.user_sgprs[2] = (uint32_t)mat.sc_va;
        d.user_sgprs[3] = (uint32_t)(mat.sc_va >> 32);
        d.user_sgprs[4] = (uint32_t)X_va;
        d.user_sgprs[5] = (uint32_t)(X_va >> 32);
        d.user_sgprs[6] = (uint32_t)Y_va;
        d.user_sgprs[7] = (uint32_t)(Y_va >> 32);
        d.user_sgprs[8] = nb;
        d.user_sgprs[9] = Mp * 4u;
        d.user_sgprs[10] = x_stride;
        d.user_sgprs[11] = 0u;

        if (is_iq4) {
            d.user_sgprs[12] = (uint32_t)iq4_lut_va;
            d.user_sgprs[13] = (uint32_t)(iq4_lut_va >> 32);
        }

        batch_push(d);
        uint64_t qs_bytes = (uint64_t)Mp * nb * gpu_qs_bpb(mat.qtype);
        uint64_t sc_bytes = (uint64_t)Mp * nb * gpu_sc_bpb(mat.qtype);
        gpu_bytes_read += (qs_bytes + sc_bytes) * (uint64_t)(B_pad / 4u);
    }

    /* Record batched GEMM (auto-selects 2x-rate dot2 gemm8 + Q8_0 Split-K for low-WG narrow-M
     * matrices + gemm4 tail): Y[t, 0..Mp-1] = W[Mp, K] * X[t, 0..K-1], t in 0..B_pad-1. */
    void rec_gemm4(const GpuMatrix &mat, uint64_t X_va, uint64_t Y_va, uint32_t B_pad,
                   bool barrier_first, uint32_t x_stride_bytes = 0u)
    {
        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        uint32_t nb = mat.K / 32u;
        uint32_t x_stride = x_stride_bytes ? x_stride_bytes : (mat.K * 4u);

        uint64_t sh4_va = gemm4_shader_for(mat.qtype);
        if (!sh4_va || (B_pad & 3u) != 0u || B_pad < 4u) {
            for (uint32_t t = 0; t < B_pad; t++) {
                rec_gemv(mat, X_va + (uint64_t)t * x_stride, Y_va + (uint64_t)t * Mp * 4ull, 1u,
                         barrier_first && (t == 0u));
            }
            return;
        }

        uint32_t B8 = B_pad & ~7u;
        uint64_t sh8_va = gemm8_dot2_shader_for(mat.qtype);
        uint64_t f16_bytes = ((uint64_t)B8 * nb * 64ull + 255ull) & ~255ull;
        uint64_t xsum_bytes = (uint64_t)nb * B8 * 4ull;

        bool can_dot2 = sh8_va && shader_pack_f16_va && pf_xf16_va && (B8 >= 8u) &&
                        (f16_bytes + xsum_bytes <= pf_xf16_bytes);
        if (can_dot2) {
            bool cache_hit = !barrier_first && (pack_x_va == X_va) && (pack_B == B8) &&
                             (pack_K == mat.K) && (pack_stride == x_stride);

            bool can_repack = barrier_first || batch.empty();
            if (cache_hit || can_repack) {
                uint64_t xs_va = pf_xf16_va + f16_bytes;
                bool g_bar = barrier_first;

                if (!cache_hit) {
                    rec_pack_f16_xsum(X_va, pf_xf16_va, xs_va, B8, mat.K, x_stride, barrier_first);
                    pack_x_va = X_va;
                    pack_B = B8;
                    pack_K = mat.K;
                    pack_stride = x_stride;
                    pack_xsum_va = xs_va;
                    g_bar = true;
                }

                /* Split-K for low-WG narrow-M wide-K Q8_0 (e.g. Q8_0_hcdi [288x8192]) using 2 MB
                 * y0_va scratch */
                uint32_t S = 1u;
                auto overlaps_y0 = [&](uint64_t va, uint64_t len) -> bool {
                    return len > 0ull && va < y0_va + (2ull << 20) && (va + len) > y0_va;
                };
                uint64_t wq_bytes = (uint64_t)Mp * nb * gpu_qs_bpb(mat.qtype);
                uint64_t ws_bytes = (uint64_t)Mp * nb * gpu_sc_bpb(mat.qtype);
                uint64_t x_bytes = (uint64_t)B_pad * x_stride;

                uint64_t y_bytes = (uint64_t)B_pad * Mp * 4ull;
                if (mat.qtype == GGML_Q8_0 && can_repack && y0_va && nb >= 32u &&
                    !overlaps_y0(mat.qs4_va, wq_bytes) && !overlaps_y0(mat.sc_va, ws_bytes) &&
                    !overlaps_y0(X_va, x_bytes) && !overlaps_y0(Y_va, y_bytes)) {
                    uint32_t wg_xy = (Mp / 32u) * (B8 / 8u);
                    if (wg_xy < 200u) {
                        uint32_t cand = (wg_xy <= 80u) ? 8u : 4u;
                        while (cand > 1u) {
                            uint32_t split_nb = (((nb + cand - 1u) / cand) + 1u) & ~1u;
                            if (split_nb >= 8u && (cand - 1u) * split_nb < nb &&
                                (uint64_t)cand * B8 * Mp * 4ull <= (2ull << 20)) {
                                S = cand;
                                break;
                            }

                            cand >>= 1;
                        }
                    }
                }

                if (S > 1u) {
                    rec_gemm8_dot2_packed(mat, pf_xf16_va, pack_xsum_va, B8 * 4u, y0_va, B8, g_bar,
                                          S);
                    rec_splitk_reduce(y0_va, Y_va, B8 * Mp, S, true);
                } else {
                    rec_gemm8_dot2_packed(mat, pf_xf16_va, pack_xsum_va, B8 * 4u, Y_va, B8, g_bar,
                                          1u);
                }

                uint32_t B_rem = B_pad - B8;
                if (B_rem > 0u) {
                    rec_gemm4_only(mat, X_va + (uint64_t)B8 * x_stride,
                                   Y_va + (uint64_t)B8 * Mp * 4ull, B_rem, false, x_stride);
                }

                return;
            }
        }

        rec_gemm4_only(mat, X_va, Y_va, B_pad, barrier_first, x_stride);
    }

    /* ---------------- Batched Qwen4-Exp Prefill Shader Launchers ---------------- */

    void rec_hc_rmsnorm_batch(uint64_t X_va, uint64_t w_va, uint64_t Out_va, uint32_t D, float eps,
                              uint32_t hc, uint32_t B, bool barrier)
    {
        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_hc_rmsnorm_batch_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = hc;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 10u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)X_va;
        d.user_sgprs[1] = (uint32_t)(X_va >> 32);
        d.user_sgprs[2] = (uint32_t)w_va;
        d.user_sgprs[3] = (uint32_t)(w_va >> 32);
        d.user_sgprs[4] = (uint32_t)Out_va;
        d.user_sgprs[5] = (uint32_t)(Out_va >> 32);
        d.user_sgprs[6] = D;
        d.user_sgprs[7] = eps_bits;
        d.user_sgprs[8] = hc;
        d.user_sgprs[9] = 0u;
        batch_push(d);
    }

    void rec_hc_combine_batch(uint64_t rhc_va, uint64_t block_out_va, uint64_t inject_va,
                              uint32_t hc, uint32_t D, uint32_t lo_stride_bytes, uint32_t B,
                              bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_hc_combine_batch_va;
        d.rsrc1 = (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | COMPUTE_PGM_RSRC1__WGP_MODE_MASK |
                  COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 8 VGPR, 24 SGPR */
        d.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = D / 32u;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 10u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)rhc_va;
        d.user_sgprs[1] = (uint32_t)(rhc_va >> 32);
        d.user_sgprs[2] = (uint32_t)block_out_va;
        d.user_sgprs[3] = (uint32_t)(block_out_va >> 32);
        d.user_sgprs[4] = (uint32_t)inject_va;
        d.user_sgprs[5] = (uint32_t)(inject_va >> 32);
        d.user_sgprs[6] = hc;
        d.user_sgprs[7] = D * 4u;
        d.user_sgprs[8] = lo_stride_bytes;
        d.user_sgprs[9] = 0u;
        batch_push(d);
    }

    void rec_hc_silu_scale_batch(uint64_t lo_va, uint32_t lr, uint32_t di_rows_pad, float inv_hc,
                                 uint32_t B, bool barrier)
    {
        uint32_t ihc_bits = 0;
        memcpy(&ihc_bits, &inv_hc, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_hc_silu_batch_va;
        d.rsrc1 = (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | COMPUTE_PGM_RSRC1__WGP_MODE_MASK |
                  COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 8 VGPR, 16 SGPR */
        d.rsrc2 = (6u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = di_rows_pad / 32u;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 6u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)lo_va;
        d.user_sgprs[1] = (uint32_t)(lo_va >> 32);
        d.user_sgprs[2] = lr;
        d.user_sgprs[3] = ihc_bits;
        d.user_sgprs[4] = di_rows_pad * 4u;
        d.user_sgprs[5] = 0u;
        batch_push(d);
    }

    void rec_hc_collapse_batch(uint64_t xn_va, uint64_t gate_va, uint64_t out_va, uint32_t hc,
                               uint32_t D, float inv_hc, uint32_t B, bool barrier)
    {
        uint32_t ihc_bits = 0;
        memcpy(&ihc_bits, &inv_hc, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_hc_collapse_batch_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = D / 32u;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 10u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)xn_va;
        d.user_sgprs[1] = (uint32_t)(xn_va >> 32);
        d.user_sgprs[2] = (uint32_t)gate_va;
        d.user_sgprs[3] = (uint32_t)(gate_va >> 32);
        d.user_sgprs[4] = (uint32_t)out_va;
        d.user_sgprs[5] = (uint32_t)(out_va >> 32);
        d.user_sgprs[6] = hc;
        d.user_sgprs[7] = D * 4u;
        d.user_sgprs[8] = ihc_bits;
        d.user_sgprs[9] = 0u;
        batch_push(d);
    }

    void rec_hc_mix_batch_gpu(uint64_t rhc_va, uint64_t norm_va, const GpuMatrix &g_di,
                              const GpuMatrix &g_up, uint64_t xn_va, uint64_t lo_va,
                              uint64_t gate_va, uint64_t out_va, uint32_t hc, uint32_t D,
                              uint32_t lr, float eps, uint32_t B_pad, bool barrier_first)
    {
        float inv_hc = 1.0f / (float)hc;
        uint32_t Mp_di = g_di.M_pad ? g_di.M_pad : g_di.M;
        rec_hc_rmsnorm_batch(rhc_va, norm_va, xn_va, D, eps, hc, B_pad, barrier_first);
        rec_gemm4(g_di, xn_va, lo_va, B_pad, true);
        rec_hc_silu_scale_batch(lo_va, lr, Mp_di, inv_hc, B_pad, true);
        rec_gemm4(g_up, lo_va, gate_va, B_pad, true, Mp_di * 4u);
        rec_hc_collapse_batch(xn_va, gate_va, out_va, hc, D, inv_hc, B_pad, true);
    }

    void rec_gdn_conv_silu_batch(uint64_t conv_state_va, uint64_t conv_w_va, uint64_t qkvz_va,
                                 uint64_t conv_out_va, uint32_t conv_dim,
                                 uint32_t qkvz_stride_bytes, uint32_t B, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_gdn_conv_batch_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (12u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = conv_dim / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 12u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)conv_state_va;
        d.user_sgprs[1] = (uint32_t)(conv_state_va >> 32);
        d.user_sgprs[2] = (uint32_t)conv_w_va;
        d.user_sgprs[3] = (uint32_t)(conv_w_va >> 32);
        d.user_sgprs[4] = (uint32_t)qkvz_va;
        d.user_sgprs[5] = (uint32_t)(qkvz_va >> 32);
        d.user_sgprs[6] = (uint32_t)conv_out_va;
        d.user_sgprs[7] = (uint32_t)(conv_out_va >> 32);
        d.user_sgprs[8] = conv_dim * 4u;
        d.user_sgprs[9] = qkvz_stride_bytes;
        d.user_sgprs[10] = B;
        d.user_sgprs[11] = 0u;
        batch_push(d);
    }

    void rec_gdn_step_batch(uint64_t ssm_state_va, uint64_t conv_out_va, uint64_t ba_va,
                            uint64_t meta_va, uint64_t out_va, uint32_t H_k, uint32_t H_v,
                            uint32_t key_dim, float eps, float q_scale, uint32_t B,
                            uint32_t ba_stride_dw, bool barrier)
    {
        uint32_t eps_bits = 0, qs_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        memcpy(&qs_bits, &q_scale, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_gdn_step_batch_va;
        d.rsrc1 = (7u << 0) | (5u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 64 VGPR, 48 SGPR */
        d.rsrc2 = (16u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = H_v * 16u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 16u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)ssm_state_va;
        d.user_sgprs[1] = (uint32_t)(ssm_state_va >> 32);
        d.user_sgprs[2] = (uint32_t)conv_out_va;
        d.user_sgprs[3] = (uint32_t)(conv_out_va >> 32);
        d.user_sgprs[4] = (uint32_t)ba_va;
        d.user_sgprs[5] = (uint32_t)(ba_va >> 32);
        d.user_sgprs[6] = (uint32_t)meta_va;
        d.user_sgprs[7] = (uint32_t)(meta_va >> 32);
        d.user_sgprs[8] = (uint32_t)out_va;
        d.user_sgprs[9] = (uint32_t)(out_va >> 32);
        d.user_sgprs[10] = H_k - 1u;
        d.user_sgprs[11] = H_v * 4u;
        d.user_sgprs[12] = key_dim * 4u;
        d.user_sgprs[13] = eps_bits;
        d.user_sgprs[14] = qs_bits;
        d.user_sgprs[15] = (B & 0xFFFFu) | (ba_stride_dw << 16);
        batch_push(d);
    }

    void rec_gdn_norm_gate_batch(uint64_t out_va, uint64_t norm_va, uint64_t z_va, uint32_t H_v,
                                 float eps, uint32_t qkvz_stride_bytes, uint32_t B, bool barrier)
    {
        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_gdn_norm_batch_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = H_v;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 10u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)out_va;
        d.user_sgprs[1] = (uint32_t)(out_va >> 32);
        d.user_sgprs[2] = (uint32_t)norm_va;
        d.user_sgprs[3] = (uint32_t)(norm_va >> 32);
        d.user_sgprs[4] = (uint32_t)z_va;
        d.user_sgprs[5] = (uint32_t)(z_va >> 32);
        d.user_sgprs[6] = eps_bits;
        d.user_sgprs[7] = H_v * 512u;
        d.user_sgprs[8] = qkvz_stride_bytes;
        d.user_sgprs[9] = 0u;
        batch_push(d);
    }

    void rec_qsa_qk_norm_rope_kv_bf16_batch(uint64_t q_full_va, uint64_t k_in_va,
                                            uint64_t qk_norm_va, uint64_t rope_cs_pos0_va,
                                            uint64_t k_cache_pos0_va, uint64_t v_cache_pos0_va,
                                            uint32_t n_heads, uint32_t n_kv_heads, float eps,
                                            uint32_t v_in_off_bytes, uint32_t B, bool barrier)
    {
        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_qsa_prep_batch_va;
        d.rsrc1 = (2u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 24 VGPR, 24 SGPR */
        d.rsrc2 = (16u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_heads + n_kv_heads;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 16u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)q_full_va;
        d.user_sgprs[1] = (uint32_t)(q_full_va >> 32);
        d.user_sgprs[2] = (uint32_t)k_in_va;
        d.user_sgprs[3] = (uint32_t)(k_in_va >> 32);
        d.user_sgprs[4] = (uint32_t)qk_norm_va;
        d.user_sgprs[5] = (uint32_t)(qk_norm_va >> 32);
        d.user_sgprs[6] = (uint32_t)rope_cs_pos0_va;
        d.user_sgprs[7] = (uint32_t)(rope_cs_pos0_va >> 32);
        d.user_sgprs[8] = (uint32_t)k_cache_pos0_va;
        d.user_sgprs[9] = (uint32_t)(k_cache_pos0_va >> 32);
        d.user_sgprs[10] = (uint32_t)v_cache_pos0_va;
        d.user_sgprs[11] = (uint32_t)(v_cache_pos0_va >> 32);
        d.user_sgprs[12] = n_heads;
        d.user_sgprs[13] = eps_bits;
        d.user_sgprs[14] = n_kv_heads * 1024u;
        d.user_sgprs[15] = v_in_off_bytes;
        batch_push(d);
    }

    void rec_qsa_flash_gqa_bf16_gate_batch(uint64_t q_full_va, uint64_t k_cache_va,
                                           uint64_t v_cache_va, uint64_t xb_out_va, uint32_t pos0,
                                           uint32_t kv_dim, uint32_t kv_mul_shift,
                                           float inv_sqrt_hd, uint32_t n_heads, uint32_t B,
                                           bool barrier)
    {
        uint32_t isq_bits = 0;
        memcpy(&isq_bits, &inv_sqrt_hd, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_qsa_gqa_batch_va;
        d.rsrc1 = (5u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 48 VGPR, 24 SGPR */
        d.rsrc2 = (14u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_heads;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 14u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)q_full_va;
        d.user_sgprs[1] = (uint32_t)(q_full_va >> 32);
        d.user_sgprs[2] = (uint32_t)k_cache_va;
        d.user_sgprs[3] = (uint32_t)(k_cache_va >> 32);
        d.user_sgprs[4] = (uint32_t)v_cache_va;
        d.user_sgprs[5] = (uint32_t)(v_cache_va >> 32);
        d.user_sgprs[6] = (uint32_t)xb_out_va;
        d.user_sgprs[7] = (uint32_t)(xb_out_va >> 32);
        d.user_sgprs[8] = pos0;
        d.user_sgprs[9] = kv_dim * 2u;
        d.user_sgprs[10] = kv_mul_shift;
        d.user_sgprs[11] = isq_bits;
        d.user_sgprs[12] = n_heads * 2048u;
        d.user_sgprs[13] = n_heads * 1024u;
        batch_push(d);
    }

    void rec_moe_gather(uint64_t X_va, uint64_t X_e_va, uint64_t gather_tok_va, uint32_t S_tot,
                        uint32_t D, bool barrier)
    {
        if (!S_tot) {
            return;
        }

        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_moe_gather_va;
        d.rsrc1 = (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | COMPUTE_PGM_RSRC1__WGP_MODE_MASK |
                  COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 8 VGPR, 16 SGPR */
        d.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = D / 32u;
        d.grid_y = S_tot;
        d.grid_z = 1u;
        d.num_user_sgprs = 8u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)X_va;
        d.user_sgprs[1] = (uint32_t)(X_va >> 32);
        d.user_sgprs[2] = (uint32_t)X_e_va;
        d.user_sgprs[3] = (uint32_t)(X_e_va >> 32);
        d.user_sgprs[4] = (uint32_t)gather_tok_va;
        d.user_sgprs[5] = (uint32_t)(gather_tok_va >> 32);
        d.user_sgprs[6] = D * 4u;
        d.user_sgprs[7] = 0u;
        batch_push(d);
    }

    void rec_moe_scatter_add(uint64_t O_e_va, uint64_t sh_out_va, uint64_t slots_va,
                             uint64_t wts_va, uint64_t sh_wts_va, uint64_t Out_va, uint32_t D,
                             uint32_t K_max, uint32_t B, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_moe_scatter_va;
        d.rsrc1 = (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | COMPUTE_PGM_RSRC1__WGP_MODE_MASK |
                  COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 8 VGPR, 24 SGPR */
        d.rsrc2 = (14u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = D / 32u;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 14u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)O_e_va;
        d.user_sgprs[1] = (uint32_t)(O_e_va >> 32);
        d.user_sgprs[2] = (uint32_t)sh_out_va;
        d.user_sgprs[3] = (uint32_t)(sh_out_va >> 32);
        d.user_sgprs[4] = (uint32_t)slots_va;
        d.user_sgprs[5] = (uint32_t)(slots_va >> 32);
        d.user_sgprs[6] = (uint32_t)wts_va;
        d.user_sgprs[7] = (uint32_t)(wts_va >> 32);
        d.user_sgprs[8] = (uint32_t)sh_wts_va;
        d.user_sgprs[9] = (uint32_t)(sh_wts_va >> 32);
        d.user_sgprs[10] = (uint32_t)Out_va;
        d.user_sgprs[11] = (uint32_t)(Out_va >> 32);
        d.user_sgprs[12] = D * 4u;
        d.user_sgprs[13] = K_max;
        batch_push(d);
    }

    void rec_rmsnorm_batch(uint64_t X_va, uint64_t w_va, uint64_t Out_va, uint32_t n, float eps,
                           uint32_t B, bool barrier)
    {
        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_rmsnorm_batch_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = B;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 8u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)X_va;
        d.user_sgprs[1] = (uint32_t)(X_va >> 32);
        d.user_sgprs[2] = (uint32_t)w_va;
        d.user_sgprs[3] = (uint32_t)(w_va >> 32);
        d.user_sgprs[4] = (uint32_t)Out_va;
        d.user_sgprs[5] = (uint32_t)(Out_va >> 32);
        d.user_sgprs[6] = n;
        d.user_sgprs[7] = eps_bits;
        batch_push(d);
    }

    void rec_add_rmsnorm_batch(uint64_t X_va, uint64_t Y_va, uint64_t w_va, uint64_t Out_va,
                               uint32_t n, float eps, uint32_t B, bool barrier)
    {
        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_add_rmsnorm_batch_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = B;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 10u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)X_va;
        d.user_sgprs[1] = (uint32_t)(X_va >> 32);
        d.user_sgprs[2] = (uint32_t)Y_va;
        d.user_sgprs[3] = (uint32_t)(Y_va >> 32);
        d.user_sgprs[4] = (uint32_t)w_va;
        d.user_sgprs[5] = (uint32_t)(w_va >> 32);
        d.user_sgprs[6] = (uint32_t)Out_va;
        d.user_sgprs[7] = (uint32_t)(Out_va >> 32);
        d.user_sgprs[8] = n;
        d.user_sgprs[9] = eps_bits;
        batch_push(d);
    }

    void rec_add_bias_batch(uint64_t Y_va, uint64_t bias_va, uint32_t n, uint32_t B, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_add_bias_batch_va;
        d.rsrc1 = (0u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (6u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n / 32u;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 6u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)Y_va;
        d.user_sgprs[1] = (uint32_t)(Y_va >> 32);
        d.user_sgprs[2] = (uint32_t)bias_va;
        d.user_sgprs[3] = (uint32_t)(bias_va >> 32);
        d.user_sgprs[4] = n * 4u;
        d.user_sgprs[5] = 0u;
        batch_push(d);
    }

    void rec_rope_neox_batch(uint64_t in_va, uint64_t out_va, uint64_t cos_va, uint64_t sin_va,
                             uint32_t n_heads, uint32_t head_dim, uint32_t B, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_rope_batch_va;
        d.rsrc1 = (1u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (12u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_heads;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 12u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)in_va;
        d.user_sgprs[1] = (uint32_t)(in_va >> 32);
        d.user_sgprs[2] = (uint32_t)out_va;
        d.user_sgprs[3] = (uint32_t)(out_va >> 32);
        d.user_sgprs[4] = (uint32_t)cos_va;
        d.user_sgprs[5] = (uint32_t)(cos_va >> 32);
        d.user_sgprs[6] = (uint32_t)sin_va;
        d.user_sgprs[7] = (uint32_t)(sin_va >> 32);
        d.user_sgprs[8] = head_dim * 4u;
        d.user_sgprs[9] = head_dim / 2u;
        d.user_sgprs[10] = n_heads * head_dim * 4u;
        d.user_sgprs[11] = 0u;
        batch_push(d);
    }

    void rec_flash_gqa_batch(uint64_t Q_va, uint64_t kc_va, uint64_t vc_va, uint64_t Out_va,
                             uint32_t pos0, uint32_t kv_dim, uint32_t n_heads, uint32_t kv_mul,
                             float inv_sqrt_hd, uint32_t B, bool barrier)
    {
        uint32_t inv_bits = 0;
        memcpy(&inv_bits, &inv_sqrt_hd, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_gqa_batch_va;
        d.rsrc1 = (6u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 56 VGPR, 24 SGPR */
        d.rsrc2 = (14u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_heads;
        d.grid_y = B;
        d.grid_z = 1u;
        d.num_user_sgprs = 14u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)Q_va;
        d.user_sgprs[1] = (uint32_t)(Q_va >> 32);
        d.user_sgprs[2] = (uint32_t)kc_va;
        d.user_sgprs[3] = (uint32_t)(kc_va >> 32);
        d.user_sgprs[4] = (uint32_t)vc_va;
        d.user_sgprs[5] = (uint32_t)(vc_va >> 32);
        d.user_sgprs[6] = (uint32_t)Out_va;
        d.user_sgprs[7] = (uint32_t)(Out_va >> 32);
        d.user_sgprs[8] = pos0;
        d.user_sgprs[9] = kv_dim * 4u;
        d.user_sgprs[10] = kv_mul;
        d.user_sgprs[11] = inv_bits;
        d.user_sgprs[12] = n_heads * 512u;
        d.user_sgprs[13] = 0u;
        batch_push(d);
    }

    void rec_splitk_reduce_bias(uint64_t src_va, uint64_t dst_va, uint64_t bias_va, uint32_t M,
                                uint32_t split_k, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_reduce_bias_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = M / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 8u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)src_va;
        d.user_sgprs[1] = (uint32_t)(src_va >> 32);
        d.user_sgprs[2] = (uint32_t)dst_va;
        d.user_sgprs[3] = (uint32_t)(dst_va >> 32);
        d.user_sgprs[4] = (uint32_t)bias_va;
        d.user_sgprs[5] = (uint32_t)(bias_va >> 32);
        d.user_sgprs[6] = split_k;
        d.user_sgprs[7] = M * 4u;
        batch_push(d);
    }

    /* Multi-wave workgroup RMSNorm (1 wave per 128 floats, local_x = D/4, LDS = 128 B).
       flags bit0: write back xn to x_va; flags bit1: HC combine using inject_va. */
    void rec_rmsnorm_wg(uint64_t x_va_in, uint64_t partials_va, uint64_t w_va, uint64_t out_va,
                        uint64_t inject_va, uint32_t streams, uint32_t D, float eps,
                        uint32_t split_k, uint32_t stride_bytes, uint32_t flags, bool barrier)
    {
        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_rmsnorm_wg_va;
        d.rsrc1 = (6u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 56 VGPR, 24 SGPR */
        d.rsrc2 = (15u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  (1u << COMPUTE_PGM_RSRC2__LDS_SIZE__SHIFT); /* USER_SGPR=15, TGID_X=1, LDS_SIZE=1
                                                                 (512 B) */
        d.local_x = D / 4u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = streams;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 15u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)x_va_in;
        d.user_sgprs[1] = (uint32_t)(x_va_in >> 32);
        d.user_sgprs[2] = (uint32_t)partials_va;
        d.user_sgprs[3] = (uint32_t)(partials_va >> 32);
        d.user_sgprs[4] = (uint32_t)w_va;
        d.user_sgprs[5] = (uint32_t)(w_va >> 32);
        d.user_sgprs[6] = (uint32_t)out_va;
        d.user_sgprs[7] = (uint32_t)(out_va >> 32);
        d.user_sgprs[8] = (uint32_t)inject_va;
        d.user_sgprs[9] = (uint32_t)(inject_va >> 32);
        d.user_sgprs[10] = D;
        d.user_sgprs[11] = eps_bits;
        d.user_sgprs[12] = split_k;
        d.user_sgprs[13] = stride_bytes;
        d.user_sgprs[14] = flags;
        batch_push(d);
    }

    void rec_splitk_add_rmsnorm(uint64_t x_in_out, uint64_t partials_va, uint64_t w_va,
                                uint64_t out_va, uint32_t D, float eps, uint32_t split_k,
                                bool barrier)
    {
        if (D >= 128u && D <= 4096u && (D % 128u) == 0u) {
            rec_rmsnorm_wg(x_in_out, partials_va, w_va, out_va, 0ull, 1u, D, eps, split_k, D * 4u,
                           1u, barrier);
            return;
        }

        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_sk_add_rmsnorm_va;
        d.rsrc1 = (1u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;         /* VGPRS=16, SGPRS=24 */
        d.rsrc2 = (12u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT); /* USER_SGPR=12, TGID_X=0 */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = 1u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 12u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)x_in_out;
        d.user_sgprs[1] = (uint32_t)(x_in_out >> 32);
        d.user_sgprs[2] = (uint32_t)partials_va;
        d.user_sgprs[3] = (uint32_t)(partials_va >> 32);
        d.user_sgprs[4] = (uint32_t)w_va;
        d.user_sgprs[5] = (uint32_t)(w_va >> 32);
        d.user_sgprs[6] = (uint32_t)out_va;
        d.user_sgprs[7] = (uint32_t)(out_va >> 32);
        d.user_sgprs[8] = D;
        memcpy(&d.user_sgprs[9], &eps, 4);
        d.user_sgprs[10] = split_k;
        d.user_sgprs[11] = D * 4u;
        batch_push(d);
    }

    void rec_splitk_reduce(uint64_t src_va, uint64_t dst_va, uint32_t M, uint32_t split_k,
                           bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_reduce_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (6u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = M / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 6u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)src_va;
        d.user_sgprs[1] = (uint32_t)(src_va >> 32);
        d.user_sgprs[2] = (uint32_t)dst_va;
        d.user_sgprs[3] = (uint32_t)(dst_va >> 32);
        d.user_sgprs[4] = split_k;
        d.user_sgprs[5] = M * 4u;
        batch_push(d);
    }

    void rec_swiglu(uint64_t gate_va, uint64_t up_va, uint32_t n, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_swiglu_va;
        d.rsrc1 = COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (4u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 4u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)gate_va;
        d.user_sgprs[1] = (uint32_t)(gate_va >> 32);
        d.user_sgprs[2] = (uint32_t)up_va;
        d.user_sgprs[3] = (uint32_t)(up_va >> 32);
        batch_push(d);
    }

    void rec_add(uint64_t dst_va, uint64_t src_va, uint32_t n, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_add_va;
        d.rsrc1 = COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (4u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 4u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)dst_va;
        d.user_sgprs[1] = (uint32_t)(dst_va >> 32);
        d.user_sgprs[2] = (uint32_t)src_va;
        d.user_sgprs[3] = (uint32_t)(src_va >> 32);
        batch_push(d);
    }

    void rec_rmsnorm(uint64_t in_va, uint64_t w_va, uint64_t out_va, uint32_t n, float eps,
                     bool barrier)
    {
        if (n >= 128u && n <= 4096u && (n % 128u) == 0u) {
            rec_rmsnorm_wg(in_va, 0ull, w_va, out_va, 0ull, 1u, n, eps, 0u, 0u, 0u, barrier);
            return;
        }

        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_rmsnorm_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT);
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = 1u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 8u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)in_va;
        d.user_sgprs[1] = (uint32_t)(in_va >> 32);
        d.user_sgprs[2] = (uint32_t)w_va;
        d.user_sgprs[3] = (uint32_t)(w_va >> 32);
        d.user_sgprs[4] = (uint32_t)out_va;
        d.user_sgprs[5] = (uint32_t)(out_va >> 32);
        d.user_sgprs[6] = n;
        d.user_sgprs[7] = eps_bits;
        batch_push(d);
    }

    void rec_add_rmsnorm(uint64_t x_gpu, uint64_t y_gpu, uint64_t w_va, uint64_t out_va, uint32_t n,
                         float eps, bool barrier)
    {
        if (n >= 128u && n <= 4096u && (n % 128u) == 0u) {
            rec_rmsnorm_wg(x_gpu, y_gpu, w_va, out_va, 0ull, 1u, n, eps, 1u, n * 4u, 1u, barrier);
            return;
        }

        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_add_rmsnorm_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT);
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = 1u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 10u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)x_gpu;
        d.user_sgprs[1] = (uint32_t)(x_gpu >> 32);
        d.user_sgprs[2] = (uint32_t)y_gpu;
        d.user_sgprs[3] = (uint32_t)(y_gpu >> 32);
        d.user_sgprs[4] = (uint32_t)w_va;
        d.user_sgprs[5] = (uint32_t)(w_va >> 32);
        d.user_sgprs[6] = (uint32_t)out_va;
        d.user_sgprs[7] = (uint32_t)(out_va >> 32);
        d.user_sgprs[8] = n;
        d.user_sgprs[9] = eps_bits;
        batch_push(d);
    }

    void rec_rope_neox(uint64_t in_va, uint64_t out_va, uint64_t cos_va, uint64_t sin_va,
                       uint32_t n_heads, uint32_t head_dim, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_rope_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_heads;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 10u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)in_va;
        d.user_sgprs[1] = (uint32_t)(in_va >> 32);
        d.user_sgprs[2] = (uint32_t)out_va;
        d.user_sgprs[3] = (uint32_t)(out_va >> 32);
        d.user_sgprs[4] = (uint32_t)cos_va;
        d.user_sgprs[5] = (uint32_t)(cos_va >> 32);
        d.user_sgprs[6] = (uint32_t)sin_va;
        d.user_sgprs[7] = (uint32_t)(sin_va >> 32);
        d.user_sgprs[8] = head_dim * 4u;
        d.user_sgprs[9] = head_dim / 2u;
        batch_push(d);
    }

    void rec_flash_gqa(uint64_t q_gpu, uint64_t kc_va, uint64_t vc_va, uint64_t out_va,
                       uint32_t seq_len, uint32_t kv_dim, uint32_t n_kv_heads, uint32_t kv_mul,
                       float inv_sqrt_hd, bool barrier)
    {
        uint32_t isq_bits = 0;
        memcpy(&isq_bits, &inv_sqrt_hd, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_gqa_va;
        d.rsrc1 = (6u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 56 VGPR, 24 SGPR */
        d.rsrc2 = (12u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK; /* TGID_X + TGID_Y */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_kv_heads;
        d.grid_y = kv_mul;
        d.grid_z = 1u;
        d.num_user_sgprs = 12u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)q_gpu;
        d.user_sgprs[1] = (uint32_t)(q_gpu >> 32);
        d.user_sgprs[2] = (uint32_t)kc_va;
        d.user_sgprs[3] = (uint32_t)(kc_va >> 32);
        d.user_sgprs[4] = (uint32_t)vc_va;
        d.user_sgprs[5] = (uint32_t)(vc_va >> 32);
        d.user_sgprs[6] = (uint32_t)out_va;
        d.user_sgprs[7] = (uint32_t)(out_va >> 32);
        d.user_sgprs[8] = seq_len;
        d.user_sgprs[9] = kv_dim * 4u;
        d.user_sgprs[10] = kv_mul;
        d.user_sgprs[11] = isq_bits;
        batch_push(d);
    }

    /* 2-Stage 128-WG Parallel Argmax: ~80x faster than 1-WG scan (~30 us vs ~2.5 ms!) */
    void rec_argmax(uint64_t logits_va, uint64_t out_page_va, uint32_t v_pad, bool barrier)
    {
        uint64_t tv_va = out_page_va + 0x100ull;
        uint64_t ti_va = out_page_va + 0x400ull;
        PetraGpuDispatchAbi d1 = {};
        d1.shader_va = shader_argmax_p1_va;
        d1.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                   COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                   COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d1.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d1.local_x = 32u;
        d1.local_y = 1u;
        d1.local_z = 1u;
        d1.grid_x = 128u;
        d1.grid_y = 1u;
        d1.grid_z = 1u;
        d1.num_user_sgprs = 8u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d1.user_sgprs[0] = (uint32_t)logits_va;
        d1.user_sgprs[1] = (uint32_t)(logits_va >> 32);
        d1.user_sgprs[2] = (uint32_t)tv_va;
        d1.user_sgprs[3] = (uint32_t)(tv_va >> 32);
        d1.user_sgprs[4] = (uint32_t)ti_va;
        d1.user_sgprs[5] = (uint32_t)(ti_va >> 32);
        d1.user_sgprs[6] = v_pad;
        d1.user_sgprs[7] = 4096u;
        batch_push(d1);

        PetraGpuDispatchAbi d2 = {};
        d2.shader_va = shader_argmax_p2_va;
        d2.rsrc1 = (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | COMPUTE_PGM_RSRC1__WGP_MODE_MASK |
                   COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK | COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d2.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT);
        d2.local_x = 32u;
        d2.local_y = 1u;
        d2.local_z = 1u;
        d2.grid_x = 1u;
        d2.grid_y = 1u;
        d2.grid_z = 1u;
        d2.num_user_sgprs = 8u | PETRAGPU_DISPATCH_BARRIER;
        d2.user_sgprs[0] = (uint32_t)tv_va;
        d2.user_sgprs[1] = (uint32_t)(tv_va >> 32);
        d2.user_sgprs[2] = (uint32_t)ti_va;
        d2.user_sgprs[3] = (uint32_t)(ti_va >> 32);
        d2.user_sgprs[4] = (uint32_t)out_page_va;
        d2.user_sgprs[5] = (uint32_t)(out_page_va >> 32);
        d2.user_sgprs[6] = 128u;
        d2.user_sgprs[7] = 0u;
        batch_push(d2);
    }

    /* Greedy LM head in 2 dispatches: q8/q6_bf16_gemv_x4_argmax writes one (value, index) pair per
       wave of 32 rows into lm_pairs_va (values [Mp/32], then indices [Mp/32]), then
       argmax_pairs_f32 (one workgroup of 32 waves) writes the index to out_page_va[0]. Rows
       mat.M..Mp-1 are excluded. The result equals rec_gemv + rec_argmax over rows 0..mat.M-1
       (largest value, lowest index among equal values; checked in tools/rdna2_asm.py and in
       selftest_kernels). Records nothing and returns false when mat has no argmax variant. */
    static bool lm_argmax_supported(const GpuMatrix &mat)
    {
        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        return (mat.qtype == GPU_QT_Q8_BF16 || mat.qtype == GPU_QT_Q6_BF16) && Mp % 32u == 0u &&
               Mp / 32u <= LM_PAIRS_MAX && mat.M <= Mp;
    }

    bool rec_lm_head_argmax(const GpuMatrix &mat, uint64_t x_gpu, uint64_t out_page_va,
                            bool barrier)
    {
        if (!lm_argmax_supported(mat)) {
            return false;
        }

        uint32_t Mp = mat.M_pad ? mat.M_pad : mat.M;
        uint32_t nb = mat.K / 32u, n_waves = Mp / 32u;
        bool q6 = (mat.qtype == GPU_QT_Q6_BF16);
        PetraGpuDispatchAbi d = {};
        d.shader_va = q6 ? shader_q6_bf16_am_va : shader_q8_bf16_am_va;
        d.rsrc1 = gemv_rsrc1_for(mat.qtype);
        d.rsrc2 = (11u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                  COMPUTE_PGM_RSRC2__TGID_X_EN_MASK; /* USER_SGPR=11, TGID_X=1 */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_waves;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 11u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)mat.qs4_va;
        d.user_sgprs[1] = (uint32_t)(mat.qs4_va >> 32);
        d.user_sgprs[2] = (uint32_t)mat.sc_va;
        d.user_sgprs[3] = (uint32_t)(mat.sc_va >> 32);
        d.user_sgprs[4] = (uint32_t)x_gpu;
        d.user_sgprs[5] = (uint32_t)(x_gpu >> 32);
        d.user_sgprs[6] = (uint32_t)lm_pairs_va;
        d.user_sgprs[7] = (uint32_t)(lm_pairs_va >> 32);
        d.user_sgprs[8] = nb;
        d.user_sgprs[9] = Mp * 4u;
        d.user_sgprs[10] = mat.M;
        batch_push(d);
        gpu_bytes_read += (uint64_t)Mp * nb * (q6 ? 28ull : 36ull);

        rec_argmax_pairs(n_waves, out_page_va);
        return true;
    }

    /* argmax_pairs_f32 over the n pairs in lm_pairs_va (values [n], then indices [n]). */
    void rec_argmax_pairs(uint32_t n, uint64_t out_page_va)
    {
        uint64_t idx_va = lm_pairs_va + (uint64_t)n * 4ull;
        PetraGpuDispatchAbi f = {};
        f.shader_va = shader_argmax_pairs_va;
        f.rsrc1 = (3u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 32 VGPR, 16 SGPR */
        f.rsrc2 =
            (7u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
            (1u
             << COMPUTE_PGM_RSRC2__LDS_SIZE__SHIFT); /* USER_SGPR=7, TGID_X=0, LDS_SIZE=1 (512 B) */
        f.local_x = 32u * LM_PAIRS_WAVES;
        f.local_y = 1u;
        f.local_z = 1u;
        f.grid_x = 1u;
        f.grid_y = 1u;
        f.grid_z = 1u;
        f.num_user_sgprs = 7u | PETRAGPU_DISPATCH_BARRIER;
        f.user_sgprs[0] = (uint32_t)lm_pairs_va;
        f.user_sgprs[1] = (uint32_t)(lm_pairs_va >> 32);
        f.user_sgprs[2] = (uint32_t)idx_va;
        f.user_sgprs[3] = (uint32_t)(idx_va >> 32);
        f.user_sgprs[4] = (uint32_t)out_page_va;
        f.user_sgprs[5] = (uint32_t)(out_page_va >> 32);
        f.user_sgprs[6] = n;
        batch_push(f);
    }

    void rec_gdn_conv_silu(uint64_t conv_state_va, uint64_t conv_w_va, uint64_t qkv_in_va,
                           uint64_t conv_out_va, uint32_t conv_dim, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_gdn_conv_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (9u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = conv_dim / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 9u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)conv_state_va;
        d.user_sgprs[1] = (uint32_t)(conv_state_va >> 32);
        d.user_sgprs[2] = (uint32_t)conv_w_va;
        d.user_sgprs[3] = (uint32_t)(conv_w_va >> 32);
        d.user_sgprs[4] = (uint32_t)qkv_in_va;
        d.user_sgprs[5] = (uint32_t)(qkv_in_va >> 32);
        d.user_sgprs[6] = (uint32_t)conv_out_va;
        d.user_sgprs[7] = (uint32_t)(conv_out_va >> 32);
        d.user_sgprs[8] = conv_dim * 4u;
        batch_push(d);
    }

    void rec_gdn_step(uint64_t ssm_state_va, uint64_t conv_out_va, uint64_t ba_va, uint64_t meta_va,
                      uint64_t out_va, uint32_t H_k, uint32_t H_v, uint32_t key_dim, float eps,
                      float q_scale, bool barrier)
    {
        uint32_t eps_bits = 0, qs_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        memcpy(&qs_bits, &q_scale, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_gdn_step_va;
        d.rsrc1 = (6u << 0) | (5u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 56 VGPR, 48 SGPR */
        d.rsrc2 = (15u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = H_v * 8u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 15u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)ssm_state_va;
        d.user_sgprs[1] = (uint32_t)(ssm_state_va >> 32);
        d.user_sgprs[2] = (uint32_t)conv_out_va;
        d.user_sgprs[3] = (uint32_t)(conv_out_va >> 32);
        d.user_sgprs[4] = (uint32_t)ba_va;
        d.user_sgprs[5] = (uint32_t)(ba_va >> 32);
        d.user_sgprs[6] = (uint32_t)meta_va;
        d.user_sgprs[7] = (uint32_t)(meta_va >> 32);
        d.user_sgprs[8] = (uint32_t)out_va;
        d.user_sgprs[9] = (uint32_t)(out_va >> 32);
        d.user_sgprs[10] = H_k - 1u;
        d.user_sgprs[11] = H_v * 4u;
        d.user_sgprs[12] = key_dim * 4u;
        d.user_sgprs[13] = eps_bits;
        d.user_sgprs[14] = qs_bits;
        batch_push(d);
    }

    void rec_gdn_norm_gate(uint64_t out_va, uint64_t norm_va, uint64_t z_va, uint32_t H_v,
                           float eps, bool barrier)
    {
        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_gdn_norm_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (7u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = H_v;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 7u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)out_va;
        d.user_sgprs[1] = (uint32_t)(out_va >> 32);
        d.user_sgprs[2] = (uint32_t)norm_va;
        d.user_sgprs[3] = (uint32_t)(norm_va >> 32);
        d.user_sgprs[4] = (uint32_t)z_va;
        d.user_sgprs[5] = (uint32_t)(z_va >> 32);
        d.user_sgprs[6] = eps_bits;
        batch_push(d);
    }

    void rec_hc_silu_scale(uint64_t lo_va, uint32_t lr, uint32_t di_rows_pad, float inv_hc,
                           bool barrier)
    {
        uint32_t ihc_bits = 0;
        memcpy(&ihc_bits, &inv_hc, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_hc_silu_va;
        d.rsrc1 = COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
        d.rsrc2 = (4u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = di_rows_pad / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 4u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)lo_va;
        d.user_sgprs[1] = (uint32_t)(lo_va >> 32);
        d.user_sgprs[2] = lr;
        d.user_sgprs[3] = ihc_bits;
        batch_push(d);
    }

    void rec_hc_collapse(uint64_t xn_va, uint64_t gate_va, uint64_t out_va, uint32_t hc, uint32_t D,
                         float inv_hc, bool barrier)
    {
        uint32_t ihc_bits = 0;
        memcpy(&ihc_bits, &inv_hc, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_hc_collapse_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (9u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = D / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 9u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)xn_va;
        d.user_sgprs[1] = (uint32_t)(xn_va >> 32);
        d.user_sgprs[2] = (uint32_t)gate_va;
        d.user_sgprs[3] = (uint32_t)(gate_va >> 32);
        d.user_sgprs[4] = (uint32_t)out_va;
        d.user_sgprs[5] = (uint32_t)(out_va >> 32);
        d.user_sgprs[6] = hc;
        d.user_sgprs[7] = D * 4u;
        d.user_sgprs[8] = ihc_bits;
        batch_push(d);
    }

    void rec_hc_combine(uint64_t rhc_va, uint64_t block_out_va, uint64_t inject_va, uint32_t hc,
                        uint32_t D, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_hc_combine_va;
        d.rsrc1 = (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | COMPUTE_PGM_RSRC1__WGP_MODE_MASK |
                  COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 8 VGPR, 24 SGPR */
        d.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = D / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 8u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)rhc_va;
        d.user_sgprs[1] = (uint32_t)(rhc_va >> 32);
        d.user_sgprs[2] = (uint32_t)block_out_va;
        d.user_sgprs[3] = (uint32_t)(block_out_va >> 32);
        d.user_sgprs[4] = (uint32_t)inject_va;
        d.user_sgprs[5] = (uint32_t)(inject_va >> 32);
        d.user_sgprs[6] = hc;
        d.user_sgprs[7] = D * 4u;
        batch_push(d);
    }

    void rec_splitk_hc_silu_scale(uint64_t src_va, uint64_t dst_va, uint32_t split_k,
                                  uint32_t di_rows_pad, uint32_t lr, float inv_hc, bool barrier)
    {
        uint32_t ihc_bits = 0;
        memcpy(&ihc_bits, &inv_hc, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_sk_hc_silu_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                  COMPUTE_PGM_RSRC2__TGID_X_EN_MASK; /* USER_SGPR=8, TGID_X=1 */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = di_rows_pad / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 8u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)src_va;
        d.user_sgprs[1] = (uint32_t)(src_va >> 32);
        d.user_sgprs[2] = (uint32_t)dst_va;
        d.user_sgprs[3] = (uint32_t)(dst_va >> 32);
        d.user_sgprs[4] = split_k;
        d.user_sgprs[5] = di_rows_pad * 4u;
        d.user_sgprs[6] = lr;
        d.user_sgprs[7] = ihc_bits;
        batch_push(d);
    }

    void rec_hc_combine_rmsnorm(uint64_t rhc_va, uint64_t partials_va, uint64_t inject_va,
                                uint64_t norm_va, uint64_t out_xn_va, uint32_t hc, uint32_t D,
                                float eps, uint32_t split_k, uint32_t stride_bytes, bool barrier)
    {
        if (D >= 128u && D <= 4096u && (D % 128u) == 0u) {
            rec_rmsnorm_wg(rhc_va, partials_va, norm_va, out_xn_va, inject_va, hc, D, eps, split_k,
                           stride_bytes, 3u, barrier);
            return;
        }

        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_hc_comb_rms_va;
        d.rsrc1 = (2u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 24 VGPR, 24 SGPR */
        d.rsrc2 = (14u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                  COMPUTE_PGM_RSRC2__TGID_X_EN_MASK; /* USER_SGPR=14, TGID_X=1 */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = hc;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 14u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)rhc_va;
        d.user_sgprs[1] = (uint32_t)(rhc_va >> 32);
        d.user_sgprs[2] = (uint32_t)partials_va;
        d.user_sgprs[3] = (uint32_t)(partials_va >> 32);
        d.user_sgprs[4] = (uint32_t)inject_va;
        d.user_sgprs[5] = (uint32_t)(inject_va >> 32);
        d.user_sgprs[6] = (uint32_t)norm_va;
        d.user_sgprs[7] = (uint32_t)(norm_va >> 32);
        d.user_sgprs[8] = (uint32_t)out_xn_va;
        d.user_sgprs[9] = (uint32_t)(out_xn_va >> 32);
        d.user_sgprs[10] = D;
        d.user_sgprs[11] = eps_bits;
        d.user_sgprs[12] = split_k;
        d.user_sgprs[13] = stride_bytes;
        batch_push(d);
    }

    /* Record full Qwen4-Exp Hyper-Connection mix into batch:
       res_hc_va -> hc_xn_va -> hc_lo_va (inject stays at hc_lo_va + lr*4) -> y1_va (gate) ->
       out_va. Fuses preceding splitk_reduce + hc_combine + 4x rmsnorm and fuses g_di splitk_reduce
       + hc_silu_scale. */
    void rec_hc_mix_gpu(uint64_t rhc_va, uint64_t norm_va, const GpuMatrix &g_di,
                        const GpuMatrix &g_up, uint64_t out_va, uint32_t hc, uint32_t D,
                        uint32_t lr, float eps, bool barrier_first, uint64_t comb_block_va = 0,
                        uint64_t comb_inj_va = 0, uint32_t comb_sk = 1u, uint32_t comb_stride = 0u)
    {
        float inv_hc = 1.0f / (float)hc;

        if (comb_block_va != 0 && (D % 128u) == 0u) {
            rec_hc_combine_rmsnorm(rhc_va, comb_block_va, comb_inj_va, norm_va, hc_xn_va, hc, D,
                                   eps, comb_sk, comb_stride ? comb_stride : (D * 4u),
                                   barrier_first);
        } else {
            if (comb_block_va != 0) {
                uint64_t bva = comb_block_va;

                if (comb_sk > 1u) {
                    rec_splitk_reduce(comb_block_va, q_va, comb_stride ? (comb_stride / 4u) : D,
                                      comb_sk, barrier_first);
                    barrier_first = true;
                    bva = q_va;
                }

                rec_hc_combine(rhc_va, bva, comb_inj_va, hc, D, barrier_first);
                barrier_first = true;
            }

            if (D >= 128u && D <= 4096u && (D % 128u) == 0u) {
                rec_rmsnorm_wg(rhc_va, 0ull, norm_va, hc_xn_va, 0ull, hc, D, eps, 0u, 0u, 0u,
                               barrier_first);
            } else {
                for (uint32_t s = 0; s < hc; s++) {
                    uint64_t off = (uint64_t)s * D * 4ull;
                    rec_rmsnorm(rhc_va + off, norm_va + off, hc_xn_va + off, D, eps,
                                barrier_first && (s == 0u));
                }
            }
        }

        uint32_t Mp_di = g_di.M_pad ? g_di.M_pad : g_di.M;

        uint32_t sk_di = choose_split_k(Mp_di, g_di.K / 32u, g_di.qtype);
        if (sk_di > 1u) {
            rec_gemv(g_di, hc_xn_va, y0_va, sk_di, true);
            rec_splitk_hc_silu_scale(y0_va, hc_lo_va, sk_di, Mp_di, lr, inv_hc, true);
        } else {
            rec_gemv(g_di, hc_xn_va, hc_lo_va, 1u, true);
            rec_hc_silu_scale(hc_lo_va, lr, Mp_di, inv_hc, true);
        }

        uint32_t Mp_up = g_up.M_pad ? g_up.M_pad : g_up.M;

        uint32_t sk_up = choose_split_k(Mp_up, g_up.K / 32u, g_up.qtype);
        if (sk_up > 1u) {
            rec_gemv(g_up, hc_lo_va, y0_va, sk_up, true);
            rec_splitk_reduce(y0_va, y1_va, Mp_up, sk_up, true);
        } else {
            rec_gemv(g_up, hc_lo_va, y1_va, 1u, true);
        }

        rec_hc_collapse(hc_xn_va, y1_va, out_va, hc, D, inv_hc, true);
    }

    void rec_moe_reduce(uint64_t outs_va, uint64_t wts_va, uint64_t out_dst_va, uint32_t count,
                        uint32_t D_pad, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_moe_reduce_va;
        d.rsrc1 = (1u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 16 VGPR, 24 SGPR */
        d.rsrc2 = (8u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK;
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = D_pad / 32u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 8u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)outs_va;
        d.user_sgprs[1] = (uint32_t)(outs_va >> 32);
        d.user_sgprs[2] = (uint32_t)wts_va;
        d.user_sgprs[3] = (uint32_t)(wts_va >> 32);
        d.user_sgprs[4] = (uint32_t)out_dst_va;
        d.user_sgprs[5] = (uint32_t)(out_dst_va >> 32);
        d.user_sgprs[6] = count;
        d.user_sgprs[7] = D_pad * 4u;
        batch_push(d);
    }

    /* Record all Top-K VRAM MoE experts + optional shared expert + weighted GPU reduction into
       the caller's active batch WITHOUT flushing (allows chaining directly into the next layer). */
    bool rec_moe_batch_vram(const GpuMatrix *const *gates, const GpuMatrix *const *ups,
                            const GpuMatrix *const *downs, uint32_t count, uint64_t xb_gpu,
                            uint64_t wts_gpu, uint64_t out_dst_va, bool barrier_first)
    {
        if (!count || gpu_err) {
            return false;
        }

        uint32_t D_out = downs[0]->M;

        uint32_t D_pad = downs[0]->M_pad ? downs[0]->M_pad : D_out;
        if ((D_pad % 32u) != 0u || count > 16u || ((uint64_t)D_pad * 4ull > 65536ull) ||
            ((uint64_t)count * D_pad * 4ull > 256ull * 1024ull)) {
            return false;
        }

        uint64_t tot_ff_bytes = 0, tot_sk_bytes = 0;
        uint32_t sks[16] = {};
        uint64_t ff_off[16] = {}, sk_off[16] = {};
        bool enough_wgs_no_sk = ((uint64_t)count * (D_pad / 32u) >= 256ull);
        for (uint32_t i = 0; i < count; i++) {
            uint32_t Fp = gates[i]->M_pad ? gates[i]->M_pad : gates[i]->M;
            ff_off[i] = tot_ff_bytes;
            tot_ff_bytes += ((uint64_t)Fp * 4ull + 255ull) & ~255ull;
            sks[i] =
                enough_wgs_no_sk ? 1u : choose_split_k(D_pad, downs[i]->K / 32u, downs[i]->qtype);
            sk_off[i] = tot_sk_bytes;
            tot_sk_bytes += ((uint64_t)sks[i] * D_pad * 4ull + 255ull) & ~255ull;
        }

        if (tot_ff_bytes > 512ull * 1024ull || tot_sk_bytes > 512ull * 1024ull) {
            return false;
        }

        for (uint32_t i = 0; i < count; i++) {
            rec_gemv(*gates[i], xb_gpu, y0_va + ff_off[i], 1u, barrier_first && (i == 0u));
            rec_gemv(*ups[i], xb_gpu, y1_va + ff_off[i], 1u, false);
        }
        rec_swiglu(y0_va, y1_va, (uint32_t)(tot_ff_bytes / 4ull), true);
        bool any_sk = false;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t dst =
                (sks[i] > 1u) ? (y1_va + sk_off[i]) : (y2_va + (uint64_t)i * D_pad * 4ull);
            rec_gemv(*downs[i], y0_va + ff_off[i], dst, sks[i], i == 0u);

            if (sks[i] > 1u) {
                any_sk = true;
            }
        }

        if (any_sk) {
            bool first = true;
            for (uint32_t i = 0; i < count; i++) {
                if (sks[i] > 1u) {
                    rec_splitk_reduce(y1_va + sk_off[i], y2_va + (uint64_t)i * D_pad * 4ull, D_pad,
                                      sks[i], first);
                    first = false;
                }
            }
        }

        rec_moe_reduce(y2_va, wts_gpu, out_dst_va, count, D_pad, true);
        return true;
    }

    /* Stage 21: 1-Wave32 GPU Top-K MoE Router (E <= 256, Kexp <= 16).
       shexp_flag: 0=none, 1=append 1.0f at wts[Kexp], 2=append sigmoid(logits[E]) at wts[Kexp]. */
    void rec_moe_topk_route(uint64_t logits_va, uint64_t out_idx_va, uint64_t out_wts_va,
                            uint32_t E, uint32_t Kexp, uint32_t shexp_flag, bool barrier)
    {
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_moe_topk_va;
        d.rsrc1 = (1u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;        /* 16 VGPR, 16 SGPR */
        d.rsrc2 = (9u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT); /* USER_SGPR=9, TGID_X=0 */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = 1u;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 9u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)logits_va;
        d.user_sgprs[1] = (uint32_t)(logits_va >> 32);
        d.user_sgprs[2] = (uint32_t)out_idx_va;
        d.user_sgprs[3] = (uint32_t)(out_idx_va >> 32);
        d.user_sgprs[4] = (uint32_t)out_wts_va;
        d.user_sgprs[5] = (uint32_t)(out_wts_va >> 32);
        d.user_sgprs[6] = E;
        d.user_sgprs[7] = Kexp;
        d.user_sgprs[8] = shexp_flag;
        batch_push(d);
    }

    /* Stage 21: 2D Indirect IQ4_XS MoE gate/up GEMV across Kexp experts (grid_y = Kexp). */
    void rec_iq4_xs_moe_gemv(const GpuMoeStack &st, uint64_t x_gpu, uint64_t y_base_gpu,
                             uint64_t idx_va, uint32_t Kexp, bool barrier)
    {
        uint32_t Mp = st.M_pad ? st.M_pad : st.M;
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_iq4_moe_va;
        d.rsrc1 = (4u << 0) | (9u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 40 VGPR, 80 SGPR */
        d.rsrc2 = (16u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK; /* USER_SGPR=16, TGID_X|Y */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = Mp / 32u;
        d.grid_y = Kexp;
        d.grid_z = 1u;
        d.num_user_sgprs = 16u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)st.qs4_va;
        d.user_sgprs[1] = (uint32_t)(st.qs4_va >> 32);
        d.user_sgprs[2] = (uint32_t)st.sc_va;
        d.user_sgprs[3] = (uint32_t)(st.sc_va >> 32);
        d.user_sgprs[4] = (uint32_t)x_gpu;
        d.user_sgprs[5] = (uint32_t)(x_gpu >> 32);
        d.user_sgprs[6] = (uint32_t)y_base_gpu;
        d.user_sgprs[7] = (uint32_t)(y_base_gpu >> 32);
        d.user_sgprs[8] = (uint32_t)idx_va;
        d.user_sgprs[9] = (uint32_t)(idx_va >> 32);
        d.user_sgprs[10] = (uint32_t)iq4_lut_va;
        d.user_sgprs[11] = (uint32_t)(iq4_lut_va >> 32);
        d.user_sgprs[12] = st.K / 32u;
        d.user_sgprs[13] = Mp * 4u;
        d.user_sgprs[14] = st.qs_stride;
        d.user_sgprs[15] = st.sc_stride;
        batch_push(d);
        gpu_bytes_read += (uint64_t)Kexp * ((uint64_t)st.qs_stride + (uint64_t)st.sc_stride);
    }

    /* Stage 21: 2D Indirect Q4_K MoE down-projection GEMV across Kexp experts (grid_y = Kexp). */
    void rec_q4_k32_moe_gemv(const GpuMoeStack &st, uint64_t x_base_gpu, uint64_t y_base_gpu,
                             uint64_t idx_va, uint32_t Kexp, bool barrier)
    {
        uint32_t Mp = st.M_pad ? st.M_pad : st.M;
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_q4k_moe_va;
        d.rsrc1 = (2u << 0) | (9u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) | RSRC1_FP16_DENORM |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 24 VGPR, 80 SGPR */
        d.rsrc2 = (14u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) | COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                  COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK; /* USER_SGPR=14, TGID_X|Y */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = Mp / 32u;
        d.grid_y = Kexp;
        d.grid_z = 1u;
        d.num_user_sgprs = 14u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)st.qs4_va;
        d.user_sgprs[1] = (uint32_t)(st.qs4_va >> 32);
        d.user_sgprs[2] = (uint32_t)st.sc_va;
        d.user_sgprs[3] = (uint32_t)(st.sc_va >> 32);
        d.user_sgprs[4] = (uint32_t)x_base_gpu;
        d.user_sgprs[5] = (uint32_t)(x_base_gpu >> 32);
        d.user_sgprs[6] = (uint32_t)y_base_gpu;
        d.user_sgprs[7] = (uint32_t)(y_base_gpu >> 32);
        d.user_sgprs[8] = (uint32_t)idx_va;
        d.user_sgprs[9] = (uint32_t)(idx_va >> 32);
        d.user_sgprs[10] = st.K / 32u;
        d.user_sgprs[11] = Mp * 4u;
        d.user_sgprs[12] = st.qs_stride;
        d.user_sgprs[13] = st.sc_stride;
        batch_push(d);
        gpu_bytes_read += (uint64_t)Kexp * ((uint64_t)st.qs_stride + (uint64_t)st.sc_stride);
    }

    /* Stage 21: 100% GPU-resident MoE block (Top-K router + 2D indirect IQ4_XS gate/up + SwiGLU +
       2D indirect Q4_K down + optional shared expert + moe_reduce -> out_dst_va) with ZERO CPU
       sync! */
    bool rec_moe_indirect_vram(uint64_t logits_va, uint32_t E, uint32_t Kexp,
                               const GpuMoeStack &st_gate, const GpuMoeStack &st_up,
                               const GpuMoeStack &st_down, const GpuMatrix *sh_gate,
                               const GpuMatrix *sh_up, const GpuMatrix *sh_down,
                               uint32_t shexp_flag, uint64_t xb_gpu, uint64_t out_dst_va,
                               bool barrier_first)
    {
        if (gpu_err || !st_gate.valid() || !st_up.valid() || !st_down.valid()) {
            return false;
        }

        if (st_gate.qtype != GGML_IQ4_XS || st_up.qtype != GGML_IQ4_XS ||
            st_down.qtype != GGML_Q4_K) {
            return false;
        }

        if (E == 0u || E > 256u || Kexp == 0u || Kexp > 16u) {
            return false;
        }

        bool has_sh = (shexp_flag != 0u && sh_gate && sh_up && sh_down);
        uint32_t cnt = Kexp + (has_sh ? 1u : 0u);
        uint32_t exp_Fp = st_gate.M_pad ? st_gate.M_pad : st_gate.M;
        uint32_t sh_Fp = has_sh ? (sh_gate->M_pad ? sh_gate->M_pad : sh_gate->M) : 0u;

        uint32_t D_pad = st_down.M_pad ? st_down.M_pad : st_down.M;
        if (cnt > 16u || (exp_Fp % 32u) != 0u || (D_pad % 32u) != 0u) {
            return false;
        }

        if ((uint64_t)Kexp * exp_Fp * 4ull + (uint64_t)sh_Fp * 4ull > 512ull * 1024ull) {
            return false;
        }

        if ((uint64_t)cnt * D_pad * 4ull > 256ull * 1024ull) {
            return false;
        }

        if (st_down.K != exp_Fp) {
            return false;
        }

        uint64_t wts_va = gdn_ba_va;          /* +0x000: float[32] top_w[0..Kexp] */
        uint64_t idx_va = gdn_ba_va + 256ull; /* +0x100: uint32_t[Kexp] top_e */
        uint64_t sh_ff_off = (uint64_t)Kexp * exp_Fp * 4ull;

        rec_moe_topk_route(logits_va, idx_va, wts_va, E, Kexp, has_sh ? shexp_flag : 0u,
                           barrier_first);
        rec_iq4_xs_moe_gemv(st_gate, xb_gpu, y0_va, idx_va, Kexp, true);
        rec_iq4_xs_moe_gemv(st_up, xb_gpu, y1_va, idx_va, Kexp, false);

        if (has_sh) {
            rec_gemv(*sh_gate, xb_gpu, y0_va + sh_ff_off, 1u, false);
            rec_gemv(*sh_up, xb_gpu, y1_va + sh_ff_off, 1u, false);
        }

        rec_swiglu(y0_va, y1_va, Kexp * exp_Fp + sh_Fp, true);
        rec_q4_k32_moe_gemv(st_down, y0_va, y2_va, idx_va, Kexp, true);

        if (has_sh) {
            rec_gemv(*sh_down, y0_va + sh_ff_off, y2_va + (uint64_t)Kexp * D_pad * 4ull, 1u, false);
        }

        rec_moe_reduce(y2_va, wts_va, out_dst_va, cnt, D_pad, true);
        return true;
    }

    /* Stage 21: Launch cached VRAM experts + shared expert asynchronously directly on xb_va ->
       dst_va (zero xb H2D upload, zero expert D2H download; caller fuses dst_va on GPU in next
       batch). */
    bool start_moe_vram_reduce_async(const GpuMatrix *const *gates, const GpuMatrix *const *ups,
                                     const GpuMatrix *const *downs, const float *wts,
                                     uint32_t count, uint64_t xb_gpu, uint64_t dst_va,
                                     uint64_t &fence_out)
    {
        fence_out = 0;

        if (!count || count > 16u || gpu_err) {
            return false;
        }

        double t0 = prof_now_ms();

        if (!upload_bytes(gdn_ba_va, wts, (uint64_t)count * 4ull)) {
            return false;
        }

        gpu_dma_ms += (prof_now_ms() - t0);
        batch_begin();

        if (!rec_moe_batch_vram(gates, ups, downs, count, xb_gpu, gdn_ba_va, dst_va, false)) {
            batch.clear();
            return false;
        }

        return batch_flush_async(fence_out);
    }

    void rec_qsa_qk_norm_rope_kv_bf16(uint64_t q_full_va, uint64_t k_in_va, uint64_t qk_norm_va,
                                      uint64_t rope_cs_pos_va, uint64_t k_cache_pos_va,
                                      uint64_t v_cache_pos_va, uint32_t n_heads,
                                      uint32_t n_kv_heads, float eps, bool barrier)
    {
        uint32_t eps_bits = 0;
        memcpy(&eps_bits, &eps, 4);
        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_qsa_prep_va;
        d.rsrc1 = (2u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 24 VGPR, 24 SGPR */
        d.rsrc2 = (15u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                  COMPUTE_PGM_RSRC2__TGID_X_EN_MASK; /* USER_SGPR=15, TGID_X=1 */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_heads + n_kv_heads;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 15u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)q_full_va;
        d.user_sgprs[1] = (uint32_t)(q_full_va >> 32);
        d.user_sgprs[2] = (uint32_t)k_in_va;
        d.user_sgprs[3] = (uint32_t)(k_in_va >> 32);
        d.user_sgprs[4] = (uint32_t)qk_norm_va;
        d.user_sgprs[5] = (uint32_t)(qk_norm_va >> 32);
        d.user_sgprs[6] = (uint32_t)rope_cs_pos_va;
        d.user_sgprs[7] = (uint32_t)(rope_cs_pos_va >> 32);
        d.user_sgprs[8] = (uint32_t)k_cache_pos_va;
        d.user_sgprs[9] = (uint32_t)(k_cache_pos_va >> 32);
        d.user_sgprs[10] = (uint32_t)v_cache_pos_va;
        d.user_sgprs[11] = (uint32_t)(v_cache_pos_va >> 32);
        d.user_sgprs[12] = n_heads;
        d.user_sgprs[13] = eps_bits;
        d.user_sgprs[14] = n_kv_heads * 1024u;
        batch_push(d);
    }

    void rec_qsa_flash_gqa_bf16_gate(uint64_t q_full_va, uint64_t k_cache_va, uint64_t v_cache_va,
                                     uint64_t xb_out_va, uint32_t seq_len, uint32_t kv_dim,
                                     uint32_t kv_mul_shift, float inv_sqrt_hd, uint32_t n_heads,
                                     bool barrier)
    {
        uint32_t isq_bits = 0;
        memcpy(&isq_bits, &inv_sqrt_hd, 4);

        /* Flash-decoding split over sequence when seq_len > 32 (y0_va = O_part, y1_va = {m,l}) */
        uint32_t n_splits = (seq_len > 32u) ? ((seq_len + 31u) / 32u) : 1u;
        if (n_splits > 32u) {
            n_splits = 32u;
        }

        bool can_split = (n_splits > 1u) &&
                         ((uint64_t)n_heads * n_splits * 1024ull <= 2048ull * 1024ull) &&
                         ((uint64_t)n_heads * n_splits * 8ull <= 512ull * 1024ull) &&
                         (q_full_va != y0_va) && (k_cache_va != y0_va) && (v_cache_va != y0_va) &&
                         (xb_out_va != y0_va) && (q_full_va != y1_va) && (k_cache_va != y1_va) &&
                         (v_cache_va != y1_va) && (xb_out_va != y1_va);
        if (can_split) {
            uint32_t chunk = (seq_len + n_splits - 1u) / n_splits;
            PetraGpuDispatchAbi d1 = {};
            d1.shader_va = shader_qsa_split_va;
            d1.rsrc1 = (5u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                       COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                       COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 48 VGPR, 24 SGPR */
            d1.rsrc2 = (16u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                       COMPUTE_PGM_RSRC2__TGID_X_EN_MASK |
                       COMPUTE_PGM_RSRC2__TGID_Y_EN_MASK; /* USER_SGPR=16, TGID_X|Y */
            d1.local_x = 32u;
            d1.local_y = 1u;
            d1.local_z = 1u;
            d1.grid_x = n_heads;
            d1.grid_y = n_splits;
            d1.grid_z = 1u;
            d1.num_user_sgprs = 16u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
            d1.user_sgprs[0] = (uint32_t)q_full_va;
            d1.user_sgprs[1] = (uint32_t)(q_full_va >> 32);
            d1.user_sgprs[2] = (uint32_t)k_cache_va;
            d1.user_sgprs[3] = (uint32_t)(k_cache_va >> 32);
            d1.user_sgprs[4] = (uint32_t)v_cache_va;
            d1.user_sgprs[5] = (uint32_t)(v_cache_va >> 32);
            d1.user_sgprs[6] = (uint32_t)y0_va;
            d1.user_sgprs[7] = (uint32_t)(y0_va >> 32);
            d1.user_sgprs[8] = (uint32_t)y1_va;
            d1.user_sgprs[9] = (uint32_t)(y1_va >> 32);
            d1.user_sgprs[10] = seq_len;
            d1.user_sgprs[11] = kv_dim * 2u;
            d1.user_sgprs[12] = kv_mul_shift;
            d1.user_sgprs[13] = isq_bits;
            d1.user_sgprs[14] = chunk;
            d1.user_sgprs[15] = n_splits;
            batch_push(d1);

            PetraGpuDispatchAbi d2 = {};
            d2.shader_va = shader_qsa_comb_va;
            d2.rsrc1 = (5u << 0) | (2u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                       COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                       COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 48 VGPR, 24 SGPR */
            d2.rsrc2 = (10u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                       COMPUTE_PGM_RSRC2__TGID_X_EN_MASK; /* USER_SGPR=10, TGID_X=1 */
            d2.local_x = 32u;
            d2.local_y = 1u;
            d2.local_z = 1u;
            d2.grid_x = n_heads;
            d2.grid_y = 1u;
            d2.grid_z = 1u;
            d2.num_user_sgprs = 10u | PETRAGPU_DISPATCH_BARRIER;
            d2.user_sgprs[0] = (uint32_t)q_full_va;
            d2.user_sgprs[1] = (uint32_t)(q_full_va >> 32);
            d2.user_sgprs[2] = (uint32_t)y0_va;
            d2.user_sgprs[3] = (uint32_t)(y0_va >> 32);
            d2.user_sgprs[4] = (uint32_t)y1_va;
            d2.user_sgprs[5] = (uint32_t)(y1_va >> 32);
            d2.user_sgprs[6] = (uint32_t)xb_out_va;
            d2.user_sgprs[7] = (uint32_t)(xb_out_va >> 32);
            d2.user_sgprs[8] = n_splits;
            d2.user_sgprs[9] = 0u;
            batch_push(d2);
            return;
        }

        PetraGpuDispatchAbi d = {};
        d.shader_va = shader_qsa_gqa_va;
        d.rsrc1 = (5u << 0) | (1u << COMPUTE_PGM_RSRC1__SGPRS__SHIFT) |
                  COMPUTE_PGM_RSRC1__WGP_MODE_MASK | COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                  COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK; /* 48 VGPR, 16 SGPR */
        d.rsrc2 = (12u << COMPUTE_PGM_RSRC2__USER_SGPR__SHIFT) |
                  COMPUTE_PGM_RSRC2__TGID_X_EN_MASK; /* USER_SGPR=12, TGID_X=1 */
        d.local_x = 32u;
        d.local_y = 1u;
        d.local_z = 1u;
        d.grid_x = n_heads;
        d.grid_y = 1u;
        d.grid_z = 1u;
        d.num_user_sgprs = 12u | (barrier ? PETRAGPU_DISPATCH_BARRIER : 0u);
        d.user_sgprs[0] = (uint32_t)q_full_va;
        d.user_sgprs[1] = (uint32_t)(q_full_va >> 32);
        d.user_sgprs[2] = (uint32_t)k_cache_va;
        d.user_sgprs[3] = (uint32_t)(k_cache_va >> 32);
        d.user_sgprs[4] = (uint32_t)v_cache_va;
        d.user_sgprs[5] = (uint32_t)(v_cache_va >> 32);
        d.user_sgprs[6] = (uint32_t)xb_out_va;
        d.user_sgprs[7] = (uint32_t)(xb_out_va >> 32);
        d.user_sgprs[8] = seq_len;
        d.user_sgprs[9] = kv_dim * 2u;
        d.user_sgprs[10] = kv_mul_shift;
        d.user_sgprs[11] = isq_bits;
        batch_push(d);
    }

    /* ---------------- --verify kernel self-test ----------------
       Each kernel runs on synthetic data written directly in its GPU layout (the layouts produced
       by the upload_*_matrix functions). The CPU reference decodes the same layout in double
       precision. Error measure: max over outputs of |gpu - ref| / (sum of |terms| + 1e-30), so a
       kernel that reads a wrong or stale operand gives an error near 1 and FP32 rounding gives
       about 1e-6. Uses the y0, y1 and y2 scratch buffers: call only when no token is in flight. */
    static uint32_t st_rand(uint32_t &s)
    {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
    static float st_unif(uint32_t &s, float lo, float hi)
    {
        return lo + (hi - lo) * (float)(st_rand(s) >> 8) * (1.0f / 16777216.0f);
    }

    /* Weight (m, b*32 + k) of a GEMV matrix in GPU layout. */
    static double st_gemv_weight(uint32_t qtype, const uint32_t *qs, const uint32_t *sc,
                                 uint32_t Mp, uint32_t m, uint32_t b, uint32_t k)
    {
        if (qtype == GGML_Q8_0 || qtype == GPU_QT_Q8_BF16) {
            uint32_t h = k >> 4;
            uint32_t wd = qs[((size_t)(b * 2u + h) * Mp + m) * 4u + ((k & 15u) >> 2)];
            double q = (double)(int8_t)(uint8_t)(wd >> ((k & 3u) * 8u));

            if (qtype == GGML_Q8_0) {
                uint32_t s = sc[(size_t)(b >> 1) * Mp + m];
                return (double)fp16_to_f32((uint16_t)((b & 1u) ? (s >> 16) : (s & 0xFFFFu))) * q;
            }

            uint32_t s = sc[(size_t)b * Mp + m];
            return (double)bf16_to_f32((uint16_t)(h ? (s >> 16) : (s & 0xFFFFu))) * q;
        }

        uint32_t wd = qs[((size_t)b * Mp + m) * 4u + (k >> 3)];
        uint32_t q4 = (wd >> ((k & 7u) * 4u)) & 0xFu;

        if (qtype == GGML_Q4_K || qtype == GGML_Q5_K) {
            uint32_t s, qh = 0;

            if (qtype == GGML_Q4_K) {
                s = sc[(size_t)b * Mp + m];
            } else {
                qh = sc[((size_t)b * Mp + m) * 2u];
                s = sc[((size_t)b * Mp + m) * 2u + 1u];
            }

            double q = (double)(q4 | (((qh >> k) & 1u) << 4));
            return (double)bf16_to_f32((uint16_t)(s & 0xFFFFu)) * q +
                   (double)bf16_to_f32((uint16_t)(s >> 16));
        }

        if (qtype == GGML_IQ4_XS) {
            uint32_t s = sc[(size_t)(b >> 1) * Mp + m];
            return (double)bf16_to_f32((uint16_t)((b & 1u) ? (s >> 16) : (s & 0xFFFFu))) *
                   (double)kvalues_iq4nl[q4];
        }

        /* GGML_Q6_K: per block and 32-row group, 64 dwords {qh0, qh1} per row then 32 dwords
         * {sc0|sc1} */
        size_t base = (size_t)b * Mp * 3u + (size_t)(m >> 5) * 96u;
        uint32_t ln = m & 31u;
        uint32_t qh = sc[base + ln * 2u + (k >> 4)];
        uint32_t s = sc[base + 64u + ln];
        double d = (double)bf16_to_f32((uint16_t)((k < 16u) ? (s & 0xFFFFu) : (s >> 16)));
        return d * ((double)(q4 | (((qh >> ((k & 15u) * 2u)) & 3u) << 4)) - 32.0);
    }

    /* Returns the error measure, or -1.0 when the GPU path failed. */
    double selftest_gemv(uint32_t qtype, uint32_t Mp, uint32_t nb, uint32_t &seed)
    {
        uint32_t nbp = (nb + 1u) / 2u;
        size_t qs_words = (size_t)nb * Mp * (size_t)(gpu_qs_bpb(qtype) / 4u);
        size_t sc_words = (qtype == GGML_Q8_0 || qtype == GGML_IQ4_XS) ? (size_t)nbp * Mp
                          : (qtype == GGML_Q5_K)                       ? (size_t)nb * Mp * 2u
                          : (qtype == GGML_Q6_K)                       ? (size_t)nb * Mp * 3u
                                                                       : (size_t)nb * Mp;

        uint64_t sc_off = ((uint64_t)qs_words * 4ull + 255ull) & ~255ull;
        if (sc_off + (uint64_t)sc_words * 4ull > 2048ull * 1024ull ||
            (uint64_t)nb * 128ull > 512ull * 1024ull) {
            return -1.0;
        }

        std::vector<uint32_t> qs(qs_words), sc(sc_words);
        std::vector<float> x((size_t)nb * 32u), y(Mp, 0.0f);
        for (auto &w : qs) {
            w = st_rand(seed);
        }
        for (size_t i = 0; i < sc_words; i++) {
            uint32_t lo, hi;

            if (qtype == GGML_Q8_0) {
                lo = f32_to_fp16(st_unif(seed, 0.005f, 0.08f));
                hi = f32_to_fp16(st_unif(seed, 0.005f, 0.08f));
            } else if (qtype == GGML_Q4_K || qtype == GGML_Q5_K) {
                lo = f32_to_bf16(st_unif(seed, 0.01f, 0.2f));
                hi = f32_to_bf16(-st_unif(seed, 0.0f, 0.3f));
            } else {
                lo = f32_to_bf16(st_unif(seed, -0.1f, 0.1f));
                hi = f32_to_bf16(st_unif(seed, -0.1f, 0.1f));
            }

            bool qh_word =
                (qtype == GGML_Q5_K && (i & 1u) == 0u) || (qtype == GGML_Q6_K && (i % 96u) < 64u);
            sc[i] = qh_word ? st_rand(seed) : (lo | (hi << 16));
        }
        for (auto &v : x) {
            v = st_unif(seed, -1.0f, 1.0f);
        }

        GpuMatrix mat;
        mat.M = Mp;
        mat.M_pad = Mp;
        mat.K = nb * 32u;
        mat.qtype = qtype;
        mat.qs4_va = y0_va;

        mat.sc_va = y0_va + sc_off;
        if (!upload_bytes(mat.qs4_va, qs.data(), (uint64_t)qs_words * 4ull) ||
            !upload_bytes(mat.sc_va, sc.data(), (uint64_t)sc_words * 4ull) ||
            !upload_bytes(y1_va, x.data(), (uint64_t)x.size() * 4ull)) {
            return -1.0;
        }

        batch_begin();
        rec_gemv(mat, y1_va, y2_va, 1u, false);

        if (!batch_flush_and_wait() || !download_bytes(y.data(), y2_va, (uint64_t)Mp * 4ull)) {
            return -1.0;
        }

        double worst = 0.0;
        for (uint32_t m = 0; m < Mp; m++) {
            double ref = 0.0, mag = 0.0;
            for (uint32_t b = 0; b < nb; b++) {
                for (uint32_t k = 0; k < 32u; k++) {
                    double t = st_gemv_weight(qtype, qs.data(), sc.data(), Mp, m, b, k) *
                               (double)x[(size_t)b * 32u + k];
                    ref += t;
                    mag += fabs(t);
                }
            }

            double e = fabs((double)y[m] - ref) / (mag + 1e-30);
            if (!(e <= 1e30)) {
                e = 1e30; /* NaN or Inf from the GPU */
            }

            if (e > worst) {
                worst = e;
            }
        }
        return worst;
    }

    /* Verify 4-token-per-weight-load batched GEMM (B tokens, mult of 4) on GPU layout vs double
     * reference. */
    double selftest_gemm4(uint32_t qtype, uint32_t Mp, uint32_t nb, uint32_t B, uint32_t &seed)
    {
        uint32_t nbp = (nb + 1u) / 2u;
        size_t qs_words = (size_t)nb * Mp * (size_t)(gpu_qs_bpb(qtype) / 4u);
        size_t sc_words = (qtype == GGML_Q8_0 || qtype == GGML_IQ4_XS) ? (size_t)nbp * Mp
                          : (qtype == GGML_Q5_K)                       ? (size_t)nb * Mp * 2u
                          : (qtype == GGML_Q6_K)                       ? (size_t)nb * Mp * 3u
                                                                       : (size_t)nb * Mp;

        uint64_t sc_off = ((uint64_t)qs_words * 4ull + 255ull) & ~255ull;
        if (sc_off + (uint64_t)sc_words * 4ull > 2048ull * 1024ull ||
            (uint64_t)B * nb * 128ull > 512ull * 1024ull ||
            (uint64_t)B * Mp * 4ull > 256ull * 1024ull) {
            return -1.0;
        }

        std::vector<uint32_t> qs(qs_words), sc(sc_words);
        std::vector<float> X((size_t)B * nb * 32u), Y((size_t)B * Mp, 0.0f);
        for (auto &w : qs) {
            w = st_rand(seed);
        }
        for (size_t i = 0; i < sc_words; i++) {
            uint32_t lo, hi;

            if (qtype == GGML_Q8_0) {
                lo = f32_to_fp16(st_unif(seed, 0.005f, 0.08f));
                hi = f32_to_fp16(st_unif(seed, 0.005f, 0.08f));
            } else if (qtype == GGML_Q4_K || qtype == GGML_Q5_K) {
                lo = f32_to_bf16(st_unif(seed, 0.01f, 0.2f));
                hi = f32_to_bf16(-st_unif(seed, 0.0f, 0.3f));
            } else {
                lo = f32_to_bf16(st_unif(seed, -0.1f, 0.1f));
                hi = f32_to_bf16(st_unif(seed, -0.1f, 0.1f));
            }

            bool qh_word =
                (qtype == GGML_Q5_K && (i & 1u) == 0u) || (qtype == GGML_Q6_K && (i % 96u) < 64u);
            sc[i] = qh_word ? st_rand(seed) : (lo | (hi << 16));
        }
        for (auto &v : X) {
            v = st_unif(seed, -1.0f, 1.0f);
        }

        if (B >= 12u || B == 4u) {
            /* Test dot2 with FP16-representable inputs so tol=1e-4 checks exact kernel arithmetic
             */
            for (auto &v : X) {
                v = fp16_to_f32(f32_to_fp16(v));
            }
        }

        GpuMatrix mat;
        mat.M = Mp;
        mat.M_pad = Mp;
        mat.K = nb * 32u;
        mat.qtype = qtype;
        mat.qs4_va = y0_va;

        mat.sc_va = y0_va + sc_off;
        if (!upload_bytes(mat.qs4_va, qs.data(), (uint64_t)qs_words * 4ull) ||
            !upload_bytes(mat.sc_va, sc.data(), (uint64_t)sc_words * 4ull) ||
            !upload_bytes(y1_va, X.data(), (uint64_t)X.size() * 4ull)) {
            return -1.0;
        }

        batch_begin();

        if (B == 8u) {
            rec_gemm4_only(mat, y1_va, y2_va, B, false);
        } else if (B == 4u && gemm4_dot2_shader_for(qtype) && shader_pack_f16_va && pf_xf16_va) {
            uint64_t f16_b = ((uint64_t)B * nb * 64ull + 255ull) & ~255ull;
            rec_pack_f16_xsum(y1_va, pf_xf16_va, pf_xf16_va + f16_b, B, nb * 32u, nb * 128u, false);
            rec_gemm4_dot2_packed(mat, pf_xf16_va, pf_xf16_va + f16_b, B * 4u, y2_va, B, true);
        } else if (B >= 12u && gemm8_dot2_shader_for(qtype) && shader_pack_f16_va && pf_xf16_va) {
            uint32_t B8 = B & ~7u, B_rem = B - B8;
            uint64_t f16_b = ((uint64_t)B8 * nb * 64ull + 255ull) & ~255ull;
            rec_pack_f16_xsum(y1_va, pf_xf16_va, pf_xf16_va + f16_b, B8, nb * 32u, nb * 128u,
                              false);
            rec_gemm8_dot2_packed(mat, pf_xf16_va, pf_xf16_va + f16_b, B8 * 4u, y2_va, B8, true);

            if (B_rem > 0u) {
                rec_gemm4_only(mat, y1_va + (uint64_t)B8 * nb * 128ull,
                               y2_va + (uint64_t)B8 * Mp * 4ull, B_rem, false);
            }
        } else {
            rec_gemm4(mat, y1_va, y2_va, B, false);
        }

        if (!batch_flush_and_wait() ||
            !download_bytes(Y.data(), y2_va, (uint64_t)Y.size() * 4ull)) {
            return -1.0;
        }

        double worst = 0.0;
        for (uint32_t t = 0; t < B; t++) {
            const float *xt = X.data() + (size_t)t * nb * 32u;
            const float *yt = Y.data() + (size_t)t * Mp;
            for (uint32_t m = 0; m < Mp; m++) {
                double ref = 0.0, mag = 0.0;
                for (uint32_t b = 0; b < nb; b++) {
                    for (uint32_t k = 0; k < 32u; k++) {
                        double term = st_gemv_weight(qtype, qs.data(), sc.data(), Mp, m, b, k) *
                                      (double)xt[(size_t)b * 32u + k];
                        ref += term;
                        mag += fabs(term);
                    }
                }

                double e = fabs((double)yt[m] - ref) / (mag + 1e-30);
                if (!(e <= 1e30)) {
                    e = 1e30;
                }

                if (e > worst) {
                    worst = e;
                }
            }
        }
        return worst;
    }

    /* One log line per kernel. Returns the number of kernels that failed. */
    uint32_t selftest_kernels()
    {
        static const struct {
            uint32_t qtype;
            const char *name;
        } gemvs[] = {
            {GGML_Q8_0, "q8_0_gemv_x4"},     {GPU_QT_Q8_BF16, "q8_bf16_gemv_x4"},
            {GGML_Q5_K, "q5_k32_gemv_x4"},   {GGML_Q4_K, "q4_k32_gemv_x4"},
            {GGML_IQ4_XS, "iq4_xs_gemv_x4"}, {GGML_Q6_K, "q6_k32_gemv_x4"},
        };
        static const uint32_t nbs[] = {1u, 2u, 3u, 5u, 8u, 17u};
        const double tol = 1e-4;
        uint32_t seed = 0x2545F491u, fails = 0, total = 0;
        for (const auto &g : gemvs) {
            double worst = 0.0;
            for (uint32_t nb : nbs) {
                double e = selftest_gemv(g.qtype, 96u, nb, seed);
                if (e < 0.0) {
                    e = 1e30; /* GPU path failed */
                }

                if (e > worst) {
                    worst = e;
                }
            }
            bool ok = worst < tol;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf(
                "petrallm: --verify kernel %-16s M=96 nb=1,2,3,5,8,17 max_rel_err=%.3e (%s)\n",
                g.name, worst, ok ? "PASS" : "MISMATCH");

            if (gpu_err) {
                break;
            }
        }
        static const struct {
            uint32_t qtype;
            const char *name;
        } gemms[] = {
            {GGML_Q8_0, "q8_0_gemm4"},     {GPU_QT_Q8_BF16, "q8_bf16_gemm4"},
            {GGML_Q5_K, "q5_k32_gemm4"},   {GGML_Q4_K, "q4_k32_gemm4"},
            {GGML_IQ4_XS, "iq4_xs_gemm4"}, {GGML_Q6_K, "q6_k32_gemm4"},
        };
        for (const auto &g : gemms) {
            if (gpu_err) {
                break;
            }

            double worst = 0.0;
            for (uint32_t nb : nbs) {
                double e = selftest_gemm4(g.qtype, 96u, nb, 8u, seed);
                if (e < 0.0) {
                    e = 1e30;
                }

                if (e > worst) {
                    worst = e;
                }
            }
            bool ok = worst < tol;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf(
                "petrallm: --verify kernel %-16s M=96 B=8 nb=1,2,3,5,8,17 max_rel_err=%.3e (%s)\n",
                g.name, worst, ok ? "PASS" : "MISMATCH");
        }
        static const struct {
            uint32_t qtype;
            const char *name;
        } gemm8s[] = {
            {GGML_Q8_0, "q8_0_gemm8_dot2"},   {GGML_Q5_K, "q5_k32_gemm8_dot2"},
            {GGML_Q4_K, "q4_k32_gemm8_dot2"}, {GGML_IQ4_XS, "iq4_xs_gemm8_dot2"},
            {GGML_Q6_K, "q6_k32_gemm8_dot2"},
        };
        uint32_t seed8 = 0x517CC1B7u;
        for (const auto &g : gemm8s) {
            if (gpu_err) {
                break;
            }

            double worst = 0.0;
            for (uint32_t nb : nbs) {
                double e = selftest_gemm4(g.qtype, 96u, nb, 12u, seed8);
                if (e < 0.0) {
                    e = 1e30;
                }

                if (e > worst) {
                    worst = e;
                }
            }
            bool ok = worst < tol;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf(
                "petrallm: --verify kernel %-16s M=96 B=12 nb=1,2,3,5,8,17 max_rel_err=%.3e (%s)\n",
                g.name, worst, ok ? "PASS" : "MISMATCH");
        }
        static const struct {
            uint32_t qtype;
            const char *name;
        } gemm4d[] = {
            {GGML_Q4_K, "q4_k32_gemm4_d2"},
            {GGML_IQ4_XS, "iq4_xs_gemm4_d2"},
        };
        for (const auto &g : gemm4d) {
            if (gpu_err) {
                break;
            }

            double worst = 0.0;
            for (uint32_t nb : nbs) {
                double e = selftest_gemm4(g.qtype, 96u, nb, 4u, seed8);
                if (e < 0.0) {
                    e = 1e30;
                }

                if (e > worst) {
                    worst = e;
                }
            }
            bool ok = worst < tol;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf(
                "petrallm: --verify kernel %-16s M=96 B=4  nb=1,2,3,5,8,17 max_rel_err=%.3e (%s)\n",
                g.name, worst, ok ? "PASS" : "MISMATCH");
        }

        /* Q8_0 dot2 Split-K verification (S=4, M=96, B=16, nb=8,16,34) */
        if (!gpu_err && shader_pack_f16_va && shader_q8_0_gemm8_va && pf_xf16_va) {
            double worst = 0.0;
            uint32_t Mp = 96u, B = 16u;
            for (uint32_t nb : {8u, 16u, 34u}) {
                uint32_t qs_words = Mp * nb * 8u;
                uint32_t sc_words = Mp * ((nb + 1u) / 2u);
                uint64_t sc_off = ((uint64_t)qs_words * 4ull + 255ull) & ~255ull;
                std::vector<uint32_t> qs(qs_words), sc(sc_words);
                std::vector<float> X((size_t)B * nb * 32u), Y((size_t)B * Mp);
                for (auto &w : qs) {
                    w = st_rand(seed8);
                }
                for (uint32_t i = 0; i < sc_words; i++) {
                    uint32_t lo = f32_to_fp16(st_unif(seed8, 0.005f, 0.08f));
                    uint32_t hi = f32_to_fp16(st_unif(seed8, 0.005f, 0.08f));
                    sc[i] = lo | (hi << 16);
                }
                for (auto &v : X) {
                    v = fp16_to_f32(f32_to_fp16(st_unif(seed8, -1.0f, 1.0f)));
                }
                GpuMatrix mat = {};
                mat.M = Mp;
                mat.M_pad = Mp;
                mat.K = nb * 32u;
                mat.qtype = GGML_Q8_0;
                mat.qs4_va = y0_va;
                mat.sc_va = y0_va + sc_off;
                uint64_t tmp_va = y0_va + sc_off + (((uint64_t)sc_words * 4ull + 255ull) & ~255ull);

                if (!upload_bytes(mat.qs4_va, qs.data(), (uint64_t)qs_words * 4ull) ||
                    !upload_bytes(mat.sc_va, sc.data(), (uint64_t)sc_words * 4ull) ||
                    !upload_bytes(y1_va, X.data(), (uint64_t)X.size() * 4ull)) {
                    worst = 1e30;
                    break;
                }

                batch_begin();
                rec_pack_f16_xsum(y1_va, pf_xf16_va, 0ull, B, nb * 32u, nb * 128u, false);
                rec_gemm8_dot2_packed(mat, pf_xf16_va, 0ull, 0u, tmp_va, B, true, 4u);
                rec_splitk_reduce(tmp_va, y2_va, B * Mp, 4u, true);

                if (!batch_flush_and_wait() ||
                    !download_bytes(Y.data(), y2_va, (uint64_t)Y.size() * 4ull)) {
                    worst = 1e30;
                    break;
                }

                for (uint32_t t = 0; t < B; t++) {
                    const float *xt = X.data() + (size_t)t * nb * 32u;
                    const float *yt = Y.data() + (size_t)t * Mp;
                    for (uint32_t m = 0; m < Mp; m++) {
                        double ref = 0.0, mag = 0.0;
                        for (uint32_t b = 0; b < nb; b++) {
                            for (uint32_t k = 0; k < 32u; k++) {
                                double term =
                                    st_gemv_weight(GGML_Q8_0, qs.data(), sc.data(), Mp, m, b, k) *
                                    (double)xt[(size_t)b * 32u + k];
                                ref += term;
                                mag += fabs(term);
                            }
                        }

                        double e = fabs((double)yt[m] - ref) / (mag + 1e-30);
                        if (!(e <= 1e30)) {
                            e = 1e30;
                        }

                        if (e > worst) {
                            worst = e;
                        }
                    }
                }
            }
            bool ok = worst < tol;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf(
                "petrallm: --verify kernel %-16s M=96 B=16 S=4 nb=8,16,34 max_rel_err=%.3e (%s)\n",
                "q8_0_gemm8_sk", worst, ok ? "PASS" : "MISMATCH");
        }

        /* Multi-wave rmsnorm_wg_f32 (plain S=0, split-K S=9, HC streams=4 S=9, D=1536) */
        if (!gpu_err) {
            const uint32_t D = 1536u, hc = 4u, S = 9u;
            const float eps = 1e-6f;
            std::vector<float> x(hc * D), w(hc * D), inj(hc), part(S * D), out(hc * D),
                x_gpu(hc * D);
            for (auto &v : x) {
                v = st_unif(seed, -2.0f, 2.0f);
            }
            for (auto &v : w) {
                v = st_unif(seed, 0.5f, 2.0f);
            }
            for (auto &v : inj) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            for (auto &v : part) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            double worst = 0.0;
            uint64_t x_off = 0, w_off = 32768ull, o_off = 65536ull, i_off = 98304ull;
            for (int mode = 0; mode < 3 && !gpu_err; mode++) {
                uint32_t st = (mode == 2) ? hc : 1u;
                uint32_t sk = (mode == 0) ? 0u : S;
                uint32_t fl = (mode == 0) ? 0u : (mode == 1 ? 1u : 3u);

                if (!upload_bytes(y0_va + x_off, x.data(), (uint64_t)st * D * 4ull) ||
                    !upload_bytes(y0_va + w_off, w.data(), (uint64_t)st * D * 4ull) ||
                    !upload_bytes(y0_va + i_off, inj.data(), (uint64_t)hc * 4ull) ||
                    (sk && !upload_bytes(y1_va, part.data(), (uint64_t)sk * D * 4ull))) {
                    worst = 1e30;
                    break;
                }

                batch_begin();
                rec_rmsnorm_wg(y0_va + x_off, y1_va, y0_va + w_off, y0_va + o_off, y0_va + i_off,
                               st, D, eps, sk, D * 4u, fl, false);

                if (!batch_flush_and_wait() ||
                    !download_bytes(out.data(), y0_va + o_off, (uint64_t)st * D * 4ull) ||
                    !download_bytes(x_gpu.data(), y0_va + x_off, (uint64_t)st * D * 4ull)) {
                    worst = 1e30;
                    break;
                }

                for (uint32_t g = 0; g < st; g++) {
                    std::vector<double> xn(D);
                    double wi = (mode == 2) ? (2.0 / (1.0 + exp(-(double)inj[g]))) : 1.0;
                    double ss = 0.0;
                    for (uint32_t i = 0; i < D; i++) {
                        double ps = 0.0;
                        for (uint32_t s = 0; s < sk; s++) {
                            ps += (double)part[(size_t)s * D + i];
                        }
                        xn[i] = (double)x[(size_t)g * D + i] + (sk ? wi * ps : 0.0);
                        ss += xn[i] * xn[i];
                    }
                    double inv = 1.0 / sqrt(ss / (double)D + (double)eps);
                    for (uint32_t i = 0; i < D; i++) {
                        double ref_o = xn[i] * inv * (double)w[(size_t)g * D + i];
                        double eo =
                            fabs((double)out[(size_t)g * D + i] - ref_o) / (fabs(ref_o) + 1e-6);
                        double ex =
                            fabs((double)x_gpu[(size_t)g * D + i] - xn[i]) / (fabs(xn[i]) + 1e-6);

                        if (!(eo <= 1e30)) {
                            eo = 1e30;
                        }

                        if (!(ex <= 1e30)) {
                            ex = 1e30;
                        }

                        if (eo > worst) {
                            worst = eo;
                        }

                        if (fl & 1u) {
                            if (ex > worst) {
                                worst = ex;
                            }
                        }
                    }
                }
            }
            bool ok = worst < tol;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf(
                "petrallm: --verify kernel %-16s D=1536 S=0,9 hc=1,4 max_rel_err=%.3e (%s)\n",
                "rmsnorm_wg_f32", worst, ok ? "PASS" : "MISMATCH");
        }

        /* Batched splitk_reduce_f32 (S=9) and moe_reduce_f32 (K=9) */
        if (!gpu_err) {
            const uint32_t M = 256u, S = 9u;
            std::vector<float> src(S * M), wts(S), dst(M, 0.0f);
            for (auto &v : src) {
                v = st_unif(seed, -2.0f, 2.0f);
            }
            for (auto &v : wts) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            double worst_sk = 0.0, worst_moe = 0.0;

            if (!upload_bytes(y0_va, src.data(), (uint64_t)S * M * 4ull) ||
                !upload_bytes(y1_va, wts.data(), (uint64_t)S * 4ull)) {
                worst_sk = worst_moe = 1e30;
            } else {
                batch_begin();
                rec_splitk_reduce(y0_va, y2_va, M, S, false);

                if (!batch_flush_and_wait() ||
                    !download_bytes(dst.data(), y2_va, (uint64_t)M * 4ull)) {
                    worst_sk = 1e30;
                } else {
                    for (uint32_t m = 0; m < M; m++) {
                        double ref = 0.0, mag = 0.0;
                        for (uint32_t s = 0; s < S; s++) {
                            double v = src[(size_t)s * M + m];
                            ref += v;
                            mag += fabs(v);
                        }

                        double e = fabs((double)dst[m] - ref) / (mag + 1e-30);
                        if (!(e <= 1e30)) {
                            e = 1e30;
                        }

                        if (e > worst_sk) {
                            worst_sk = e;
                        }
                    }
                }

                batch_begin();
                rec_moe_reduce(y0_va, y1_va, y2_va, S, M, false);

                if (!batch_flush_and_wait() ||
                    !download_bytes(dst.data(), y2_va, (uint64_t)M * 4ull)) {
                    worst_moe = 1e30;
                } else {
                    for (uint32_t m = 0; m < M; m++) {
                        double ref = 0.0, mag = 0.0;
                        for (uint32_t s = 0; s < S; s++) {
                            double t = (double)wts[s] * (double)src[(size_t)s * M + m];
                            ref += t;
                            mag += fabs(t);
                        }

                        double e = fabs((double)dst[m] - ref) / (mag + 1e-30);
                        if (!(e <= 1e30)) {
                            e = 1e30;
                        }

                        if (e > worst_moe) {
                            worst_moe = e;
                        }
                    }
                }
            }

            bool ok_sk = worst_sk < tol, ok_moe = worst_moe < tol;
            total += 2u;

            if (!ok_sk) {
                fails++;
            }

            if (!ok_moe) {
                fails++;
            }

            log_printf("petrallm: --verify kernel %-16s M=256 S=9 max_rel_err=%.3e (%s)\n",
                       "splitk_reduce_f32", worst_sk, ok_sk ? "PASS" : "MISMATCH");
            log_printf("petrallm: --verify kernel %-16s M=256 K=9 max_rel_err=%.3e (%s)\n",
                       "moe_reduce_f32", worst_moe, ok_moe ? "PASS" : "MISMATCH");
        }

        /* Batched gdn_step_f32 (H_k=2, H_v=4, Sv=128, FP16 state) */
        if (!gpu_err) {
            const uint32_t Hk = 2u, Hv = 4u, Sv = 128u, kd = Hk * Sv, vd = Hv * Sv;
            const float eps = 1e-6f, q_scale = 1.0f / sqrtf((float)Sv);
            std::vector<uint16_t> s_fp16(Hv * Sv * Sv), s_gpu(Hv * Sv * Sv);
            std::vector<float> conv(2u * kd + vd), ba(2u * Hv), meta(2u * Hv), out(vd, 0.0f);
            for (auto &h : s_fp16) {
                h = f32_to_fp16(st_unif(seed, -0.5f, 0.5f));
            }
            for (auto &v : conv) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            for (auto &v : ba) {
                v = st_unif(seed, -1.5f, 1.5f);
            }
            for (uint32_t h = 0; h < Hv; h++) {
                meta[h] = st_unif(seed, -1.0f, 1.0f);
                meta[Hv + h] = -st_unif(seed, 0.05f, 0.5f);
            }
            uint64_t s_va = y0_va;
            uint64_t c_va = y1_va;
            uint64_t ba_va_t = y1_va + 16384ull;
            uint64_t m_va = y1_va + 20480ull;
            uint64_t o_va = y2_va;
            double worst = 0.0;

            if (!upload_bytes(s_va, s_fp16.data(), (uint64_t)s_fp16.size() * 2ull) ||
                !upload_bytes(c_va, conv.data(), (uint64_t)conv.size() * 4ull) ||
                !upload_bytes(ba_va_t, ba.data(), (uint64_t)ba.size() * 4ull) ||
                !upload_bytes(m_va, meta.data(), (uint64_t)meta.size() * 4ull)) {
                worst = 1e30;
            } else {
                batch_begin();
                rec_gdn_step(s_va, c_va, ba_va_t, m_va, o_va, Hk, Hv, kd, eps, q_scale, false);

                if (!batch_flush_and_wait() ||
                    !download_bytes(out.data(), o_va, (uint64_t)vd * 4ull) ||
                    !download_bytes(s_gpu.data(), s_va, (uint64_t)s_gpu.size() * 2ull)) {
                    worst = 1e30;
                } else {
                    for (uint32_t h = 0; h < Hv; h++) {
                        uint32_t kh = h & (Hk - 1u);
                        double qn[128], kn[128], q2 = 0.0, k2 = 0.0;
                        for (uint32_t i = 0; i < Sv; i++) {
                            double qv = conv[kh * Sv + i], kv = conv[kd + kh * Sv + i];
                            q2 += qv * qv;
                            k2 += kv * kv;
                        }
                        double iq = 1.0 / sqrt(q2 + eps), ik = 1.0 / sqrt(k2 + eps);
                        for (uint32_t i = 0; i < Sv; i++) {
                            qn[i] = conv[kh * Sv + i] * iq;
                            kn[i] = conv[kd + kh * Sv + i] * ik;
                        }
                        double beta = 1.0 / (1.0 + exp(-(double)ba[h]));
                        double ab = (double)ba[Hv + h] + (double)meta[h];
                        double sp = (ab > 20.0) ? ab : log(1.0 + exp(ab));
                        double decay = exp(sp * (double)meta[Hv + h]);
                        for (uint32_t j = 0; j < Sv; j++) {
                            double kv_mem = 0.0, s_row[128];
                            for (uint32_t i = 0; i < Sv; i++) {
                                s_row[i] =
                                    (double)fp16_to_f32(s_fp16[(h * Sv + j) * Sv + i]) * decay;
                                kv_mem += s_row[i] * kn[i];
                            }
                            double dj = ((double)conv[2u * kd + h * Sv + j] - kv_mem) * beta;
                            double oj = 0.0;
                            for (uint32_t i = 0; i < Sv; i++) {
                                s_row[i] += dj * kn[i];
                                oj += s_row[i] * qn[i];
                                double sg = (double)fp16_to_f32(s_gpu[(h * Sv + j) * Sv + i]);

                                double es = fabs(sg - s_row[i]) / (fabs(s_row[i]) + 1e-2);
                                if (!(es <= 1e30)) {
                                    es = 1e30;
                                }

                                if (es > worst) {
                                    worst = es;
                                }
                            }
                            oj *= (double)q_scale;

                            double eo = fabs((double)out[h * Sv + j] - oj) / (fabs(oj) + 1e-3);
                            if (!(eo <= 1e30)) {
                                eo = 1e30;
                            }

                            if (eo > worst) {
                                worst = eo;
                            }
                        }
                    }
                }
            }

            bool ok = worst < 5e-3;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf("petrallm: --verify kernel %-16s H=2/4 Sv=128 max_rel_err=%.3e (%s)\n",
                       "gdn_step_f32", worst, ok ? "PASS" : "MISMATCH");
        }

        /* Flash-decoding QSA BF16 attention (seq_len=69, n_splits=3, H=4/2, HD=256) */
        if (!gpu_err) {
            const uint32_t H = 4u, KVH = 2u, HD = 256u, SEQ = 69u, KVD = KVH * HD;
            const float inv_s = 1.0f / sqrtf((float)HD);
            std::vector<float> qf(H * 2u * HD), out(H * HD, 0.0f);
            std::vector<uint16_t> kc(SEQ * KVD), vc(SEQ * KVD);
            for (auto &v : qf) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            for (auto &v : kc) {
                v = f32_to_bf16(st_unif(seed, -1.0f, 1.0f));
            }
            for (auto &v : vc) {
                v = f32_to_bf16(st_unif(seed, -1.0f, 1.0f));
            }
            /* Place qf, kc, vc, out inside y2_va (256 KB) so y0_va and y1_va are free for
             * flash-decoding */
            uint64_t qf_va_t = y2_va;
            uint64_t kc_va_t = y2_va + 16384ull;
            uint64_t vc_va_t = y2_va + 106496ull;
            uint64_t ob_va_t = y2_va + 196608ull;
            double worst = 0.0;

            if (!upload_bytes(qf_va_t, qf.data(), (uint64_t)qf.size() * 4ull) ||
                !upload_bytes(kc_va_t, kc.data(), (uint64_t)kc.size() * 2ull) ||
                !upload_bytes(vc_va_t, vc.data(), (uint64_t)vc.size() * 2ull)) {
                worst = 1e30;
            } else {
                batch_begin();
                rec_qsa_flash_gqa_bf16_gate(qf_va_t, kc_va_t, vc_va_t, ob_va_t, SEQ, KVD, 1u, inv_s,
                                            H, false);

                if (!batch_flush_and_wait() ||
                    !download_bytes(out.data(), ob_va_t, (uint64_t)out.size() * 4ull)) {
                    worst = 1e30;
                } else {
                    for (uint32_t h = 0; h < H; h++) {
                        uint32_t kvh = h >> 1;
                        std::vector<double> sc(SEQ);
                        double mx = -1e30;
                        for (uint32_t t = 0; t < SEQ; t++) {
                            double d = 0.0;
                            for (uint32_t i = 0; i < HD; i++) {
                                d += (double)qf[(2u * h) * HD + i] *
                                     (double)bf16_to_f32(kc[t * KVD + kvh * HD + i]);
                            }

                            sc[t] = d * (double)inv_s;
                            if (sc[t] > mx) {
                                mx = sc[t];
                            }
                        }
                        double sm = 0.0;
                        for (uint32_t t = 0; t < SEQ; t++) {
                            sc[t] = exp(sc[t] - mx);
                            sm += sc[t];
                        }
                        for (uint32_t i = 0; i < HD; i++) {
                            double ov = 0.0;
                            for (uint32_t t = 0; t < SEQ; t++) {
                                ov +=
                                    (sc[t] / sm) * (double)bf16_to_f32(vc[t * KVD + kvh * HD + i]);
                            }
                            double g = 1.0 / (1.0 + exp(-(double)qf[(2u * h + 1u) * HD + i]));
                            double ref = ov * g;

                            double e = fabs((double)out[h * HD + i] - ref) / (fabs(ref) + 1e-3);
                            if (!(e <= 1e30)) {
                                e = 1e30;
                            }

                            if (e > worst) {
                                worst = e;
                            }
                        }
                    }
                }
            }

            bool ok = worst < tol;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf(
                "petrallm: --verify kernel %-16s H=4/2 HD=256 seq=69 max_rel_err=%.3e (%s)\n",
                "qsa_flash_decode", worst, ok ? "PASS" : "MISMATCH");
        }

        if (!gpu_err) {
            uint32_t f = selftest_lm_head(seed);
            total += 3u;
            fails += f;
        }

        /* Batched Qwen4-Exp GDN scan (B=4, H=2/4, Sv=128) + MoE gather/scatter_add silicon check */
        if (!gpu_err) {
            const uint32_t Bg = 4u, Hk = 2u, Hv = 4u, Sv = 128u, kd = Hk * Sv, vd = Hv * Sv,
                           cd = 2u * kd + vd, ba_p = 32u;
            const float eps = 1e-6f, q_scale = 1.0f / sqrtf((float)Sv);
            std::vector<uint16_t> s0(Hv * Sv * Sv), sb_out(Hv * Sv * Sv), sr_out(Hv * Sv * Sv);
            std::vector<float> conv_all(Bg * cd), ba_all(Bg * ba_p), meta(2u * Hv), ob_out(Bg * vd),
                or_out(Bg * vd);
            for (auto &h : s0) {
                h = f32_to_fp16(st_unif(seed, -0.4f, 0.4f));
            }
            for (auto &v : conv_all) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            for (auto &v : ba_all) {
                v = st_unif(seed, -1.5f, 1.5f);
            }
            for (uint32_t h = 0; h < Hv; h++) {
                meta[h] = st_unif(seed, -1.0f, 1.0f);
                meta[Hv + h] = -st_unif(seed, 0.05f, 0.5f);
            }
            uint64_t s_va = y0_va, sr_va = y0_va + 262144ull;
            uint64_t c_va = y1_va, b_va = y1_va + 65536ull, m_va = y1_va + 81920ull;
            uint64_t ob_va = y2_va, or_va = y2_va + 65536ull;
            double worst = 0.0;

            if (!upload_bytes(s_va, s0.data(), s0.size() * 2ull) ||
                !upload_bytes(sr_va, s0.data(), s0.size() * 2ull) ||
                !upload_bytes(c_va, conv_all.data(), conv_all.size() * 4ull) ||
                !upload_bytes(b_va, ba_all.data(), ba_all.size() * 4ull) ||
                !upload_bytes(m_va, meta.data(), meta.size() * 4ull)) {
                worst = 1e30;
            } else {
                batch_begin();
                rec_gdn_step_batch(s_va, c_va, b_va, m_va, ob_va, Hk, Hv, kd, eps, q_scale, Bg,
                                   ba_p, false);
                for (uint32_t t = 0; t < Bg; t++) {
                    rec_gdn_step(sr_va, c_va + (uint64_t)t * cd * 4ull,
                                 b_va + (uint64_t)t * ba_p * 4ull, m_va,
                                 or_va + (uint64_t)t * vd * 4ull, Hk, Hv, kd, eps, q_scale, t > 0u);
                }

                if (!batch_flush_and_wait() ||
                    !download_bytes(ob_out.data(), ob_va, ob_out.size() * 4ull) ||
                    !download_bytes(or_out.data(), or_va, or_out.size() * 4ull) ||
                    !download_bytes(sb_out.data(), s_va, sb_out.size() * 2ull) ||
                    !download_bytes(sr_out.data(), sr_va, sr_out.size() * 2ull)) {
                    worst = 1e30;
                } else {
                    for (size_t i = 0; i < ob_out.size(); i++) {
                        double e = fabs((double)ob_out[i] - (double)or_out[i]) /
                                   (fabs((double)or_out[i]) + 1.0);
                        if (!(e <= 1e30)) {
                            e = 1e30;
                        }

                        if (e > worst) {
                            worst = e;
                        }
                    }
                    for (size_t i = 0; i < sb_out.size(); i++) {
                        double a = fp16_to_f32(sb_out[i]), b = fp16_to_f32(sr_out[i]);

                        double e = fabs(a - b) / (fabs(b) + 1.0);
                        if (!(e <= 1e30)) {
                            e = 1e30;
                        }

                        if (e > worst) {
                            worst = e;
                        }
                    }
                }
            }

            bool ok = worst < 5e-3;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf("petrallm: --verify kernel %-16s B=%u H=2/4 Sv=128 max_rel_err=%.3e (%s)\n",
                       "gdn_step_batch", Bg, worst, ok ? "PASS" : "MISMATCH");
        }

        if (!gpu_err) {
            const uint32_t Bm = 5u, Dm = 128u, Km = 3u, St = 6u;
            std::vector<float> Xm(Bm * Dm), sh(Bm * Dm), wts(Bm * Km), shw(Bm), out(Bm * Dm);
            std::vector<uint32_t> gtok = {0u, 3u, 1u, 4u, 2u, 0u};
            std::vector<uint32_t> slts = {0u,          5u,          0xFFFFFFFFu, 2u,
                                          0xFFFFFFFFu, 0xFFFFFFFFu, 4u,          0xFFFFFFFFu,
                                          0xFFFFFFFFu, 1u,          0xFFFFFFFFu, 0xFFFFFFFFu,
                                          3u,          0xFFFFFFFFu, 0xFFFFFFFFu};
            for (auto &v : Xm) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            for (auto &v : sh) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            for (auto &v : wts) {
                v = st_unif(seed, 0.1f, 0.9f);
            }
            for (auto &v : shw) {
                v = st_unif(seed, 0.1f, 1.0f);
            }
            uint64_t x_va_t = y0_va, xe_va_t = y0_va + 16384ull, sh_va_t = y0_va + 32768ull;
            uint64_t gt_va = y1_va, sl_va = y1_va + 256ull, wt_va = y1_va + 512ull,
                     sw_va = y1_va + 768ull;
            double worst = 0.0;

            if (!upload_bytes(x_va_t, Xm.data(), Xm.size() * 4ull) ||
                !upload_bytes(sh_va_t, sh.data(), sh.size() * 4ull) ||
                !upload_bytes(gt_va, gtok.data(), gtok.size() * 4ull) ||
                !upload_bytes(sl_va, slts.data(), slts.size() * 4ull) ||
                !upload_bytes(wt_va, wts.data(), wts.size() * 4ull) ||
                !upload_bytes(sw_va, shw.data(), shw.size() * 4ull)) {
                worst = 1e30;
            } else {
                batch_begin();
                rec_moe_gather(x_va_t, xe_va_t, gt_va, St, Dm, false);
                rec_moe_scatter_add(xe_va_t, sh_va_t, sl_va, wt_va, sw_va, y2_va, Dm, Km, Bm, true);

                if (!batch_flush_and_wait() ||
                    !download_bytes(out.data(), y2_va, out.size() * 4ull)) {
                    worst = 1e30;
                } else {
                    for (uint32_t t = 0; t < Bm; t++) {
                        for (uint32_t i = 0; i < Dm; i++) {
                            double ref = (double)shw[t] * (double)sh[t * Dm + i];
                            for (uint32_t k = 0; k < Km; k++) {
                                uint32_t sl = slts[t * Km + k];
                                if (sl != 0xFFFFFFFFu) {
                                    ref += (double)wts[t * Km + k] * (double)Xm[gtok[sl] * Dm + i];
                                }
                            }

                            double e = fabs((double)out[t * Dm + i] - ref) / (fabs(ref) + 1.0);
                            if (!(e <= 1e30)) {
                                e = 1e30;
                            }

                            if (e > worst) {
                                worst = e;
                            }
                        }
                    }
                }
            }

            bool ok = worst < tol;
            total++;

            if (!ok) {
                fails++;
            }

            log_printf("petrallm: --verify kernel %-16s B=%u S=%u D=%u max_rel_err=%.3e (%s)\n",
                       "moe_gather_scat", Bm, St, Dm, worst, ok ? "PASS" : "MISMATCH");
        }

        log_printf("petrallm: --verify kernels: %u of %u PASS (tolerance %.0e)\n", total - fails,
                   total, tol);
        return fails;
    }

    /* LM head kernels, 3 checks (one log line each), returns the number that failed:
       1. q6_bf16_gemv_x4 output bits equal q8_bf16_gemv_x4 for the same weights (Mp=96, nb=1, 2,
       5).
       2. rec_lm_head_argmax (Q8_BF16 and Q6_BF16) returns the index of rec_gemv + rec_argmax, and
       of a CPU scan of the downloaded logits, with equal values in one wave, across waves, and a
          larger value in a row >= M that must be ignored.
       3. argmax_pairs_f32 alone on 7760 pairs with equal values at 5 indices.
       Uses y0, y1, y2, lm_pairs_va and argmax_va. */
    uint32_t selftest_lm_head(uint32_t &seed)
    {
        const uint32_t Mp = 96u, M = 90u, nbs[3] = {1u, 2u, 5u};
        const uint64_t q8_va = y0_va, q6_va = y0_va + 65536ull, sc_va = y0_va + 131072ull;
        const uint64_t lg8_va = y2_va, lg6_va = y2_va + 16384ull;
        bool bits_ok = true, am_ok = true;
        uint32_t tok_old = 0, tok_f8 = 0, tok_f6 = 0, tok_ref = 0;
        for (uint32_t c = 0; c < 3u && !gpu_err; c++) {
            uint32_t nb = nbs[c];
            std::vector<int8_t> w((size_t)Mp * nb * 32u);
            std::vector<uint32_t> sc((size_t)nb * Mp), q8((size_t)nb * 8u * Mp),
                q6((size_t)nb * 7u * Mp);
            std::vector<float> x((size_t)nb * 32u);
            for (auto &v : x) {
                v = st_unif(seed, -1.0f, 1.0f);
            }
            for (auto &v : w) {
                v = (int8_t)((int32_t)(st_rand(seed) % 64u) - 32);
            }
            for (auto &v : sc) {
                v = f32_to_bf16(st_unif(seed, -0.06f, 0.06f)) |
                    ((uint32_t)f32_to_bf16(st_unif(seed, -0.06f, 0.06f)) << 16);
            }
            /* row 30 (wave 0) is the largest below M; rows 7 and 61 (wave 1) are copies; row 93 >=
             * M is larger */
            auto make_big = [&](uint32_t r, float s) {
                for (uint32_t k = 0; k < nb * 32u; k++) {
                    w[(size_t)r * nb * 32u + k] = (int8_t)(x[k] > 0.0f ? 31 : -32);
                }
                for (uint32_t b = 0; b < nb; b++) {
                    sc[(size_t)b * Mp + r] = f32_to_bf16(s) | ((uint32_t)f32_to_bf16(s) << 16);
                }
            };
            make_big(30u, 0.2f);
            make_big(93u, 0.4f);
            for (uint32_t r : {7u, 61u}) {
                memcpy(&w[(size_t)r * nb * 32u], &w[(size_t)30u * nb * 32u], (size_t)nb * 32u);
                for (uint32_t b = 0; b < nb; b++) {
                    sc[(size_t)b * Mp + r] = sc[(size_t)b * Mp + 30u];
                }
            }
            for (uint32_t m = 0; m < Mp; m++) {
                for (uint32_t b = 0; b < nb; b++) {
                    const int8_t *t = &w[((size_t)m * nb + b) * 32u];
                    for (uint32_t h = 0; h < 2u; h++) {
                        memcpy(&q8[(((size_t)b * 2u + h) * Mp + m) * 4u], t + h * 16u, 16);
                    }
                    uint32_t d6[6];
                    q6_bf16_pack(t, d6);
                    uint32_t *tl = &q6[q6_bf16_tile(nb, m, b) / 4u];
                    memcpy(tl + (m & 31u) * 4u, d6, 16);
                    memcpy(tl + 128u + (m & 31u) * 2u, d6 + 4, 8);
                    tl[192u + (m & 31u)] = sc[(size_t)b * Mp + m];
                }
            }
            GpuMatrix m8, m6;
            m8.M = M;
            m8.M_pad = Mp;
            m8.K = nb * 32u;
            m8.qtype = GPU_QT_Q8_BF16;
            m8.qs4_va = q8_va;
            m8.sc_va = sc_va;
            m6 = m8;
            m6.qtype = GPU_QT_Q6_BF16;
            m6.qs4_va = q6_va;
            m6.sc_va = q6_va;
            std::vector<float> pad(4096u - M, -1e30f);
            std::vector<uint32_t> y8(Mp), y6(Mp);

            if (!upload_bytes(q8_va, q8.data(), q8.size() * 4ull) ||
                !upload_bytes(q6_va, q6.data(), q6.size() * 4ull) ||
                !upload_bytes(sc_va, sc.data(), sc.size() * 4ull) ||
                !upload_bytes(y1_va, x.data(), x.size() * 4ull)) {
                return 3u;
            }

            batch_begin();
            rec_gemv(m8, y1_va, lg8_va, 1u, false);
            rec_gemv(m6, y1_va, lg6_va, 1u, false);

            if (!batch_flush_and_wait() || !download_bytes(y8.data(), lg8_va, Mp * 4ull) ||
                !download_bytes(y6.data(), lg6_va, Mp * 4ull) ||
                !upload_bytes(lg8_va + M * 4ull, pad.data(), pad.size() * 4ull)) {
                return 3u;
            }

            if (memcmp(y8.data(), y6.data(), Mp * 4u) != 0) {
                bits_ok = false;
            }

            batch_begin();
            rec_argmax(lg8_va, argmax_va, 4096u, false);

            if (!batch_flush_and_wait() || !download_bytes(&tok_old, argmax_va, 4ull)) {
                return 3u;
            }

            batch_begin();
            rec_lm_head_argmax(m8, y1_va, argmax_va, false);

            if (!batch_flush_and_wait() || !download_bytes(&tok_f8, argmax_va, 4ull)) {
                return 3u;
            }

            batch_begin();
            rec_lm_head_argmax(m6, y1_va, argmax_va, false);

            if (!batch_flush_and_wait() || !download_bytes(&tok_f6, argmax_va, 4ull)) {
                return 3u;
            }

            tok_ref = 0u;
            float best = -1e30f;
            for (uint32_t r = 0; r < M; r++) {
                float v;
                memcpy(&v, &y8[r], 4);

                if (v > best) {
                    best = v;
                    tok_ref = r;
                }
            }

            if (tok_ref != 7u || tok_old != tok_ref || tok_f8 != tok_ref || tok_f6 != tok_ref) {
                am_ok = false;
            }
        }
        log_printf("petrallm: --verify kernel %-16s M=96 nb=1,2,5 output bits equal "
                   "q8_bf16_gemv_x4 (%s)\n",
                   "q6_bf16_gemv_x4", bits_ok ? "PASS" : "MISMATCH");
        log_printf("petrallm: --verify kernel %-16s M=90/96 ties: two-step=%u q8_bf16=%u "
                   "q6_bf16=%u cpu=%u (%s)\n",
                   "lm_head_argmax", tok_old, tok_f8, tok_f6, tok_ref, am_ok ? "PASS" : "MISMATCH");

        /* argmax_pairs_f32 alone: 7760 pairs (the 35B vocabulary 248320 / 32), equal values at 5
         * indices */
        const uint32_t n = 7760u;
        std::vector<float> pv(n);
        std::vector<uint32_t> pi(n);
        for (uint32_t i = 0; i < n; i++) {
            pv[i] = st_unif(seed, -30.0f, 20.0f);
            pi[i] = st_rand(seed) & 0xFFFFFu;
        }
        const uint32_t at[5] = {7001u, 5u, 1030u, 4100u, 7759u},
                       ix[5] = {9000u, 700u, 650u, 651u, 649u};
        for (int k = 0; k < 5; k++) {
            pv[at[k]] = 25.5f;
            pi[at[k]] = ix[k];
        }
        uint32_t got = 0xFFFFFFFFu;

        bool pairs_ok = upload_bytes(lm_pairs_va, pv.data(), n * 4ull) &&
                        upload_bytes(lm_pairs_va + n * 4ull, pi.data(), n * 4ull);
        if (pairs_ok) {
            batch_begin();
            rec_argmax_pairs(n, argmax_va);
            pairs_ok =
                batch_flush_and_wait() && download_bytes(&got, argmax_va, 4ull) && got == 649u;
        }

        log_printf("petrallm: --verify kernel %-16s n=7760 ties got=%u exp=649 (%s)\n",
                   "argmax_pairs_f32", got, pairs_ok ? "PASS" : "MISMATCH");
        return (bits_ok ? 0u : 1u) + (am_ok ? 0u : 1u) + (pairs_ok ? 0u : 1u);
    }

    /* Quick ~0.3s GPU prefill kernel microbenchmark on Qwen4-35B-A3B real matrix shapes. */
    void bench_prefill_kernels()
    {
        if (!live || gpu_err || arena_size - arena_cur < (40ull << 20)) {
            return;
        }

        uint64_t saved_cur = arena_cur;
        uint64_t w_va = bump(20ull << 20, 4096);
        uint64_t sc_va = bump(8ull << 20, 4096);
        uint64_t x_va2 = bump(4ull << 20, 4096);

        uint64_t y_va2 = bump(8ull << 20, 4096);
        if (!w_va || !sc_va || !x_va2 || !y_va2) {
            arena_cur = saved_cur;
            return;
        }

        auto time_gemm = [&](const char *tag, uint32_t qtype, uint32_t M, uint32_t K, uint32_t B) {
            GpuMatrix mat = {};
            mat.M = M;
            mat.M_pad = M;
            mat.K = K;
            mat.qtype = qtype;
            mat.qs4_va = w_va;
            mat.sc_va = sc_va;
            const int reps = (B <= 32u) ? 8 : 4;
            batch_begin();
            rec_gemm4_only(mat, x_va2, y_va2, B, false);
            (void)batch_flush_and_wait();
            double t0 = now_ms();
            batch_begin();
            for (int r = 0; r < reps; r++) {
                rec_gemm4_only(mat, x_va2, y_va2, B, r > 0);
            }
            (void)batch_flush_and_wait();
            double ms4 = (now_ms() - t0) / reps;
            batch_begin();
            rec_gemm4(mat, x_va2, y_va2, B, false);
            (void)batch_flush_and_wait();
            double t1 = now_ms();
            batch_begin();
            for (int r = 0; r < reps; r++) {
                rec_gemm4(mat, x_va2, y_va2, B, r > 0);
            }
            (void)batch_flush_and_wait();
            double ms16 = (now_ms() - t1) / reps;
            log_printf(
                "petrallm --bench %-14s [%5ux%-4u] B=%3u: gemm4=%6.3f ms  fast=%6.3f ms (%.2fx)\n",
                tag, M, K, B, ms4, ms16, ms4 / std::max(ms16, 1e-6));
        };
        for (uint32_t B : {32u, 64u, 128u}) {
            time_gemm("Q5_K_qkv", GGML_Q5_K, 12288u, 2048u, B);
            time_gemm("Q8_0_ssmo", GGML_Q8_0, 2048u, 4096u, B);
            time_gemm("Q8_0_wq", GGML_Q8_0, 8192u, 2048u, B);
            time_gemm("Q8_0_hcdi", GGML_Q8_0, 288u, 8192u, B);
            time_gemm("Q6_K_hcup", GGML_Q6_K, 8192u, 256u, B);
            time_gemm("IQ4_moe_gu", GGML_IQ4_XS, 512u, 2048u, B);
            time_gemm("Q4_K_moe_d", GGML_Q4_K, 2048u, 512u, B);
            /* gdn_step_batch (H_k=16, H_v=32, S_v=128) */
            batch_begin();
            rec_gdn_step_batch(w_va, x_va2, sc_va, sc_va + 65536ull, y_va2, 16u, 32u, 2048u, 1e-6f,
                               0.088388f, B, 64u, false);
            (void)batch_flush_and_wait();
            double tg0 = now_ms();
            batch_begin();
            for (int r = 0; r < 4; r++) {
                rec_gdn_step_batch(w_va, x_va2, sc_va, sc_va + 65536ull, y_va2, 16u, 32u, 2048u,
                                   1e-6f, 0.088388f, B, 64u, r > 0);
            }
            (void)batch_flush_and_wait();
            double msg = (now_ms() - tg0) / 4.0;
            log_printf("petrallm --bench %-14s [H=16/32   ] B=%3u: %6.3f ms\n", "gdn_step_batch", B,
                       msg);
        }
        arena_cur = saved_cur;
    }
};
