/* petrallm_selftest.inl -- self-test.
   Part of petrallm.cpp, which includes it once, inside its namespace. */

/* ------------------------------------------- Stage 5 Self-Test (Q4_K, Q6_K, MoE,
 * PetraGpuSubmitBatch) */

static int run_selftest()
{
    int ok = 1;

    /* 1. Verify Q4_K block size + dequant -> Q8_0 roundtrip */
    if (sizeof(BlockQ4_K) != 144 || sizeof(BlockQ6_K) != 210) {
        printf("petrallm --selftest: FAIL block sizes Q4_K=%zu Q6_K=%zu\n", sizeof(BlockQ4_K),
               sizeof(BlockQ6_K));
        return 1;
    }

    BlockQ4_K bk4 = {};
    bk4.d = f32_to_fp16(0.25f);
    bk4.dmin = f32_to_fp16(0.125f);
    for (int i = 0; i < 12; i++) {
        bk4.scales[i] = (uint8_t)((i * 7 + 3) & 0x3F);
    }
    for (int i = 0; i < 128; i++) {
        bk4.qs[i] = (uint8_t)(((i * 5) & 0x0F) | (((i * 3 + 1) & 0x0F) << 4));
    }
    float f4[256];
    dequant_q4_k_block(bk4, f4);
    BlockQ8_0 q8_4[8];
    quantize_f32_to_q8_0(f4, q8_4, 256);
    float err4 = 0.0f, max4 = 1e-6f;
    for (int b = 0; b < 8; b++) {
        float sc = fp16_to_f32(q8_4[b].d);
        for (int j = 0; j < 32; j++) {
            float ref = f4[b * 32 + j];
            max4 = std::max(max4, fabsf(ref));
            err4 = std::max(err4, fabsf(sc * (float)q8_4[b].qs[j] - ref));
        }
    }

    float rel4 = err4 / max4;
    if (rel4 > 0.01f) {
        printf("petrallm --selftest: FAIL Q4_K roundtrip rel=%.5f\n", rel4);
        ok = 0;
    }

    /* 2. Verify Q6_K dequant -> Q8_0 roundtrip */
    BlockQ6_K bk6 = {};
    bk6.d = f32_to_fp16(0.05f);
    for (int i = 0; i < 16; i++) {
        bk6.scales[i] = (int8_t)((i & 7) - 3);
    }
    for (int i = 0; i < 128; i++) {
        bk6.ql[i] = (uint8_t)((i * 11 + 5) & 0xFF);
    }
    for (int i = 0; i < 64; i++) {
        bk6.qh[i] = (uint8_t)((i * 13 + 7) & 0xFF);
    }
    float f6[256];
    dequant_q6_k_block(bk6, f6);
    BlockQ8_0 q8_6[8];
    quantize_f32_to_q8_0(f6, q8_6, 256);
    float err6 = 0.0f, max6 = 1e-6f;
    for (int b = 0; b < 8; b++) {
        float sc = fp16_to_f32(q8_6[b].d);
        for (int j = 0; j < 32; j++) {
            float ref = f6[b * 32 + j];
            max6 = std::max(max6, fabsf(ref));
            err6 = std::max(err6, fabsf(sc * (float)q8_6[b].qs[j] - ref));
        }
    }

    float rel6 = err6 / max6;
    if (rel6 > 0.01f) {
        printf("petrallm --selftest: FAIL Q6_K roundtrip rel=%.5f\n", rel6);
        ok = 0;
    }

    printf("petrallm --selftest: code: %s\n", PETRALLM_CODEGEN);

    /* 3. Verify AVX2 Q8_0, Q4_K, IQ4_XS, IQ4_NL & Q5_K dot products against scalar reference */
    const bool run_avx2_tests = g_has_avx2 && g_has_f16c;
    if (!run_avx2_tests) {
        printf("petrallm --selftest: AVX2/FMA/F16C SKIP (not supported by CPU)\n");
    } else {
        float xvec[256];
        for (int i = 0; i < 256; i++) {
            xvec[i] = sinf((float)(i + 1) * 0.13f);
        }
        float ref_dot = 0.0f;
        for (int b = 0; b < 8; b++) {
            float sc = fp16_to_f32(q8_4[b].d);
            for (int j = 0; j < 32; j++) {
                ref_dot += sc * (float)q8_4[b].qs[j] * xvec[b * 32 + j];
            }
        }

        float got_dot = dot_q8_0_f32_avx2(q8_4, xvec, 8);
        if (fabsf(got_dot - ref_dot) > 1e-5f * (1.0f + fabsf(ref_dot))) {
            printf("petrallm --selftest: FAIL Q8_0 AVX2 dot (got=%.6f ref=%.6f)\n", got_dot,
                   ref_dot);
            ok = 0;
        }

        float ref_q4k = 0.0f;
        for (int i = 0; i < 256; i++) {
            ref_q4k += f4[i] * xvec[i];
        }

        float got_q4k = dot_q4_k_f32_avx2(&bk4, xvec, 1);
        if (fabsf(got_q4k - ref_q4k) > 1e-4f * (1.0f + fabsf(ref_q4k))) {
            printf("petrallm --selftest: FAIL Q4_K AVX2 dot (got=%.6f ref=%.6f)\n", got_q4k,
                   ref_q4k);
            ok = 0;
        }

        BlockIQ4_XS biq = {};
        biq.d = f32_to_fp16(0.01f);
        biq.scales_h = 0x9B4Eu;
        for (int i = 0; i < 4; i++) {
            biq.scales_l[i] = (uint8_t)(0x25 + i * 0x33);
        }
        for (int i = 0; i < 128; i++) {
            biq.qs[i] = (uint8_t)(((i * 7 + 3) & 0x0F) | (((i * 5 + 9) & 0x0F) << 4));
        }
        float fiq[256];
        dequant_iq4_xs_block(biq, fiq);
        float ref_iq = 0.0f;
        for (int i = 0; i < 256; i++) {
            ref_iq += fiq[i] * xvec[i];
        }

        float got_iq = dot_iq4_xs_f32_avx2(&biq, xvec, 1);
        if (fabsf(got_iq - ref_iq) > 1e-4f * (1.0f + fabsf(ref_iq))) {
            printf("petrallm --selftest: FAIL IQ4_XS AVX2 dot (got=%.6f ref=%.6f)\n", got_iq,
                   ref_iq);
            ok = 0;
        }

        BlockIQ4_NL bnl[8] = {};
        float fnl[256];
        for (int b = 0; b < 8; b++) {
            bnl[b].d = f32_to_fp16(0.02f * (float)(b + 1));
            for (int j = 0; j < 16; j++) {
                bnl[b].qs[j] = (uint8_t)(((b * 3 + j) & 0x0F) | (((j * 5 + 1) & 0x0F) << 4));
            }
            dequant_iq4_nl_block(bnl[b], fnl + b * 32);
        }
        float ref_nl = 0.0f;
        for (int i = 0; i < 256; i++) {
            ref_nl += fnl[i] * xvec[i];
        }

        float got_nl = dot_iq4_nl_f32_avx2(bnl, xvec, 8);
        if (fabsf(got_nl - ref_nl) > 1e-4f * (1.0f + fabsf(ref_nl))) {
            printf("petrallm --selftest: FAIL IQ4_NL AVX2 dot (got=%.6f ref=%.6f)\n", got_nl,
                   ref_nl);
            ok = 0;
        }

        BlockQ5_K bk5 = {};
        bk5.d = f32_to_fp16(0.15f);
        bk5.dmin = f32_to_fp16(0.05f);
        for (int i = 0; i < 12; i++) {
            bk5.scales[i] = (uint8_t)((i * 9 + 5) & 0x3F);
        }
        for (int i = 0; i < 32; i++) {
            bk5.qh[i] = (uint8_t)((i * 29 + 11) & 0xFF);
        }
        for (int i = 0; i < 128; i++) {
            bk5.qs[i] = (uint8_t)(((i * 3 + 2) & 0x0F) | (((i * 7 + 4) & 0x0F) << 4));
        }
        float f5[256];
        dequant_q5_k_block(bk5, f5);
        float ref_q5 = 0.0f;
        for (int i = 0; i < 256; i++) {
            ref_q5 += f5[i] * xvec[i];
        }

        float got_q5 = dot_dequant_k_f32_avx2((const uint8_t *)&bk5, GGML_Q5_K, xvec, 1);
        if (fabsf(got_q5 - ref_q5) > 1e-4f * (1.0f + fabsf(ref_q5))) {
            printf("petrallm --selftest: FAIL Q5_K AVX2 dot (got=%.6f ref=%.6f)\n", got_q5, ref_q5);
            ok = 0;
        }

        /* 3b. Verify Stage 9 UD-IQ4_XS quant types: Q2_K, Q3_K, Q4_1, Q5_0, Q5_1 */
        BlockQ2_K bk2 = {};
        bk2.d = f32_to_fp16(0.2f);
        bk2.dmin = f32_to_fp16(0.1f);
        for (int i = 0; i < 16; i++) {
            bk2.scales[i] = (uint8_t)((i & 0xF) | (((i * 3 + 1) & 0xF) << 4));
        }
        for (int i = 0; i < 64; i++) {
            bk2.qs[i] = (uint8_t)((i * 37 + 19) & 0xFF);
        }
        float f2[256];
        dequant_q2_k_block(bk2, f2);
        float ref_q2 = 0.0f;
        for (int i = 0; i < 256; i++) {
            ref_q2 += f2[i] * xvec[i];
        }

        float got_q2 = dot_row_any_avx2((const uint8_t *)&bk2, GGML_Q2_K, xvec, 256);
        if (fabsf(got_q2 - ref_q2) > 1e-4f * (1.0f + fabsf(ref_q2))) {
            printf("petrallm --selftest: FAIL Q2_K AVX2 dot (got=%.6f ref=%.6f)\n", got_q2, ref_q2);
            ok = 0;
        }

        BlockQ3_K bk3 = {};
        bk3.d = f32_to_fp16(0.05f);
        for (int i = 0; i < 32; i++) {
            bk3.hmask[i] = (uint8_t)((i * 19 + 5) & 0xFF);
        }
        for (int i = 0; i < 64; i++) {
            bk3.qs[i] = (uint8_t)((i * 23 + 7) & 0xFF);
        }
        for (int i = 0; i < 12; i++) {
            bk3.scales[i] = (uint8_t)((i * 13 + 3) & 0xFF);
        }
        float f3[256];
        dequant_q3_k_block(bk3, f3);
        float ref_q3 = 0.0f;
        for (int i = 0; i < 256; i++) {
            ref_q3 += f3[i] * xvec[i];
        }

        float got_q3 = dot_row_any_avx2((const uint8_t *)&bk3, GGML_Q3_K, xvec, 256);
        if (fabsf(got_q3 - ref_q3) > 1e-4f * (1.0f + fabsf(ref_q3))) {
            printf("petrallm --selftest: FAIL Q3_K AVX2 dot (got=%.6f ref=%.6f)\n", got_q3, ref_q3);
            ok = 0;
        }

        BlockQ4_1 b41[8] = {};
        BlockQ5_0 b50[8] = {};
        BlockQ5_1 b51[8] = {};
        float f41[256], f50[256], f51[256];
        for (int b = 0; b < 8; b++) {
            b41[b].d = f32_to_fp16(0.1f);
            b41[b].m = f32_to_fp16(-0.5f);
            b50[b].d = f32_to_fp16(0.08f);
            b50[b].qh[0] = 0x5A;
            b50[b].qh[1] = 0xA5;
            b50[b].qh[2] = 0x3C;
            b50[b].qh[3] = 0xC3;
            b51[b].d = f32_to_fp16(0.06f);
            b51[b].m = f32_to_fp16(-0.3f);
            b51[b].qh[0] = 0xF0;
            b51[b].qh[1] = 0x0F;
            b51[b].qh[2] = 0xAA;
            b51[b].qh[3] = 0x55;
            for (int j = 0; j < 16; j++) {
                uint8_t v = (uint8_t)(((b + j) & 0xF) | (((j * 3 + 2) & 0xF) << 4));
                b41[b].qs[j] = v;
                b50[b].qs[j] = v;
                b51[b].qs[j] = v;
            }
            dequant_q4_1_block(b41[b], f41 + b * 32);
            dequant_q5_0_block(b50[b], f50 + b * 32);
            dequant_q5_1_block(b51[b], f51 + b * 32);
        }
        float ref41 = 0, ref50 = 0, ref51 = 0;
        for (int i = 0; i < 256; i++) {
            ref41 += f41[i] * xvec[i];
            ref50 += f50[i] * xvec[i];
            ref51 += f51[i] * xvec[i];
        }

        if (fabsf(dot_row_any_avx2((const uint8_t *)b41, GGML_Q4_1, xvec, 256) - ref41) >
                1e-4f * (1.0f + fabsf(ref41)) ||
            fabsf(dot_row_any_avx2((const uint8_t *)b50, GGML_Q5_0, xvec, 256) - ref50) >
                1e-4f * (1.0f + fabsf(ref50)) ||
            fabsf(dot_row_any_avx2((const uint8_t *)b51, GGML_Q5_1, xvec, 256) - ref51) >
                1e-4f * (1.0f + fabsf(ref51))) {
            printf("petrallm --selftest: FAIL Q4_1/Q5_0/Q5_1 AVX2 dot\n");
            ok = 0;
        }

        /* 4. Synthetic Sparse MoE (Top-2 of 8 experts) routing & weighted SwiGLU check */
        const int E = 8, K_EXP = 2, D = 32;
        float r_logits[E] = {-1.2f, 0.4f, 2.1f, -0.5f, 1.3f, 0.0f, -2.0f, 0.9f};
        softmax_inplace(r_logits, E);
        int top_i[K_EXP] = {-1, -1};
        float top_w[K_EXP] = {-1.0f, -1.0f};
        for (int e = 0; e < E; e++) {
            if (r_logits[e] > top_w[0]) {
                top_w[1] = top_w[0];
                top_i[1] = top_i[0];
                top_w[0] = r_logits[e];
                top_i[0] = e;
            } else if (r_logits[e] > top_w[1]) {
                top_w[1] = r_logits[e];
                top_i[1] = e;
            }
        }
        float wsum = top_w[0] + top_w[1];
        top_w[0] /= wsum;
        top_w[1] /= wsum;
        float moe_out[D] = {};
        for (int k = 0; k < K_EXP; k++) {
            float scale = 0.25f * (float)(top_i[k] + 1);
            for (int d = 0; d < D; d++) {
                float g = xvec[d] * scale;
                moe_out[d] += top_w[k] * (g / (1.0f + expf(-g))) * (xvec[d + 32] + 1.0f);
            }
        }

        if (top_i[0] != 2 || top_i[1] != 4 || fabsf(top_w[0] + top_w[1] - 1.0f) > 1e-5f ||
            !std::isfinite(moe_out[0])) {
            printf("petrallm --selftest: FAIL MoE top-2 routing\n");
            ok = 0;
        }

        /* 4b. Verify Qwen4-Exp Gated DeltaNet single-pass AVX2 vs scalar reference */
        {
            const uint32_t Hk = 2, Hv = 4, Sv = 32;
            std::vector<float> st_avx(Hv * Sv * Sv, 0.0f), st_ref(Hv * Sv * Sv, 0.0f);
            std::vector<float> qv(Hk * Sv), kv(Hk * Sv), vv(Hv * Sv), gv(Hv), bv(Hv);
            std::vector<float> o_avx(Hv * Sv, 0.0f), o_ref(Hv * Sv, 0.0f);
            for (uint32_t i = 0; i < Hk * Sv; i++) {
                qv[i] = sinf((float)(i + 1) * 0.21f);
                kv[i] = cosf((float)(i + 1) * 0.17f);
            }
            for (uint32_t h = 0; h < Hk; h++) {
                l2norm_inplace(&qv[h * Sv], Sv, 1e-6f);
                l2norm_inplace(&kv[h * Sv], Sv, 1e-6f);
            }
            for (uint32_t i = 0; i < Hv * Sv; i++) {
                vv[i] = sinf((float)(i + 3) * 0.11f);
            }
            for (uint32_t h = 0; h < Hv; h++) {
                gv[h] = -0.25f * (float)(h + 1);
                bv[h] = 0.2f * (float)(h + 1);
            }
            for (int step = 0; step < 2; step++) {
                gdn_step_avx2(st_avx.data(), qv.data(), kv.data(), vv.data(), gv.data(), bv.data(),
                              o_avx.data(), Hk, Hv, Sv, 2);
                float sc = 1.0f / sqrtf((float)Sv);
                for (uint32_t h = 0; h < Hv; h++) {
                    uint32_t kh = h % Hk;
                    float dec = expf(gv[h]);
                    float *S = st_ref.data() + h * Sv * Sv;
                    for (uint32_t i = 0; i < Sv * Sv; i++) {
                        S[i] *= dec;
                    }
                    for (uint32_t j = 0; j < Sv; j++) {
                        float s = 0;
                        for (uint32_t i = 0; i < Sv; i++) {
                            s += S[j * Sv + i] * kv[kh * Sv + i];
                        }
                        float dj = (vv[h * Sv + j] - s) * bv[h];
                        for (uint32_t i = 0; i < Sv; i++) {
                            S[j * Sv + i] += dj * kv[kh * Sv + i];
                        }
                        float o = 0;
                        for (uint32_t i = 0; i < Sv; i++) {
                            o += S[j * Sv + i] * qv[kh * Sv + i];
                        }
                        o_ref[h * Sv + j] = o * sc;
                    }
                }
            }
            float gdn_err = 0.0f;
            for (uint32_t i = 0; i < Hv * Sv; i++) {
                gdn_err = std::max(gdn_err, fabsf(o_avx[i] - o_ref[i]));
            }

            if (gdn_err > 1e-5f || !std::isfinite(gdn_err)) {
                printf("petrallm --selftest: FAIL GDN AVX2 (err=%.6e)\n", gdn_err);
                ok = 0;
            }
        }

        /* 4c. Verify AVX2 exp256_ps, 2-row IQ4_XS/Q4_K dots, WorkerPool, and fused CPU MoE */
        {
            float exp_in[32], exp_out[32];
            for (int i = 0; i < 32; i++) {
                exp_in[i] = -90.0f + (float)i * 3.5f;
            }
            for (int i = 0; i < 32; i += 8) {
                _mm256_storeu_ps(exp_out + i, exp256_ps(_mm256_loadu_ps(exp_in + i)));
            }
            float max_rel = 0.0f;
            for (int i = 0; i < 32; i++) {
                float ref = expf(exp_in[i]);
                float diff = fabsf(exp_out[i] - ref);

                float rel = (ref > 1e-30f) ? (diff / ref) : diff;
                if (rel > max_rel) {
                    max_rel = rel;
                }
            }

            if (max_rel > 1e-5f || !std::isfinite(max_rel)) {
                printf("petrallm --selftest: FAIL exp256_ps (max_rel=%.6e)\n", max_rel);
                ok = 0;
            }

            /* 2-row IQ4_XS and Q4_K dot products vs 1-row references */
            BlockIQ4_XS iq_rows[2] = {biq, biq};
            iq_rows[1].d = f32_to_fp16(0.03f);
            for (int i = 0; i < 128; i++) {
                iq_rows[1].qs[i] = (uint8_t)(((i * 5) & 0xF) | (((i * 9 + 1) & 0xF) << 4));
            }
            float i2_0 = 0.0f, i2_1 = 0.0f;
            dot_iq4_xs_2rows_avx2(&iq_rows[0], &iq_rows[1], xvec, 1, i2_0, i2_1);
            float i1_0 = dot_iq4_xs_f32_avx2(&iq_rows[0], xvec, 1);

            float i1_1 = dot_iq4_xs_f32_avx2(&iq_rows[1], xvec, 1);
            if (fabsf(i2_0 - i1_0) > 1e-4f || fabsf(i2_1 - i1_1) > 1e-4f) {
                printf("petrallm --selftest: FAIL dot_iq4_xs_2rows (%.6f vs %.6f, %.6f vs %.6f)\n",
                       i2_0, i1_0, i2_1, i1_1);
                ok = 0;
            }

            BlockQ4_K q4_rows[2] = {bk4, bk4};
            q4_rows[1].d = f32_to_fp16(0.18f);
            for (int i = 0; i < 128; i++) {
                q4_rows[1].qs[i] = (uint8_t)(((i * 11) & 0xF) | (((i * 3 + 5) & 0xF) << 4));
            }
            float q2_0 = 0.0f, q2_1 = 0.0f;
            dot_q4_k_2rows_avx2(&q4_rows[0], &q4_rows[1], xvec, 1, q2_0, q2_1);
            float q1_0 = dot_q4_k_f32_avx2(&q4_rows[0], xvec, 1);

            float q1_1 = dot_q4_k_f32_avx2(&q4_rows[1], xvec, 1);
            if (fabsf(q2_0 - q1_0) > 1e-4f || fabsf(q2_1 - q1_1) > 1e-4f) {
                printf("petrallm --selftest: FAIL dot_q4_k_2rows (%.6f vs %.6f, %.6f vs %.6f)\n",
                       q2_0, q1_0, q2_1, q1_1);
                ok = 0;
            }

            /* Q8_K integer AVX2 dots (IQ4_XS and Q4_K) + 2-row FP32 dot vs exact references */
            BlockQ8_K q8x[1];
            quantize_f32_to_q8_k(xvec, q8x, 256);
            float iq8_0 = 0.0f, iq8_1 = 0.0f;
            dot_iq4_xs_q8k_2rows_avx2(&iq_rows[0], &iq_rows[1], q8x, 1, iq8_0, iq8_1);
            BlockQ8_K q8px[1];
            q8k_to_iq4_pair_order(q8x, q8px, 1);
            const BlockIQ4_XS *iq_r4[4] = {&iq_rows[0], &iq_rows[1], &iq_rows[0], &iq_rows[1]};
            float iq8_4[4];
            dot_iq4_xs_q8kp_avx2<4>(iq_r4, q8px, 1, 0, iq8_4);
            float iq8_40 = iq8_4[0], iq8_41 = iq8_4[1], iq8_42 = iq8_4[2], iq8_43 = iq8_4[3];
            float iq8_s0 = dot_iq4_xs_q8k_avx2(&iq_rows[0], q8x, 1);
            float iq8_s1 = dot_iq4_xs_q8k_avx2(&iq_rows[1], q8x, 1);
            float xq8_f[256];
            for (int i = 0; i < 256; i++) {
                xq8_f[i] = q8x[0].d * (float)q8x[0].qs[i];
            }
            float iq_qref0 = dot_iq4_xs_f32_avx2(&iq_rows[0], xq8_f, 1);

            float iq_qref1 = dot_iq4_xs_f32_avx2(&iq_rows[1], xq8_f, 1);
            if (fabsf(iq8_0 - iq_qref0) > 1e-4f * (1.0f + fabsf(iq_qref0)) ||
                fabsf(iq8_1 - iq_qref1) > 1e-4f * (1.0f + fabsf(iq_qref1)) ||
                fabsf(iq8_40 - iq_qref0) > 1e-4f * (1.0f + fabsf(iq_qref0)) ||
                fabsf(iq8_41 - iq_qref1) > 1e-4f * (1.0f + fabsf(iq_qref1)) ||
                fabsf(iq8_42 - iq_qref0) > 1e-4f * (1.0f + fabsf(iq_qref0)) ||
                fabsf(iq8_43 - iq_qref1) > 1e-4f * (1.0f + fabsf(iq_qref1)) ||
                fabsf(iq8_s0 - iq_qref0) > 1e-4f * (1.0f + fabsf(iq_qref0)) ||
                fabsf(iq8_s1 - iq_qref1) > 1e-4f * (1.0f + fabsf(iq_qref1))) {
                printf("petrallm --selftest: FAIL dot_iq4_xs_q8k (%.6f vs %.6f, %.6f vs %.6f)\n",
                       iq8_0, iq_qref0, iq8_1, iq_qref1);
                ok = 0;
            }

            float q48_0 = 0.0f, q48_1 = 0.0f;
            dot_q4_k_q8k_2rows_avx2(&q4_rows[0], &q4_rows[1], q8x, 1, q48_0, q48_1);
            float q48_s0 = dot_q4_k_q8k_avx2(&q4_rows[0], q8x, 1);
            float q48_s1 = dot_q4_k_q8k_avx2(&q4_rows[1], q8x, 1);
            float q4_qref0 = dot_q4_k_f32_avx2(&q4_rows[0], xq8_f, 1);

            float q4_qref1 = dot_q4_k_f32_avx2(&q4_rows[1], xq8_f, 1);
            if (fabsf(q48_0 - q4_qref0) > 1e-4f * (1.0f + fabsf(q4_qref0)) ||
                fabsf(q48_1 - q4_qref1) > 1e-4f * (1.0f + fabsf(q4_qref1)) ||
                fabsf(q48_s0 - q4_qref0) > 1e-4f * (1.0f + fabsf(q4_qref0)) ||
                fabsf(q48_s1 - q4_qref1) > 1e-4f * (1.0f + fabsf(q4_qref1))) {
                printf("petrallm --selftest: FAIL dot_q4_k_q8k (%.6f vs %.6f, %.6f vs %.6f)\n",
                       q48_0, q4_qref0, q48_1, q4_qref1);
                ok = 0;
            }

            /* Multi-token ntok (NT=3) and wide many (nt=9) IQ4_XS & Q4_K dot products vs exact
             * 1-tok references */
            {
                const BlockQ8_K *qp_ptrs[9], *q_ptrs[9];
                BlockQ8_K q_arr[9], qp_arr[9];
                float iq_ref9[9], q4_ref9[9], iq_got9[9], q4_got9[9], iq_got3[3], q4_got3[3];
                for (int t = 0; t < 9; t++) {
                    float xt[256];
                    for (int i = 0; i < 256; i++) {
                        xt[i] = xvec[(i + t * 19) & 255] * (0.6f + 0.1f * (float)t);
                    }
                    quantize_f32_to_q8_k(xt, &q_arr[t], 256);
                    q8k_to_iq4_pair_order(&q_arr[t], &qp_arr[t], 1);
                    q_ptrs[t] = &q_arr[t];
                    qp_ptrs[t] = &qp_arr[t];
                    iq_ref9[t] = dot_iq4_xs_q8k_avx2(&iq_rows[0], &q_arr[t], 1);
                    q4_ref9[t] = dot_q4_k_q8k_avx2(&q4_rows[0], &q_arr[t], 1);
                }
                dot_iq4_xs_q8kp_ntok_avx2<3>(&iq_rows[0], qp_ptrs, 1, iq_got3);
                dot_q4_k_q8k_ntok_avx2<3>(&q4_rows[0], q_ptrs, 1, q4_got3);
                dot_iq4_xs_q8kp_many_avx2(&iq_rows[0], qp_ptrs, 9u, 1u, iq_got9);
                dot_q4_k_q8k_many_avx2(&q4_rows[0], q_ptrs, 9u, 1u, q4_got9);
                for (int t = 0; t < 9; t++) {
                    if (fabsf(iq_got9[t] - iq_ref9[t]) > 1e-4f * (1.0f + fabsf(iq_ref9[t])) ||
                        fabsf(q4_got9[t] - q4_ref9[t]) > 1e-4f * (1.0f + fabsf(q4_ref9[t])) ||
                        (t < 3 &&
                         (fabsf(iq_got3[t] - iq_ref9[t]) > 1e-4f * (1.0f + fabsf(iq_ref9[t])) ||
                          fabsf(q4_got3[t] - q4_ref9[t]) > 1e-4f * (1.0f + fabsf(q4_ref9[t]))))) {
                        printf("petrallm --selftest: FAIL multi-tok IQ4/Q4K dot (t=%d)\n", t);
                        ok = 0;
                        break;
                    }
                }
            }
            /* Q8_K integer AVX2 dots for Q5_K and Q6_K (1-row and 2-row) vs exact xq8_f references
             */
            BlockQ5_K q5_rows[2] = {bk5, bk5};
            q5_rows[1].d = f32_to_fp16(0.22f);
            q5_rows[1].dmin = f32_to_fp16(0.07f);
            for (int i = 0; i < 32; i++) {
                q5_rows[1].qh[i] = (uint8_t)((i * 17 + 9) & 0xFF);
            }
            float q58_0 = 0.0f, q58_1 = 0.0f;
            dot_q5_k_q8k_2rows_avx2(&q5_rows[0], &q5_rows[1], q8x, 1, q58_0, q58_1);
            float q58_s0 = dot_q5_k_q8k_avx2(&q5_rows[0], q8x, 1);
            float q58_s1 = dot_q5_k_q8k_avx2(&q5_rows[1], q8x, 1);
            float q5_qref0 =
                dot_dequant_k_f32_avx2((const uint8_t *)&q5_rows[0], GGML_Q5_K, xq8_f, 1);

            float q5_qref1 =
                dot_dequant_k_f32_avx2((const uint8_t *)&q5_rows[1], GGML_Q5_K, xq8_f, 1);
            if (fabsf(q58_0 - q5_qref0) > 1e-4f * (1.0f + fabsf(q5_qref0)) ||
                fabsf(q58_1 - q5_qref1) > 1e-4f * (1.0f + fabsf(q5_qref1)) ||
                fabsf(q58_s0 - q5_qref0) > 1e-4f * (1.0f + fabsf(q5_qref0)) ||
                fabsf(q58_s1 - q5_qref1) > 1e-4f * (1.0f + fabsf(q5_qref1))) {
                printf("petrallm --selftest: FAIL dot_q5_k_q8k (%.6f vs %.6f, %.6f vs %.6f)\n",
                       q58_0, q5_qref0, q58_1, q5_qref1);
                ok = 0;
            }

            BlockQ6_K q6_rows[2] = {bk6, bk6};
            q6_rows[1].d = f32_to_fp16(0.19f);
            for (int i = 0; i < 64; i++) {
                q6_rows[1].qh[i] = (uint8_t)((i * 23 + 13) & 0xFF);
            }
            float q68_0 = 0.0f, q68_1 = 0.0f;
            dot_q6_k_q8k_2rows_avx2(&q6_rows[0], &q6_rows[1], q8x, 1, q68_0, q68_1);
            float q68_s0 = dot_q6_k_q8k_avx2(&q6_rows[0], q8x, 1);
            float q68_s1 = dot_q6_k_q8k_avx2(&q6_rows[1], q8x, 1);
            float q6_qref0 =
                dot_dequant_k_f32_avx2((const uint8_t *)&q6_rows[0], GGML_Q6_K, xq8_f, 1);

            float q6_qref1 =
                dot_dequant_k_f32_avx2((const uint8_t *)&q6_rows[1], GGML_Q6_K, xq8_f, 1);
            if (fabsf(q68_0 - q6_qref0) > 1e-4f * (1.0f + fabsf(q6_qref0)) ||
                fabsf(q68_1 - q6_qref1) > 1e-4f * (1.0f + fabsf(q6_qref1)) ||
                fabsf(q68_s0 - q6_qref0) > 1e-4f * (1.0f + fabsf(q6_qref0)) ||
                fabsf(q68_s1 - q6_qref1) > 1e-4f * (1.0f + fabsf(q6_qref1))) {
                printf("petrallm --selftest: FAIL dot_q6_k_q8k (%.6f vs %.6f, %.6f vs %.6f)\n",
                       q68_0, q6_qref0, q68_1, q6_qref1);
                ok = 0;
            }

            float f2_0 = 0.0f, f2_1 = 0.0f;
            dot_f32_2rows_avx2(f4, f6, xvec, 256, f2_0, f2_1);

            if (fabsf(f2_0 - dot_f32_avx2(f4, xvec, 256)) > 1e-4f ||
                fabsf(f2_1 - dot_f32_avx2(f6, xvec, 256)) > 1e-4f) {
                printf("petrallm --selftest: FAIL dot_f32_2rows\n");
                ok = 0;
            }

            /* BF16 KV cache AVX2 conversion, dot, and fmadd checks */
            uint16_t bf_kv[131];
            float bf_ref[131], bf_dst[131] = {}, bf_dst_ref[131] = {};
            copy_f32_to_bf16_avx2(bf_kv, xvec, 131);
            for (int i = 0; i < 131; i++) {
                bf_ref[i] = bf16_to_f32(bf_kv[i]);
            }
            float bf_dot_got = dot_f32_bf16_avx2(f4, bf_kv, 131);
            float bf_dot_ref = dot_f32_avx2(f4, bf_ref, 131);
            fmadd_f32_bf16_avx2(bf_dst, bf_kv, 0.37f, 131);
            fmadd_f32_avx2(bf_dst_ref, bf_ref, 0.37f, 131);
            float bf_fm_err = 0.0f;
            for (int i = 0; i < 131; i++) {
                bf_fm_err = std::max(bf_fm_err, fabsf(bf_dst[i] - bf_dst_ref[i]));
            }

            if (fabsf(bf_dot_got - bf_dot_ref) > 1e-4f * (1.0f + fabsf(bf_dot_ref)) ||
                bf_fm_err > 1e-5f) {
                printf("petrallm --selftest: FAIL BF16 KV AVX2 (dot=%.6f vs %.6f, fm_err=%.6e)\n",
                       bf_dot_got, bf_dot_ref, bf_fm_err);
                ok = 0;
            }

            /* Fused 2-pass parallel CPU MoE (Q8_K integer path) across WorkerPool vs FP32 reference
             */
            const uint32_t E = 4, Kexp = 2, Fexp = 256, Dm = 256;
            CpuTensor tg, tu, td;
            tg.type = GGML_IQ4_XS;
            tu.type = GGML_IQ4_XS;
            td.type = GGML_Q4_K;
            size_t g_rb = CpuTensor::bytes_for(tg.type, Dm);
            size_t d_rb = CpuTensor::bytes_for(td.type, Fexp);
            tg.data.resize((size_t)E * Fexp * g_rb);
            tu.data.resize((size_t)E * Fexp * g_rb);
            td.data.resize((size_t)E * Dm * d_rb);
            for (uint32_t e = 0; e < E; e++) {
                for (uint32_t m = 0; m < Fexp; m++) {
                    memcpy(tg.data.data() + ((size_t)e * Fexp + m) * g_rb, &iq_rows[(e + m) & 1],
                           g_rb);
                    memcpy(tu.data.data() + ((size_t)e * Fexp + m) * g_rb,
                           &iq_rows[(e + m + 1) & 1], g_rb);
                }
                for (uint32_t m = 0; m < Dm; m++) {
                    memcpy(td.data.data() + ((size_t)e * Dm + m) * d_rb, &q4_rows[(e + m) & 1],
                           d_rb);
                }
            }
            uint32_t te[2] = {1, 3};
            float tw[2] = {0.65f, 0.35f};
            std::vector<float> hb_all((size_t)Kexp * Fexp), out_fused(Dm, 0.0f), out_ref(Dm, 0.0f);
            run_moe_cpu_fused(tg, tu, td, te, tw, Kexp, Fexp, Dm, xvec, hb_all.data(),
                              out_fused.data(), 4);
            /* Exact sequential Q8_K reference (must match run_moe_cpu_fused to <= 1e-5f) */
            std::vector<float> out_qref(Dm, 0.0f);
            std::vector<float> rhb(Fexp), rhb2(Fexp), rout(Dm), xq_in(Dm), rhb_q(Fexp);
            BlockQ8_K qin_ref[1], qhb_ref[1];
            quantize_f32_to_q8_k(xvec, qin_ref, Dm);
            for (uint32_t i = 0; i < Dm; i++) {
                xq_in[i] = qin_ref[0].d * (float)qin_ref[0].qs[i];
            }
            for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                uint32_t e = te[k_i];
                cpu_gemv_any(tg, (size_t)e * Fexp * g_rb, Fexp, Dm, xq_in.data(), rhb.data(), 1);
                cpu_gemv_any(tu, (size_t)e * Fexp * g_rb, Fexp, Dm, xq_in.data(), rhb2.data(), 1);
                for (uint32_t i = 0; i < Fexp; i++) {
                    float g = rhb[i];
                    rhb[i] = (g / (1.0f + expf(-g))) * rhb2[i];
                }
                quantize_f32_to_q8_k(rhb.data(), qhb_ref, Fexp);
                for (uint32_t i = 0; i < Fexp; i++) {
                    rhb_q[i] = qhb_ref[0].d * (float)qhb_ref[0].qs[i];
                }
                cpu_gemv_any(td, (size_t)e * Dm * d_rb, Dm, Fexp, rhb_q.data(), rout.data(), 1);
                fmadd_f32_avx2(out_qref.data(), rout.data(), tw[k_i], Dm);
            }
            float moe_qrel = 0.0f;
            uint32_t bad_qm = 0;
            for (uint32_t m = 0; m < Dm; m++) {
                float rel = fabsf(out_fused[m] - out_qref[m]) / (1.0f + fabsf(out_qref[m]));
                if (rel > moe_qrel) {
                    moe_qrel = rel;
                    bad_qm = m;
                }
            }

            if (moe_qrel > 1e-5f || !std::isfinite(moe_qrel)) {
                printf("petrallm --selftest: FAIL fused CPU MoE Q8_K exact (rel=%.6e m=%u got=%.6f "
                       "ref=%.6f)\n",
                       moe_qrel, bad_qm, out_fused[bad_qm], out_qref[bad_qm]);
                ok = 0;
            }

            /* FP32 unquantized reference (confirms 2-stage Q8_K quantization error stays bounded)
             */
            for (uint32_t k_i = 0; k_i < Kexp; k_i++) {
                uint32_t e = te[k_i];
                cpu_gemv_any(tg, (size_t)e * Fexp * g_rb, Fexp, Dm, xvec, rhb.data(), 1);
                cpu_gemv_any(tu, (size_t)e * Fexp * g_rb, Fexp, Dm, xvec, rhb2.data(), 1);
                for (uint32_t i = 0; i < Fexp; i++) {
                    float g = rhb[i];
                    rhb[i] = (g / (1.0f + expf(-g))) * rhb2[i];
                }
                cpu_gemv_any(td, (size_t)e * Dm * d_rb, Dm, Fexp, rhb.data(), rout.data(), 1);
                fmadd_f32_avx2(out_ref.data(), rout.data(), tw[k_i], Dm);
            }
            float moe_rel = 0.0f;
            uint32_t bad_m = 0;
            for (uint32_t m = 0; m < Dm; m++) {
                float rel = fabsf(out_fused[m] - out_ref[m]) / (1.0f + fabsf(out_ref[m]));
                if (rel > moe_rel) {
                    moe_rel = rel;
                    bad_m = m;
                }
            }

            if (moe_rel > 5e-2f || !std::isfinite(moe_rel)) {
                printf("petrallm --selftest: FAIL fused CPU MoE FP32 bound (rel=%.6e m=%u got=%.6f "
                       "ref=%.6f)\n",
                       moe_rel, bad_m, out_fused[bad_m], out_ref[bad_m]);
                ok = 0;
            }

            /* 4c2. Batched CPU GEMM (B=13, non-multiple of 4) parity against sequential
             * cpu_gemv_any */
            {
                const uint32_t BG = 13u, MG = 71u, KG = 256u;
                std::vector<float> Xg((size_t)BG * KG), Ygemm((size_t)BG * MG),
                    Yref((size_t)BG * MG);
                for (uint32_t t = 0; t < BG; t++) {
                    for (uint32_t i = 0; i < KG; i++) {
                        Xg[(size_t)t * KG + i] =
                            sinf((float)(t * 37u + i + 1u) * 0.071f) * (0.5f + 0.1f * (float)t);
                    }
                }

                auto check_gemm_type = [&](uint32_t qt, const char *name, const void *b0,
                                           const void *b1) {
                    CpuTensor W;
                    W.type = qt;
                    size_t rb = CpuTensor::bytes_for(qt, KG);
                    W.data.resize((size_t)MG * rb);
                    for (uint32_t m = 0; m < MG; m++) {
                        memcpy(W.data.data() + (size_t)m * rb, (m & 1u) ? b1 : b0, rb);
                    }
                    cpu_gemm_any(W, 0, MG, KG, Xg.data(), KG, Ygemm.data(), MG, BG, 4);
                    for (uint32_t t = 0; t < BG; t++) {
                        cpu_gemv_any(W, 0, MG, KG, Xg.data() + (size_t)t * KG,
                                     Yref.data() + (size_t)t * MG, 1);
                    }
                    float max_rel = 0.0f;
                    for (size_t i = 0; i < Ygemm.size(); i++) {
                        float r = fabsf(Ygemm[i] - Yref[i]) / (1.0f + fabsf(Yref[i]));
                        if (r > max_rel) {
                            max_rel = r;
                        }
                    }

                    if (max_rel > 1e-4f || !std::isfinite(max_rel)) {
                        printf("petrallm --selftest: FAIL cpu_gemm_any %s (max_rel=%.6e)\n", name,
                               max_rel);
                        ok = 0;
                    }
                };

                BlockQ8_0 q8_r1[8];
                for (int b = 0; b < 8; b++) {
                    q8_r1[b].d = f32_to_fp16(0.03f * (float)(b + 1));
                    for (int j = 0; j < 32; j++) {
                        q8_r1[b].qs[j] = (int8_t)(((b * 13 + j * 7) % 200) - 100);
                    }
                }
                BlockQ4_0 q40_r0[8], q40_r1[8];
                for (int b = 0; b < 8; b++) {
                    q40_r0[b].d = f32_to_fp16(0.05f * (float)(b + 1));
                    q40_r1[b].d = f32_to_fp16(0.04f * (float)(8 - b));
                    for (int j = 0; j < 16; j++) {
                        q40_r0[b].qs[j] = (uint8_t)(((b + j * 3) & 15) | (((j * 5 + 2) & 15) << 4));
                        q40_r1[b].qs[j] = (uint8_t)(((b * 7 + j) & 15) | (((j * 3 + 9) & 15) << 4));
                    }
                }
                uint16_t f16_r0[256], f16_r1[256];
                for (int i = 0; i < 256; i++) {
                    f16_r0[i] = f32_to_fp16(f4[i]);
                    f16_r1[i] = f32_to_fp16(f6[i]);
                }

                check_gemm_type(GGML_F32, "F32", f4, f6);
                check_gemm_type(GGML_F16, "F16", f16_r0, f16_r1);
                check_gemm_type(GGML_Q8_0, "Q8_0", q8_4, q8_r1);
                check_gemm_type(GGML_Q4_0, "Q4_0", q40_r0, q40_r1);
                check_gemm_type(GGML_Q4_K, "Q4_K", &q4_rows[0], &q4_rows[1]);
                check_gemm_type(GGML_IQ4_XS, "IQ4_XS", &iq_rows[0], &iq_rows[1]);
                check_gemm_type(GGML_Q5_K, "Q5_K", &q5_rows[0], &q5_rows[1]);
                check_gemm_type(GGML_Q6_K, "Q6_K", &q6_rows[0], &q6_rows[1]);

                /* Expert-grouped batched CPU MoE (B=10) parity against sequential run_moe_cpu_fused
                 * Test both row-parallel (nt=4) and expert-parallel single-barrier (nt=2) +
                 * 0xFFFFFFFF skip sentinels. */
                const uint32_t BM = 10u;
                std::vector<uint32_t> b_te((size_t)BM * Kexp);
                std::vector<float> b_tw((size_t)BM * Kexp);
                for (uint32_t t = 0; t < BM; t++) {
                    b_te[t * Kexp + 0] = (t * 3u + 1u) % E;
                    b_te[t * Kexp + 1] = (t * 3u + 2u) % E;
                    b_tw[t * Kexp + 0] = 0.6f + 0.02f * (float)(t & 3u);
                    b_tw[t * Kexp + 1] = 1.0f - b_tw[t * Kexp + 0];
                }
                std::vector<float> Ymoe_b((size_t)BM * Dm), Ymoe_ref((size_t)BM * Dm);
                for (uint32_t t = 0; t < BM; t++) {
                    run_moe_cpu_fused(tg, tu, td, b_te.data() + (size_t)t * Kexp,
                                      b_tw.data() + (size_t)t * Kexp, Kexp, Fexp, Dm,
                                      Xg.data() + (size_t)t * Dm, hb_all.data(),
                                      Ymoe_ref.data() + (size_t)t * Dm, 4);
                }
                for (int nt_try : {4, 2}) {
                    run_moe_cpu_batch(tg, tu, td, E, b_te.data(), b_tw.data(), Kexp, Fexp, Dm,
                                      Xg.data(), Dm, Ymoe_b.data(), Dm, BM, nt_try);
                    float bmoe_rel = 0.0f;
                    for (size_t i = 0; i < Ymoe_b.size(); i++) {
                        float r = fabsf(Ymoe_b[i] - Ymoe_ref[i]) / (1.0f + fabsf(Ymoe_ref[i]));
                        if (r > bmoe_rel) {
                            bmoe_rel = r;
                        }
                    }

                    if (bmoe_rel > 1e-4f || !std::isfinite(bmoe_rel)) {
                        printf("petrallm --selftest: FAIL run_moe_cpu_batch nt=%d (max_rel=%.6e)\n",
                               nt_try, bmoe_rel);
                        ok = 0;
                    }
                }
                /* Verify 0xFFFFFFFFu skip sentinel (simulating GPU-cached experts skipped by CPU
                 * MoE) */
                std::vector<uint32_t> b_te_skip = b_te;
                for (uint32_t t = 0; t < BM; t++) {
                    b_te_skip[t * Kexp + 1] = 0xFFFFFFFFu;
                }
                run_moe_cpu_batch(tg, tu, td, E, b_te_skip.data(), b_tw.data(), Kexp, Fexp, Dm,
                                  Xg.data(), Dm, Ymoe_b.data(), Dm, BM, 2);
                for (uint32_t t = 0; t < BM; t++) {
                    run_moe_cpu_fused(tg, tu, td, b_te.data() + (size_t)t * Kexp,
                                      b_tw.data() + (size_t)t * Kexp, 1u, Fexp, Dm,
                                      Xg.data() + (size_t)t * Dm, hb_all.data(),
                                      Ymoe_ref.data() + (size_t)t * Dm, 2);
                }
                float skip_rel = 0.0f;
                for (size_t i = 0; i < Ymoe_b.size(); i++) {
                    float r = fabsf(Ymoe_b[i] - Ymoe_ref[i]) / (1.0f + fabsf(Ymoe_ref[i]));
                    if (r > skip_rel) {
                        skip_rel = r;
                    }
                }

                if (skip_rel > 1e-4f || !std::isfinite(skip_rel)) {
                    printf("petrallm --selftest: FAIL run_moe_cpu_batch skip (max_rel=%.6e)\n",
                           skip_rel);
                    ok = 0;
                }
            }
            worker_pool().shutdown();
        }
    } /* end if (run_avx2_tests) */

    /* 4d. now_ms() (both QPC fallback and RDTSC path) and the TSC period measured by clock_init()
     */
    {
        int64_t q0, q1;
        uint64_t t0, t1;
        bool saved_tsc = g_clk.use_tsc;
        g_clk.use_tsc = false;
        clock_pair(q0, t0);
        double n0 = now_ms();
        g_clk.use_tsc = (g_clk.ms_per_tick > 0.0);
        double nt0 = now_ms();
        double prev = nt0;
        bool mono = true;
        for (int i = 0; i < 1000; i++) {
            double cur = now_ms();
            if (cur < prev) {
                mono = false;
                break;
            }

            prev = cur;
        }
        Sleep(50);
        double nt1 = now_ms();
        g_clk.use_tsc = false;
        double n1 = now_ms();
        clock_pair(q1, t1);
        g_clk.use_tsc = saved_tsc;
        double qms = (double)(q1 - q0) * g_clk.ms_per_qpc;
        double tms = (double)(t1 - t0) * g_clk.ms_per_tick;
        double nms = n1 - n0;

        double ntms = nt1 - nt0;
        if (g_clk.ms_per_tick <= 0.0 || !mono || qms < 45.0 || fabs(tms - qms) > 0.02 * qms ||
            nms < 45.0 || nms > qms * 1.02 + 0.1 || ntms < 45.0 ||
            fabs(ntms - qms) > 0.02 * qms + 0.2) {
            printf("petrallm --selftest: FAIL clock (QPC %.3f ms, TSC %.3f ms, now_ms_qpc %.3f ms, "
                   "now_ms_tsc %.3f ms, mono=%d over Sleep(50))\n",
                   qms, tms, nms, ntms, mono ? 1 : 0);
            ok = 0;
        }
    }

    /* 4e. WorkerPool: each part of each task runs once, while workers spin and after they blocked
       in WaitOnAddress (Sleep(5) > spin_us); a lost wake-up would show as a 100 ms WaitOnAddress
       timeout. */
    {
        std::atomic<uint32_t> parts[8] = {};
        WorkerPool::TaskFn count = [](void *p, int tid, int) {
            ((std::atomic<uint32_t> *)p)[tid].fetch_add(1u);
        };
        double cold_min = 1e9;
        uint32_t runs4 = 0, runs3 = 0;
        for (int i = 0; i < 400; i++) {
            bool cold = (i % 50) == 0;
            if (cold) {
                Sleep(5);
            }

            int nt = (i & 1) ? 3 : 4;
            double c0 = now_ms();
            worker_pool().run(nt, count, parts);

            if (cold) {
                cold_min = std::min(cold_min, now_ms() - c0);
            }

            if (nt == 4) {
                runs4++;
            } else {
                runs3++;
            }
        }
        worker_pool().shutdown();
        bool pool_ok = cold_min < 50.0;
        for (int t = 0; t < 8; t++) {
            pool_ok = pool_ok && parts[t].load() == (t < 3 ? runs4 + runs3 : (t == 3 ? runs4 : 0u));
        }

        if (!pool_ok) {
            printf("petrallm --selftest: FAIL WorkerPool (parts %u %u %u %u %u, fastest dispatch "
                   "after idle %.1f ms)\n",
                   parts[0].load(), parts[1].load(), parts[2].load(), parts[3].load(),
                   parts[4].load(), cold_min);
            ok = 0;
        }
    }

    if (run_avx2_tests) {
        if (!selftest_cpu_kernels()) {
            ok = 0;
        }

        selftest_bench();
    }

    /* 4g. GPU_QT_Q6_BF16 encoding and tile offsets equal tools/rdna2_asm.py (q6_bf16_pack and
          q6_bf16_tile_offsets, which the simulator checks against q8_bf16_gemv_x4) */
    {
        int8_t t[32];
        for (int i = 0; i < 32; i++) {
            t[i] = (int8_t)(((i * 7 + 3) % 64) - 32);
        }
        static const uint32_t want[6] = {0xFFE31AA3u, 0x626D4346u, 0x45FB7C29u,
                                         0xE885A4CCu, 0xCB13DDAFu, 0x2E9E0652u};
        uint32_t d6[6];
        PetraGpuEngine::q6_bf16_pack(t, d6);

        size_t tile = PetraGpuEngine::q6_bf16_tile(5u, 70u, 3u) +
                      (70u & 31u) * 16u; /* Mp=96, nb=5, m=70, b=3 */
        if (memcmp(d6, want, sizeof want) != 0 || tile != 11744u) {
            printf("petrallm --selftest: FAIL Q6_BF16 encoding (d0=0x%08X tile=%zu)\n", d6[0],
                   tile);
            ok = 0;
        }
    }

    /* 4f. prof_now_ms() gating, AsyncTokenWriter ordering, and priority-queue BPE tokenizer */
    {
        bool saved_p = g_profile;
        g_profile = false;
        double p0 = prof_now_ms();
        g_profile = true;
        double p1 = prof_now_ms();
        g_profile = saved_p;

        if (p0 != 0.0 || p1 <= 0.0) {
            printf("petrallm --selftest: FAIL prof_now_ms (off=%.6f on=%.6f)\n", p0, p1);
            ok = 0;
        }

        std::string got_out, exp_out;
        AsyncTokenWriter w;
        w.start([](void *c, const char *d, size_t n) { ((std::string *)c)->append(d, n); },
                &got_out);
        for (int i = 0; i < 60; i++) {
            std::string piece = "tok" + std::to_string(i) + " ";
            exp_out.append(piece);
            w.push(piece, i == 0);
        }
        w.finish();

        if (got_out != exp_out) {
            printf("petrallm --selftest: FAIL AsyncTokenWriter (got %zu bytes, expected %zu)\n",
                   got_out.size(), exp_out.size());
            ok = 0;
        }

        Tokenizer tk;
        tk.init_byte_tables();
        for (int b = 0; b < 256; b++) {
            tk.vocab.push_back(tk.b2u[b]);
        }
        tk.vocab.push_back("ab");   /* 256 */
        tk.vocab.push_back("abc");  /* 257 */
        tk.vocab.push_back("abab"); /* 258 */
        tk.merge_rank["a b"] = 0;
        tk.merge_rank["ab ab"] = 1;
        tk.merge_rank["ab c"] = 2;
        ModelConfig dummy_cfg;
        tk.build_maps(dummy_cfg);
        auto ids = tk.encode("ababc");

        /* "a b a b c" -> "ab ab c" -> "abab c" (rank 1 beats rank 2) */
        if (ids.size() != 2 || ids[0] != 258 || ids[1] != (int)'c') {
            printf("petrallm --selftest: FAIL BPE tokenizer (len=%zu)\n", ids.size());
            ok = 0;
        }
    }

    /* 5. Verify PetraGpuSubmitBatch Ring-3 syscall (live or PetraOS QEMU simulation mode) */
    HMODULE gmod = LoadLibraryA("petragpu.dll");
    bool batch_tested = false;

    if (gmod) {
        auto fn_info = (FnGpuGetInfo)GetProcAddress(gmod, "PetraGpuGetInfo");
        auto fn_create = (FnGpuCreateVmCtx)GetProcAddress(gmod, "PetraGpuCreateVmContext");
        auto fn_dest = (FnGpuDestroyCtx)GetProcAddress(gmod, "PetraGpuDestroyContext");
        auto fn_alloc = (FnGpuAllocVram)GetProcAddress(gmod, "PetraGpuAllocVram");
        auto fn_free = (FnGpuFreeVram)GetProcAddress(gmod, "PetraGpuFreeVram");
        auto fn_vmap = (FnGpuVmMapVram)GetProcAddress(gmod, "PetraGpuVmMapVram");
        auto fn_vunmap = (FnGpuVmUnmap)GetProcAddress(gmod, "PetraGpuVmUnmap");
        auto fn_pin = (FnGpuPinHost)GetProcAddress(gmod, "PetraGpuPinHost");
        auto fn_unpin = (FnGpuUnpinHost)GetProcAddress(gmod, "PetraGpuUnpinHost");
        auto fn_copy = (FnGpuSubmitCopy)GetProcAddress(gmod, "PetraGpuSubmitCopy");
        auto fn_batch = (FnGpuSubmitBatch)GetProcAddress(gmod, "PetraGpuSubmitBatch");
        auto fn_wait = (FnGpuWaitFence)GetProcAddress(gmod, "PetraGpuWaitFence");
        auto fn_mapf = (FnGpuMapFence)GetProcAddress(gmod, "PetraGpuMapFence");
        auto fn_wvram = (FnGpuWriteVram)GetProcAddress(gmod, "PetraGpuWriteVram");
        auto fn_mkib = (FnGpuCreateIB)GetProcAddress(gmod, "PetraGpuCreateIB");
        auto fn_subib = (FnGpuSubmitIB)GetProcAddress(gmod, "PetraGpuSubmitIB");
        auto fn_delib = (FnGpuDestroyIB)GetProcAddress(gmod, "PetraGpuDestroyIB");

        if (fn_info && fn_create && fn_dest && fn_alloc && fn_free && fn_vmap && fn_vunmap &&
            fn_batch && fn_wait) {
            PetraGpuInfoAbi ginfo = {};
            fn_info(&ginfo, sizeof(ginfo));
            uint64_t ctx = fn_create(0);
            uint64_t ctx2 =
                ctx ? fn_create(0) : 0; /* non-exclusive: second VM context must coexist */

            uint64_t vpa = 0, va = PETRALLM_ARENA_GVA, fence = 0;
            if (!ctx || !ctx2 || !fn_alloc(ctx, 4ull << 20, 0, &vpa) || !vpa ||
                (vpa & ((2ull << 20) - 1ull)) != 0 ||
                !fn_vmap(ctx, va, vpa, 4ull << 20, PETRAGPU_VM_WRITE | PETRAGPU_VM_EXE)) {
                printf("petrallm --selftest: FAIL GPU vm ctx/alloc/map (ctx=%llu ctx2=%llu "
                       "vpa=0x%llx)\n",
                       (unsigned long long)ctx, (unsigned long long)ctx2, (unsigned long long)vpa);

                if (ctx2) {
                    fn_dest(ctx2);
                }

                if (vpa) {
                    fn_free(ctx, vpa);
                }

                if (ctx) {
                    fn_dest(ctx);
                }

                ok = 0;
            } else {
                fn_dest(ctx2);
                bool shader_ready = true;

                if (ginfo.present && fn_pin && fn_unpin && fn_copy) {
                    /* Live GPU: upload a real gfx1030 s_endpgm shader before dispatching! */
                    uint32_t *pg = (uint32_t *)VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE,
                                                            PAGE_READWRITE);
                    uint64_t pg_gva = 0, cf = 0;

                    if (pg) {
                        pg[0] = 0xBF810000u; /* s_endpgm */

                        if (fn_pin(ctx, pg, 4096, &pg_gva)) {
                            shader_ready = fn_copy(ctx, va, pg_gva, 256, &cf) && fn_wait(ctx, cf);
                            fn_unpin(ctx, pg_gva);
                        } else {
                            shader_ready = false;
                        }

                        VirtualFree(pg, 0, MEM_RELEASE);
                    } else {
                        shader_ready = false;
                    }
                }

                uint64_t fence_uva = 0;

                if (!fn_mapf) {
                    printf("petrallm --selftest: FAIL PetraGpuMapFence missing\n");
                    ok = 0;
                } else if (ginfo.present) {
                    if (!fn_mapf(ctx, &fence_uva) || !fence_uva) {
                        printf("petrallm --selftest: FAIL PetraGpuMapFence live\n");
                        ok = 0;
                    }
                } else {
                    if (fn_mapf(ctx, &fence_uva) != 0) {
                        printf("petrallm --selftest: FAIL PetraGpuMapFence sim expected 0\n");
                        ok = 0;
                    }
                }

                PetraGpuDispatchAbi batch[8] = {};
                for (int i = 0; i < 8; i++) {
                    batch[i].shader_va = va;
                    batch[i].rsrc1 = COMPUTE_PGM_RSRC1__WGP_MODE_MASK |
                                     COMPUTE_PGM_RSRC1__MEM_ORDERED_MASK |
                                     COMPUTE_PGM_RSRC1__FWD_PROGRESS_MASK;
                    batch[i].rsrc2 = 0u;
                    batch[i].local_x = 32u;
                    batch[i].local_y = 1u;
                    batch[i].local_z = 1u;
                    batch[i].grid_x = 1u;
                    batch[i].grid_y = 1u;
                    batch[i].grid_z = 1u;
                    batch[i].num_user_sgprs = (i > 0 ? PETRAGPU_DISPATCH_BARRIER : 0u);
                }

                if (!shader_ready || !fn_batch(ctx, batch, 8u, &fence) || !fence ||
                    !fn_wait(ctx, fence)) {
                    printf("petrallm --selftest: FAIL PetraGpuSubmitBatch\n");
                    ok = 0;
                } else if (ginfo.present && fence_uva) {
                    _mm_lfence();
                    uint64_t got_f =
                        *(const volatile uint64_t *)(fence_uva + PETRAGPU_FENCE_MEC_OFF);

                    uint64_t exp_f = fence & ~PETRAGPU_FENCE_MEC_FLAG;
                    if (got_f < exp_f) {
                        printf("petrallm --selftest: FAIL host MEC fence got=%llu exp=%llu\n",
                               (unsigned long long)got_f, (unsigned long long)exp_f);
                        ok = 0;
                    } else {
                        batch_tested = true;
                    }
                } else {
                    batch_tested = true;
                }

                /* Kernel batch validation: one bad descriptor rejects the whole batch. */
                if (batch_tested) {
                    PetraGpuDispatchAbi bad[8];
                    memcpy(bad, batch, sizeof bad);
                    bad[5].shader_va = va + 4; /* not 256-byte aligned */

                    bool rej_ok = fn_batch(ctx, bad, 8u, &fence) == 0;
                    if (rej_ok) {
                        printf("petrallm --selftest: batch with invalid descriptor rejected ok\n");
                    } else {
                        printf("petrallm --selftest: FAIL invalid batch descriptor accepted\n");
                        ok = 0;
                    }

                    /* A batch without fence, then a fenced one behind it; a fence never issued
                     * fails at once. */
                    uint64_t f2 = 0;

                    bool nf_ok = fn_batch(ctx, batch, 8u, nullptr) &&
                                 fn_batch(ctx, batch, 1u, &f2) && f2 && fn_wait(ctx, f2) &&
                                 fn_wait(ctx, f2 + 1000000u) == 0;
                    if (nf_ok) {
                        printf("petrallm --selftest: unfenced batch and unissued fence ok\n");
                    } else {
                        printf("petrallm --selftest: FAIL unfenced batch / unissued fence\n");
                        ok = 0;
                    }

                    /* Inline MEC0 WriteVram and reusable host-RAM IB syscalls. */
                    bool ext_ok = (fn_wvram && fn_mkib && fn_subib && fn_delib);
                    if (ext_ok) {
                        uint32_t wbuf[16];
                        for (uint32_t i = 0; i < 16; i++) {
                            wbuf[i] = 0x50455452u + i;
                        }
                        uint64_t wf = 0;
                        ext_ok = fn_wvram(ctx, va + 256, wbuf, sizeof(wbuf), &wf) && wf &&
                                 fn_wait(ctx, wf) &&
                                 fn_wvram(ctx, va + 512, wbuf, sizeof(wbuf), nullptr) &&
                                 fn_wvram(ctx, va + 256, wbuf, 0, nullptr) == 0 &&
                                 fn_wvram(ctx, va + 256, wbuf, 3, nullptr) == 0 &&
                                 fn_wvram(ctx, va + 258, wbuf, 16, nullptr) == 0 &&
                                 fn_wvram(ctx, va + 256, wbuf, PETRAGPU_WRITE_VRAM_MAX + 4u,
                                          nullptr) == 0;
                        uint64_t ib = 0, ib_bad = 0, ibf = 0;
                        ext_ok = ext_ok && fn_mkib(ctx, bad, 8u, &ib_bad) == 0 &&
                                 fn_mkib(ctx, batch, 8u, &ib) && ib && fn_subib(ctx, ib, nullptr) &&
                                 fn_subib(ctx, ib, &ibf) && ibf && fn_wait(ctx, ibf) &&
                                 fn_delib(ctx, ib) && fn_subib(ctx, ib, &ibf) == 0 &&
                                 fn_delib(ctx, ib) == 0;

                        /* Measure 1536-descriptor SubmitBatch vs compiled SubmitIB (simulated
                         * context). */
                        if (ext_ok && !ginfo.present) {
                            std::vector<PetraGpuDispatchAbi> big(1536);
                            for (size_t i = 0; i < big.size(); i++) {
                                big[i] = batch[i & 7];
                            }

                            uint64_t big_ib = 0;
                            if (fn_mkib(ctx, big.data(), (uint32_t)big.size(), &big_ib) && big_ib) {
                                const int iters = 20;
                                double t0 = now_ms();
                                for (int it = 0; it < iters; it++) {
                                    uint64_t bf = 0;
                                    fn_batch(ctx, big.data(), (uint32_t)big.size(), &bf);
                                }
                                double batch_us = (now_ms() - t0) * 1000.0 / iters;
                                double t1 = now_ms();
                                for (int it = 0; it < iters; it++) {
                                    uint64_t ibf2 = 0;
                                    fn_subib(ctx, big_ib, &ibf2);
                                }
                                double ib_us = (now_ms() - t1) * 1000.0 / iters;
                                printf("petrallm --selftest: 1536-desc SubmitBatch=%.1f us  "
                                       "SubmitIB=%.1f us\n",
                                       batch_us, ib_us);
                                fn_delib(ctx, big_ib);
                            } else {
                                ext_ok = false;
                            }
                        }
                    }

                    if (ext_ok) {
                        printf("petrallm --selftest: WriteVram and IB ok\n");
                    } else {
                        printf("petrallm --selftest: FAIL WriteVram / IB\n");
                        ok = 0;
                    }

                    /* Negative VMID 1..7 isolation & bounds checks. */
                    {
                        auto fn_vmid0 =
                            (FnGpuCreateCtx)GetProcAddress(gmod, "PetraGpuCreateContext");
                        bool sec_ok =
                            (!fn_vmid0 ||
                             fn_vmid0() == 0); /* petrallm no longer holds TRUST_CAP_VMID0 */
                        /* Reserved kernel IB window & non-canonical bit-47 VAs must be rejected. */
                        sec_ok = sec_ok &&
                                 fn_vmap(ctx, (1ull << 47) - (16ull << 20), vpa, 4096,
                                         PETRAGPU_VM_WRITE) == 0 &&
                                 fn_vmap(ctx, (1ull << 47), vpa, 4096, PETRAGPU_VM_WRITE) == 0;

                        /* Read-only / non-exec VRAM mapping must reject WriteVram, SubmitCopy dst,
                         * and SubmitBatch/CreateIB. */
                        uint64_t ro_va = va + (8ull << 20);
                        if (fn_vmap(ctx, ro_va, vpa, 4096, 0)) {
                            uint32_t tmp_dw[4] = {1, 2, 3, 4};
                            PetraGpuDispatchAbi bad_nx = batch[0];
                            bad_nx.shader_va = ro_va;
                            uint64_t bad_ib = 0, dummy_f = 0;
                            sec_ok = sec_ok &&
                                     (!fn_wvram ||
                                      fn_wvram(ctx, ro_va, tmp_dw, sizeof(tmp_dw), nullptr) == 0) &&
                                     (!fn_copy || fn_copy(ctx, ro_va, va, 256, &dummy_f) == 0) &&
                                     fn_batch(ctx, &bad_nx, 1u, &dummy_f) == 0 &&
                                     (!fn_mkib || fn_mkib(ctx, &bad_nx, 1u, &bad_ib) == 0);
                            fn_vunmap(ctx, ro_va, 4096);
                        } else {
                            sec_ok = false;
                        }

                        if (sec_ok) {
                            printf("petrallm --selftest: VMID1..7 isolation checks ok\n");
                        } else {
                            printf("petrallm --selftest: FAIL VMID1..7 isolation checks\n");
                            ok = 0;
                        }
                    }
                }

                fn_vunmap(ctx, va, 4ull << 20);
                fn_free(ctx, vpa);
                fn_dest(ctx);
            }
        }
    }

    /* Live GPU: the --verify kernel checks (every GEMV format, norms, reductions, GDN, attention,
       LM head and argmax) on synthetic data, without a model. */
    {
        PetraGpuEngine eng;

        if (eng.init(64ull << 20)) {
            uint32_t kf = eng.selftest_kernels();
            if (kf != 0u || eng.gpu_err) {
                printf("petrallm --selftest: FAIL GPU kernels (%u failed)\n", kf);
                ok = 0;
            } else if (g_profile) {
                eng.bench_prefill_kernels();
            }

            eng.shutdown();
        } else {
            printf("petrallm --selftest: GPU kernels SKIP (no AMD GPU)\n");
        }
    }

    printf("petrallm --selftest: %s (Q4_K_rel=%.4f Q6_K_rel=%.4f Q8_AVX2=%s MoE-Top2=%s "
           "BatchSyscall=%s)\n",
           ok ? "PASS" : "FAIL", rel4, rel6, run_avx2_tests ? "ok" : "SKIP",
           run_avx2_tests ? "ok" : "SKIP", batch_tested ? "PASS" : "skip");
    return ok ? 0 : 1;
}
