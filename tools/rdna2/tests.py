"""Checks of the assembler, the simulator and the shaders."""
import math, random, struct

from .asm import (
    Asm, IMM, S, V, WaitcntError, bf16_to_f32, bits_f32, f16_to_f32, f32_bits, f32_to_bf16, f32_to_f16,
    waitcnt_imm)
from .sim import sim_wave32, sim_workgroup
from .shaders_ops import (
    RMSNORM_WG_REL_TOL, build_add_f32, build_add_rmsnorm_f32, build_argmax_p1_f32, build_argmax_p2_f32,
    build_copy_f32, build_flash_gqa_f32, build_gdn_conv_silu_f32, build_gdn_norm_gate_f32,
    build_gdn_step_f32, build_hc_collapse_f32, build_hc_combine_f32, build_hc_combine_rmsnorm_f32,
    build_hc_silu_scale_f32, build_qsa_flash_gqa_bf16_gate, build_qsa_flash_gqa_combine_gate,
    build_qsa_flash_gqa_split_bf16, build_qsa_qk_norm_rope_kv_bf16, build_rmsnorm_f32,
    build_rmsnorm_wg_f32, build_rope_neox_f32, build_splitk_add_rmsnorm_f32,
    build_splitk_hc_silu_scale_f32, build_splitk_reduce_bias_f32, build_swiglu_f32)
from .shaders_gemv import (
    build_iq4_xs_gemm4, build_iq4_xs_gemm4_dot2, build_iq4_xs_gemm8_dot2, build_iq4_xs_gemv_x4,
    build_pack_f16_xsum_batch_f32, build_q4_0_gemm4, build_q4_0_gemv_x4, build_q4_k32_gemm4,
    build_q4_k32_gemm4_dot2, build_q4_k32_gemm8_dot2, build_q4_k32_gemv_x4, build_q5_k32_gemm4,
    build_q5_k32_gemm8_dot2, build_q5_k32_gemv_x4, build_q6_bf16_gemv_x4, build_q6_k32_gemm4,
    build_q6_k32_gemm8_dot2, build_q6_k32_gemv_x4, build_q8_0_gemm4, build_q8_0_gemm8_dot2,
    build_q8_0_gemv_x4, build_q8_bf16_gemm4, build_q8_bf16_gemv_x4, q6_bf16_pack, q6_bf16_tile_offsets)
from .shaders_batch import (
    ARGMAX_PAIRS_WAVES, build_add_bias_batch_f32, build_add_rmsnorm_batch_f32, build_argmax_pairs_f32,
    build_flash_gqa_batch_f32, build_iq4_xs_moe_gemv_x4, build_moe_reduce_f32, build_moe_topk_route_f32,
    build_q4_k32_moe_gemv_x4, build_rmsnorm_batch_f32, build_rope_neox_batch_f32)
from .shaders_comp import (
    build_wm_alpha_rect, build_wm_blit_rect, build_wm_capture_uv, build_wm_capture_y,
    build_wm_cursor_blend, build_wm_rounded_edge, build_wm_scale_blit, build_wm_shadow_rect)
from .shaders_qwen4_batch import (
    build_gdn_conv_silu_batch_f32, build_gdn_norm_gate_batch_f32, build_gdn_step_batch_f32,
    build_hc_collapse_batch_f32, build_hc_combine_batch_f32, build_hc_rmsnorm_batch_f32,
    build_hc_silu_scale_batch_f32, build_moe_gather_f32, build_moe_scatter_add_f32,
    build_qsa_flash_gqa_bf16_gate_batch, build_qsa_qk_norm_rope_kv_bf16_batch)


# ----------------------------------------------------------------- Self-verify against silicon-proven shaders

def verify_known_shaders():
    # 1. Reference 17-dw splitk_reduce encoding check
    exp_red = [
        0x8F078706, 0x34020082, 0x4A020207, 0x7E040280, 0xBE870380, 0xDC308000, 0x03000001, 0xBF8C0000,
        0x06040702, 0x80000500, 0x82018001, 0x80078107, 0xBF0A0407, 0xBF85FFF7, 0xDC718000, 0x00020201,
        0xBF810000
    ]
    a = Asm()
    a.s_lshl_b32(7, 6, IMM(7)); a.v_lshlrev_b32(1, IMM(2), 0); a.v_add_nc_u32(1, 7, 1)
    a.v_mov_b32(2, IMM(0)); a.s_mov_b32(7, IMM(0)); a.label("loop")
    a.global_load_dword(3, 1, 0); a.s_waitcnt(0); a.v_add_f32(2, V(2), 3)
    a.s_add_u32(0, 0, 5); a.s_addc_u32(1, 1, IMM(0)); a.s_add_u32(7, 7, IMM(1))
    a.s_cmp_lt_u32(7, 4); a.s_cbranch_scc1("loop"); a.global_store_dword(1, 2, 2, glc=1); a.s_endpgm()
    got_red = a.resolve()
    assert got_red == exp_red, f"splitk mismatch: {[hex(x) for x in got_red]}"

    # 2. k_gfx1030_swiglu_f32 (19 dw)
    exp_swi = [
        0x8F058704, 0x34020082, 0x4A020205, 0xDC308000, 0x02000001, 0xDC308000, 0x03020001, 0xBF8C0000,
        0x100804FF, 0xBFB8AA3B, 0x7E084B04, 0x060808FF, 0x3F800000, 0x7E085504, 0x10040902, 0x10040702,
        0xDC718000, 0x00000201, 0xBF810000
    ]
    got_swi = build_swiglu_f32()
    assert got_swi == exp_swi, f"swiglu mismatch: {[hex(x) for x in got_swi]}"
    print("Known silicon-proven shaders reproduced 100% BIT-FOR-BIT!")

def verify_waitcnt_model():
    """Checks of the Scoreboard: each case is a small shader that must pass or raise WaitcntError."""
    def run(build, expect_error):
        a = Asm()
        build(a)
        a.s_endpgm()
        mem = bytearray(4096)
        try:
            sim_wave32(a.resolve(), mem, [0x100, 0])
        except WaitcntError:
            assert expect_error, "scoreboard: unexpected WaitcntError"
            return
        assert not expect_error, "scoreboard: missing WaitcntError"

    def vm_no_wait(a):                     # VMEM result read with no wait
        a.global_load_dword(2, 0, 0)
        a.v_add_f32(3, V(2), 2)
    def vm_partial_ok(a):                  # in-order VMEM: vmcnt(1) covers the older load
        a.global_load_dword(2, 0, 0)
        a.global_load_dword(3, 0, 0)
        a.s_waitcnt(waitcnt_imm(vmcnt=1))
        a.v_add_f32(4, V(2), 2)
    def vm_partial_bad(a):                 # ... but not the newer one
        a.global_load_dword(2, 0, 0)
        a.global_load_dword(3, 0, 0)
        a.s_waitcnt(waitcnt_imm(vmcnt=1))
        a.v_add_f32(4, V(3), 3)
    def smem_partial_bad(a):               # SMEM can return out of order: lgkmcnt(1) covers nothing
        a.s_load_dword(10, 0, 125)
        a.s_load_dword(11, 0, 125)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=1))
        a.v_mov_b32(2, 10)
    def smem_zero_ok(a):
        a.s_load_dwordx16(16, 0, 125)
        a.s_load_dwordx16(32, 0, 125)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_mov_b32(2, 47)
    def lds_partial_ok(a):                 # LDS only: lgkmcnt is in order
        a.ds_swizzle_b32_xor(2, 0, 1)
        a.ds_swizzle_b32_xor(3, 0, 2)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=1))
        a.v_add_f32(4, V(2), 2)
    def stage21_pattern_bad(a):            # 2+2 SMEM pending, lgkmcnt(2): old pipelined GEMV wait
        a.s_load_dwordx16(16, 0, 125)
        a.s_load_dwordx16(32, 0, 125)
        a.s_load_dwordx16(48, 0, 125)
        a.s_load_dwordx16(64, 0, 125)
        a.s_waitcnt(waitcnt_imm(vmcnt=2, lgkmcnt=2))
        a.v_mov_b32(2, 16)
    def overwrite_bad(a):                  # ALU write to a register a load has not filled yet
        a.global_load_dword(2, 0, 0)
        a.v_mov_b32(2, IMM(0))
    def barrier_bad(a):                    # LDS write not covered by lgkmcnt(0) before s_barrier
        a.v_mov_b32(1, IMM(0))
        a.ds_write_b32(1, 0)
        a.s_barrier()
    run(vm_no_wait, True)
    run(vm_partial_ok, False)
    run(vm_partial_bad, True)
    run(smem_partial_bad, True)
    run(smem_zero_ok, False)
    run(lds_partial_ok, False)
    run(stage21_pattern_bad, True)
    run(overwrite_bad, True)
    run(barrier_bad, True)
    print("s_waitcnt scoreboard: 9 of 9 model checks PASS")

def test_rmsnorm_wg(rng):
    """rmsnorm_wg_f32 against the single-wave kernels it replaces (xn and res_hc bit-identical, out within
    RMSNORM_WG_REL_TOL relative) and against a float64 reference, incl. nw = 1, 3 and 32 waves."""
    wg_sh  = build_rmsnorm_wg_f32()
    rms_sh = build_rmsnorm_f32()
    sk_sh  = build_splitk_add_rmsnorm_f32()
    hcr_sh = build_hc_combine_rmsnorm_f32()
    eps = 1e-6
    X_VA, W_VA, O_VA, I_VA, P_VA = 0x1000, 0x10000, 0x20000, 0x800, 0x40000
    worst_rel = worst_ref = 0.0
    runs = 0

    def check(mem_new, mem_old, D, hc):
        nonlocal worst_rel, worst_ref
        n = hc * D
        assert mem_new[X_VA:X_VA + n * 4] == mem_old[X_VA:X_VA + n * 4], f"rmsnorm_wg xn differs (D={D})"
        o_new = struct.unpack_from(f'<{n}f', mem_new, O_VA)
        o_old = struct.unpack_from(f'<{n}f', mem_old, O_VA)
        xn = struct.unpack_from(f'<{n}f', mem_new, X_VA)
        wv = struct.unpack_from(f'<{n}f', mem_new, W_VA)
        for g in range(hc):
            seg = xn[g * D:(g + 1) * D]
            inv = 1.0 / math.sqrt(sum(v * v for v in seg) / D + eps)
            for i in range(D):
                k = g * D + i
                worst_rel = max(worst_rel, abs(o_new[k] - o_old[k]) / max(abs(o_old[k]), 1e-30))
                worst_ref = max(worst_ref, abs(o_new[k] - seg[i] * inv * wv[k]))

    for D in (128, 384, 1536, 4096):
        nw = D // 128
        for S in (0, 1, 3, 8, 9, 17):
            mem = bytearray(0x40000 + 17 * 4096 * 4)
            struct.pack_into(f'<{D}f', mem, X_VA, *[rng.uniform(-3, 3) for _ in range(D)])
            struct.pack_into(f'<{D}f', mem, W_VA, *[rng.uniform(0.5, 2.0) for _ in range(D)])
            if S:
                struct.pack_into(f'<{S*D}f', mem, P_VA, *[rng.uniform(-1, 1) for _ in range(S * D)])
            old = bytearray(mem)
            sim_workgroup(wg_sh, mem, [X_VA, 0, P_VA, 0, W_VA, 0, O_VA, 0, 0, 0,
                                       D, f32_bits(eps), S, D * 4, 1 if S else 0],
                          nw, tgid_x=0, lds_bytes=128, order_seed=D * 31 + S)
            if S == 0:
                sim_wave32(rms_sh, old, [X_VA, 0, W_VA, 0, O_VA, 0, D, f32_bits(eps)])
            else:
                sim_wave32(sk_sh, old, [X_VA, 0, P_VA, 0, W_VA, 0, O_VA, 0, D, f32_bits(eps), S, D * 4])
            check(mem, old, D, 1)
            runs += 1
    for D in (128, 1536):
        for hc in (1, 3):
            for S in (1, 4, 9):
                mem = bytearray(0x40000 + 9 * 1536 * 4)
                struct.pack_into(f'<{hc*D}f', mem, X_VA, *[rng.uniform(-2, 2) for _ in range(hc * D)])
                struct.pack_into(f'<{hc*D}f', mem, W_VA, *[rng.uniform(0.5, 2.0) for _ in range(hc * D)])
                struct.pack_into(f'<{hc}f', mem, I_VA, *[rng.uniform(-1, 1) for _ in range(hc)])
                struct.pack_into(f'<{S*D}f', mem, P_VA, *[rng.uniform(-1, 1) for _ in range(S * D)])
                old = bytearray(mem)
                for g in range(hc):
                    sim_workgroup(wg_sh, mem, [X_VA, 0, P_VA, 0, W_VA, 0, O_VA, 0, I_VA, 0,
                                               D, f32_bits(eps), S, D * 4, 3],
                                  D // 128, tgid_x=g, lds_bytes=128, order_seed=g + S)
                    sim_wave32(hcr_sh, old, [X_VA, 0, P_VA, 0, I_VA, 0, W_VA, 0, O_VA, 0,
                                             D, f32_bits(eps), S, D * 4], tgid_x=g)
                check(mem, old, D, hc)
                runs += 1
    assert worst_rel < RMSNORM_WG_REL_TOL, f"rmsnorm_wg out vs single-wave kernels rel={worst_rel}"
    assert worst_ref < 1e-5, f"rmsnorm_wg out vs float64 reference err={worst_ref}"
    print(f"rmsnorm_wg_f32 ({len(wg_sh)} dw, {runs} runs, D=128..4096, S=0..17, hc=1/3): PASS "
          f"(xn bit-identical, out rel diff vs 1-wave kernels={worst_rel:.2e}, err vs f64={worst_ref:.2e})")

# ----------------------------------------------------------------- Functional Tests

def run_tests():
    verify_known_shaders()
    verify_waitcnt_model()
    rng = random.Random(42)

    # Test 1: add_f32 & copy_f32
    add_sh = build_add_f32()
    cpy_sh = build_copy_f32()
    mem = bytearray(65536)
    N = 128
    A = [rng.uniform(-2, 2) for _ in range(N)]
    B = [rng.uniform(-2, 2) for _ in range(N)]
    struct.pack_into(f'<{N}f', mem, 0x1000, *A)
    struct.pack_into(f'<{N}f', mem, 0x2000, *B)
    for wg in range(N // 32):
        sim_wave32(add_sh, mem, [0x1000, 0, 0x2000, 0], tgid_x=wg)
    got = struct.unpack_from(f'<{N}f', mem, 0x1000)
    err = max(abs(got[i] - (A[i] + B[i])) for i in range(N))
    assert err < 1e-6, f"add_f32 err={err}"
    for wg in range(N // 32):
        sim_wave32(cpy_sh, mem, [0x3000, 0, 0x1000, 0], tgid_x=wg)
    got_c = struct.unpack_from(f'<{N}f', mem, 0x3000)
    assert got_c == got
    print(f"add_f32 ({len(add_sh)} dw) & copy_f32 ({len(cpy_sh)} dw): PASS (err={err:.2e})")

    # Test 2: dwordx4 rmsnorm_f32 & fused add_rmsnorm_f32 (D=1536)
    rms_sh = build_rmsnorm_f32()
    arm_sh = build_add_rmsnorm_f32()
    D = 1536
    X = [rng.uniform(-3, 3) for _ in range(D)]
    Y = [rng.uniform(-2, 2) for _ in range(D)]
    W = [rng.uniform(0.5, 2.0) for _ in range(D)]
    eps = 1e-6
    mem = bytearray(65536)
    struct.pack_into(f'<{D}f', mem, 0x1000, *X)
    struct.pack_into(f'<{D}f', mem, 0x4000, *W)
    sim_wave32(rms_sh, mem, [0x1000, 0, 0x4000, 0, 0x7000, 0, D, f32_bits(eps)])
    got = struct.unpack_from(f'<{D}f', mem, 0x7000)
    ss = sum(v * v for v in X) / D + eps
    inv = 1.0 / math.sqrt(ss)
    ref = [X[i] * inv * W[i] for i in range(D)]
    err = max(abs(got[i] - ref[i]) for i in range(D))
    assert err < 1e-5, f"rmsnorm err={err}"
    print(f"rmsnorm_f32 x4 ({len(rms_sh)} dw, D={D}): PASS (max_err={err:.2e})")

    struct.pack_into(f'<{D}f', mem, 0x1000, *X)
    struct.pack_into(f'<{D}f', mem, 0x2800, *Y)
    struct.pack_into(f'<{D}f', mem, 0x4000, *W)
    sim_wave32(arm_sh, mem, [0x1000, 0, 0x2800, 0, 0x4000, 0, 0x7000, 0, D, f32_bits(eps)])
    got_x = struct.unpack_from(f'<{D}f', mem, 0x1000)
    got_o = struct.unpack_from(f'<{D}f', mem, 0x7000)
    xy = [X[i] + Y[i] for i in range(D)]
    ss2 = sum(v * v for v in xy) / D + eps
    inv2 = 1.0 / math.sqrt(ss2)
    ref_o = [xy[i] * inv2 * W[i] for i in range(D)]
    err_x = max(abs(got_x[i] - xy[i]) for i in range(D))
    err_o = max(abs(got_o[i] - ref_o[i]) for i in range(D))
    assert err_x < 1e-6 and err_o < 1e-5, f"add_rmsnorm err_x={err_x} err_o={err_o}"
    print(f"add_rmsnorm_f32 x4 ({len(arm_sh)} dw, D={D}): PASS (err_x={err_x:.2e}, err_o={err_o:.2e})")

    # Test 3: rope_neox_f32 (in-place AND out-of-place to k_cache!)
    rope_sh = build_rope_neox_f32()
    H, HD = 12, 128
    half = HD // 2
    Q = [rng.uniform(-2, 2) for _ in range(H * HD)]
    cos_r = [math.cos(7.0 / (1000000.0 ** (2.0 * i / HD))) for i in range(half)]
    sin_r = [math.sin(7.0 / (1000000.0 ** (2.0 * i / HD))) for i in range(half)]
    mem = bytearray(65536)
    struct.pack_into(f'<{H*HD}f', mem, 0x1000, *Q)
    struct.pack_into(f'<{half}f', mem, 0x4000, *cos_r)
    struct.pack_into(f'<{half}f', mem, 0x5000, *sin_r)
    for h in range(H):
        sim_wave32(rope_sh, mem, [0x1000, 0, 0x6000, 0, 0x4000, 0, 0x5000, 0, HD * 4, half], tgid_x=h)
    got = struct.unpack_from(f'<{H*HD}f', mem, 0x6000)
    ref = list(Q)
    for h in range(H):
        for i in range(half):
            x0, x1 = Q[h*HD + i], Q[h*HD + half + i]
            ref[h*HD + i]        = x0 * cos_r[i] - x1 * sin_r[i]
            ref[h*HD + half + i] = x0 * sin_r[i] + x1 * cos_r[i]
    err = max(abs(got[i] - ref[i]) for i in range(H * HD))
    assert err < 1e-5, f"rope err={err}"
    print(f"rope_neox_f32 io ({len(rope_sh)} dw, H={H}, HD={HD}): PASS (max_err={err:.2e})")

    # Test 4: flash_gqa_f32 (H=12, KVH=2, HD=128, seq_len=9)
    gqa_sh = build_flash_gqa_f32()
    KVH, SEQ = 2, 9
    KV_MUL = H // KVH
    KV_DIM = KVH * HD
    Q = [rng.uniform(-1, 1) for _ in range(H * HD)]
    K = [rng.uniform(-1, 1) for _ in range(SEQ * KV_DIM)]
    V_arr = [rng.uniform(-1, 1) for _ in range(SEQ * KV_DIM)]
    mem = bytearray(262144)
    q_va, k_va, v_va, o_va = 0x1000, 0x10000, 0x20000, 0x30000
    struct.pack_into(f'<{len(Q)}f', mem, q_va, *Q)
    struct.pack_into(f'<{len(K)}f', mem, k_va, *K)
    struct.pack_into(f'<{len(V_arr)}f', mem, v_va, *V_arr)
    inv_sqrt = 1.0 / math.sqrt(HD)
    for kvh in range(KVH):
        for sh in range(KV_MUL):
            sim_wave32(gqa_sh, mem,
                       [q_va, 0, k_va, 0, v_va, 0, o_va, 0, SEQ, KV_DIM * 4, KV_MUL, f32_bits(inv_sqrt)],
                       tgid_x=kvh, tgid_y=sh)
    got = struct.unpack_from(f'<{H*HD}f', mem, o_va)
    ref = [0.0] * (H * HD)
    for h in range(H):
        kvh = h // KV_MUL
        scores = []
        for t in range(SEQ):
            d = sum(Q[h*HD + i] * K[t*KV_DIM + kvh*HD + i] for i in range(HD)) * inv_sqrt
            scores.append(d)
        mx = max(scores)
        ex = [math.exp(s - mx) for s in scores]
        sm = sum(ex)
        for t in range(SEQ):
            w = ex[t] / sm
            for i in range(HD):
                ref[h*HD + i] += w * V_arr[t*KV_DIM + kvh*HD + i]
    err = max(abs(got[i] - ref[i]) for i in range(H * HD))
    assert err < 1e-5, f"flash_gqa err={err}"
    print(f"flash_gqa_f32 ({len(gqa_sh)} dw, H={H}/{KVH}, HD={HD}, seq={SEQ}): PASS (max_err={err:.2e})")

    # Test 5: 2-stage parallel argmax (V=16384, 128 workgroups)
    am1_sh = build_argmax_p1_f32()
    am2_sh = build_argmax_p2_f32()
    V_N = 16384
    L = [rng.uniform(-10, 10) for _ in range(V_N)]
    L[12345] = 15.75
    mem = bytearray(131072)
    struct.pack_into(f'<{V_N}f', mem, 0x1000, *L)
    for wg in range(128):
        sim_wave32(am1_sh, mem, [0x1000, 0, 0x14000, 0, 0x15000, 0, V_N, 4096], tgid_x=wg)
    sim_wave32(am2_sh, mem, [0x14000, 0, 0x15000, 0, 0x16000, 0, 128, 0])
    got_id = struct.unpack_from('<I', mem, 0x16000)[0]
    assert got_id == 12345, f"argmax_2stage got {got_id} exp 12345"
    # Exact tie across lanes and workgroups: lowest index (500) must win
    L[500] = 42.5; L[517] = 42.5; L[12345] = 42.5
    struct.pack_into(f'<{V_N}f', mem, 0x1000, *L)
    for wg in range(128):
        sim_wave32(am1_sh, mem, [0x1000, 0, 0x14000, 0, 0x15000, 0, V_N, 4096], tgid_x=wg)
    sim_wave32(am2_sh, mem, [0x14000, 0, 0x15000, 0, 0x16000, 0, 128, 0])
    got_tie = struct.unpack_from('<I', mem, 0x16000)[0]
    assert got_tie == 500, f"argmax_2stage tie got {got_tie} exp 500"
    print(f"argmax_p1 ({len(am1_sh)} dw) + argmax_p2 ({len(am2_sh)} dw, V={V_N}, 128 WGs, ties): PASS (got={got_id}, tie={got_tie})")

    # Test 6: splitk_reduce_bias_f32 (S=6, M=256)
    srb_sh = build_splitk_reduce_bias_f32()
    S, M = 6, 256
    P = [rng.uniform(-1, 1) for _ in range(S * M)]
    B = [rng.uniform(-0.5, 0.5) for _ in range(M)]
    mem = bytearray(65536)
    struct.pack_into(f'<{S*M}f', mem, 0x1000, *P)
    struct.pack_into(f'<{M}f', mem, 0x8000, *B)
    for wg in range(M // 32):
        sim_wave32(srb_sh, mem, [0x1000, 0, 0x9000, 0, 0x8000, 0, S, M * 4], tgid_x=wg)
    got = struct.unpack_from(f'<{M}f', mem, 0x9000)
    ref = [B[m] + sum(P[s * M + m] for s in range(S)) for m in range(M)]
    err = max(abs(got[m] - ref[m]) for m in range(M))
    assert err < 1e-5, f"splitk_reduce_bias err={err}"
    print(f"splitk_reduce_bias_f32 ({len(srb_sh)} dw, S={S}, M={M}): PASS (max_err={err:.2e})")

    # Test 7: splitk_add_rmsnorm_f32 (S=8, D=1536)
    sarm_sh = build_splitk_add_rmsnorm_f32()
    S8, D = 8, 1536
    X = [rng.uniform(-2, 2) for _ in range(D)]
    P8 = [rng.uniform(-0.5, 0.5) for _ in range(S8 * D)]
    W = [rng.uniform(0.5, 2.0) for _ in range(D)]
    mem = bytearray(131072)
    struct.pack_into(f'<{D}f', mem, 0x1000, *X)
    struct.pack_into(f'<{S8*D}f', mem, 0x4000, *P8)
    struct.pack_into(f'<{D}f', mem, 0x14000, *W)
    sim_wave32(sarm_sh, mem, [0x1000, 0, 0x4000, 0, 0x14000, 0, 0x18000, 0, D, f32_bits(eps), S8, D * 4])
    got_x = struct.unpack_from(f'<{D}f', mem, 0x1000)
    got_o = struct.unpack_from(f'<{D}f', mem, 0x18000)
    x_ref = [X[i] + sum(P8[s * D + i] for s in range(S8)) for i in range(D)]
    inv_r = 1.0 / math.sqrt(sum(v * v for v in x_ref) / D + eps)
    o_ref = [x_ref[i] * inv_r * W[i] for i in range(D)]
    err_x = max(abs(got_x[i] - x_ref[i]) for i in range(D))
    err_o = max(abs(got_o[i] - o_ref[i]) for i in range(D))
    assert err_x < 1e-5 and err_o < 1e-5, f"splitk_add_rmsnorm err_x={err_x} err_o={err_o}"
    print(f"splitk_add_rmsnorm_f32 ({len(sarm_sh)} dw, S={S8}, D={D}): PASS (err_x={err_x:.2e}, err_o={err_o:.2e})")

    # Test 8: q4_k32_gemv_x4 (Q4_K asymmetric 4-bit GEMV with BF16 scales, M=64, K=128)
    q4k_sh = build_q4_k32_gemv_x4()
    QM, QK = 64, 128
    QNB = QK // 32
    QX = [rng.uniform(-1.5, 1.5) for _ in range(QK)]
    mem = bytearray(65536)
    struct.pack_into(f'<{QK}f', mem, 0x1000, *QX)
    q4_va, sc_va, y_va = 0x2000, 0x6000, 0x9000
    ref_y = [0.0] * QM
    for b in range(QNB):
        for m in range(QM):
            d_sub = rng.uniform(0.01, 0.25)
            m_sub = rng.uniform(0.0, 0.4)
            hd = f32_to_bf16(d_sub)
            hm = f32_to_bf16(-m_sub)
            struct.pack_into('<I', mem, sc_va + (b * QM + m) * 4, hd | (hm << 16))
            d_q, nm_q = bf16_to_f32(hd), bf16_to_f32(hm)
            for w_i in range(4):
                dw = 0
                for nib in range(8):
                    qv = rng.randint(0, 15)
                    dw |= (qv << (nib * 4))
                    k_idx = b * 32 + w_i * 8 + nib
                    ref_y[m] += (d_q * qv + nm_q) * QX[k_idx]
                struct.pack_into('<I', mem, q4_va + (b * QM + m) * 16 + w_i * 4, dw)
    for wg in range(QM // 32):
        sim_wave32(q4k_sh, mem, [q4_va, 0, sc_va, 0, 0x1000, 0, y_va, 0, QNB, QM * 4], tgid_x=wg)
    got_y = struct.unpack_from(f'<{QM}f', mem, y_va)
    err_q4k = max(abs(got_y[m] - ref_y[m]) for m in range(QM))
    assert err_q4k < 1e-4, f"q4_k32_gemv err={err_q4k}"
    print(f"q4_k32_gemv_x4 ({len(q4k_sh)} dw, M={QM}, K={QK}): PASS (max_err={err_q4k:.2e})")

    # Test 9: iq4_xs_gemv_x4 (IQ4_XS / IQ4_NL L0-LUT GEMV with packed BF16 pair scales, M=64, K=128)
    iq4_sh = build_iq4_xs_gemv_x4()
    kvals = [-127, -104, -83, -65, -49, -35, -22, -10, 1, 13, 25, 38, 53, 69, 89, 113]
    mem = bytearray(65536)
    lut_va = 0x0800
    struct.pack_into('<16f', mem, lut_va, *[float(v) for v in kvals])
    struct.pack_into(f'<{QK}f', mem, 0x1000, *QX)
    ref_iq = [0.0] * QM
    for bp in range(QNB // 2):
        for m in range(QM):
            h0 = f32_to_bf16(rng.uniform(-0.05, 0.05))
            h1 = f32_to_bf16(rng.uniform(-0.05, 0.05))
            struct.pack_into('<I', mem, sc_va + (bp * QM + m) * 4, h0 | (h1 << 16))
            for sub, hs in ((0, h0), (1, h1)):
                b = bp * 2 + sub
                dl = bf16_to_f32(hs)
                for w_i in range(4):
                    dw = 0
                    for nib in range(8):
                        qv = rng.randint(0, 15)
                        dw |= (qv << (nib * 4))
                        k_idx = b * 32 + w_i * 8 + nib
                        ref_iq[m] += (dl * kvals[qv]) * QX[k_idx]
                    struct.pack_into('<I', mem, q4_va + (b * QM + m) * 16 + w_i * 4, dw)
    for wg in range(QM // 32):
        sim_wave32(iq4_sh, mem, [q4_va, 0, sc_va, 0, 0x1000, 0, y_va, 0, QNB, QM * 4, lut_va, 0], tgid_x=wg)
    got_iq = struct.unpack_from(f'<{QM}f', mem, y_va)
    err_iq = max(abs(got_iq[m] - ref_iq[m]) for m in range(QM))
    assert err_iq < 1e-4, f"iq4_xs_gemv err={err_iq}"
    print(f"iq4_xs_gemv_x4 ({len(iq4_sh)} dw, M={QM}, K={QK}): PASS (max_err={err_iq:.2e})")

    # Test 10: q8_0_gemv_x4 (High-MLP Q8_0 GEMV with lossless packed FP16 scale pairs, M=64, K=128)
    q8_sh = build_q8_0_gemv_x4()
    mem = bytearray(65536)
    struct.pack_into(f'<{QK}f', mem, 0x1000, *QX)
    ref_q8 = [0.0] * QM
    for bp in range(QNB // 2):
        for m in range(QM):
            h0 = f32_to_f16(rng.uniform(0.005, 0.08))
            h1 = f32_to_f16(rng.uniform(0.005, 0.08))
            struct.pack_into('<I', mem, sc_va + (bp * QM + m) * 4, h0 | (h1 << 16))
            for sub, hs in ((0, h0), (1, h1)):
                b = bp * 2 + sub
                sc_v = f16_to_f32(hs)
                qs_vals = [rng.randint(-127, 127) for _ in range(32)]
                for k_i in range(32):
                    ref_q8[m] += (sc_v * qs_vals[k_i]) * QX[b * 32 + k_i]
                struct.pack_into('<16b', mem, q4_va + ((b * 2) * QM + m) * 16, *qs_vals[:16])
                struct.pack_into('<16b', mem, q4_va + ((b * 2 + 1) * QM + m) * 16, *qs_vals[16:])
    for wg in range(QM // 32):
        sim_wave32(q8_sh, mem, [q4_va, 0, sc_va, 0, 0x1000, 0, y_va, 0, QNB, QM * 4], tgid_x=wg)
    got_q8 = struct.unpack_from(f'<{QM}f', mem, y_va)
    err_q8 = max(abs(got_q8[m] - ref_q8[m]) for m in range(QM))
    assert err_q8 < 1e-4, f"q8_0_gemv err={err_q8}"
    print(f"q8_0_gemv_x4 ({len(q8_sh)} dw, M={QM}, K={QK}): PASS (max_err={err_q8:.2e})")

    # Test 11: q4_0_gemv_x4 (High-MLP Q4_0 GEMV, M=64, K=128)
    q4_sh = build_q4_0_gemv_x4()
    mem = bytearray(65536)
    struct.pack_into(f'<{QK}f', mem, 0x1000, *QX)
    ref_q4 = [0.0] * QM
    for b in range(QNB):
        for m in range(QM):
            sc_v = rng.uniform(0.01, 0.2)
            struct.pack_into('<f', mem, sc_va + (b * QM + m) * 4, sc_v)
            qb = bytearray(16)
            for j in range(16):
                lo = rng.randint(0, 15)
                hi = rng.randint(0, 15)
                qb[j] = lo | (hi << 4)
                ref_q4[m] += sc_v * (lo - 8) * QX[b * 32 + j]
                ref_q4[m] += sc_v * (hi - 8) * QX[b * 32 + j + 16]
            mem[q4_va + (b * QM + m) * 16 : q4_va + (b * QM + m) * 16 + 16] = qb
    for wg in range(QM // 32):
        sim_wave32(q4_sh, mem, [q4_va, 0, sc_va, 0, 0x1000, 0, y_va, 0, QNB, QM * 4], tgid_x=wg)
    got_q4 = struct.unpack_from(f'<{QM}f', mem, y_va)
    err_q4 = max(abs(got_q4[m] - ref_q4[m]) for m in range(QM))
    assert err_q4 < 1e-4, f"q4_0_gemv err={err_q4}"
    print(f"q4_0_gemv_x4 ({len(q4_sh)} dw, M={QM}, K={QK}): PASS (max_err={err_q4:.2e})")

    # Test 12: gdn_conv_silu_f32 (conv_dim=128, d_conv=4)
    gconv_sh = build_gdn_conv_silu_f32()
    CD = 128
    mem = bytearray(65536)
    st_va, cw_va, qk_va, co_va = 0x1000, 0x3000, 0x6000, 0x7000
    st0 = [rng.uniform(-1, 1) for _ in range(3 * CD)]
    cw_t = [rng.uniform(-0.5, 0.5) for _ in range(4 * CD)]
    qkv = [rng.uniform(-2, 2) for _ in range(CD)]
    struct.pack_into(f'<{3*CD}f', mem, st_va, *st0)
    struct.pack_into(f'<{4*CD}f', mem, cw_va, *cw_t)
    struct.pack_into(f'<{CD}f', mem, qk_va, *qkv)
    st0_f32 = struct.unpack_from(f'<{3*CD}f', mem, st_va)
    qkv_f32 = struct.unpack_from(f'<{CD}f', mem, qk_va)
    for wg in range(CD // 32):
        sim_wave32(gconv_sh, mem, [st_va, 0, cw_va, 0, qk_va, 0, co_va, 0, CD * 4], tgid_x=wg)
    got_co = struct.unpack_from(f'<{CD}f', mem, co_va)
    got_st = struct.unpack_from(f'<{3*CD}f', mem, st_va)
    ref_co = []
    for c in range(CD):
        acc = st0[c]*cw_t[c] + st0[CD+c]*cw_t[CD+c] + st0[2*CD+c]*cw_t[2*CD+c] + qkv[c]*cw_t[3*CD+c]
        ref_co.append(acc / (1.0 + math.exp(-acc)))
    err_gc = max(abs(got_co[c] - ref_co[c]) for c in range(CD))
    err_st = max(max(abs(got_st[c] - st0_f32[CD+c]) for c in range(CD)),
                 max(abs(got_st[CD+c] - st0_f32[2*CD+c]) for c in range(CD)),
                 max(abs(got_st[2*CD+c] - qkv_f32[c]) for c in range(CD)))
    assert err_gc < 1e-5 and err_st == 0.0, f"gdn_conv err={err_gc} st={err_st}"
    print(f"gdn_conv_silu_f32 ({len(gconv_sh)} dw, CD={CD}): PASS (max_err={err_gc:.2e})")

    # Test 13: gdn_step_f32 (H_k=2, H_v=4, S_v=128, 2 sequential steps, including ab > 20 branch)
    gstep_sh = build_gdn_step_f32()
    HK, HV, SV = 2, 4, 128
    KD = HK * SV
    VD = HV * SV
    mem = bytearray(512 * 1024)
    S_va, cv_va, ba_va, mt_va, go_va = 0x1000, 0x50000, 0x58000, 0x59000, 0x5A000
    S_ref = [0.0] * (HV * SV * SV)
    dt_bias = [rng.uniform(-0.5, 0.5) for _ in range(HV)]
    ssm_a = [-rng.uniform(0.05, 0.3) for _ in range(HV)]
    struct.pack_into(f'<{HV}f', mem, mt_va, *dt_bias)
    struct.pack_into(f'<{HV}f', mem, mt_va + HV * 4, *ssm_a)
    q_scale = 1.0 / math.sqrt(SV)
    eps_g = 1e-6
    for step_i in range(2):
        qv = [rng.uniform(-1, 1) for _ in range(KD)]
        kv = [rng.uniform(-1, 1) for _ in range(KD)]
        vv = [rng.uniform(-1, 1) for _ in range(VD)]
        ba_v = [rng.uniform(-1, 1) for _ in range(HV)] + [rng.uniform(-1, 1) for _ in range(HV)]
        if step_i == 1:
            ba_v[HV + 1] = 25.0  # exercise ab > 20 branch
        struct.pack_into(f'<{KD}f', mem, cv_va, *qv)
        struct.pack_into(f'<{KD}f', mem, cv_va + KD * 4, *kv)
        struct.pack_into(f'<{VD}f', mem, cv_va + 2 * KD * 4, *vv)
        struct.pack_into(f'<{2*HV}f', mem, ba_va, *ba_v)
        for wg in range(HV * 8):
            sim_wave32(gstep_sh, mem,
                       [S_va, 0, cv_va, 0, ba_va, 0, mt_va, 0, go_va, 0,
                        HK - 1, HV * 4, KD * 4, f32_bits(eps_g), f32_bits(q_scale)],
                       tgid_x=wg)
        got_g = struct.unpack_from(f'<{VD}f', mem, go_va)
        # Reference
        qn = list(qv); kn = list(kv)
        for h in range(HK):
            sq = math.sqrt(sum(qn[h*SV + i]**2 for i in range(SV)) + eps_g)
            sk = math.sqrt(sum(kn[h*SV + i]**2 for i in range(SV)) + eps_g)
            for i in range(SV):
                qn[h*SV + i] /= sq; kn[h*SV + i] /= sk
        ref_g = [0.0] * VD
        for h in range(HV):
            kh = h % HK
            beta = 1.0 / (1.0 + math.exp(-ba_v[h]))
            ab = ba_v[HV + h] + dt_bias[h]
            sp = ab if ab > 20.0 else math.log1p(math.exp(ab))
            dec = math.exp(sp * ssm_a[h])
            off = h * SV * SV
            for j in range(SV):
                for i in range(SV):
                    S_ref[off + j*SV + i] *= dec
                kv_m = sum(S_ref[off + j*SV + i] * kn[kh*SV + i] for i in range(SV))
                dj = (vv[h*SV + j] - kv_m) * beta
                for i in range(SV):
                    S_ref[off + j*SV + i] += dj * kn[kh*SV + i]
                ref_g[h*SV + j] = sum(S_ref[off + j*SV + i] * qn[kh*SV + i] for i in range(SV)) * q_scale
        err_gs = max(abs(got_g[i] - ref_g[i]) for i in range(VD))
        assert err_gs < 1e-3, f"gdn_step step={step_i} err={err_gs}"
    print(f"gdn_step_f32 fp16-state ({len(gstep_sh)} dw, H={HK}/{HV}, Sv={SV}): PASS (max_err={err_gs:.2e})")

    # Test 14: gdn_norm_gate_f32 (H_v=4, S_v=128)
    gnorm_sh = build_gdn_norm_gate_f32()
    mem = bytearray(65536)
    o_va, nw_va, z_va = 0x1000, 0x3000, 0x4000
    ov = [rng.uniform(-2, 2) for _ in range(VD)]
    nw = [rng.uniform(0.5, 1.5) for _ in range(SV)]
    zv = [rng.uniform(-2, 2) for _ in range(VD)]
    struct.pack_into(f'<{VD}f', mem, o_va, *ov)
    struct.pack_into(f'<{SV}f', mem, nw_va, *nw)
    struct.pack_into(f'<{VD}f', mem, z_va, *zv)
    for h in range(HV):
        sim_wave32(gnorm_sh, mem, [o_va, 0, nw_va, 0, z_va, 0, f32_bits(eps_g)], tgid_x=h)
    got_ng = struct.unpack_from(f'<{VD}f', mem, o_va)
    ref_ng = [0.0] * VD
    for h in range(HV):
        ss = sum(ov[h*SV + i]**2 for i in range(SV)) / SV + eps_g
        inv = 1.0 / math.sqrt(ss)
        for i in range(SV):
            ref_ng[h*SV + i] = ov[h*SV + i] * inv * nw[i] / (1.0 + math.exp(-zv[h*SV + i]))
    err_ng = max(abs(got_ng[i] - ref_ng[i]) for i in range(VD))
    assert err_ng < 1e-5, f"gdn_norm_gate err={err_ng}"
    print(f"gdn_norm_gate_f32 ({len(gnorm_sh)} dw, H_v={HV}, Sv={SV}): PASS (max_err={err_ng:.2e})")

    # Test 15: hc_silu_scale_f32, hc_collapse_f32, hc_combine_f32 (hc=4, D=128, lr=64)
    hcs_sh = build_hc_silu_scale_f32()
    hcc_sh = build_hc_collapse_f32()
    hcb_sh = build_hc_combine_f32()
    HC, DH, LR = 4, 128, 64
    mem = bytearray(65536)
    lo_in = [rng.uniform(-2, 2) for _ in range(96)]
    struct.pack_into(f'<{len(lo_in)}f', mem, 0x1000, *lo_in)
    for wg in range(3):
        sim_wave32(hcs_sh, mem, [0x1000, 0, LR, f32_bits(1.0 / HC)], tgid_x=wg)
    got_lo = struct.unpack_from(f'<{LR+HC}f', mem, 0x1000)
    ref_lo = [(lo_in[i] / HC) / (1.0 + math.exp(-(lo_in[i] / HC))) if i < LR else (lo_in[i] / HC) for i in range(LR + HC)]
    err_hs = max(abs(got_lo[i] - ref_lo[i]) for i in range(LR + HC))
    assert err_hs < 1e-5, f"hc_silu_scale err={err_hs}"

    xn_v = [rng.uniform(-2, 2) for _ in range(HC * DH)]
    gt_v = [rng.uniform(-2, 2) for _ in range(HC * DH)]
    struct.pack_into(f'<{HC*DH}f', mem, 0x2000, *xn_v)
    struct.pack_into(f'<{HC*DH}f', mem, 0x4000, *gt_v)
    for wg in range(DH // 32):
        sim_wave32(hcc_sh, mem, [0x2000, 0, 0x4000, 0, 0x6000, 0, HC, DH * 4, f32_bits(1.0 / HC)], tgid_x=wg)
    got_hc = struct.unpack_from(f'<{DH}f', mem, 0x6000)
    ref_hc = [sum(xn_v[s*DH + i] / (1.0 + math.exp(-gt_v[s*DH + i])) for s in range(HC)) / HC for i in range(DH)]
    err_hc = max(abs(got_hc[i] - ref_hc[i]) for i in range(DH))
    assert err_hc < 1e-5, f"hc_collapse err={err_hc}"

    rh_v = [rng.uniform(-2, 2) for _ in range(HC * DH)]
    bo_v = [rng.uniform(-2, 2) for _ in range(DH)]
    ij_v = [rng.uniform(-2, 2) for _ in range(HC)]
    struct.pack_into(f'<{HC*DH}f', mem, 0x7000, *rh_v)
    struct.pack_into(f'<{DH}f', mem, 0x9000, *bo_v)
    struct.pack_into(f'<{HC}f', mem, 0x9800, *ij_v)
    for wg in range(DH // 32):
        sim_wave32(hcb_sh, mem, [0x7000, 0, 0x9000, 0, 0x9800, 0, HC, DH * 4], tgid_x=wg)
    got_cb = struct.unpack_from(f'<{HC*DH}f', mem, 0x7000)
    ref_cb = [rh_v[s*DH + i] + (2.0 / (1.0 + math.exp(-ij_v[s]))) * bo_v[i] for s in range(HC) for i in range(DH)]
    err_cb = max(abs(got_cb[i] - ref_cb[i]) for i in range(HC * DH))
    assert err_cb < 1e-5, f"hc_combine err={err_cb}"
    print(f"hc_silu_scale ({len(hcs_sh)} dw), hc_collapse ({len(hcc_sh)} dw), hc_combine ({len(hcb_sh)} dw): PASS "
          f"(errs={err_hs:.2e}, {err_hc:.2e}, {err_cb:.2e})")

    # Test 16: q5_k32_gemv_x4 with block-level SoA BF16 scales (M=64, K=64 -> nb=2)
    q5k_sh = build_q5_k32_gemv_x4()
    mem = bytearray(65536)
    M5, NB5 = 64, 2
    wq5_va, sc5_va, x5_va, y5_va = 0x1000, 0x3000, 0x5000, 0x6000
    x5 = [rng.uniform(-1, 1) for _ in range(NB5 * 32)]
    struct.pack_into(f'<{NB5*32}f', mem, x5_va, *x5)
    ref5 = [0.0] * M5
    for b in range(NB5):
        for m in range(M5):
            hd = f32_to_bf16(rng.uniform(0.01, 0.2))
            hm = f32_to_bf16(-rng.uniform(0.0, 0.3))
            d_sub, neg_m = bf16_to_f32(hd), bf16_to_f32(hm)
            q5_vals = [rng.randint(0, 31) for _ in range(32)]
            qh_word = 0
            for k_i in range(32):
                if q5_vals[k_i] & 16:
                    qh_word |= (1 << k_i)
                ref5[m] += (d_sub * q5_vals[k_i] + neg_m) * x5[b * 32 + k_i]
            for w_i in range(4):
                dw = 0
                for nib in range(8):
                    dw |= (q5_vals[w_i * 8 + nib] & 15) << (nib * 4)
                struct.pack_into('<I', mem, wq5_va + (b * M5 + m) * 16 + w_i * 4, dw)
            struct.pack_into('<I', mem, sc5_va + (b * M5 * 2 + m * 2 + 0) * 4, qh_word)
            struct.pack_into('<I', mem, sc5_va + (b * M5 * 2 + m * 2 + 1) * 4, hd | (hm << 16))
    for wg in range(M5 // 32):
        sim_wave32(q5k_sh, mem, [wq5_va, 0, sc5_va, 0, x5_va, 0, y5_va, 0, NB5, M5 * 4], tgid_x=wg)
    got5 = struct.unpack_from(f'<{M5}f', mem, y5_va)
    err5 = max(abs(got5[m] - ref5[m]) for m in range(M5))
    assert err5 < 1e-4, f"q5_k32_gemv_x4 err={err5}"
    print(f"q5_k32_gemv_x4 ({len(q5k_sh)} dw, M={M5}, K={NB5*32}): PASS (max_err={err5:.2e})")

    # Test 17: q6_k32_gemv_x4 with block-level SoA BF16 scales (M=64, K=64 -> nb=2)
    q6k_sh = build_q6_k32_gemv_x4()
    mem = bytearray(65536)
    M6, NB6 = 64, 2
    wq6_va, sc6_va, x6_va, y6_va = 0x1000, 0x3000, 0x5000, 0x6000
    x6 = [rng.uniform(-1, 1) for _ in range(NB6 * 32)]
    struct.pack_into(f'<{NB6*32}f', mem, x6_va, *x6)
    ref6 = [0.0] * M6
    for b in range(NB6):
        for m in range(M6):
            h0 = f32_to_bf16(rng.uniform(-0.2, 0.2))
            h1 = f32_to_bf16(rng.uniform(-0.2, 0.2))
            sc0, sc1 = bf16_to_f32(h0), bf16_to_f32(h1)
            q6_vals = [rng.randint(0, 63) for _ in range(32)]
            qh0, qh1 = 0, 0
            for k_i in range(16):
                qh0 |= ((q6_vals[k_i] >> 4) & 3) << (k_i * 2)
                ref6[m] += sc0 * (q6_vals[k_i] - 32) * x6[b * 32 + k_i]
            for k_i in range(16):
                qh1 |= ((q6_vals[16 + k_i] >> 4) & 3) << (k_i * 2)
                ref6[m] += sc1 * (q6_vals[16 + k_i] - 32) * x6[b * 32 + 16 + k_i]
            for w_i in range(4):
                dw = 0
                for nib in range(8):
                    dw |= (q6_vals[w_i * 8 + nib] & 15) << (nib * 4)
                struct.pack_into('<I', mem, wq6_va + (b * M6 + m) * 16 + w_i * 4, dw)
            wg_i, ln_i = m >> 5, m & 31
            struct.pack_into('<I', mem, sc6_va + (b * M6 * 3 + wg_i * 96 + ln_i * 2 + 0) * 4, qh0)
            struct.pack_into('<I', mem, sc6_va + (b * M6 * 3 + wg_i * 96 + ln_i * 2 + 1) * 4, qh1)
            struct.pack_into('<I', mem, sc6_va + (b * M6 * 3 + wg_i * 96 + 64 + ln_i) * 4, h0 | (h1 << 16))
    for wg in range(M6 // 32):
        sim_wave32(q6k_sh, mem, [wq6_va, 0, sc6_va, 0, x6_va, 0, y6_va, 0, NB6, M6 * 4], tgid_x=wg)
    got6 = struct.unpack_from(f'<{M6}f', mem, y6_va)
    err6 = max(abs(got6[m] - ref6[m]) for m in range(M6))
    assert err6 < 1e-4, f"q6_k32_gemv_x4 err={err6}"
    print(f"q6_k32_gemv_x4 ({len(q6k_sh)} dw, M={M6}, K={NB6*32}): PASS (max_err={err6:.2e})")

    # Test 18: moe_reduce_f32 (count=9, D=128)
    mr_sh = build_moe_reduce_f32()
    mem = bytearray(65536)
    CNT, DM = 9, 128
    in_va, wt_va, out_va = 0x1000, 0x5000, 0x6000
    outs_v = [rng.uniform(-2, 2) for _ in range(CNT * DM)]
    wts_v  = [rng.uniform(0.0, 1.0) for _ in range(CNT)]
    struct.pack_into(f'<{CNT*DM}f', mem, in_va, *outs_v)
    struct.pack_into(f'<{CNT}f', mem, wt_va, *wts_v)
    for wg in range(DM // 32):
        sim_wave32(mr_sh, mem, [in_va, 0, wt_va, 0, out_va, 0, CNT, DM * 4], tgid_x=wg)
    got_mr = struct.unpack_from(f'<{DM}f', mem, out_va)
    ref_mr = [sum(wts_v[k] * outs_v[k * DM + i] for k in range(CNT)) for i in range(DM)]
    err_mr = max(abs(got_mr[i] - ref_mr[i]) for i in range(DM))
    assert err_mr < 1e-5, f"moe_reduce_f32 err={err_mr}"
    print(f"moe_reduce_f32 ({len(mr_sh)} dw, K={CNT}, D={DM}): PASS (max_err={err_mr:.2e})")

    # Test 19: q8_bf16_gemv_x4 (signed int8 + packed BF16 half-block scales, M=64, K=128)
    q8b_sh = build_q8_bf16_gemv_x4()
    mem = bytearray(65536)
    struct.pack_into(f'<{QK}f', mem, 0x1000, *QX)
    ref_q8b = [0.0] * QM
    for b in range(QNB):
        for m in range(QM):
            h0 = f32_to_bf16(rng.uniform(-0.15, 0.15))
            h1 = f32_to_bf16(rng.uniform(-0.15, 0.15))
            s0, s1 = bf16_to_f32(h0), bf16_to_f32(h1)
            struct.pack_into('<I', mem, sc_va + (b * QM + m) * 4, h0 | (h1 << 16))
            qs_vals = [rng.randint(-32, 31) for _ in range(32)]
            for k_i in range(16):
                ref_q8b[m] += (s0 * qs_vals[k_i]) * QX[b * 32 + k_i]
            for k_i in range(16, 32):
                ref_q8b[m] += (s1 * qs_vals[k_i]) * QX[b * 32 + k_i]
            struct.pack_into('<16b', mem, q4_va + ((b * 2) * QM + m) * 16, *qs_vals[:16])
            struct.pack_into('<16b', mem, q4_va + ((b * 2 + 1) * QM + m) * 16, *qs_vals[16:])
    for wg in range(QM // 32):
        sim_wave32(q8b_sh, mem, [q4_va, 0, sc_va, 0, 0x1000, 0, y_va, 0, QNB, QM * 4], tgid_x=wg)
    got_q8b = struct.unpack_from(f'<{QM}f', mem, y_va)
    err_q8b = max(abs(got_q8b[m] - ref_q8b[m]) for m in range(QM))
    assert err_q8b < 1e-4, f"q8_bf16_gemv_x4 err={err_q8b}"
    print(f"q8_bf16_gemv_x4 ({len(q8b_sh)} dw, M={QM}, K={QK}): PASS (max_err={err_q8b:.2e})")

    # Test 20: hc_combine_rmsnorm_f32 (4 streams, D=256, both split_k=1 and split_k=4)
    hcr_sh = build_hc_combine_rmsnorm_f32()
    HC_S, HC_D = 4, 256
    for sk_test in (1, 4):
        mem = bytearray(65536)
        rhc_in = [rng.uniform(-2, 2) for _ in range(HC_S * HC_D)]
        parts  = [rng.uniform(-1, 1) for _ in range(sk_test * HC_D)]
        bout   = [sum(parts[k * HC_D + i] for k in range(sk_test)) for i in range(HC_D)]
        inj    = [rng.uniform(-1, 1) for _ in range(HC_S)]
        nw     = [rng.uniform(0.5, 2.0) for _ in range(HC_S * HC_D)]
        struct.pack_into(f'<{HC_S*HC_D}f', mem, 0x1000, *rhc_in)
        struct.pack_into(f'<{sk_test*HC_D}f', mem, 0x3000, *parts)
        struct.pack_into(f'<{HC_S}f',      mem, 0x5800, *inj)
        struct.pack_into(f'<{HC_S*HC_D}f', mem, 0x6000, *nw)
        for s in range(HC_S):
            sim_wave32(hcr_sh, mem,
                       [0x1000, 0, 0x3000, 0, 0x5800, 0, 0x6000, 0, 0x8000, 0, HC_D, f32_bits(1e-6), sk_test, HC_D * 4],
                       tgid_x=s)
        got_rhc = struct.unpack_from(f'<{HC_S*HC_D}f', mem, 0x1000)
        got_xn  = struct.unpack_from(f'<{HC_S*HC_D}f', mem, 0x8000)
        err_r = 0.0; err_x = 0.0
        for s in range(HC_S):
            w_inj = 2.0 / (1.0 + math.exp(-inj[s]))
            ref_r = [rhc_in[s * HC_D + i] + w_inj * bout[i] for i in range(HC_D)]
            ss = sum(v * v for v in ref_r) / HC_D + 1e-6
            inv = 1.0 / math.sqrt(ss)
            ref_x = [ref_r[i] * inv * nw[s * HC_D + i] for i in range(HC_D)]
            for i in range(HC_D):
                err_r = max(err_r, abs(got_rhc[s * HC_D + i] - ref_r[i]))
                err_x = max(err_x, abs(got_xn[s * HC_D + i]  - ref_x[i]))
        assert err_r < 1e-5 and err_x < 1e-5, f"hc_combine_rmsnorm sk={sk_test} err_r={err_r} err_x={err_x}"
    print(f"hc_combine_rmsnorm_f32 ({len(hcr_sh)} dw, hc={HC_S}, D={HC_D}, sk=1&4): PASS (err_r={err_r:.2e}, err_x={err_x:.2e})")

    # Test 21: splitk_hc_silu_scale_f32 (sk=8, Mp=288, lr=256)
    skhc_sh = build_splitk_hc_silu_scale_f32()
    SK_N, MP_DI, LR_N = 8, 288, 256
    mem = bytearray(65536)
    sk_in = [rng.uniform(-1, 1) for _ in range(SK_N * MP_DI)]
    struct.pack_into(f'<{SK_N*MP_DI}f', mem, 0x1000, *sk_in)
    for wg in range(MP_DI // 32):
        sim_wave32(skhc_sh, mem, [0x1000, 0, 0x8000, 0, SK_N, MP_DI * 4, LR_N, f32_bits(0.25)], tgid_x=wg)
    got_skhc = struct.unpack_from(f'<{MP_DI}f', mem, 0x8000)
    err_skhc = 0.0
    for i in range(MP_DI):
        v = sum(sk_in[k * MP_DI + i] for k in range(SK_N)) * 0.25
        ref = (v / (1.0 + math.exp(-v))) if i < LR_N else v
        err_skhc = max(err_skhc, abs(got_skhc[i] - ref))
    assert err_skhc < 1e-5, f"splitk_hc_silu_scale err={err_skhc}"
    print(f"splitk_hc_silu_scale_f32 ({len(skhc_sh)} dw, sk={SK_N}, M={MP_DI}): PASS (max_err={err_skhc:.2e})")

    # Test 22 & 23: qsa_qk_norm_rope_kv_bf16 + qsa_flash_gqa_bf16_gate (H=8, KVH=2, HD=256, rdim=64, seq=3)
    qsa_prep_sh = build_qsa_qk_norm_rope_kv_bf16()
    qsa_gqa_sh  = build_qsa_flash_gqa_bf16_gate()
    QH, QKVH, QHD, QRDIM, QSEQ = 8, 2, 256, 64, 3
    QKV_DIM = QKVH * QHD
    QHALF = QRDIM // 2
    mem = bytearray(512 * 1024)
    qf_va   = 0x1000
    kin_va  = 0x10000
    qkn_va  = 0x18000
    rcs_va  = 0x19000
    kc_va   = 0x20000
    vc_va   = 0x30000
    xbo_va  = 0x40000
    q_norm = [rng.uniform(0.5, 1.5) for _ in range(QHD)]
    k_norm = [rng.uniform(0.5, 1.5) for _ in range(QHD)]
    struct.pack_into(f'<{QHD}f', mem, qkn_va, *q_norm)
    struct.pack_into(f'<{QHD}f', mem, qkn_va + QHD * 4, *k_norm)
    k_ref_hist = []
    v_ref_hist = []
    for pos_t in range(QSEQ):
        q_full = [rng.uniform(-1.5, 1.5) for _ in range(QH * 2 * QHD)]
        k_in   = [rng.uniform(-1.5, 1.5) for _ in range(QKV_DIM)]
        v_in   = [rng.uniform(-1.5, 1.5) for _ in range(QKV_DIM)]
        cos_t  = [math.cos((pos_t + 1.0) / (1000000.0 ** (2.0 * i / QRDIM))) for i in range(QHALF)]
        sin_t  = [math.sin((pos_t + 1.0) / (1000000.0 ** (2.0 * i / QRDIM))) for i in range(QHALF)]
        struct.pack_into(f'<{len(q_full)}f', mem, qf_va, *q_full)
        struct.pack_into(f'<{QKV_DIM}f', mem, kin_va, *k_in)
        struct.pack_into(f'<{QKV_DIM}f', mem, kin_va + QKV_DIM * 4, *v_in)
        struct.pack_into(f'<{QHALF}f', mem, rcs_va, *cos_t)
        struct.pack_into(f'<{QHALF}f', mem, rcs_va + QHALF * 4, *sin_t)
        k_pos_va = kc_va + pos_t * QKV_DIM * 2
        v_pos_va = vc_va + pos_t * QKV_DIM * 2
        for wg in range(QH + QKVH):
            sim_wave32(qsa_prep_sh, mem,
                       [qf_va, 0, kin_va, 0, qkn_va, 0, rcs_va, 0, k_pos_va, 0, v_pos_va, 0,
                        QH, f32_bits(1e-6), QKV_DIM * 4],
                       tgid_x=wg)
        # CPU reference for prep + attention at pos_t
        q_ref = []
        g_ref = []
        for h in range(QH):
            qh = list(q_full[(2 * h) * QHD : (2 * h + 1) * QHD])
            gh = list(q_full[(2 * h + 1) * QHD : (2 * h + 2) * QHD])
            inv = 1.0 / math.sqrt(sum(v * v for v in qh) / QHD + 1e-6)
            qh = [qh[i] * inv * q_norm[i] for i in range(QHD)]
            for i in range(QHALF):
                x0, x1 = qh[i], qh[i + QHALF]
                qh[i] = x0 * cos_t[i] - x1 * sin_t[i]
                qh[i + QHALF] = x0 * sin_t[i] + x1 * cos_t[i]
            q_ref.append(qh); g_ref.append(gh)
        k_cur = []
        for h in range(QKVH):
            kh = list(k_in[h * QHD : (h + 1) * QHD])
            inv = 1.0 / math.sqrt(sum(v * v for v in kh) / QHD + 1e-6)
            kh = [kh[i] * inv * k_norm[i] for i in range(QHD)]
            for i in range(QHALF):
                x0, x1 = kh[i], kh[i + QHALF]
                kh[i] = x0 * cos_t[i] - x1 * sin_t[i]
                kh[i + QHALF] = x0 * sin_t[i] + x1 * cos_t[i]
            k_cur.extend(kh)
        k_ref_hist.append(k_cur)
        v_ref_hist.append(list(v_in))
        if pos_t == QSEQ - 1:
            for h in range(QH):
                sim_wave32(qsa_gqa_sh, mem,
                           [qf_va, 0, kc_va, 0, vc_va, 0, xbo_va, 0,
                            QSEQ, QKV_DIM * 2, 2, f32_bits(1.0 / math.sqrt(QHD))],
                           tgid_x=h)
            got_xbo = struct.unpack_from(f'<{QH * QHD}f', mem, xbo_va)
            err_qsa = 0.0
            for h in range(QH):
                kvh = h >> 2
                sc_list = []
                for t in range(QSEQ):
                    s = sum(q_ref[h][i] * k_ref_hist[t][kvh * QHD + i] for i in range(QHD)) / math.sqrt(QHD)
                    sc_list.append(s)
                mx = max(sc_list)
                ex = [math.exp(s - mx) for s in sc_list]
                sm = sum(ex)
                for i in range(QHD):
                    ov = sum((ex[t] / sm) * v_ref_hist[t][kvh * QHD + i] for t in range(QSEQ))
                    ov *= 1.0 / (1.0 + math.exp(-g_ref[h][i]))
                    err_qsa = max(err_qsa, abs(got_xbo[h * QHD + i] - ov))
            assert err_qsa < 5e-3, f"qsa_bf16_attn err={err_qsa}"
    print(f"qsa_qk_norm_rope_kv_bf16 ({len(qsa_prep_sh)} dw) + qsa_flash_gqa_bf16_gate ({len(qsa_gqa_sh)} dw, H={QH}/{QKVH}, HD={QHD}, seq={QSEQ}): PASS (max_err={err_qsa:.2e})")

    # Test 24: Odd/even nb edge cases (nb=1, 2, 3, 5) for 2-stage pipelined Q8_0, Q5_K, Q8_BF16
    q5_pipe_sh = build_q5_k32_gemv_x4()
    q8b_pipe_sh = build_q8_bf16_gemv_x4()
    for nb_t in (1, 2, 3, 5):
        Mt, Kt = 32, nb_t * 32
        Xt = [rng.uniform(-1.5, 1.5) for _ in range(Kt)]
        # Q8_0 odd/even
        mem = bytearray(65536)
        struct.pack_into(f'<{Kt}f', mem, 0x1000, *Xt)
        ref = [0.0] * Mt
        for b in range(nb_t):
            for m in range(Mt):
                d_h = f32_to_f16(rng.uniform(0.01, 0.2))
                d_v = f16_to_f32(d_h)
                sc_off = 0x5000 + ((b >> 1) * Mt + m) * 4 + (2 if (b & 1) else 0)
                struct.pack_into('<H', mem, sc_off, d_h)
                qs = [rng.randint(-127, 127) for _ in range(32)]
                for k_i in range(32): ref[m] += d_v * qs[k_i] * Xt[b * 32 + k_i]
                struct.pack_into('<16b', mem, 0x2000 + ((b * 2) * Mt + m) * 16, *qs[:16])
                struct.pack_into('<16b', mem, 0x2000 + ((b * 2 + 1) * Mt + m) * 16, *qs[16:])
        sim_wave32(q8_sh, mem, [0x2000, 0, 0x5000, 0, 0x1000, 0, 0x7000, 0, nb_t, Mt * 4], tgid_x=0)
        got = struct.unpack_from(f'<{Mt}f', mem, 0x7000)
        assert max(abs(got[m] - ref[m]) for m in range(Mt)) < 1e-4, f"q8_0 pipe nb={nb_t}"
        # Q8_BF16 odd/even
        mem = bytearray(65536)
        struct.pack_into(f'<{Kt}f', mem, 0x1000, *Xt)
        ref = [0.0] * Mt
        for b in range(nb_t):
            for m in range(Mt):
                s0 = f32_to_bf16(rng.uniform(0.01, 0.2))
                s1 = f32_to_bf16(rng.uniform(0.01, 0.2))
                struct.pack_into('<I', mem, 0x5000 + (b * Mt + m) * 4, s0 | (s1 << 16))
                qs = [rng.randint(-32, 31) for _ in range(32)]
                for k_i in range(16): ref[m] += bf16_to_f32(s0) * qs[k_i] * Xt[b * 32 + k_i]
                for k_i in range(16): ref[m] += bf16_to_f32(s1) * qs[16 + k_i] * Xt[b * 32 + 16 + k_i]
                struct.pack_into('<16b', mem, 0x2000 + ((b * 2) * Mt + m) * 16, *qs[:16])
                struct.pack_into('<16b', mem, 0x2000 + ((b * 2 + 1) * Mt + m) * 16, *qs[16:])
        sim_wave32(q8b_pipe_sh, mem, [0x2000, 0, 0x5000, 0, 0x1000, 0, 0x7000, 0, nb_t, Mt * 4], tgid_x=0)
        got = struct.unpack_from(f'<{Mt}f', mem, 0x7000)
        assert max(abs(got[m] - ref[m]) for m in range(Mt)) < 1e-4, f"q8_bf16 pipe nb={nb_t}"
        # Q5_K odd/even
        mem = bytearray(65536)
        struct.pack_into(f'<{Kt}f', mem, 0x1000, *Xt)
        ref = [0.0] * Mt
        for b in range(nb_t):
            for m in range(Mt):
                d_bf = f32_to_bf16(rng.uniform(0.01, 0.2))
                m_bf = f32_to_bf16(-rng.uniform(0.01, 0.2))
                dv, mv = bf16_to_f32(d_bf), bf16_to_f32(m_bf)
                qh = 0
                q4w = [0] * 4
                for k_i in range(32):
                    qv = rng.randint(0, 31)
                    q4w[k_i >> 3] |= (qv & 15) << ((k_i & 7) * 4)
                    if qv & 16: qh |= (1 << k_i)
                    ref[m] += (dv * qv + mv) * Xt[b * 32 + k_i]
                struct.pack_into('<4I', mem, 0x2000 + (b * Mt + m) * 16, *q4w)
                struct.pack_into('<2I', mem, 0x5000 + (b * Mt + m) * 8, qh, d_bf | (m_bf << 16))
        sim_wave32(q5_pipe_sh, mem, [0x2000, 0, 0x5000, 0, 0x1000, 0, 0x7000, 0, nb_t, Mt * 4], tgid_x=0)
        got = struct.unpack_from(f'<{Mt}f', mem, 0x7000)
        assert max(abs(got[m] - ref[m]) for m in range(Mt)) < 1e-4, f"q5_k pipe nb={nb_t}"
        # Q4_K odd/even
        mem = bytearray(65536)
        struct.pack_into(f'<{Kt}f', mem, 0x1000, *Xt)
        ref = [0.0] * Mt
        for b in range(nb_t):
            for m in range(Mt):
                d_bf = f32_to_bf16(rng.uniform(0.01, 0.2))
                m_bf = f32_to_bf16(-rng.uniform(0.01, 0.2))
                dv, mv = bf16_to_f32(d_bf), bf16_to_f32(m_bf)
                q4w = [0] * 4
                for k_i in range(32):
                    qv = rng.randint(0, 15)
                    q4w[k_i >> 3] |= qv << ((k_i & 7) * 4)
                    ref[m] += (dv * qv + mv) * Xt[b * 32 + k_i]
                struct.pack_into('<4I', mem, 0x2000 + (b * Mt + m) * 16, *q4w)
                struct.pack_into('<I', mem, 0x5000 + (b * Mt + m) * 4, d_bf | (m_bf << 16))
        sim_wave32(q4k_sh, mem, [0x2000, 0, 0x5000, 0, 0x1000, 0, 0x7000, 0, nb_t, Mt * 4], tgid_x=0)
        got = struct.unpack_from(f'<{Mt}f', mem, 0x7000)
        assert max(abs(got[m] - ref[m]) for m in range(Mt)) < 1e-4, f"q4_k pipe nb={nb_t}"
        # IQ4_XS odd/even
        mem = bytearray(65536)
        struct.pack_into(f'<{Kt}f', mem, 0x1000, *Xt)
        iq4_lut = [-127, -104, -83, -65, -49, -35, -22, -10, 1, 13, 25, 38, 53, 69, 89, 113]
        struct.pack_into('<16f', mem, 0x800, *[float(v) for v in iq4_lut])
        ref = [0.0] * Mt
        for b in range(nb_t):
            for m in range(Mt):
                dl_bf = f32_to_bf16(rng.uniform(-0.08, 0.08))
                dl_v = bf16_to_f32(dl_bf)
                sc_off = 0x5000 + ((b >> 1) * Mt + m) * 4 + (2 if (b & 1) else 0)
                struct.pack_into('<H', mem, sc_off, dl_bf)
                q4w = [0] * 4
                for k_i in range(32):
                    qv = rng.randint(0, 15)
                    q4w[k_i >> 3] |= qv << ((k_i & 7) * 4)
                    ref[m] += dl_v * iq4_lut[qv] * Xt[b * 32 + k_i]
                struct.pack_into('<4I', mem, 0x2000 + (b * Mt + m) * 16, *q4w)
        sim_wave32(iq4_sh, mem, [0x2000, 0, 0x5000, 0, 0x1000, 0, 0x7000, 0, nb_t, Mt * 4, 0x800, 0], tgid_x=0)
        got = struct.unpack_from(f'<{Mt}f', mem, 0x7000)
        assert max(abs(got[m] - ref[m]) for m in range(Mt)) < 1e-3, f"iq4_xs pipe nb={nb_t}"
        # Q6_K odd/even
        mem = bytearray(65536)
        struct.pack_into(f'<{Kt}f', mem, 0x1000, *Xt)
        ref = [0.0] * Mt
        for b in range(nb_t):
            base_sc = 0x5000 + b * Mt * 12
            for m in range(Mt):
                s0 = f32_to_bf16(rng.uniform(-0.1, 0.1))
                s1 = f32_to_bf16(rng.uniform(-0.1, 0.1))
                d0, d1 = bf16_to_f32(s0), bf16_to_f32(s1)
                q4w = [0] * 4
                qh0 = qh1 = 0
                for k_i in range(32):
                    qv = rng.randint(0, 63)
                    q4w[k_i >> 3] |= (qv & 15) << ((k_i & 7) * 4)
                    if k_i < 16:
                        qh0 |= (qv >> 4) << (k_i * 2)
                        ref[m] += d0 * (qv - 32) * Xt[b * 32 + k_i]
                    else:
                        qh1 |= (qv >> 4) << ((k_i - 16) * 2)
                        ref[m] += d1 * (qv - 32) * Xt[b * 32 + k_i]
                struct.pack_into('<4I', mem, 0x2000 + (b * Mt + m) * 16, *q4w)
                struct.pack_into('<2I', mem, base_sc + m * 8, qh0, qh1)
                struct.pack_into('<I', mem, base_sc + 256 + m * 4, s0 | (s1 << 16))
        sim_wave32(q6k_sh, mem, [0x2000, 0, 0x5000, 0, 0x1000, 0, 0x7000, 0, nb_t, Mt * 4], tgid_x=0)
        got = struct.unpack_from(f'<{Mt}f', mem, 0x7000)
        assert max(abs(got[m] - ref[m]) for m in range(Mt)) < 1e-4, f"q6_k pipe nb={nb_t}"
    print(f"2-stage pipelined GEMVs (q8_0={len(q8_sh)}, q8_bf16={len(q8b_pipe_sh)}, q5_k={len(q5_pipe_sh)}, q4_k={len(q4k_sh)}, iq4_xs={len(iq4_sh)}, q6_k={len(q6k_sh)} dw, nb=1,2,3,5): PASS")

    # Test 25: moe_topk_route_f32 (E=256, E=100, K=8, shexp_flag=0,1,2, including exact ties)
    topk_sh = build_moe_topk_route_f32()
    for E_t, K_t, fl_t in [(256, 8, 2), (256, 8, 1), (100, 4, 0)]:
        mem = bytearray(65536)
        r_in = [rng.uniform(-4.0, 4.0) for _ in range(E_t + 1)]
        r_in[7] = 5.0
        r_in[42] = 5.0  # exact tie: index 7 must beat 42
        struct.pack_into(f'<{E_t+1}f', mem, 0x1000, *r_in)
        sim_wave32(topk_sh, mem, [0x1000, 0, 0x2000, 0, 0x3000, 0, E_t, K_t, fl_t])
        got_idx = list(struct.unpack_from(f'<{K_t}I', mem, 0x2000))
        got_wts = list(struct.unpack_from(f'<{K_t + (1 if fl_t else 0)}f', mem, 0x3000))
        # CPU reference matching forward_qwen4exp
        r_f32 = list(struct.unpack_from(f'<{E_t+1}f', mem, 0x1000))
        rmax = max(r_f32[:E_t])
        ex = [math.exp(v - rmax) for v in r_f32[:E_t]]
        esum = sum(ex)
        sm = [v / esum for v in ex]
        order = sorted(range(E_t), key=lambda i: (-sm[i], i))[:K_t]
        w_ref = [sm[i] for i in order]
        wsum = sum(w_ref)
        w_ref = [w / wsum for w in w_ref]
        if fl_t == 1: w_ref.append(1.0)
        elif fl_t == 2: w_ref.append(1.0 / (1.0 + math.exp(-r_f32[E_t])))
        assert got_idx == order, f"topk idx mismatch E={E_t} fl={fl_t}: got={got_idx} ref={order}"
        err_tk = max(abs(got_wts[i] - w_ref[i]) for i in range(len(w_ref)))
        assert err_tk < 1e-5, f"topk wts err={err_tk}"
    print(f"moe_topk_route_f32 ({len(topk_sh)} dw, E=256/100, K=8/4, ties+shexp): PASS (max_err={err_tk:.2e})")

    # Test 26 & 27: 2D Indirect MoE shaders (iq4_xs_moe_gemv_x4 + q4_k32_moe_gemv_x4, E=12, Kexp=4)
    iq4_moe_sh = build_iq4_xs_moe_gemv_x4()
    q4k_moe_sh = build_q4_k32_moe_gemv_x4()
    E_m, Kexp_m, M_m, K_m = 12, 4, 64, 64
    nb_m = K_m // 32
    mem = bytearray(512 * 1024)
    lut_vals = [-127.0, -104.0, -83.0, -65.0, -49.0, -35.0, -22.0, -10.0,
                 1.0, 13.0, 25.0, 38.0, 53.0, 69.0, 89.0, 113.0]
    lut_va = 0x1000
    idx_va = 0x1100
    x_va   = 0x2000
    y_va   = 0x4000
    wq_va  = 0x10000
    ws_va  = 0x40000
    struct.pack_into('<16f', mem, lut_va, *lut_vals)
    sel_e = [9, 2, 11, 0]
    struct.pack_into(f'<{Kexp_m}I', mem, idx_va, *sel_e)
    X_m = [rng.uniform(-1.5, 1.5) for _ in range(K_m)]
    struct.pack_into(f'<{K_m}f', mem, x_va, *X_m)
    q4_str = nb_m * M_m * 16
    sc_str = (nb_m // 2) * M_m * 4
    ref_iq4m = [[0.0] * M_m for _ in range(E_m)]
    for e in range(E_m):
        for b in range(nb_m):
            for m in range(M_m):
                dl_bf = f32_to_bf16(rng.uniform(0.01, 0.1))
                dl_v = bf16_to_f32(dl_bf)
                sc_off = ws_va + e * sc_str + ((b >> 1) * M_m + m) * 4 + (2 if (b & 1) else 0)
                struct.pack_into('<H', mem, sc_off, dl_bf)
                q4w = [0] * 4
                for k_i in range(32):
                    ni = rng.randint(0, 15)
                    q4w[k_i >> 3] |= ni << ((k_i & 7) * 4)
                    ref_iq4m[e][m] += dl_v * lut_vals[ni] * X_m[b * 32 + k_i]
                struct.pack_into('<4I', mem, wq_va + e * q4_str + (b * M_m + m) * 16, *q4w)
    for ky in range(Kexp_m):
        for gx in range(M_m // 32):
            sim_wave32(iq4_moe_sh, mem,
                       [wq_va, 0, ws_va, 0, x_va, 0, y_va, 0, idx_va, 0, lut_va, 0,
                        nb_m, M_m * 4, q4_str, sc_str],
                       tgid_x=gx, tgid_y=ky)
    got_iq4m = struct.unpack_from(f'<{Kexp_m * M_m}f', mem, y_va)
    err_iq4m = max(abs(got_iq4m[ky * M_m + m] - ref_iq4m[sel_e[ky]][m]) for ky in range(Kexp_m) for m in range(M_m))
    assert err_iq4m < 1e-3, f"iq4_xs_moe_gemv err={err_iq4m}"

    # Q4_K 2D indirect MoE down-proj (each wgid_y reads its own x slice!)
    mem = bytearray(512 * 1024)
    struct.pack_into(f'<{Kexp_m}I', mem, idx_va, *sel_e)
    X_downs = [[rng.uniform(-1.5, 1.5) for _ in range(K_m)] for _ in range(Kexp_m)]
    for ky in range(Kexp_m):
        struct.pack_into(f'<{K_m}f', mem, x_va + ky * K_m * 4, *X_downs[ky])
    sc_str_k = nb_m * M_m * 4
    ref_q4km = [[0.0] * M_m for _ in range(Kexp_m)]
    for e in range(E_m):
        for b in range(nb_m):
            for m in range(M_m):
                d_bf = f32_to_bf16(rng.uniform(0.01, 0.2))
                m_bf = f32_to_bf16(-rng.uniform(0.01, 0.2))
                dv, mv = bf16_to_f32(d_bf), bf16_to_f32(m_bf)
                q4w = [0] * 4
                qs = [rng.randint(0, 15) for _ in range(32)]
                for k_i in range(32): q4w[k_i >> 3] |= qs[k_i] << ((k_i & 7) * 4)
                struct.pack_into('<4I', mem, wq_va + e * q4_str + (b * M_m + m) * 16, *q4w)
                struct.pack_into('<I', mem, ws_va + e * sc_str_k + (b * M_m + m) * 4, d_bf | (m_bf << 16))
                if e in sel_e:
                    for ky in range(Kexp_m):
                        if sel_e[ky] == e:
                            for k_i in range(32):
                                ref_q4km[ky][m] += (dv * qs[k_i] + mv) * X_downs[ky][b * 32 + k_i]
    for ky in range(Kexp_m):
        for gx in range(M_m // 32):
            sim_wave32(q4k_moe_sh, mem,
                       [wq_va, 0, ws_va, 0, x_va, 0, y_va, 0, idx_va, 0,
                        nb_m, M_m * 4, q4_str, sc_str_k],
                       tgid_x=gx, tgid_y=ky)
    got_q4km = struct.unpack_from(f'<{Kexp_m * M_m}f', mem, y_va)
    err_q4km = max(abs(got_q4km[ky * M_m + m] - ref_q4km[ky][m]) for ky in range(Kexp_m) for m in range(M_m))
    assert err_q4km < 1e-3, f"q4_k32_moe_gemv err={err_q4km}"
    print(f"iq4_xs_moe_gemv_x4 ({len(iq4_moe_sh)} dw, err={err_iq4m:.2e}) + q4_k32_moe_gemv_x4 ({len(q4k_moe_sh)} dw, err={err_q4km:.2e}): PASS")

    test_rmsnorm_wg(rng)

    # Test 28: Flash-decoding split + combine QSA BF16 attention (seq_len=37, n_splits=5, H=4/2, HD=256)
    qsa_sp_sh = build_qsa_flash_gqa_split_bf16()
    qsa_cb_sh = build_qsa_flash_gqa_combine_gate()
    F_H, F_KVH, F_HD, F_SEQ, F_SP = 4, 2, 256, 37, 5
    F_CHUNK = (F_SEQ + F_SP - 1) // F_SP
    mem = bytearray(0x80000)
    qf_va, kc_va, vc_va, op_va, ml_va, ob_va = 0x1000, 0x10000, 0x20000, 0x30000, 0x50000, 0x60000
    qf_vals = [rng.uniform(-1.0, 1.0) for _ in range(F_H * 2 * F_HD)]
    struct.pack_into(f'<{len(qf_vals)}f', mem, qf_va, *qf_vals)
    k_hist, v_hist = [], []
    for t in range(F_SEQ):
        kt = [bf16_to_f32(f32_to_bf16(rng.uniform(-1.0, 1.0))) for _ in range(F_KVH * F_HD)]
        vt = [bf16_to_f32(f32_to_bf16(rng.uniform(-1.0, 1.0))) for _ in range(F_KVH * F_HD)]
        k_hist.append(kt); v_hist.append(vt)
        struct.pack_into(f'<{F_KVH * F_HD}H', mem, kc_va + t * F_KVH * F_HD * 2, *[f32_to_bf16(v) for v in kt])
        struct.pack_into(f'<{F_KVH * F_HD}H', mem, vc_va + t * F_KVH * F_HD * 2, *[f32_to_bf16(v) for v in vt])
    inv_s = 1.0 / math.sqrt(F_HD)
    for h in range(F_H):
        for sp in range(F_SP):
            sim_wave32(qsa_sp_sh, mem,
                       [qf_va, 0, kc_va, 0, vc_va, 0, op_va, 0, ml_va, 0,
                        F_SEQ, F_KVH * F_HD * 2, 1, f32_bits(inv_s), F_CHUNK, F_SP],
                       tgid_x=h, tgid_y=sp)
        sim_wave32(qsa_cb_sh, mem,
                   [qf_va, 0, op_va, 0, ml_va, 0, ob_va, 0, F_SP, 0],
                   tgid_x=h)
    got_fd = struct.unpack_from(f'<{F_H * F_HD}f', mem, ob_va)
    # Also check unrolled single-pass qsa_flash_gqa_bf16_gate on same seq=37
    ob1_va = 0x68000
    for h in range(F_H):
        sim_wave32(qsa_gqa_sh, mem,
                   [qf_va, 0, kc_va, 0, vc_va, 0, ob1_va, 0, F_SEQ, F_KVH * F_HD * 2, 1, f32_bits(inv_s)],
                   tgid_x=h)
    got_sp1 = struct.unpack_from(f'<{F_H * F_HD}f', mem, ob1_va)
    err_fd = err_sp1 = 0.0
    for h in range(F_H):
        kvh = h >> 1
        qh = qf_vals[(2 * h) * F_HD : (2 * h + 1) * F_HD]
        gh = qf_vals[(2 * h + 1) * F_HD : (2 * h + 2) * F_HD]
        scs = [sum(qh[i] * k_hist[t][kvh * F_HD + i] for i in range(F_HD)) * inv_s for t in range(F_SEQ)]
        mx = max(scs)
        ex = [math.exp(s - mx) for s in scs]
        sm = sum(ex)
        for i in range(F_HD):
            ov = sum((ex[t] / sm) * v_hist[t][kvh * F_HD + i] for t in range(F_SEQ))
            ov *= 1.0 / (1.0 + math.exp(-gh[i]))
            err_fd = max(err_fd, abs(got_fd[h * F_HD + i] - ov))
            err_sp1 = max(err_sp1, abs(got_sp1[h * F_HD + i] - ov))
    assert err_fd < 1e-4 and err_sp1 < 1e-4, f"qsa flash-decoding err_fd={err_fd} err_sp1={err_sp1}"
    print(f"qsa_flash_decoding (split={len(qsa_sp_sh)} dw, combine={len(qsa_cb_sh)} dw, seq={F_SEQ}, splits={F_SP}): PASS (err_fd={err_fd:.2e}, err_1pass={err_sp1:.2e})")
    test_qsa_flash_long()
    test_lm_head_argmax(rng)
    test_batched_prefill_shaders(rng)
    test_qwen4_batch_shaders()


def test_qsa_flash_long():
    """Test 28b: the split and combine QSA shaders on a sequence longer than indexer_top_k (2048), as
    petrallm runs them when --qsa-gpu-cap is above it: 4133 tokens, 32 splits of 130 (the last has 103),
    head 3 of 4 (KV head 1), 1024 bytes of BF16 keys per token. Own random numbers, so the tests after
    this one get the values they had."""
    rng = random.Random(7)
    sp_sh, cb_sh = build_qsa_flash_gqa_split_bf16(), build_qsa_flash_gqa_combine_gate()
    H, KVH, HD, SEQ, SP, h = 4, 2, 256, 4133, 32, 3
    chunk = (SEQ + SP - 1) // SP
    n = SEQ * KVH * HD
    qf, kc = 0x1000, 0x100000
    vc = (kc + n * 2 + 0xFFF) & ~0xFFF
    op = (vc + n * 2 + 0xFFF) & ~0xFFF
    ml, ob = op + 0x40000, op + 0x50000
    mem = bytearray(ob + 0x10000)
    qv = [rng.uniform(-3.0, 3.0) for _ in range(H * 2 * HD)]
    struct.pack_into(f'<{len(qv)}f', mem, qf, *qv)
    kb = [f32_to_bf16(rng.uniform(-1.0, 1.0)) for _ in range(n)]
    vb = [f32_to_bf16(rng.uniform(-1.0, 1.0)) for _ in range(n)]
    struct.pack_into(f'<{n}H', mem, kc, *kb)
    struct.pack_into(f'<{n}H', mem, vc, *vb)
    inv_s = 1.0 / math.sqrt(HD)
    for sp in range(SP):
        sim_wave32(sp_sh, mem, [qf, 0, kc, 0, vc, 0, op, 0, ml, 0, SEQ, KVH * HD * 2, 1, f32_bits(inv_s), chunk, SP],
                   tgid_x=h, tgid_y=sp, max_steps=5000000)
    sim_wave32(cb_sh, mem, [qf, 0, op, 0, ml, 0, ob, 0, SP, 0], tgid_x=h)
    got = struct.unpack_from(f'<{HD}f', mem, ob + h * HD * 4)
    kvh = h >> 1
    qh, gh = qv[2 * h * HD:(2 * h + 1) * HD], qv[(2 * h + 1) * HD:(2 * h + 2) * HD]
    scs = []
    for t in range(SEQ):
        base = (t * KVH + kvh) * HD
        scs.append(sum(qh[i] * bf16_to_f32(kb[base + i]) for i in range(HD)) * inv_s)
    mx = max(scs)
    ex = [math.exp(s - mx) for s in scs]
    sm = sum(ex)
    out = [0.0] * HD
    for t in range(SEQ):
        w, base = ex[t] / sm, (t * KVH + kvh) * HD
        for i in range(HD):
            out[i] += w * bf16_to_f32(vb[base + i])
    err = max(abs(got[i] - out[i] / (1.0 + math.exp(-gh[i]))) for i in range(HD))
    assert err < 1e-4, f"qsa flash-decoding long err={err}"
    print(f"qsa_flash_decoding long (seq={SEQ}, splits={SP}, chunk={chunk}, head {h}): PASS (err={err:.2e}, largest weight {1.0 / sm:.3f})")


def lm_ref_argmax(vals_bits, idx):
    """Reference for the argmax shaders: a value greater than -1e30 and greater than every other value
    wins; values with the same bits keep the lowest index; 0 when no value is greater than -1e30."""
    best_v, best_i = f32_bits(-1e30), 0
    for v, i in zip(vals_bits, idx):
        fv, fb = bits_f32(v), bits_f32(best_v)
        if fv > fb:
            best_v, best_i = v, i
        elif v == best_v and i < best_i:
            best_i = i
    return best_i

def test_lm_head_argmax(rng):
    """Test 29: LM head. q6_bf16_gemv_x4 output bits equal q8_bf16_gemv_x4 for the same weights; the
    fused argmax GEMVs + argmax_pairs_f32 return the index of q8_bf16_gemv_x4 + argmax_p1/p2_f32,
    with exact ties inside a wave and across waves, and with rows M..Mp-1 excluded."""
    q8_sh, q8a_sh = build_q8_bf16_gemv_x4(), build_q8_bf16_gemv_x4(argmax=True)
    q6_sh, q6a_sh = build_q6_bf16_gemv_x4(), build_q6_bf16_gemv_x4(argmax=True)
    ap_sh = build_argmax_pairs_f32()
    am1_sh, am2_sh = build_argmax_p1_f32(), build_argmax_p2_f32()
    X_VA, Q8_VA, SC_VA, A_VA = 0x1000, 0x4000, 0x8000, 0xA000
    Y8_VA, Y6_VA, LG_VA, TV_VA, TI_VA, OUT_VA = 0x10000, 0x11000, 0x20000, 0x30000, 0x30400, 0x30800
    P8_VA, P6_VA, PO_VA = 0x40000, 0x50000, 0x60000
    cases = [  # (Mp, M, nb, src row (largest value below M), copies of src, row >= M with a larger value, expected)
        (64, 64, 2, None, [], None, None),
        (64, 64, 1, 13, [9, 30], None, 9),
        (96, 96, 5, 70, [40, 95], None, 40),
        (96, 83, 3, 82, [20], 90, 20),     # row 90 >= M has the largest value and must be ignored
        (32, 32, 4, 31, [0], None, 0),
    ]
    for Mp, M, nb, src, dups, beyond, want in cases:
        mem = bytearray(0x80000)
        K = nb * 32
        x = [rng.uniform(-1.0, 1.0) for _ in range(K)]
        struct.pack_into(f'<{K}f', mem, X_VA, *x)
        w = [[rng.randint(-32, 31) for _ in range(K)] for _ in range(Mp)]
        sc = [[(f32_to_bf16(rng.uniform(-0.06, 0.06)), f32_to_bf16(rng.uniform(-0.06, 0.06)))
               for _ in range(nb)] for _ in range(Mp)]
        if src is not None:
            w[src] = [31 if xv > 0 else -32 for xv in x]
            sc[src] = [(f32_to_bf16(0.2), f32_to_bf16(0.2)) for _ in range(nb)]
            for r in dups:
                w[r] = list(w[src]); sc[r] = list(sc[src])
        if beyond is not None:
            w[beyond] = [31 if xv > 0 else -32 for xv in x]
            sc[beyond] = [(f32_to_bf16(0.4), f32_to_bf16(0.4)) for _ in range(nb)]
        for m in range(Mp):
            for b in range(nb):
                t = w[m][b * 32:(b + 1) * 32]
                struct.pack_into('<16b', mem, Q8_VA + ((b * 2) * Mp + m) * 16, *t[:16])
                struct.pack_into('<16b', mem, Q8_VA + ((b * 2 + 1) * Mp + m) * 16, *t[16:])
                struct.pack_into('<I', mem, SC_VA + (b * Mp + m) * 4, sc[m][b][0] | (sc[m][b][1] << 16))
                d = q6_bf16_pack(t)
                oa, ob, osc = q6_bf16_tile_offsets(Mp, nb, m, b)
                struct.pack_into('<4I', mem, A_VA + oa, *d[:4])
                struct.pack_into('<2I', mem, A_VA + ob, *d[4:])
                struct.pack_into('<I', mem, A_VA + osc, sc[m][b][0] | (sc[m][b][1] << 16))
        n_w = Mp // 32
        for wg in range(n_w):
            sim_wave32(q8_sh, mem, [Q8_VA, 0, SC_VA, 0, X_VA, 0, Y8_VA, 0, nb, Mp * 4], tgid_x=wg)
            sim_wave32(q6_sh, mem, [A_VA, 0, 0, 0, X_VA, 0, Y6_VA, 0, nb, Mp * 4], tgid_x=wg)
            sim_wave32(q8a_sh, mem, [Q8_VA, 0, SC_VA, 0, X_VA, 0, P8_VA, 0, nb, Mp * 4, M], tgid_x=wg)
            sim_wave32(q6a_sh, mem, [A_VA, 0, 0, 0, X_VA, 0, P6_VA, 0, nb, Mp * 4, M], tgid_x=wg)
        y8 = list(struct.unpack_from(f'<{Mp}I', mem, Y8_VA))
        y6 = list(struct.unpack_from(f'<{Mp}I', mem, Y6_VA))
        assert y8 == y6, f"q6_bf16 output bits differ from q8_bf16 (Mp={Mp}, nb={nb})"
        # Two-step path on the same logits: rows >= M hold -1e30 like the padding of the logits buffer
        logits = [y8[m] if m < M else f32_bits(-1e30) for m in range(Mp)] + [f32_bits(-1e30)] * (4096 - Mp)
        struct.pack_into('<4096I', mem, LG_VA, *logits)
        for wg in range(128):
            sim_wave32(am1_sh, mem, [LG_VA, 0, TV_VA, 0, TI_VA, 0, 4096, 4096], tgid_x=wg)
        sim_wave32(am2_sh, mem, [TV_VA, 0, TI_VA, 0, OUT_VA, 0, 128, 0])
        old = struct.unpack_from('<I', mem, OUT_VA)[0]
        got = []
        for pv in (P8_VA, P6_VA):
            for seed in (1, 2):
                struct.pack_into('<I', mem, PO_VA, 0xFFFFFFFF)
                sim_workgroup(ap_sh, mem, [pv, 0, pv + Mp // 8, 0, PO_VA, 0, n_w], ARGMAX_PAIRS_WAVES,
                              lds_bytes=512, order_seed=seed)
                got.append(struct.unpack_from('<I', mem, PO_VA)[0])
        ref = lm_ref_argmax(y8[:M], list(range(M)))
        assert old == ref and all(g == ref for g in got), f"lm argmax Mp={Mp} M={M}: old={old} fused={got} ref={ref}"
        assert want is None or ref == want, f"lm argmax case expected {want}, got {ref}"
    # argmax_pairs_f32 alone: 7760 pairs (2 loop iterations, the second partial), ties in value with
    # different indices in several lanes and waves, -1e30 entries with index 0
    n = 7760
    vals = [f32_bits(rng.uniform(-30.0, 20.0)) for _ in range(n)]
    idx = [rng.randrange(0, 1 << 20) for _ in range(n)]
    for k in rng.sample(range(n), 40):
        vals[k], idx[k] = f32_bits(-1e30), 0
    top = f32_bits(25.5)
    for k, i in ((7001, 9000), (5, 700), (1030, 650), (4100, 651), (7759, 649)):
        vals[k], idx[k] = top, i
    mem = bytearray(0x20000)
    struct.pack_into(f'<{n}I', mem, 0x0000, *vals)
    struct.pack_into(f'<{n}I', mem, 0x8000, *idx)
    for seed in (3, 4):
        sim_workgroup(ap_sh, mem, [0x0000, 0, 0x8000, 0, 0x10000, 0, n], ARGMAX_PAIRS_WAVES,
                      lds_bytes=512, order_seed=seed)
        got_p = struct.unpack_from('<I', mem, 0x10000)[0]
        assert got_p == 649 == lm_ref_argmax(vals, idx), f"argmax_pairs got {got_p}"
    print(f"lm head: q6_bf16_gemv_x4 ({len(q6_sh)} dw) bits == q8_bf16_gemv_x4; fused argmax q8 ({len(q8a_sh)} dw), "
          f"q6 ({len(q6a_sh)} dw) + argmax_pairs_f32 ({len(ap_sh)} dw) == argmax_p1/p2 on {len(cases)} cases "
          f"(ties, M < Mp), pairs n={n}: PASS")


def test_batched_prefill_shaders(rng):
    """Test 30: Verify all 12 batched prefill shaders (7x *_gemm4 + 5x batched norm/bias/rope/flash_gqa)
    against single-token GPU shaders and FP32 references."""
    Mp, B = 64, 8
    mem = bytearray(0x180000)
    X_VA, W_VA, SC_VA, LUT_VA, Y_GEMM_VA, Y_REF_VA = 0x1000, 0x10000, 0x30000, 0x38000, 0x40000, 0x50000
    kvalues_iq4nl = [-127, -104, -83, -65, -49, -35, -22, -10, 1, 13, 25, 38, 53, 69, 89, 113]
    struct.pack_into('<16f', mem, LUT_VA, *[float(v) for v in kvalues_iq4nl])

    def run_gemm4_vs_gemv(name, gemm_sh, gemv_sh, nb, is_iq4=False, tol=1e-4):
        K = nb * 32
        x = [[rng.uniform(-1.0, 1.0) for _ in range(K)] for _ in range(B)]
        for t in range(B):
            struct.pack_into(f'<{K}f', mem, X_VA + t * K * 4, *x[t])
        # Reference via single-token GEMV
        for t in range(B):
            x_t = X_VA + t * K * 4
            y_t = Y_REF_VA + t * Mp * 4
            u = [W_VA, 0, SC_VA, 0, x_t, 0, y_t, 0, nb, Mp * 4]
            if is_iq4:
                u += [LUT_VA, 0]
            for wg in range(Mp // 32):
                sim_wave32(gemv_sh, mem, u, tgid_x=wg)
        # Batched GEMM4
        u4 = [W_VA, 0, SC_VA, 0, X_VA, 0, Y_GEMM_VA, 0, nb, Mp * 4, K * 4, 0]
        if is_iq4:
            u4 += [LUT_VA, 0]
        for wgy in range(B // 4):
            for wgx in range(Mp // 32):
                sim_wave32(gemm_sh, mem, u4, tgid_x=wgx, tgid_y=wgy)
        got = struct.unpack_from(f'<{B * Mp}f', mem, Y_GEMM_VA)
        ref = struct.unpack_from(f'<{B * Mp}f', mem, Y_REF_VA)
        err = max(abs(a - b) / (1.0 + abs(b)) for a, b in zip(got, ref))
        assert err < tol, f"{name} nb={nb} max_rel_err={err}"
        return err

    # 1. q8_0_gemm4 (both odd nb=3 and even nb=4)
    q8_sh, q8_v = build_q8_0_gemm4(), build_q8_0_gemv_x4()
    for nb in (3, 4):
        for b in range(nb):
            for m in range(Mp):
                qs = [rng.randint(-127, 127) for _ in range(32)]
                struct.pack_into('<16b', mem, W_VA + ((b * 2) * Mp + m) * 16, *qs[:16])
                struct.pack_into('<16b', mem, W_VA + ((b * 2 + 1) * Mp + m) * 16, *qs[16:])
        for p in range((nb + 1) // 2):
            for m in range(Mp):
                s0 = f32_to_f16(rng.uniform(-0.08, 0.08))
                s1 = f32_to_f16(rng.uniform(-0.08, 0.08))
                struct.pack_into('<I', mem, SC_VA + (p * Mp + m) * 4, s0 | (s1 << 16))
        run_gemm4_vs_gemv("q8_0_gemm4", q8_sh, q8_v, nb)

    # 2. q8_bf16_gemm4 (nb=3)
    q8b_sh, q8b_v = build_q8_bf16_gemm4(), build_q8_bf16_gemv_x4()
    nb = 3
    for b in range(nb):
        for m in range(Mp):
            qs = [rng.randint(-127, 127) for _ in range(32)]
            struct.pack_into('<16b', mem, W_VA + ((b * 2) * Mp + m) * 16, *qs[:16])
            struct.pack_into('<16b', mem, W_VA + ((b * 2 + 1) * Mp + m) * 16, *qs[16:])
            s0, s1 = f32_to_bf16(rng.uniform(-0.08, 0.08)), f32_to_bf16(rng.uniform(-0.08, 0.08))
            struct.pack_into('<I', mem, SC_VA + (b * Mp + m) * 4, s0 | (s1 << 16))
    run_gemm4_vs_gemv("q8_bf16_gemm4", q8b_sh, q8b_v, nb)

    # 3. q4_0_gemm4 (nb=3)
    q40_sh, q40_v = build_q4_0_gemm4(), build_q4_0_gemv_x4()
    for b in range(nb):
        for m in range(Mp):
            ws = [rng.randrange(0, 1 << 32) for _ in range(4)]
            struct.pack_into('<4I', mem, W_VA + (b * Mp + m) * 16, *ws)
            struct.pack_into('<f', mem, SC_VA + (b * Mp + m) * 4, rng.uniform(-0.1, 0.1))
    run_gemm4_vs_gemv("q4_0_gemm4", q40_sh, q40_v, nb)

    # 4. q4_k32_gemm4 (nb=3)
    q4k_sh, q4k_v = build_q4_k32_gemm4(), build_q4_k32_gemv_x4()
    for b in range(nb):
        for m in range(Mp):
            ws = [rng.randrange(0, 1 << 32) for _ in range(4)]
            struct.pack_into('<4I', mem, W_VA + (b * Mp + m) * 16, *ws)
            sd = f32_to_bf16(rng.uniform(0.01, 0.15))
            sm = f32_to_bf16(-rng.uniform(0.01, 0.15))
            struct.pack_into('<I', mem, SC_VA + (b * Mp + m) * 4, sd | (sm << 16))
    run_gemm4_vs_gemv("q4_k32_gemm4", q4k_sh, q4k_v, nb)

    # 5. iq4_xs_gemm4 (odd nb=3 and even nb=4)
    iq4_sh, iq4_v = build_iq4_xs_gemm4(), build_iq4_xs_gemv_x4()
    for nbi in (3, 4):
        for b in range(nbi):
            for m in range(Mp):
                ws = [rng.randrange(0, 1 << 32) for _ in range(4)]
                struct.pack_into('<4I', mem, W_VA + (b * Mp + m) * 16, *ws)
        for p in range((nbi + 1) // 2):
            for m in range(Mp):
                s0, s1 = f32_to_bf16(rng.uniform(-0.05, 0.05)), f32_to_bf16(rng.uniform(-0.05, 0.05))
                struct.pack_into('<I', mem, SC_VA + (p * Mp + m) * 4, s0 | (s1 << 16))
        run_gemm4_vs_gemv("iq4_xs_gemm4", iq4_sh, iq4_v, nbi, is_iq4=True)

    # 6. q5_k32_gemm4 (nb=3)
    q5k_sh, q5k_v = build_q5_k32_gemm4(), build_q5_k32_gemv_x4()
    for b in range(nb):
        for m in range(Mp):
            ws = [rng.randrange(0, 1 << 32) for _ in range(4)]
            struct.pack_into('<4I', mem, W_VA + (b * Mp + m) * 16, *ws)
            qh = rng.randrange(0, 1 << 32)
            sd = f32_to_bf16(rng.uniform(0.01, 0.15))
            sm = f32_to_bf16(-rng.uniform(0.01, 0.15))
            struct.pack_into('<2I', mem, SC_VA + (b * Mp + m) * 8, qh, sd | (sm << 16))
    run_gemm4_vs_gemv("q5_k32_gemm4", q5k_sh, q5k_v, nb)

    # 7. q6_k32_gemm4 (nb=3)
    q6k_sh, q6k_v = build_q6_k32_gemm4(), build_q6_k32_gemv_x4()
    for b in range(nb):
        for wg in range(Mp // 32):
            tile_base = SC_VA + b * Mp * 12 + wg * 384
            for ln in range(32):
                m = wg * 32 + ln
                ws = [rng.randrange(0, 1 << 32) for _ in range(4)]
                struct.pack_into('<4I', mem, W_VA + (b * Mp + m) * 16, *ws)
                qh0, qh1 = rng.randrange(0, 1 << 32), rng.randrange(0, 1 << 32)
                s0, s1 = f32_to_bf16(rng.uniform(-0.08, 0.08)), f32_to_bf16(rng.uniform(-0.08, 0.08))
                struct.pack_into('<2I', mem, tile_base + ln * 8, qh0, qh1)
                struct.pack_into('<I', mem, tile_base + 256 + ln * 4, s0 | (s1 << 16))
    run_gemm4_vs_gemv("q6_k32_gemm4", q6k_sh, q6k_v, nb)

    # 8 & 9. rmsnorm_batch_f32 and add_rmsnorm_batch_f32 (B=5, N=256)
    rms_b, rms_1 = build_rmsnorm_batch_f32(), build_rmsnorm_f32()
    arms_b, arms_1 = build_add_rmsnorm_batch_f32(), build_add_rmsnorm_f32()
    BN, DN, eps = 5, 256, 1e-6
    XB_VA, YB_VA, WB_VA, OB_VA, OR_VA, XR_VA = 0x60000, 0x64000, 0x68000, 0x6C000, 0x70000, 0x74000
    x_in = [rng.uniform(-2.0, 2.0) for _ in range(BN * DN)]
    y_in = [rng.uniform(-1.0, 1.0) for _ in range(BN * DN)]
    w_in = [rng.uniform(0.5, 1.5) for _ in range(DN)]
    struct.pack_into(f'<{BN * DN}f', mem, XB_VA, *x_in)
    struct.pack_into(f'<{BN * DN}f', mem, XR_VA, *x_in)
    struct.pack_into(f'<{BN * DN}f', mem, YB_VA, *y_in)
    struct.pack_into(f'<{DN}f', mem, WB_VA, *w_in)
    for t in range(BN):
        sim_wave32(rms_b, mem, [XB_VA, 0, WB_VA, 0, OB_VA, 0, DN, f32_bits(eps)], tgid_x=t)
        sim_wave32(rms_1, mem, [XR_VA + t * DN * 4, 0, WB_VA, 0, OR_VA + t * DN * 4, 0, DN, f32_bits(eps)])
    assert mem[OB_VA : OB_VA + BN * DN * 4] == mem[OR_VA : OR_VA + BN * DN * 4], "rmsnorm_batch mismatch"
    for t in range(BN):
        sim_wave32(arms_b, mem, [XB_VA, 0, YB_VA, 0, WB_VA, 0, OB_VA, 0, DN, f32_bits(eps)], tgid_x=t)
        sim_wave32(arms_1, mem, [XR_VA + t * DN * 4, 0, YB_VA + t * DN * 4, 0, WB_VA, 0, OR_VA + t * DN * 4, 0, DN, f32_bits(eps)])
    assert mem[OB_VA : OB_VA + BN * DN * 4] == mem[OR_VA : OR_VA + BN * DN * 4], "add_rmsnorm_batch mismatch"
    assert mem[XB_VA : XB_VA + BN * DN * 4] == mem[XR_VA : XR_VA + BN * DN * 4], "add_rmsnorm_batch residual mismatch"

    # 10. add_bias_batch_f32 (B=5, N=128)
    ab_sh = build_add_bias_batch_f32()
    N_ab = 128
    bias_v = [rng.uniform(-1.0, 1.0) for _ in range(N_ab)]
    struct.pack_into(f'<{BN * N_ab}f', mem, XB_VA, *x_in[:BN * N_ab])
    struct.pack_into(f'<{N_ab}f', mem, WB_VA, *bias_v)
    for t in range(BN):
        for wgx in range(N_ab // 32):
            sim_wave32(ab_sh, mem, [XB_VA, 0, WB_VA, 0, N_ab * 4, 0], tgid_x=wgx, tgid_y=t)
    got_ab = struct.unpack_from(f'<{BN * N_ab}f', mem, XB_VA)
    for t in range(BN):
        for i in range(N_ab):
            assert abs(got_ab[t * N_ab + i] - (x_in[t * N_ab + i] + bias_v[i])) < 1e-5

    # 11. rope_neox_batch_f32 (B=5, H=6, hd=128, pos0=3)
    rp_b, rp_1 = build_rope_neox_batch_f32(), build_rope_neox_f32()
    H_rp, HD, HALF = 6, 128, 64
    RIN_VA, ROUT_VA, RREF_VA, COS_VA, SIN_VA = 0x80000, 0x90000, 0xA0000, 0xB0000, 0xB4000
    rin = [rng.uniform(-1.0, 1.0) for _ in range(BN * H_rp * HD)]
    cos_v = [math.cos(0.1 * (t * HALF + i)) for t in range(BN) for i in range(HALF)]
    sin_v = [math.sin(0.1 * (t * HALF + i)) for t in range(BN) for i in range(HALF)]
    struct.pack_into(f'<{len(rin)}f', mem, RIN_VA, *rin)
    struct.pack_into(f'<{len(cos_v)}f', mem, COS_VA, *cos_v)
    struct.pack_into(f'<{len(sin_v)}f', mem, SIN_VA, *sin_v)
    for t in range(BN):
        for h in range(H_rp):
            sim_wave32(rp_b, mem, [RIN_VA, 0, ROUT_VA, 0, COS_VA, 0, SIN_VA, 0, HD * 4, HALF, H_rp * HD * 4, 0],
                       tgid_x=h, tgid_y=t)
            sim_wave32(rp_1, mem, [RIN_VA + t * H_rp * HD * 4, 0, RREF_VA + t * H_rp * HD * 4, 0,
                                   COS_VA + t * HALF * 4, 0, SIN_VA + t * HALF * 4, 0, HD * 4, HALF], tgid_x=h)
    assert mem[ROUT_VA : ROUT_VA + BN * H_rp * HD * 4] == mem[RREF_VA : RREF_VA + BN * H_rp * HD * 4], "rope_neox_batch mismatch"

    # 12. flash_gqa_batch_f32 (Qwen2.5-1.5B geometry: H=12, KVH=2, kv_mul=6, HD=128, pos0=3, B=6)
    fg_b, fg_1 = build_flash_gqa_batch_f32(), build_flash_gqa_f32()
    H_fg, KVH_fg, KVM_fg, POS0, B_fg = 12, 2, 6, 3, 6
    SEQ_TOT = POS0 + B_fg
    QF_VA, KC_VA, VC_VA, OF_VA, OREF_VA = 0xC0000, 0xD0000, 0xE0000, 0xF0000, 0x100000
    q_fg = [rng.uniform(-1.0, 1.0) for _ in range(B_fg * H_fg * HD)]
    k_fg = [rng.uniform(-1.0, 1.0) for _ in range(SEQ_TOT * KVH_fg * HD)]
    v_fg = [rng.uniform(-1.0, 1.0) for _ in range(SEQ_TOT * KVH_fg * HD)]
    struct.pack_into(f'<{len(q_fg)}f', mem, QF_VA, *q_fg)
    struct.pack_into(f'<{len(k_fg)}f', mem, KC_VA, *k_fg)
    struct.pack_into(f'<{len(v_fg)}f', mem, VC_VA, *v_fg)
    inv_s = 1.0 / math.sqrt(HD)
    for t in range(B_fg):
        for h in range(H_fg):
            sim_wave32(fg_b, mem, [QF_VA, 0, KC_VA, 0, VC_VA, 0, OF_VA, 0,
                                   POS0, KVH_fg * HD * 4, KVM_fg, f32_bits(inv_s), H_fg * HD * 4, 0],
                       tgid_x=h, tgid_y=t)
        for kvh in range(KVH_fg):
            for sh in range(KVM_fg):
                sim_wave32(fg_1, mem, [QF_VA + t * H_fg * HD * 4, 0, KC_VA, 0, VC_VA, 0,
                                       OREF_VA + t * H_fg * HD * 4, 0,
                                       POS0 + t + 1, KVH_fg * HD * 4, KVM_fg, f32_bits(inv_s)],
                           tgid_x=kvh, tgid_y=sh)
    assert mem[OF_VA : OF_VA + B_fg * H_fg * HD * 4] == mem[OREF_VA : OREF_VA + B_fg * H_fg * HD * 4], "flash_gqa_batch mismatch"
    print(f"batched prefill (12 shaders: q8={len(q8_sh)}, q8bf={len(q8b_sh)}, q40={len(q40_sh)}, q4k={len(q4k_sh)}, "
          f"iq4={len(iq4_sh)}, q5k={len(q5k_sh)}, q6k={len(q6k_sh)}, rms={len(rms_b)}, arms={len(arms_b)}, "
          f"bias={len(ab_sh)}, rope={len(rp_b)}, fgqa={len(fg_b)} dw, kv_mul=6 causal): PASS")

    # 13. GPU desktop compositor shaders (bit-exact against kernel/gui/wm.c & gui.h)
    def ref_mix(a, b, t):
        s = t + (t >> 7)
        inv = 256 - s
        return (((((a & 0xFF00FF) * s + (b & 0xFF00FF) * inv) >> 8) & 0xFF00FF) |
                ((((a & 0x00FF00) * s + (b & 0x00FF00) * inv) >> 8) & 0x00FF00))

    def ref_darken(p, al):
        inv = 256 - al
        return (((((p & 0xFF00FF) * inv) >> 8) & 0xFF00FF) |
                ((((p & 0x00FF00) * inv) >> 8) & 0x00FF00))

    # Verify exact div255 rounding formula across all 65,536 (val, wa) pairs
    for c_val in range(256):
        for wa_val in range(256):
            x = c_val * wa_val + 127
            assert ((x * 257 + 257) >> 16) == (x // 255)

    cmem = bytearray(1 << 20)
    DST_VA, SRC_VA, LUT_VA = 0x10000, 0x40000, 0x80000
    W, H, DP, SP = 45, 25, 80, 50  # non-multiple-of-32 width to test EXEC_LO masking
    GUARD_T, GUARD_B, GUARD_L = 2, 2, 5

    def split64(addr):
        return addr & 0xFFFFFFFF, (addr >> 32) & 0xFFFFFFFF

    def cross4g_base(va, y0, stride):
        """Return (lo, hi) that crosses 2^32 when y0 * stride is added (requires s_addc_u32)."""
        assert y0 * stride > va, "cross4g_base requires y0 * stride > va"
        return split64((1 << 64) + va - y0 * stride)

    def swap_rb_px(v):
        return ((v & 0xFF) << 16) | (v & 0xFF00) | ((v >> 16) & 0xFF)

    # 13a. wm_blit_rect (normal + swap_rb, guard pixels on all 4 sides + 4 GB boundary carry)
    sh_blit = build_wm_blit_rect()
    for y0_base in (0, 4096):
        for swap_rb in (0, 1):
            tot_h = H + GUARD_T + GUARD_B
            dst_full = [0xDEADBEEF ^ (i * 0x10001) for i in range(tot_h * DP)]
            src_px = [rng.getrandbits(32) for _ in range(H * SP)]
            struct.pack_into(f'<{len(dst_full)}I', cmem, DST_VA, *dst_full)
            struct.pack_into(f'<{len(src_px)}I', cmem, SRC_VA, *src_px)
            dst_rect_va = DST_VA + (GUARD_T * DP + GUARD_L) * 4
            dlo, dhi = cross4g_base(dst_rect_va, y0_base, DP * 4) if y0_base else (dst_rect_va, 0)
            slo, shi = cross4g_base(SRC_VA, y0_base, SP * 4) if y0_base else (SRC_VA, 0)
            gx = (W + 31) // 32
            for y in range(H):
                for xw in range(gx):
                    sim_wave32(sh_blit, cmem, [dlo, dhi, slo, shi, DP * 4, SP * 4, W, swap_rb],
                               tgid_x=xw, tgid_y=y0_base + y)
            got = struct.unpack_from(f'<{len(dst_full)}I', cmem, DST_VA)
            for gy in range(tot_h):
                for gx_i in range(DP):
                    in_y = GUARD_T <= gy < GUARD_T + H
                    in_x = GUARD_L <= gx_i < GUARD_L + W
                    if not (in_y and in_x):
                        assert got[gy * DP + gx_i] == dst_full[gy * DP + gx_i], \
                            f"wm_blit_rect guard OOB write at ({gx_i},{gy}) y0={y0_base}"
                    else:
                        sv = src_px[(gy - GUARD_T) * SP + (gx_i - GUARD_L)]
                        exp = swap_rb_px(sv) if swap_rb else sv
                        assert got[gy * DP + gx_i] == exp, \
                            f"wm_blit_rect mismatch ({gx_i},{gy}) swap={swap_rb} y0={y0_base}"

    # 13b. wm_shadow_rect (guard pixels on all 4 sides + 4 GB dst & lut boundary carry)
    sh_shad = build_wm_shadow_rect()
    SH_K = 38
    shadow_lut = [rng.randint(0, 138) for _ in range(SH_K * SH_K)]
    for y0_base in (0, 4096):
        tot_h = H + GUARD_T + GUARD_B
        dst_full = [rng.getrandbits(24) for _ in range(tot_h * DP)]
        struct.pack_into(f'<{len(dst_full)}I', cmem, DST_VA, *dst_full)
        dst_rect_va = DST_VA + (GUARD_T * DP + GUARD_L) * 4
        if y0_base == 0:
            struct.pack_into(f'<{len(shadow_lut)}I', cmem, LUT_VA, *shadow_lut)
            dlo, dhi = dst_rect_va, 0
            llo, lhi = LUT_VA, 0
            ax0, ay0 = 10, 5
            wr_x0, wr_y0, wr_x1, wr_y1 = 18, 8, 52, 22
        else:
            # Place shadow_lut[dy>=2] across a 4 GB carry boundary: lut_base = 2^64 - 256
            # so lut_base + dy * 152 wraps into [48 .. 5368] for dy in [2..37].
            lut_bias = 256
            for dy_i in range(2, SH_K):
                struct.pack_into(f'<{SH_K}I', cmem, dy_i * SH_K * 4 - lut_bias,
                                 *shadow_lut[dy_i * SH_K : (dy_i + 1) * SH_K])
            dlo, dhi = cross4g_base(dst_rect_va, y0_base, DP * 4)
            llo, lhi = split64((1 << 64) - lut_bias)
            # Keep every row in the top halo (sy <= cy0 - 2) so dy >= 2 always crosses 4 GB.
            ax0, ay0 = 10, 5
            wr_x0, wr_y0, wr_x1, wr_y1 = 18, 25, 52, 60
        sh_x0, sh_y0, sh_x1, sh_y1 = wr_x0, wr_y0 + 7, wr_x1, wr_y1 + 7
        cx0, cx1, cy0, cy1 = sh_x0 + 11, sh_x1 - 11, sh_y0 + 11, sh_y1 - 11
        gx = (W + 31) // 32
        s7_y = (ay0 + 4096 - y0_base) & 0xFFFFFFFF
        for y in range(H):
            for xw in range(gx):
                sim_wave32(sh_shad, cmem, [
                    dlo, dhi, llo, lhi, DP * 4, W,
                    ax0 + 4096, s7_y, cx0 + 4096, cx1 + 4096,
                    cy0 + 4096, cy1 + 4096, wr_y0 + 4096, wr_y1 + 4096,
                ], tgid_x=xw, tgid_y=y0_base + y)
        got = struct.unpack_from(f'<{len(dst_full)}I', cmem, DST_VA)
        for gy in range(tot_h):
            for gx_i in range(DP):
                orig = dst_full[gy * DP + gx_i]
                in_y = GUARD_T <= gy < GUARD_T + H
                in_x = GUARD_L <= gx_i < GUARD_L + W
                if not (in_y and in_x):
                    assert got[gy * DP + gx_i] == orig, f"wm_shadow_rect guard OOB write ({gx_i},{gy})"
                    continue
                ly, lx = gy - GUARD_T, gx_i - GUARD_L
                sy = ay0 + ly
                dy = (cy0 - sy) if sy < cy0 else ((sy - cy1 + 1) if sy >= cy1 else 0)
                dy = min(dy, SH_K - 1)
                sx = ax0 + lx
                if sx < cx0:
                    al = shadow_lut[dy * SH_K + min(cx0 - sx, SH_K - 1)]
                elif sx >= cx1:
                    al = shadow_lut[dy * SH_K + min(sx - cx1 + 1, SH_K - 1)]
                else:
                    al = shadow_lut[dy * SH_K + 0] if (sy < wr_y0 or sy >= wr_y1) else 0
                exp = ref_darken(orig, al) if al else orig
                assert got[gy * DP + gx_i] == exp, \
                    f"wm_shadow_rect mismatch ({lx},{ly}) y0={y0_base}: got={got[gy*DP+gx_i]:#x} exp={exp:#x}"

    # 13c. wm_rounded_edge (top & bottom 11 rows, opaque + glass, swap_rb=0/1, guard pixels + 4 GB carry)
    sh_rnd = build_wm_rounded_edge()
    corner_lut = [rng.randint(0, 255) for _ in range(121)]
    ring_lut = [rng.randint(0, 255) for _ in range(121)]
    corner_lut[0] = 0
    WIN_W, WIN_H = 50, 40
    border_rgb = 0x5A6080
    for swap_rb in (0, 1):
        for galpha in (255, 216):
            for ay_off, y0_base in ((0, 0), (WIN_H - 11, 0), (1, 4096)):
                rh = 10 if y0_base else 11
                tot_h = rh + GUARD_T + GUARD_B
                dst_full = [rng.getrandbits(24) for _ in range(tot_h * DP)]
                src_px = [rng.getrandbits(24) for _ in range(rh * SP)]
                struct.pack_into(f'<{len(dst_full)}I', cmem, DST_VA, *dst_full)
                struct.pack_into(f'<{len(src_px)}I', cmem, SRC_VA, *src_px)
                dst_rect_va = DST_VA + (GUARD_T * DP + GUARD_L) * 4
                if y0_base == 0:
                    struct.pack_into('<121I', cmem, LUT_VA, *corner_lut)
                    struct.pack_into('<121I', cmem, LUT_VA + 512, *ring_lut)
                    dlo, dhi = dst_rect_va, 0
                    slo, shi = SRC_VA, 0
                    llo, lhi = LUT_VA, 0
                else:
                    # Place j=1..10 corner/ring LUT rows across a 4 GB carry boundary: lut_base = 2^64 - 32
                    lut_bias = 32
                    for j_i in range(1, 11):
                        off_c = j_i * 11 * 4 - lut_bias
                        struct.pack_into('<11I', cmem, off_c, *corner_lut[j_i * 11 : (j_i + 1) * 11])
                        struct.pack_into('<11I', cmem, off_c + 512, *ring_lut[j_i * 11 : (j_i + 1) * 11])
                    dlo, dhi = cross4g_base(dst_rect_va, y0_base, DP * 4)
                    slo, shi = cross4g_base(SRC_VA, y0_base, SP * 4)
                    llo, lhi = split64((1 << 64) - lut_bias)
                ax_off = 3
                rw = 47
                gx = (rw + 31) // 32
                s7_stride = (SP * 4) | (0x80000000 if swap_rb else 0)
                s10_y = (ay_off - y0_base) & 0xFFFFFFFF
                for y in range(rh):
                    for xw in range(gx):
                        sim_wave32(sh_rnd, cmem, [
                            dlo, dhi, slo, shi, llo, lhi, DP * 4, s7_stride,
                            rw, ax_off, s10_y, WIN_W, WIN_H, border_rgb | (galpha << 24),
                        ], tgid_x=xw, tgid_y=y0_base + y)
                got = struct.unpack_from(f'<{len(dst_full)}I', cmem, DST_VA)
                for gy in range(tot_h):
                    for gx_i in range(DP):
                        orig = dst_full[gy * DP + gx_i]
                        in_y = GUARD_T <= gy < GUARD_T + rh
                        in_x = GUARD_L <= gx_i < GUARD_L + rw
                        if not (in_y and in_x):
                            assert got[gy * DP + gx_i] == orig, \
                                f"wm_rounded_edge guard OOB write ({gx_i},{gy}) swap={swap_rb} y0={y0_base}"
                            continue
                        y, lx = gy - GUARD_T, gx_i - GUARD_L
                        ly = ay_off + y
                        j = ly if ly < 11 else (WIN_H - 1 - ly)
                        lxw = ax_off + lx
                        sp = src_px[y * SP + lx]
                        if swap_rb:
                            sp = swap_rb_px(sp)
                        dp = orig
                        body = ref_mix(sp, dp, galpha) if galpha < 255 else sp
                        if lxw < 11:
                            k = j * 11 + lxw
                            exp = ref_mix(ref_mix(border_rgb, body, ring_lut[k]), dp, corner_lut[k]) if corner_lut[k] else dp
                        elif lxw >= WIN_W - 11:
                            k = j * 11 + (WIN_W - 1 - lxw)
                            exp = ref_mix(ref_mix(border_rgb, body, ring_lut[k]), dp, corner_lut[k]) if corner_lut[k] else dp
                        else:
                            exp = body
                        assert got[gy * DP + gx_i] == exp, \
                            f"wm_rounded_edge mismatch ({lx},{y}) ga={galpha} swap={swap_rb} y0={y0_base}"

    # 13d. wm_alpha_rect (mode 0/1/2, guard pixels on all 4 sides + 4 GB boundary carry)
    sh_alp = build_wm_alpha_rect()
    AH = 8
    for y0_base in (0, 4096):
        for mode, wa, ck in ((0, 216, 0), (1, 255, 0), (1, 180, 0), (2, 255, 0x112233), (2, 160, 0x112233)):
            tot_h = AH + GUARD_T + GUARD_B
            dst_full = [rng.getrandbits(24) for _ in range(tot_h * DP)]
            src_px = [rng.getrandbits(32) for _ in range(AH * SP)]
            src_px[0] = 0x00112233
            src_px[1] = 0xFF445566
            src_px[2] = 0x80203040
            struct.pack_into(f'<{len(dst_full)}I', cmem, DST_VA, *dst_full)
            struct.pack_into(f'<{len(src_px)}I', cmem, SRC_VA, *src_px)
            dst_rect_va = DST_VA + (GUARD_T * DP + GUARD_L) * 4
            dlo, dhi = cross4g_base(dst_rect_va, y0_base, DP * 4) if y0_base else (dst_rect_va, 0)
            slo, shi = cross4g_base(SRC_VA, y0_base, SP * 4) if y0_base else (SRC_VA, 0)
            gx = (W + 31) // 32
            for y in range(AH):
                for xw in range(gx):
                    sim_wave32(sh_alp, cmem, [dlo, dhi, slo, shi, DP * 4, SP * 4, W, mode, wa, ck],
                               tgid_x=xw, tgid_y=y0_base + y)
            got = struct.unpack_from(f'<{len(dst_full)}I', cmem, DST_VA)
            for gy in range(tot_h):
                for gx_i in range(DP):
                    orig = dst_full[gy * DP + gx_i]
                    in_y = GUARD_T <= gy < GUARD_T + AH
                    in_x = GUARD_L <= gx_i < GUARD_L + W
                    if not (in_y and in_x):
                        assert got[gy * DP + gx_i] == orig, \
                            f"wm_alpha_rect guard OOB write ({gx_i},{gy}) mode={mode} y0={y0_base}"
                        continue
                    y, lx = gy - GUARD_T, gx_i - GUARD_L
                    sp, dp = src_px[y * SP + lx], orig
                    if mode == 0:
                        exp = ref_mix(sp, dp, wa)
                    elif mode == 2:
                        if (sp & 0xFFFFFF) == ck:
                            exp = dp
                        else:
                            exp = (sp & 0xFFFFFF) if wa == 255 else ref_mix(sp & 0xFFFFFF, dp, wa)
                    else:
                        sa = (sp >> 24) & 0xFF
                        sr, sg, sb = (sp >> 16) & 0xFF, (sp >> 8) & 0xFF, sp & 0xFF
                        if wa < 255:
                            sa = (sa * wa + 127) // 255
                            sr = (sr * wa + 127) // 255
                            sg = (sg * wa + 127) // 255
                            sb = (sb * wa + 127) // 255
                        if sa == 0:
                            exp = dp
                        elif sa == 255:
                            exp = (sr << 16) | (sg << 8) | sb
                        else:
                            inv = 256 - (sa + (sa >> 7))
                            r = min(255, sr + ((((dp >> 16) & 0xFF) * inv + 128) >> 8))
                            g = min(255, sg + ((((dp >> 8) & 0xFF) * inv + 128) >> 8))
                            b = min(255, sb + (((dp & 0xFF) * inv + 128) >> 8))
                            exp = (r << 16) | (g << 8) | b
                    assert got[gy * DP + gx_i] == exp, \
                        f"wm_alpha_rect mode={mode} wa={wa} ({lx},{y}) y0={y0_base}: got={got[gy*DP+gx_i]:#x} exp={exp:#x}"

    # 13e. wm_cursor_blend (guard pixels on all 4 sides + 4 GB boundary carry)
    sh_cur = build_wm_cursor_blend()
    CW, CH = 24, 24
    for y0_base in (0, 4096):
        tot_h = CH + GUARD_T + GUARD_B
        dst_full = [rng.getrandbits(24) for _ in range(tot_h * DP)]
        cur_px = [rng.getrandbits(32) for _ in range(CH * CW)]
        cur_px[0] = 0x00123456
        cur_px[1] = 0xFFABCDEF
        struct.pack_into(f'<{len(dst_full)}I', cmem, DST_VA, *dst_full)
        struct.pack_into(f'<{len(cur_px)}I', cmem, SRC_VA, *cur_px)
        dst_rect_va = DST_VA + (GUARD_T * DP + GUARD_L) * 4
        dlo, dhi = cross4g_base(dst_rect_va, y0_base, DP * 4) if y0_base else (dst_rect_va, 0)
        slo, shi = cross4g_base(SRC_VA, y0_base, CW * 4) if y0_base else (SRC_VA, 0)
        for y in range(CH):
            sim_wave32(sh_cur, cmem, [dlo, dhi, slo, shi, DP * 4, CW * 4, CW, 0],
                       tgid_x=0, tgid_y=y0_base + y)
        got = struct.unpack_from(f'<{len(dst_full)}I', cmem, DST_VA)
        for gy in range(tot_h):
            for gx_i in range(DP):
                orig = dst_full[gy * DP + gx_i]
                in_y = GUARD_T <= gy < GUARD_T + CH
                in_x = GUARD_L <= gx_i < GUARD_L + CW
                if not (in_y and in_x):
                    assert got[gy * DP + gx_i] == orig, \
                        f"wm_cursor_blend guard OOB write ({gx_i},{gy}) y0={y0_base}"
                    continue
                y, lx = gy - GUARD_T, gx_i - GUARD_L
                cp, dp = cur_px[y * CW + lx], orig
                ca = (cp >> 24) & 0xFF
                exp = (cp & 0xFFFFFF) if ca == 255 else (ref_mix(cp & 0xFFFFFF, dp, ca) if ca else dp)
                assert got[gy * DP + gx_i] == exp, f"wm_cursor_blend mismatch ({lx},{y}) y0={y0_base}"

    # 13f. wm_scale_blit (1:1 exact, non-multiple-of-32 upscale, solid-color identity, guards + 4 GB carry)
    sh_scl = build_wm_scale_blit()

    def ref_bilerp_px(p00, p01, p10, p11, fx, fy):
        wx1, wx0 = fx, 256 - fx
        wy1, wy0 = fy, 256 - fy
        out = 0
        for sh in (0, 8, 16):
            c00 = (p00 >> sh) & 0xFF
            c01 = (p01 >> sh) & 0xFF
            c10 = (p10 >> sh) & 0xFF
            c11 = (p11 >> sh) & 0xFF
            top = (c00 * wx0 + c01 * wx1 + 128) >> 8
            bot = (c10 * wx0 + c11 * wx1 + 128) >> 8
            res = (top * wy0 + bot * wy1 + 128) >> 8
            out |= res << sh
        return out

    for (sw, sh_h, dw, dh, y0_base) in ((37, 11, 37, 11, 0), (37, 13, 53, 19, 0), (37, 13, 53, 19, 4096)):
        tot_h = dh + GUARD_T + GUARD_B
        dp_s = 72
        sp_s = 48
        dst_full = [0xDEADBEEF ^ (i * 0x10001) for i in range(tot_h * dp_s)]
        src_px = [rng.getrandbits(24) for _ in range(sh_h * sp_s)]
        # Put a solid-color block at the top-left (4x4) to verify exact flat-color identity.
        for sy in range(4):
            for sx in range(4):
                src_px[sy * sp_s + sx] = 0x3377CC
        struct.pack_into(f'<{len(dst_full)}I', cmem, DST_VA, *dst_full)
        struct.pack_into(f'<{len(src_px)}I', cmem, SRC_VA, *src_px)
        dst_rect_va = DST_VA + (GUARD_T * dp_s + GUARD_L) * 4
        step_x = (((sw - 1) << 16) + ((dw - 1) >> 1)) // (dw - 1) if dw > 1 else 0x10000
        step_y = (((sh_h - 1) << 16) + ((dh - 1) >> 1)) // (dh - 1) if dh > 1 else 0x10000
        dlo, dhi = cross4g_base(dst_rect_va, y0_base, dp_s * 4) if y0_base else (dst_rect_va, 0)
        v0_fp = (-y0_base * step_y) & 0xFFFFFFFF if y0_base else 0
        if y0_base:
            # Also exercise 4 GB carry on src_row0/src_row1 for y >= 2 by placing src across 2^64.
            src_bias = sp_s * 4 * 2
            slo, shi = split64((1 << 64) - src_bias)
            for sy in range(2, sh_h):
                struct.pack_into(f'<{sp_s}I', cmem, sy * sp_s * 4 - src_bias,
                                 *src_px[sy * sp_s : (sy + 1) * sp_s])
            # Start at y_off=4 so every sampled row has y0 >= 2.
            y_start = 4
            v0_fp = (y_start * step_y - y0_base * step_y) & 0xFFFFFFFF
            dh_run = dh - y_start
        else:
            slo, shi = SRC_VA, 0
            y_start = 0
            dh_run = dh
        gx = (dw + 31) // 32
        for y in range(dh_run):
            for xw in range(gx):
                sim_wave32(sh_scl, cmem, [
                    dlo, dhi, slo, shi, dp_s * 4, sp_s * 4, dw,
                    sw - 1, sh_h - 1, 0, v0_fp, step_x, step_y,
                ], tgid_x=xw, tgid_y=y0_base + y)
        got = struct.unpack_from(f'<{len(dst_full)}I', cmem, DST_VA)
        for gy in range(tot_h):
            for gx_i in range(dp_s):
                orig = dst_full[gy * dp_s + gx_i]
                in_y = GUARD_T <= gy < GUARD_T + dh_run
                in_x = GUARD_L <= gx_i < GUARD_L + dw
                if not (in_y and in_x):
                    assert got[gy * dp_s + gx_i] == orig, \
                        f"wm_scale_blit guard OOB write ({gx_i},{gy}) y0={y0_base}"
                    continue
                ly, lx = gy - GUARD_T, gx_i - GUARD_L
                sv = min((y_start + ly) * step_y, (sh_h - 1) << 16)
                su = min(lx * step_x, (sw - 1) << 16)
                y0, y1, fy = sv >> 16, min((sv >> 16) + 1, sh_h - 1), (sv >> 8) & 0xFF
                x0, x1, fx = su >> 16, min((su >> 16) + 1, sw - 1), (su >> 8) & 0xFF
                exp = ref_bilerp_px(src_px[y0 * sp_s + x0], src_px[y0 * sp_s + x1],
                                    src_px[y1 * sp_s + x0], src_px[y1 * sp_s + x1], fx, fy)
                assert got[gy * dp_s + gx_i] == exp, \
                    f"wm_scale_blit mismatch ({lx},{ly}) {sw}x{sh_h}->{dw}x{dh} y0={y0_base}: got={got[gy*dp_s+gx_i]:#x} exp={exp:#x}"
                if not y0_base and x1 < 4 and y1 < 4:
                    assert got[gy * dp_s + gx_i] == 0x3377CC, "wm_scale_blit flat-color drift"

    print(f"wm compositor (6 shaders: blit={len(sh_blit)}, shadow={len(sh_shad)}, rounded={len(sh_rnd)}, "
          f"alpha={len(sh_alp)}, cursor={len(sh_cur)}, scale={len(sh_scl)} dw, guards + 4GB carry): PASS")

    # 13g. GFX11 (RDNA 3 / gfx1103) bit-exact equivalence across all 8 compositor shaders
    def cmp_g10_g11(name, builder, args, gx, gy):
        s10 = builder("gfx10")
        s11 = builder("gfx11")
        assert len(s11) == len(s10), f"{name}: gfx11 len mismatch"
        m10 = bytearray(cmem)
        m11 = bytearray(cmem)
        for yy in range(gy):
            for xx in range(gx):
                sim_wave32(s10, m10, args, tgid_x=xx, tgid_y=yy, arch="gfx10")
                sim_wave32(s11, m11, args, tgid_x=xx, tgid_y=yy, arch="gfx11")
        assert m11 == m10, f"{name}: gfx11 output differs from gfx10"

    # Seed random pixels/LUTs into cmem once for GFX10 vs GFX11 lockstep checks
    for off in range(DST_VA, DST_VA + 0x10000, 4):
        struct.pack_into('<I', cmem, off, rng.getrandbits(32))
    for off in range(SRC_VA, SRC_VA + 0x10000, 4):
        struct.pack_into('<I', cmem, off, rng.getrandbits(32))
    struct.pack_into(f'<{len(shadow_lut)}I', cmem, LUT_VA, *shadow_lut)
    for sw in (0, 1):
        cmp_g10_g11(f"wm_blit_rect(swap={sw})", build_wm_blit_rect,
                    [DST_VA, 0, SRC_VA, 0, DP * 4, SP * 4, W, sw], (W + 31) // 32, 6)
    cmp_g10_g11("wm_shadow_rect", build_wm_shadow_rect,
                [DST_VA, 0, LUT_VA, 0, DP * 4, W, 4096, 4096, 4108, 4130, 4102, 4114, 4100, 4118],
                (W + 31) // 32, 8)
    struct.pack_into('<121I', cmem, LUT_VA, *corner_lut)
    struct.pack_into('<121I', cmem, LUT_VA + 512, *ring_lut)
    for ga, sw in ((255, 0), (216, 1)):
        cmp_g10_g11(f"wm_rounded_edge(ga={ga},sw={sw})", build_wm_rounded_edge,
                    [DST_VA, 0, SRC_VA, 0, LUT_VA, 0, DP * 4, (SP * 4) | (sw << 31),
                     WIN_W, 0, 0, WIN_W, WIN_H, border_rgb | (ga << 24)],
                    (WIN_W + 31) // 32, 11)
    for mode, wa, ck in ((0, 216, 0), (1, 180, 0), (2, 160, 0x112233)):
        cmp_g10_g11(f"wm_alpha_rect(m={mode})", build_wm_alpha_rect,
                    [DST_VA, 0, SRC_VA, 0, DP * 4, SP * 4, W, mode, wa, ck], (W + 31) // 32, 4)
    cmp_g10_g11("wm_cursor_blend", build_wm_cursor_blend,
                [DST_VA, 0, SRC_VA, 0, DP * 4, 24 * 4, 24, 0], 1, 8)
    for sh_step in (4, 8):
        cmp_g10_g11(f"wm_capture_y(step={sh_step})", build_wm_capture_y,
                    [DST_VA, 0, SRC_VA, 0, 32, (64 * 4) << (1 if sh_step == 8 else 0), 8, sh_step], 1, 4)
    for sc in (0, 1):
        cmp_g10_g11(f"wm_capture_uv(sc={sc})", build_wm_capture_uv,
                    [DST_VA, 0, DST_VA + 0x4000, 0, SRC_VA, 0, 16, (64 * 4) << (1 + sc), 4, 8 << sc], 1, 4)
    cmp_g10_g11("wm_scale_blit", build_wm_scale_blit,
                [DST_VA, 0, SRC_VA, 0, DP * 4, SP * 4, 45, 31, 19, 0, 0, 45000, 45000], 2, 6)
    print("wm compositor GFX11 (all 8 RDNA 3 shaders bit-exact with GFX10.3): PASS")


def test_qwen4_batch_shaders():
    """Test 31: Verify all 11 batched Qwen4-Exp prefill shaders in Wave32 simulation against
    their single-token shader counterparts and FP32 reference implementations."""
    rng = random.Random(42)
    mem = bytearray(0x280000)
    B, HC, D, LR, MP_DI, eps = 5, 4, 128, 64, 96, 1e-6

    # 1-4. HC batch shaders: hc_rmsnorm_batch, hc_combine_batch, hc_silu_scale_batch, hc_collapse_batch
    sh_hrms, sh_rms1 = build_hc_rmsnorm_batch_f32(), build_rmsnorm_f32()
    sh_hcmb, sh_cmb1 = build_hc_combine_batch_f32(), build_hc_combine_f32()
    sh_hsil, sh_sil1 = build_hc_silu_scale_batch_f32(), build_hc_silu_scale_f32()
    sh_hcol, sh_col1 = build_hc_collapse_batch_f32(), build_hc_collapse_f32()

    RHC_B, RHC_R, W_VA, XN_B, XN_R = 0x1000, 0x10000, 0x20000, 0x24000, 0x34000
    BLK_VA, LO_B, LO_R, GATE_VA, OUT_B, OUT_R = 0x44000, 0x50000, 0x58000, 0x60000, 0x70000, 0x78000
    rhc_in = [rng.uniform(-1.5, 1.5) for _ in range(B * HC * D)]
    w_in   = [rng.uniform(0.5, 1.5)  for _ in range(HC * D)]
    blk_in = [rng.uniform(-1.0, 1.0) for _ in range(B * D)]
    lo_in  = [rng.uniform(-2.0, 2.0) for _ in range(B * MP_DI)]
    gate_in = [rng.uniform(-2.0, 2.0) for _ in range(B * HC * D)]
    struct.pack_into(f'<{len(rhc_in)}f', mem, RHC_B, *rhc_in)
    struct.pack_into(f'<{len(rhc_in)}f', mem, RHC_R, *rhc_in)
    struct.pack_into(f'<{len(w_in)}f', mem, W_VA, *w_in)
    struct.pack_into(f'<{len(blk_in)}f', mem, BLK_VA, *blk_in)
    struct.pack_into(f'<{len(lo_in)}f', mem, LO_B, *lo_in)
    struct.pack_into(f'<{len(lo_in)}f', mem, LO_R, *lo_in)
    struct.pack_into(f'<{len(gate_in)}f', mem, GATE_VA, *gate_in)

    for t in range(B):
        for s in range(HC):
            sim_wave32(sh_hrms, mem, [RHC_B, 0, W_VA, 0, XN_B, 0, D, f32_bits(eps), HC, 0], tgid_x=s, tgid_y=t)
            sim_wave32(sh_rms1, mem, [RHC_R + (t * HC + s) * D * 4, 0, W_VA + s * D * 4, 0,
                                      XN_R + (t * HC + s) * D * 4, 0, D, f32_bits(eps)])
    assert mem[XN_B : XN_B + B * HC * D * 4] == mem[XN_R : XN_R + B * HC * D * 4], "hc_rmsnorm_batch mismatch"

    inv_hc = 1.0 / HC
    for t in range(B):
        for wg in range(MP_DI // 32):
            sim_wave32(sh_hsil, mem, [LO_B, 0, LR, f32_bits(inv_hc), MP_DI * 4, 0], tgid_x=wg, tgid_y=t)
            sim_wave32(sh_sil1, mem, [LO_R + t * MP_DI * 4, 0, LR, f32_bits(inv_hc)], tgid_x=wg)
    assert mem[LO_B : LO_B + B * MP_DI * 4] == mem[LO_R : LO_R + B * MP_DI * 4], "hc_silu_scale_batch mismatch"

    for t in range(B):
        for wg in range(D // 32):
            sim_wave32(sh_hcol, mem, [XN_B, 0, GATE_VA, 0, OUT_B, 0, HC, D * 4, f32_bits(inv_hc), 0], tgid_x=wg, tgid_y=t)
            sim_wave32(sh_col1, mem, [XN_R + t * HC * D * 4, 0, GATE_VA + t * HC * D * 4, 0,
                                      OUT_R + t * D * 4, 0, HC, D * 4, f32_bits(inv_hc)], tgid_x=wg)
    assert mem[OUT_B : OUT_B + B * D * 4] == mem[OUT_R : OUT_R + B * D * 4], "hc_collapse_batch mismatch"

    for t in range(B):
        for wg in range(D // 32):
            sim_wave32(sh_hcmb, mem, [RHC_B, 0, BLK_VA, 0, LO_B + LR * 4, 0, HC, D * 4, MP_DI * 4, 0], tgid_x=wg, tgid_y=t)
            sim_wave32(sh_cmb1, mem, [RHC_R + t * HC * D * 4, 0, BLK_VA + t * D * 4, 0,
                                      LO_R + t * MP_DI * 4 + LR * 4, 0, HC, D * 4], tgid_x=wg)
    assert mem[RHC_B : RHC_B + B * HC * D * 4] == mem[RHC_R : RHC_R + B * HC * D * 4], "hc_combine_batch mismatch"

    # 5-7. GDN batch shaders: gdn_conv_silu_batch, gdn_step_batch, gdn_norm_gate_batch
    sh_gc, sh_gc1 = build_gdn_conv_silu_batch_f32(), build_gdn_conv_silu_f32()
    sh_gs, sh_gs1 = build_gdn_step_batch_f32(), build_gdn_step_f32()
    sh_gn, sh_gn1 = build_gdn_norm_gate_batch_f32(), build_gdn_norm_gate_f32()
    Hk, Hv, Sv = 2, 4, 128
    kd, vd = Hk * Sv, Hv * Sv
    cd, qkvz_d, ba_pad = 2 * kd + vd, 2 * kd + 2 * vd, 32
    ST_B, ST_R, CW_VA, QKVZ_VA = 0x80000, 0x88000, 0x90000, 0x98000
    CONV_B, CONV_R, BA_VA, META_VA = 0xB8000, 0xC8000, 0xD8000, 0xDA000
    S_B, S_R, GOUT_B, GOUT_R, SNORM_VA = 0xDC000, 0xFC000, 0x11C000, 0x12C000, 0x13C000

    cst_in = [rng.uniform(-1.0, 1.0) for _ in range(3 * cd)]
    cw_in  = [rng.uniform(-0.5, 0.5) for _ in range(4 * cd)]
    qkvz_in = [rng.uniform(-1.0, 1.0) for _ in range(B * qkvz_d)]
    struct.pack_into(f'<{len(cst_in)}f', mem, ST_B, *cst_in)
    struct.pack_into(f'<{len(cst_in)}f', mem, ST_R, *cst_in)
    struct.pack_into(f'<{len(cw_in)}f', mem, CW_VA, *cw_in)
    struct.pack_into(f'<{len(qkvz_in)}f', mem, QKVZ_VA, *qkvz_in)
    for wg in range(cd // 32):
        sim_wave32(sh_gc, mem, [ST_B, 0, CW_VA, 0, QKVZ_VA, 0, CONV_B, 0, cd * 4, qkvz_d * 4, B, 0], tgid_x=wg)
    for t in range(B):
        for wg in range(cd // 32):
            sim_wave32(sh_gc1, mem, [ST_R, 0, CW_VA, 0, QKVZ_VA + t * qkvz_d * 4, 0, CONV_R + t * cd * 4, 0, cd * 4], tgid_x=wg)
    assert mem[CONV_B : CONV_B + B * cd * 4] == mem[CONV_R : CONV_R + B * cd * 4], "gdn_conv_silu_batch out mismatch"
    assert mem[ST_B : ST_B + 3 * cd * 4] == mem[ST_R : ST_R + 3 * cd * 4], "gdn_conv_silu_batch state mismatch"

    ba_in = [rng.uniform(-1.5, 1.5) for _ in range(B * ba_pad)]
    meta_in = [rng.uniform(-1.0, 1.0) for _ in range(Hv)] + [-rng.uniform(0.05, 0.5) for _ in range(Hv)]
    s_in = [f32_to_f16(rng.uniform(-0.4, 0.4)) for _ in range(Hv * Sv * Sv)]
    snorm_in = [rng.uniform(0.5, 1.5) for _ in range(Sv)]
    struct.pack_into(f'<{len(ba_in)}f', mem, BA_VA, *ba_in)
    struct.pack_into(f'<{len(meta_in)}f', mem, META_VA, *meta_in)
    struct.pack_into(f'<{len(s_in)}H', mem, S_B, *s_in)
    struct.pack_into(f'<{len(s_in)}H', mem, S_R, *s_in)
    struct.pack_into(f'<{len(snorm_in)}f', mem, SNORM_VA, *snorm_in)
    q_scale = 1.0 / math.sqrt(float(Sv))
    packed_b_ba = B | (ba_pad << 16)
    for wg in range(Hv * 16):
        sim_wave32(sh_gs, mem, [S_B, 0, CONV_B, 0, BA_VA, 0, META_VA, 0, GOUT_B, 0,
                                Hk - 1, Hv * 4, kd * 4, f32_bits(eps), f32_bits(q_scale), packed_b_ba], tgid_x=wg)
    for t in range(B):
        for wg in range(Hv * 8):
            sim_wave32(sh_gs1, mem, [S_R, 0, CONV_R + t * cd * 4, 0, BA_VA + t * ba_pad * 4, 0,
                                     META_VA, 0, GOUT_R + t * vd * 4, 0,
                                     Hk - 1, Hv * 4, kd * 4, f32_bits(eps), f32_bits(q_scale)], tgid_x=wg)
    got_go = struct.unpack_from(f'<{B * vd}f', mem, GOUT_B)
    ref_go = struct.unpack_from(f'<{B * vd}f', mem, GOUT_R)
    err_gdn = max(abs(a - b) / (1.0 + abs(b)) for a, b in zip(got_go, ref_go))
    got_s = [f16_to_f32(v) for v in struct.unpack_from(f'<{Hv * Sv * Sv}H', mem, S_B)]
    ref_s = [f16_to_f32(v) for v in struct.unpack_from(f'<{Hv * Sv * Sv}H', mem, S_R)]
    err_s = max(abs(a - b) / (1.0 + abs(b)) for a, b in zip(got_s, ref_s))
    assert err_gdn < 2e-3 and err_s < 2e-3, f"gdn_step_batch err_gdn={err_gdn} err_s={err_s}"

    # Verify gdn_norm_gate_batch bit-exact on identical input
    struct.pack_into(f'<{B * vd}f', mem, GOUT_R, *got_go)
    for t in range(B):
        for h in range(Hv):
            sim_wave32(sh_gn, mem, [GOUT_B, 0, SNORM_VA, 0, QKVZ_VA + cd * 4, 0, f32_bits(eps),
                                    vd * 4, qkvz_d * 4, 0], tgid_x=h, tgid_y=t)
            sim_wave32(sh_gn1, mem, [GOUT_R + t * vd * 4, 0, SNORM_VA, 0,
                                     QKVZ_VA + t * qkvz_d * 4 + cd * 4, 0, f32_bits(eps)], tgid_x=h)
    assert mem[GOUT_B : GOUT_B + B * vd * 4] == mem[GOUT_R : GOUT_R + B * vd * 4], "gdn_norm_gate_batch mismatch"

    # 8-9. QSA batch shaders: qsa_qk_norm_rope_kv_bf16_batch & qsa_flash_gqa_bf16_gate_batch
    sh_qp, sh_qp1 = build_qsa_qk_norm_rope_kv_bf16_batch(), build_qsa_qk_norm_rope_kv_bf16()
    sh_qg, sh_qg1 = build_qsa_flash_gqa_bf16_gate_batch(), build_qsa_flash_gqa_bf16_gate()
    QH, QKVH, QHD, POS0, B_PAD = 4, 2, 256, 3, 8
    kv_bytes = QKVH * QHD * 4
    QF_B, QF_R, KV_IN, QKN_VA, RCS_VA = 0x140000, 0x150000, 0x160000, 0x170000, 0x172000
    KC_B, VC_B, KC_R, VC_R = 0x178000, 0x188000, 0x198000, 0x1A8000
    QOB_B, QOB_R = 0x1B8000, 0x1C8000
    # Seed prior POS0 KV entries identically in both caches
    prior_kv = [f32_to_bf16(rng.uniform(-1.0, 1.0)) for _ in range(POS0 * QKVH * QHD)]
    struct.pack_into(f'<{len(prior_kv)}H', mem, KC_B, *prior_kv)
    struct.pack_into(f'<{len(prior_kv)}H', mem, KC_R, *prior_kv)
    prior_v = [f32_to_bf16(rng.uniform(-1.0, 1.0)) for _ in range(POS0 * QKVH * QHD)]
    struct.pack_into(f'<{len(prior_v)}H', mem, VC_B, *prior_v)
    struct.pack_into(f'<{len(prior_v)}H', mem, VC_R, *prior_v)
    qf_in = [rng.uniform(-1.0, 1.0) for _ in range(B * QH * 2 * QHD)]
    k_in  = [rng.uniform(-1.0, 1.0) for _ in range(B * QKVH * QHD)]
    v_in  = [rng.uniform(-1.0, 1.0) for _ in range(B * QKVH * QHD)]
    qkn_in = [rng.uniform(0.5, 1.5) for _ in range(2 * QHD)]
    rcs_in = []
    for p in range(POS0 + B):
        rcs_in += [math.cos(0.1 * (p + i)) for i in range(32)] + [math.sin(0.1 * (p + i)) for i in range(32)]
    struct.pack_into(f'<{len(qf_in)}f', mem, QF_B, *qf_in)
    struct.pack_into(f'<{len(qf_in)}f', mem, QF_R, *qf_in)
    struct.pack_into(f'<{len(k_in)}f', mem, KV_IN, *k_in)
    struct.pack_into(f'<{len(v_in)}f', mem, KV_IN + B_PAD * kv_bytes, *v_in)
    struct.pack_into(f'<{len(qkn_in)}f', mem, QKN_VA, *qkn_in)
    struct.pack_into(f'<{len(rcs_in)}f', mem, RCS_VA, *rcs_in)
    v_off = B_PAD * kv_bytes
    for t in range(B):
        for wg in range(QH + QKVH):
            sim_wave32(sh_qp, mem, [QF_B, 0, KV_IN, 0, QKN_VA, 0, RCS_VA + POS0 * 256, 0,
                                    KC_B + POS0 * (kv_bytes // 2), 0, VC_B + POS0 * (kv_bytes // 2), 0,
                                    QH, f32_bits(eps), kv_bytes, v_off], tgid_x=wg, tgid_y=t)
        # Single-token ref expects contiguous [k_t | v_t]
        KV1 = 0x1D8000
        struct.pack_into(f'<{QKVH * QHD}f', mem, KV1, *k_in[t * QKVH * QHD : (t + 1) * QKVH * QHD])
        struct.pack_into(f'<{QKVH * QHD}f', mem, KV1 + kv_bytes, *v_in[t * QKVH * QHD : (t + 1) * QKVH * QHD])
        for wg in range(QH + QKVH):
            sim_wave32(sh_qp1, mem, [QF_R + t * QH * 2048, 0, KV1, 0, QKN_VA, 0, RCS_VA + (POS0 + t) * 256, 0,
                                     KC_R + (POS0 + t) * (kv_bytes // 2), 0, VC_R + (POS0 + t) * (kv_bytes // 2), 0,
                                     QH, f32_bits(eps), kv_bytes], tgid_x=wg)
    assert mem[QF_B : QF_B + B * QH * 2048] == mem[QF_R : QF_R + B * QH * 2048], "qsa_prep_batch Q mismatch"
    assert mem[KC_B : KC_B + (POS0 + B) * (kv_bytes // 2)] == mem[KC_R : KC_R + (POS0 + B) * (kv_bytes // 2)], "qsa_prep_batch K mismatch"
    assert mem[VC_B : VC_B + (POS0 + B) * (kv_bytes // 2)] == mem[VC_R : VC_R + (POS0 + B) * (kv_bytes // 2)], "qsa_prep_batch V mismatch"

    inv_q = 1.0 / math.sqrt(float(QHD))
    for t in range(B):
        for h in range(QH):
            sim_wave32(sh_qg, mem, [QF_B, 0, KC_B, 0, VC_B, 0, QOB_B, 0,
                                    POS0, kv_bytes // 2, 1, f32_bits(inv_q), QH * 2048, QH * 1024],
                       tgid_x=h, tgid_y=t)
            sim_wave32(sh_qg1, mem, [QF_R + t * QH * 2048, 0, KC_R, 0, VC_R, 0, QOB_R + t * QH * 1024, 0,
                                     POS0 + t + 1, kv_bytes // 2, 1, f32_bits(inv_q)], tgid_x=h)
    assert mem[QOB_B : QOB_B + B * QH * 1024] == mem[QOB_R : QOB_R + B * QH * 1024], "qsa_flash_gqa_batch mismatch"

    # 10-11. MoE gather & scatter-add (with both skip sentinels 0xFFFFFFFF and optional shared expert)
    sh_mg, sh_ms = build_moe_gather_f32(), build_moe_scatter_add_f32()
    S_TOT, KMAX = 7, 3
    MX_VA, MXE_VA, MGTOK_VA, MOE_VA, MSH_VA = 0x1E0000, 0x1E8000, 0x1F0000, 0x1F4000, 0x1FC000
    MSLOTS_VA, MWTS_VA, MSHW_VA, MOUT_VA = 0x200000, 0x201000, 0x202000, 0x204000
    mx_in = [rng.uniform(-1.0, 1.0) for _ in range(B * D)]
    gtok = [0, 3, 1, 4, 2, 0, 4]
    struct.pack_into(f'<{len(mx_in)}f', mem, MX_VA, *mx_in)
    struct.pack_into(f'<{S_TOT}I', mem, MGTOK_VA, *gtok)
    for sl in range(S_TOT):
        for wg in range(D // 32):
            sim_wave32(sh_mg, mem, [MX_VA, 0, MXE_VA, 0, MGTOK_VA, 0, D * 4, 0], tgid_x=wg, tgid_y=sl)
    for sl in range(S_TOT):
        src_o = MX_VA + gtok[sl] * D * 4
        dst_o = MXE_VA + sl * D * 4
        assert mem[dst_o : dst_o + D * 4] == mem[src_o : src_o + D * 4], "moe_gather mismatch"

    moe_o = [rng.uniform(-1.0, 1.0) for _ in range(S_TOT * D)]
    sh_o  = [rng.uniform(-1.0, 1.0) for _ in range(B * D)]
    slots = [0, 5, 0xFFFFFFFF,  2, 0xFFFFFFFF, 0xFFFFFFFF,  4, 0xFFFFFFFF, 0xFFFFFFFF,  1, 0xFFFFFFFF, 0xFFFFFFFF,  3, 6, 0xFFFFFFFF]
    wts   = [rng.uniform(0.1, 0.9) for _ in range(B * KMAX)]
    sh_w  = [rng.uniform(0.1, 1.0) for _ in range(B)]
    struct.pack_into(f'<{len(moe_o)}f', mem, MOE_VA, *moe_o)
    struct.pack_into(f'<{len(sh_o)}f', mem, MSH_VA, *sh_o)
    struct.pack_into(f'<{len(slots)}I', mem, MSLOTS_VA, *slots)
    struct.pack_into(f'<{len(wts)}f', mem, MWTS_VA, *wts)
    struct.pack_into(f'<{len(sh_w)}f', mem, MSHW_VA, *sh_w)
    for use_sh in (True, False):
        for t in range(B):
            for wg in range(D // 32):
                sim_wave32(sh_ms, mem, [MOE_VA, 0, MSH_VA if use_sh else 0, 0, MSLOTS_VA, 0, MWTS_VA, 0,
                                        MSHW_VA if use_sh else 0, 0, MOUT_VA, 0, D * 4, KMAX],
                           tgid_x=wg, tgid_y=t)
        got_s = struct.unpack_from(f'<{B * D}f', mem, MOUT_VA)
        for t in range(B):
            for i in range(D):
                ref = (sh_w[t] * sh_o[t * D + i]) if use_sh else 0.0
                for k in range(KMAX):
                    sl = slots[t * KMAX + k]
                    if sl != 0xFFFFFFFF:
                        ref += wts[t * KMAX + k] * moe_o[sl * D + i]
                assert abs(got_s[t * D + i] - ref) < 1e-5, f"moe_scatter_add mismatch use_sh={use_sh}"

    print(f"qwen4 batch prefill (11 shaders: hrms={len(sh_hrms)}, hcmb={len(sh_hcmb)}, hsil={len(sh_hsil)}, "
          f"hcol={len(sh_hcol)}, gconv={len(sh_gc)}, gstep={len(sh_gs)}, gnorm={len(sh_gn)}, "
          f"qprep={len(sh_qp)}, qgqa={len(sh_qg)}, mgath={len(sh_mg)}, mscat={len(sh_ms)} dw): "
          f"PASS (gdn_err={err_gdn:.2e}, state_err={err_s:.2e})")

    # Test 32: pack_f16_xsum_batch_f32 + all 5 8-token-per-weight-load dot2 GEMM shaders (B=16, Mp=64)
    Mp8, B8 = 64, 16
    m8 = bytearray(0x200000)
    X8, XF16, XXS, W8, SC8, LUT8, YG8, YR8 = 0x1000, 0x10000, 0x18000, 0x20000, 0x40000, 0x48000, 0x50000, 0x70000
    kvalues_iq4nl = [-127, -104, -83, -65, -49, -35, -22, -10, 1, 13, 25, 38, 53, 69, 89, 113]
    struct.pack_into('<16f', m8, LUT8, *[float(v) for v in kvalues_iq4nl])
    sh_pack = build_pack_f16_xsum_batch_f32()

    def run_gemm8_dot2_vs_gemv(name, gemm_sh, gemv_sh, nb, is_iq4=False, has_xsum=False, extra_stride=0, tol=1e-5):
        K = nb * 32
        x_str = K * 4 + extra_stride
        for t in range(B8):
            xv = [f16_to_f32(f32_to_f16(rng.uniform(-1.0, 1.0))) for _ in range(K)]
            struct.pack_into(f'<{K}f', m8, X8 + t * x_str, *xv)
        # Pack FP32 X -> FP16x2 + transposed X_xsum
        up = [X8, 0, XF16, 0, XXS if has_xsum else 0, 0, x_str, nb * 64, B8 * 4, 0]
        for t in range(B8):
            for b in range(nb):
                sim_wave32(sh_pack, m8, up, tgid_x=b, tgid_y=t)
        # Reference via single-token GEMV on FP16-exact X
        for t in range(B8):
            u = [W8, 0, SC8, 0, X8 + t * x_str, 0, YR8 + t * Mp8 * 4, 0, nb, Mp8 * 4]
            if is_iq4:
                u += [LUT8, 0]
            for wg in range(Mp8 // 32):
                sim_wave32(gemv_sh, m8, u, tgid_x=wg)
        u8 = [W8, 0, SC8, 0, XF16, 0, YG8, 0, nb, Mp8 * 4, nb * 64, B8 * 4 if has_xsum else 0]
        if name == "q8_0_gemm8_dot2":
            u8[11] = nb
            u8 += [0, 0]
        elif is_iq4:
            u8 += [LUT8, 0]
        elif has_xsum:
            u8 += [XXS, 0]
        for wgy in range(B8 // 8):
            for wgx in range(Mp8 // 32):
                if name == "q8_0_gemm8_dot2":
                    sim_wave32(gemm_sh, m8, u8, tgid_x=wgx, tgid_y=wgy, tgid_z=0)
                else:
                    sim_wave32(gemm_sh, m8, u8, tgid_x=wgx, tgid_y=wgy)
        got = struct.unpack_from(f'<{B8 * Mp8}f', m8, YG8)
        ref = struct.unpack_from(f'<{B8 * Mp8}f', m8, YR8)
        err = max(abs(a - b) / (1.0 + abs(b)) for a, b in zip(got, ref))
        assert err < tol, f"{name} nb={nb} max_rel_err={err}"
        return err

    g8_q8, g8_q4k, g8_iq4, g8_q5k, g8_q6k = (
        build_q8_0_gemm8_dot2(), build_q4_k32_gemm8_dot2(), build_iq4_xs_gemm8_dot2(),
        build_q5_k32_gemm8_dot2(), build_q6_k32_gemm8_dot2())
    e_max = 0.0
    for nb in (3, 4):
        for b in range(nb):
            for m in range(Mp8):
                qs = [rng.randint(-127, 127) for _ in range(32)]
                struct.pack_into('<16b', m8, W8 + ((b * 2) * Mp8 + m) * 16, *qs[:16])
                struct.pack_into('<16b', m8, W8 + ((b * 2 + 1) * Mp8 + m) * 16, *qs[16:])
        for p in range((nb + 1) // 2):
            for m in range(Mp8):
                struct.pack_into('<I', m8, SC8 + (p * Mp8 + m) * 4,
                                 f32_to_f16(rng.uniform(-0.08, 0.08)) | (f32_to_f16(rng.uniform(-0.08, 0.08)) << 16))
        e_max = max(e_max, run_gemm8_dot2_vs_gemv("q8_0_gemm8_dot2", g8_q8, build_q8_0_gemv_x4(), nb))
    nb = 3
    for b in range(nb):
        for m in range(Mp8):
            struct.pack_into('<4I', m8, W8 + (b * Mp8 + m) * 16, *[rng.randrange(0, 1 << 32) for _ in range(4)])
            struct.pack_into('<I', m8, SC8 + (b * Mp8 + m) * 4,
                             f32_to_bf16(rng.uniform(0.01, 0.15)) | (f32_to_bf16(-rng.uniform(0.01, 0.15)) << 16))
    e_max = max(e_max, run_gemm8_dot2_vs_gemv("q4_k32_gemm8_dot2", g8_q4k, build_q4_k32_gemv_x4(), nb, has_xsum=True))
    for nbi in (3, 4):
        for b in range(nbi):
            for m in range(Mp8):
                struct.pack_into('<4I', m8, W8 + (b * Mp8 + m) * 16, *[rng.randrange(0, 1 << 32) for _ in range(4)])
        for p in range((nbi + 1) // 2):
            for m in range(Mp8):
                struct.pack_into('<I', m8, SC8 + (p * Mp8 + m) * 4,
                                 f32_to_bf16(rng.uniform(-0.05, 0.05)) | (f32_to_bf16(rng.uniform(-0.05, 0.05)) << 16))
        e_max = max(e_max, run_gemm8_dot2_vs_gemv("iq4_xs_gemm8_dot2", g8_iq4, build_iq4_xs_gemv_x4(), nbi, is_iq4=True))
    for b in range(nb):
        for m in range(Mp8):
            struct.pack_into('<4I', m8, W8 + (b * Mp8 + m) * 16, *[rng.randrange(0, 1 << 32) for _ in range(4)])
            struct.pack_into('<2I', m8, SC8 + (b * Mp8 + m) * 8, rng.randrange(0, 1 << 32),
                             f32_to_bf16(rng.uniform(0.01, 0.15)) | (f32_to_bf16(-rng.uniform(0.01, 0.15)) << 16))
    e_max = max(e_max, run_gemm8_dot2_vs_gemv("q5_k32_gemm8_dot2", g8_q5k, build_q5_k32_gemv_x4(), nb, has_xsum=True))
    for b in range(nb):
        for wg in range(Mp8 // 32):
            tb = SC8 + b * Mp8 * 12 + wg * 384
            for ln in range(32):
                m = wg * 32 + ln
                struct.pack_into('<4I', m8, W8 + (b * Mp8 + m) * 16, *[rng.randrange(0, 1 << 32) for _ in range(4)])
                struct.pack_into('<2I', m8, tb + ln * 8, rng.randrange(0, 1 << 32), rng.randrange(0, 1 << 32))
                struct.pack_into('<I', m8, tb + 256 + ln * 4,
                                 f32_to_bf16(rng.uniform(-0.08, 0.08)) | (f32_to_bf16(rng.uniform(-0.08, 0.08)) << 16))
    e_max = max(e_max, run_gemm8_dot2_vs_gemv("q6_k32_gemm8_dot2", g8_q6k, build_q6_k32_gemv_x4(), nb, extra_stride=128))
    # Also verify q4_k32_gemm4_dot2 & iq4_xs_gemm4_dot2 (4-tok single-burst dot2)
    g4_q4k, g4_iq4 = build_q4_k32_gemm4_dot2(), build_iq4_xs_gemm4_dot2()
    def run_gemm4_dot2(name, gsh, vsh, nb_i, is_iq4=False, has_xsum=False):
        K = nb_i * 32
        for t in range(8):
            xv = [f16_to_f32(f32_to_f16(rng.uniform(-1.0, 1.0))) for _ in range(K)]
            struct.pack_into(f'<{K}f', m8, X8 + t * K * 4, *xv)
        up = [X8, 0, XF16, 0, XXS if has_xsum else 0, 0, K * 4, nb_i * 64, 8 * 4, 0]
        for t in range(8):
            for b in range(nb_i): sim_wave32(sh_pack, m8, up, tgid_x=b, tgid_y=t)
        for t in range(8):
            u = [W8, 0, SC8, 0, X8 + t * K * 4, 0, YR8 + t * Mp8 * 4, 0, nb_i, Mp8 * 4] + ([LUT8, 0] if is_iq4 else [])
            for wg in range(Mp8 // 32): sim_wave32(vsh, m8, u, tgid_x=wg)
        u4 = [W8, 0, SC8, 0, XF16, 0, YG8, 0, nb_i, Mp8 * 4, nb_i * 64, 8 * 4 if has_xsum else 0]
        if is_iq4: u4 += [LUT8, 0]
        elif has_xsum: u4 += [XXS, 0]
        for wgy in range(2):
            for wgx in range(Mp8 // 32): sim_wave32(gsh, m8, u4, tgid_x=wgx, tgid_y=wgy)
        got = struct.unpack_from(f'<{8 * Mp8}f', m8, YG8)
        ref = struct.unpack_from(f'<{8 * Mp8}f', m8, YR8)
        err = max(abs(a - b) / (1.0 + abs(b)) for a, b in zip(got, ref))
        assert err < 1e-5, f"{name} nb={nb_i} max_rel_err={err}"
        return err
    for b in range(3):
        for m in range(Mp8):
            struct.pack_into('<4I', m8, W8 + (b * Mp8 + m) * 16, *[rng.randrange(0, 1 << 32) for _ in range(4)])
            struct.pack_into('<I', m8, SC8 + (b * Mp8 + m) * 4,
                             f32_to_bf16(rng.uniform(0.01, 0.15)) | (f32_to_bf16(-rng.uniform(0.01, 0.15)) << 16))
    e_max = max(e_max, run_gemm4_dot2("q4_k32_gemm4_dot2", g4_q4k, build_q4_k32_gemv_x4(), 3, has_xsum=True))
    for nbi in (3, 4):
        for b in range(nbi):
            for m in range(Mp8):
                struct.pack_into('<4I', m8, W8 + (b * Mp8 + m) * 16, *[rng.randrange(0, 1 << 32) for _ in range(4)])
        for p in range((nbi + 1) // 2):
            for m in range(Mp8):
                struct.pack_into('<I', m8, SC8 + (p * Mp8 + m) * 4,
                                 f32_to_bf16(rng.uniform(-0.05, 0.05)) | (f32_to_bf16(rng.uniform(-0.05, 0.05)) << 16))
        e_max = max(e_max, run_gemm4_dot2("iq4_xs_gemm4_dot2", g4_iq4, build_iq4_xs_gemv_x4(), nbi, is_iq4=True))
    # Also test q8_0_gemm8_dot2 Split-K (S=4, nb=8, split_nb=2)
    nb_sk, S_sk, split_nb = 8, 4, 2
    K_sk = nb_sk * 32
    for b in range(nb_sk):
        for m in range(Mp8):
            qs = [rng.randint(-127, 127) for _ in range(32)]
            struct.pack_into('<16b', m8, W8 + ((b * 2) * Mp8 + m) * 16, *qs[:16])
            struct.pack_into('<16b', m8, W8 + ((b * 2 + 1) * Mp8 + m) * 16, *qs[16:])
    for p in range(nb_sk // 2):
        for m in range(Mp8):
            struct.pack_into('<I', m8, SC8 + (p * Mp8 + m) * 4,
                             f32_to_f16(rng.uniform(-0.08, 0.08)) | (f32_to_f16(rng.uniform(-0.08, 0.08)) << 16))
    for t in range(B8):
        xv = [f16_to_f32(f32_to_f16(rng.uniform(-1.0, 1.0))) for _ in range(K_sk)]
        struct.pack_into(f'<{K_sk}f', m8, X8 + t * K_sk * 4, *xv)
    up_sk = [X8, 0, XF16, 0, 0, 0, K_sk * 4, nb_sk * 64, B8 * 4, 0]
    for t in range(B8):
        for b in range(nb_sk):
            sim_wave32(sh_pack, m8, up_sk, tgid_x=b, tgid_y=t)
    for t in range(B8):
        u = [W8, 0, SC8, 0, X8 + t * K_sk * 4, 0, YR8 + t * Mp8 * 4, 0, nb_sk, Mp8 * 4]
        for wg in range(Mp8 // 32):
            sim_wave32(build_q8_0_gemv_x4(), m8, u, tgid_x=wg)
    y_slice_b = B8 * Mp8 * 4
    usk = [W8, 0, SC8, 0, XF16, 0, YG8, 0, nb_sk, Mp8 * 4, nb_sk * 64, split_nb, y_slice_b, 0]
    for wgz in range(S_sk):
        for wgy in range(B8 // 8):
            for wgx in range(Mp8 // 32):
                sim_wave32(g8_q8, m8, usk, tgid_x=wgx, tgid_y=wgy, tgid_z=wgz)
    ref_sk = struct.unpack_from(f'<{B8 * Mp8}f', m8, YR8)
    for idx in range(B8 * Mp8):
        s_val = sum(struct.unpack_from('<f', m8, YG8 + z * y_slice_b + idx * 4)[0] for z in range(S_sk))
        rel = abs(s_val - ref_sk[idx]) / (1.0 + abs(ref_sk[idx]))
        e_max = max(e_max, rel)
        assert rel < 1e-5, f"q8_0_gemm8_dot2 split-k rel={rel}"
    print(f"gemm8/4_dot2 (8 shaders: pack={len(sh_pack)}, q8={len(g8_q8)}, q4k8={len(g8_q4k)}, iq4_8={len(g8_iq4)}, "
          f"q5k8={len(g8_q5k)}, q6k8={len(g8_q6k)}, q4k4={len(g4_q4k)}, iq4_4={len(g4_iq4)} dw, splitk=4): PASS (max_rel_err={e_max:.2e})")
