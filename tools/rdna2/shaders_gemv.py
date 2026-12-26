"""Shaders: matrix times vector and matrix times 4 vectors, for each quantized format."""

from .asm import Asm, IMM, LIT, V, f32_bits, waitcnt_imm
from .shaders_ops import _emit_gemv_argmax_epilogue


# ----------------------------------------------------------------- Silicon-Proven Core Shaders

def build_q8_0_gemv_x4():
    """2-Stage Software-Pipelined High-MLP Q8_0 GEMV with packed FP16 scale pairs (34 B/block).
       Double-buffers x (s[16:47] vs s[48:79]) and weights (v[8:15] vs v[17:24]) to overlap
       next block's GDDR6 fetch with current block's ~112 VALU dequant+FMAs: lgkmcnt(0) for the
       bank about to be computed before the next bank's SMEM loads, then a partial vmcnt wait.
       Even blocks (Bank A) load W_sc pair into v16; odd blocks (Bank B) reuse unpacked v25.
       Handles any nb >= 1 (odd or even).
       USER_SGPR=10, TGID_X_EN=1: s[0:1]=W_qs16, s[2:3]=W_sc, s[4:5]=x, s[6:7]=y, s8=nb, s9=M*4, s10=wgid_x.
       VGPRS=3 (32: v0..v25), SGPRS=9 (80: s0..s79)."""
    a = Asm()
    a.s_lshl_b32(11, 10, IMM(7))           # s11 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)          # v1 = lane * 4
    a.v_add_nc_u32(1, 11, 1)               # v1 = m * 4
    a.v_lshlrev_b32(7, IMM(2), 1)          # v7 = m * 16 (W_qs16 byte offset)
    a.s_lshl_b32(13, 9, IMM(2))            # s13 = M * 16 (W_qs16 stride)
    a.v_mov_b32(2, IMM(0))                 # v2 = acc = 0.0
    a.s_mov_b32(10, IMM(0))                # s10 = b_done = 0
    a.s_mov_b32(14, IMM(0))                # s14 = b_load = 0
    a.s_mov_b32(11, IMM(0))                # s11 = x_off = 0

    def emit_load_A():
        # Bank A (even block): 2 SMEM (s[16:47]) + 3 VMEM (v[8:11], v[12:15], v16=W_sc pair)
        a.s_load_dwordx16(16, 4, 11)
        a.s_add_u32(12, 11, IMM(64))
        a.s_load_dwordx16(32, 4, 12)
        a.global_load_dwordx4(8, 7, 0)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.global_load_dwordx4(12, 7, 0)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.global_load_dword(16, 1, 2)
        a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(11, 12, IMM(64))
        a.s_add_u32(14, 14, IMM(1))

    def emit_load_B():
        # Bank B (odd block): 2 SMEM (s[48:79]) + 2 VMEM (v[17:20], v[21:24]); reuses hi16 scale in v25
        a.s_load_dwordx16(48, 4, 11)
        a.s_add_u32(12, 11, IMM(64))
        a.s_load_dwordx16(64, 4, 12)
        a.global_load_dwordx4(17, 7, 0)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.global_load_dwordx4(21, 7, 0)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(11, 12, IMM(64))
        a.s_add_u32(14, 14, IMM(1))

    def emit_comp(vbase, sbase, v_sc):
        a.v_mov_b32(3, IMM(0))
        for w_i in range(8):
            vr = vbase + w_i
            for b_i in range(4):
                sx = sbase + w_i * 4 + b_i
                if b_i < 3:
                    a.v_lshlrev_b32(4, IMM((3 - b_i) * 8), vr)
                    a.v_ashrrev_i32(4, IMM(24), 4)
                else:
                    a.v_ashrrev_i32(4, IMM(24), vr)
                a.v_cvt_f32_i32(4, V(4))
                a.v_fmac_f32(3, sx, 4)
        a.v_fmac_f32(2, V(v_sc), 3)

    # Prologue: prefetch block 0 into Bank A
    emit_load_A()

    a.label("pipe_loop")
    # Stage A: prefetch odd block into Bank B while computing Bank A.
    # SMEM loads can return out of order, so Bank A's x loads are waited with lgkmcnt(0)
    # before Bank B's x loads are issued; VMEM loads return in order, so vmcnt(2) leaves
    # only Bank B's 2 weight loads outstanding.
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load_B()
    a.s_waitcnt(waitcnt_imm(vmcnt=2))
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    # Unpack both FP16 scales from v16 BEFORE next Bank A load overwrites v16
    a.v_cvt_f32_f16(6, V(16))
    a.v_lshrrev_b32(25, IMM(16), 16)
    a.v_cvt_f32_f16(25, V(25))
    emit_comp(8, 16, 6)
    a.s_add_u32(10, 10, IMM(1))
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc0("store")

    # Stage B: prefetch next even block into Bank A while computing Bank B
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load_A()
    a.s_waitcnt(waitcnt_imm(vmcnt=3))
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(17, 48, 25)
    a.s_add_u32(10, 10, IMM(1))
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_q4_0_gemv_x4():
    """High-MLP Q4_0 GEMV (1x global_load_dwordx4 = 32 weights, 183 dw).
       W_q4[b*M*4 + m*4 + 0..3] (low nibbles=0..15, high nibbles=16..31), W_sc[b*M + m] = FP32 scale.
       USER_SGPR=10, TGID_X_EN=1: s[0:1]=W_q4, s[2:3]=W_sc, s[4:5]=x, s[6:7]=y, s8=nb, s9=M*4, s10=wgid_x.
       VGPRS=1 (16: v0..v11), SGPRS=5 (48: s0..s47)."""
    a = Asm()
    a.s_lshl_b32(11, 10, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 11, 1)
    a.v_lshlrev_b32(7, IMM(2), 1)
    a.s_lshl_b32(13, 9, IMM(2))
    a.v_mov_b32(2, IMM(0))
    a.s_mov_b32(10, IMM(0))
    a.s_mov_b32(11, IMM(0))
    a.label("blk_loop")
    a.v_mov_b32(3, IMM(0))
    a.s_load_dwordx16(16, 4, 11)
    a.s_add_u32(12, 11, IMM(64))
    a.s_load_dwordx16(32, 4, 12)
    a.global_load_dwordx4(8, 7, 0)
    a.global_load_dword(6, 1, 2)
    a.s_add_u32(0, 0, 13)
    a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 9)
    a.s_addc_u32(3, 3, IMM(0))
    a.s_add_u32(11, 12, IMM(64))
    a.s_waitcnt(0)
    for w_i in range(4):
        vr = 8 + w_i
        for nib in range(8):
            sx = 16 + w_i * 4 + (nib // 2) + (16 if (nib & 1) else 0)
            if nib == 0:
                a.v_and_b32(4, IMM(15), vr)
            elif nib == 7:
                a.v_lshrrev_b32(4, IMM(28), vr)
            else:
                a.v_lshrrev_b32(4, IMM(nib * 4), vr)
                a.v_and_b32(4, IMM(15), 4)
            a.v_add_nc_u32(4, IMM(-8), 4)
            a.v_cvt_f32_i32(4, V(4))
            a.v_fmac_f32(3, sx, 4)
    a.v_fmac_f32(2, V(6), 3)
    a.s_add_u32(10, 10, IMM(1))
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc1("blk_loop")
    a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_q4_k32_gemv_x4():
    """2-Stage Software-Pipelined asymmetric 4-bit (Q4_K sub-block) GEMV with BF16 packed scales (0.625 B/weight).
       Double-buffers x (s[16:47] vs s[48:79]) and weights+scales (v[8:12] vs v[13:17]):
       lgkmcnt(0) before next bank's SMEM loads, vmcnt(2) after them. Handles any nb >= 1.
       USER_SGPR=10, TGID_X_EN=1: s[0:1]=W_q4, s[2:3]=W_sc, s[4:5]=x, s[6:7]=y, s8=nb, s9=M*4, s10=wgid_x.
       VGPRS=2 (24: v0..v18), SGPRS=9 (80: s0..s79)."""
    a = Asm()
    a.s_lshl_b32(11, 10, IMM(7))           # s11 = wgid_x * 128 B (32 floats)
    a.v_lshlrev_b32(1, IMM(2), 0)          # v1 = tid * 4
    a.v_add_nc_u32(1, 11, 1)               # v1 = y_off = sc_off = (wgid_x*32 + tid) * 4
    a.v_lshlrev_b32(7, IMM(2), 1)          # v7 = q4_off = m * 16
    a.s_lshl_b32(13, 9, IMM(2))            # s13 = q4_stride = M * 16
    a.v_mov_b32(2, IMM(0))                 # v2 = acc = 0.0
    a.s_mov_b32(15, IMM(0))                # s15 = b_done = 0
    a.s_mov_b32(14, IMM(0))                # s14 = b_load = 0
    a.s_mov_b32(11, IMM(0))                # s11 = x_off = 0

    def emit_load(v_q4, v_sc, s_x):
        a.s_load_dwordx16(s_x, 4, 11)
        a.s_add_u32(12, 11, IMM(64))
        a.s_load_dwordx16(s_x + 16, 4, 12)
        a.global_load_dwordx4(v_q4, 7, 0)
        a.global_load_dword(v_sc, 1, 2)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(11, 12, IMM(64))
        a.s_add_u32(14, 14, IMM(1))

    def emit_comp(v_q4, v_sc, s_x):
        a.v_mov_b32(3, IMM(0))                 # v3 = block_dot = 0.0
        a.v_lshlrev_b32(6, IMM(16), v_sc)      # v6 = +d_sub (f32)
        a.v_and_b32(18, LIT, v_sc, lit=0xFFFF0000) # v18 = -m_sub (f32)
        a.v_mov_b32(5, s_x)                    # v5 = x[0]
        for w_i in range(4):
            vr = v_q4 + w_i
            for nib in range(8):
                k = w_i * 8 + nib
                sx = s_x + k
                if k > 0:
                    a.v_add_f32(5, sx, 5)
                if nib == 0:
                    a.v_and_b32(4, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(4, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(4, IMM(nib * 4), vr)
                    a.v_and_b32(4, IMM(15), 4)
                a.v_cvt_f32_u32(4, V(4))
                a.v_fmac_f32(3, sx, 4)
        a.v_fmac_f32(2, V(6), 3)               # acc += d_sub * dot(q4, x)
        a.v_fmac_f32(2, V(18), 5)              # acc += (-m_sub) * sum(x)

    # Prologue: prefetch block 0 into Bank A
    emit_load(8, 12, 16)

    a.label("pipe_loop")
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(13, 17, 48)
    a.s_waitcnt(waitcnt_imm(vmcnt=2))
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    emit_comp(8, 12, 16)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc0("store")

    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(8, 12, 16)
    a.s_waitcnt(waitcnt_imm(vmcnt=2))
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(13, 17, 48)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_iq4_xs_gemv_x4():
    """2-Stage Software-Pipelined IQ4_XS & IQ4_NL GEMV with packed BF16 pair scales + ds_bpermute LUT.
    Bank A handles even blocks (loads q4 + scale pair = 2 VMEM loads); Bank B handles odd blocks
    (loads q4 only = 1 VMEM load, reuses odd scale unpacked during Bank A), removing odd/even branches.
    USER_SGPR=12, TGID_X_EN=1:
      s[0:1]=W_q4, s[2:3]=W_sc, s[4:5]=x, s[6:7]=y, s8=nb, s9=M*4, s[10:11]=lut_f32_va, s12=wgid_x.
    VGPRS=4 (40: v0..v36), SGPRS=9 (80: s0..s79)."""
    a = Asm()
    a.v_and_b32(4, IMM(15), 0)
    a.v_lshlrev_b32(4, IMM(2), 4)
    a.global_load_dword(15, 4, 10)         # v15 = float(kvalues_iq4nl[lane & 15])
    a.s_lshl_b32(14, 12, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 14, 1)               # v1 = m * 4
    a.v_lshlrev_b32(7, IMM(2), 1)          # v7 = m * 16 (W_q4 byte offset)
    a.s_lshl_b32(13, 9, IMM(2))            # s13 = M * 16 (W_q4 stride)
    a.v_mov_b32(2, IMM(0))                 # v2 = acc
    a.s_mov_b32(15, IMM(0))                # s15 = b_done = 0
    a.s_mov_b32(10, IMM(0))                # s10 = b_load = 0 (s[10:11] LUT ptr no longer needed)
    a.s_mov_b32(14, IMM(0))                # s14 = x_off = 0
    a.s_waitcnt(0)                         # ensure v15 LUT ready

    def emit_load_A():                     # even block: 2 VMEM loads (q4 + scale pair)
        a.s_load_dwordx16(16, 4, 14, 0)
        a.s_add_u32(12, 14, IMM(64))
        a.s_load_dwordx16(32, 4, 12, 0)
        a.global_load_dwordx4(8, 7, 0, 0)
        a.global_load_dword(0, 1, 2, 0)
        a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(14, 12, IMM(64))
        a.s_add_u32(10, 10, IMM(1))

    def emit_load_B():                     # odd block: 1 VMEM load (q4 only)
        a.s_load_dwordx16(48, 4, 14, 0)
        a.s_add_u32(12, 14, IMM(64))
        a.s_load_dwordx16(64, 4, 12, 0)
        a.global_load_dwordx4(32, 7, 0, 0)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(14, 12, IMM(64))
        a.s_add_u32(10, 10, IMM(1))

    def emit_comp(v_q4, v_sc_f32, s_x):
        a.v_mov_b32(3, IMM(0))
        for half in range(2):
            for sub_w in range(2):
                vr = v_q4 + half * 2 + sub_w
                for nib in range(8):
                    va = 16 + sub_w * 8 + nib
                    if nib == 0:
                        a.v_lshlrev_b32(va, IMM(2), vr)
                        a.v_and_b32(va, IMM(60), va)
                    elif nib == 7:
                        a.v_lshrrev_b32(va, IMM(28), vr)
                        a.v_lshlrev_b32(va, IMM(2), va)
                    else:
                        a.v_lshrrev_b32(va, IMM(nib * 4 - 2), vr)
                        a.v_and_b32(va, IMM(60), va)
            for i in range(16):
                a.ds_bpermute_b32(16 + i, 16 + i, 15)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0)) # retire bpermute without stalling next bank's VMEM
            for i in range(16):
                a.v_fmac_f32(3, s_x + half * 16 + i, 16 + i)
        a.v_fmac_f32(2, V(v_sc_f32), 3)

    # Prologue: prefetch block 0 (even) into Bank A
    emit_load_A()

    a.label("pipe_loop")
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))    # Bank A x ready
    emit_load_B()                          # prefetch odd block (1 VMEM load)
    a.s_waitcnt(waitcnt_imm(vmcnt=1))      # Bank A q4+sc ready; Bank B q4 stays in flight
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    a.v_lshlrev_b32(6, IMM(16), 0)         # v6 = dl_even (f32)
    a.v_and_b32(36, LIT, 0, lit=0xFFFF0000) # v36 = dl_odd (f32), freeing v0 for next Bank A
    emit_comp(8, 6, 16)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc0("store")

    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))    # Bank B x ready
    emit_load_A()                          # prefetch next even block (2 VMEM loads)
    a.s_waitcnt(waitcnt_imm(vmcnt=2))      # Bank B q4 ready; next Bank A q4+sc stay in flight
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(32, 36, 48)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_q5_k32_gemv_x4():
    """2-Stage Software-Pipelined Q5_K sub-block GEMV with coalesced dwordx2 {qh, BF16 scales} (0.75 B/weight).
    Double-buffers x (s[16:47] vs s[48:79]) and weights (v[8:13] vs v[16:21]): lgkmcnt(0) before the
    next bank's SMEM loads, vmcnt(2) after them.
    Handles any nb >= 1 (odd or even).
    USER_SGPR=10, TGID_X_EN=1: s[0:1]=W_q4, s[2:3]=W_sc, s[4:5]=x, s[6:7]=y, s8=nb, s9=M*4, s10=wgid_x.
    VGPRS=2 (24: v0..v21), SGPRS=9 (80: s0..s79)."""
    a = Asm()
    a.s_lshl_b32(11, 10, IMM(7))           # s11 = wgid_x * 128 B
    a.v_lshlrev_b32(1, IMM(2), 0)          # v1 = lane * 4
    a.v_add_nc_u32(1, 11, 1)               # v1 = m * 4
    a.v_lshlrev_b32(0, IMM(1), 1)          # v0 = m * 8 (W_sc dwordx2 byte offset)
    a.v_lshlrev_b32(7, IMM(2), 1)          # v7 = m * 16 (W_q4 byte offset)
    a.s_lshl_b32(13, 9, IMM(2))            # s13 = M * 16 (W_q4 stride)
    a.s_lshl_b32(14, 9, IMM(1))            # s14 = M * 8 (W_sc stride)
    a.v_mov_b32(2, IMM(0))                 # v2 = acc = 0.0
    a.s_mov_b32(15, IMM(0))                # s15 = b_done = 0
    a.s_mov_b32(9, IMM(0))                 # s9  = b_load = 0 (M*4 no longer needed)
    a.s_mov_b32(11, IMM(0))                # s11 = x_off = 0

    def emit_load(v_q4, v_sc, s_x):
        a.s_load_dwordx16(s_x, 4, 11)
        a.s_add_u32(12, 11, IMM(64))
        a.s_load_dwordx16(s_x + 16, 4, 12)
        a.global_load_dwordx4(v_q4, 7, 0)
        a.global_load_dwordx2(v_sc, 0, 2)
        a.s_add_u32(2, 2, 14); a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(11, 12, IMM(64))
        a.s_add_u32(9, 9, IMM(1))

    def emit_comp(v_q4, v_qh, v_sc, s_x):
        a.v_mov_b32(3, IMM(0))
        a.v_lshlrev_b32(6, IMM(16), v_sc)
        a.v_and_b32(14, LIT, v_sc, lit=0xFFFF0000)
        a.v_mov_b32(5, s_x)
        for w_i in range(4):
            vr = v_q4 + w_i
            for nib in range(8):
                k = w_i * 8 + nib
                sx = s_x + k
                if k > 0:
                    a.v_add_f32(5, sx, 5)
                if nib == 0:
                    a.v_and_b32(4, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(4, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(4, IMM(nib * 4), vr)
                    a.v_and_b32(4, IMM(15), 4)
                a.v_and_b32(15, IMM(1), v_qh)
                if k < 31:
                    a.v_lshrrev_b32(v_qh, IMM(1), v_qh)
                a.v_lshlrev_b32(15, IMM(4), 15)
                a.v_add_nc_u32(4, V(4), 15)
                a.v_cvt_f32_u32(4, V(4))
                a.v_fmac_f32(3, sx, 4)
        a.v_fmac_f32(2, V(6), 3)
        a.v_fmac_f32(2, V(14), 5)

    # Prologue: prefetch block 0 into Bank A (v[8:11], v[12:13], s[16:47])
    emit_load(8, 12, 16)

    a.label("pipe_loop")
    a.s_cmp_lt_u32(9, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))    # Bank A x (SMEM returns out of order)
    emit_load(16, 20, 48)
    a.s_waitcnt(waitcnt_imm(vmcnt=2))      # Bank A weights; Bank B's 2 VMEM loads stay in flight
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    emit_comp(8, 12, 13, 16)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc0("store")

    a.s_cmp_lt_u32(9, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(8, 12, 16)
    a.s_waitcnt(waitcnt_imm(vmcnt=2))
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(16, 20, 21, 48)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


def build_q6_k32_gemv_x4():
    """2-Stage Software-Pipelined 6-bit (Q6_K) GEMV with tile-contiguous dwordx2 qh + BF16 scales (0.875 B/weight).
    Double-buffers x (s[16:47] vs s[48:79]) and ql+qh+sc (v[8:14] vs v[15:21]):
    lgkmcnt(0) before next bank's SMEM loads, vmcnt(3) after them. Handles any nb >= 1.
    USER_SGPR=10, TGID_X_EN=1: s[0:1]=W_ql, s[2:3]=W_sc, s[4:5]=x, s[6:7]=y, s8=nb, s9=M*4, s10=wgid_x.
    VGPRS=2 (24: v0..v23), SGPRS=9 (80: s0..s79)."""
    a = Asm()
    a.s_lshl_b32(11, 10, IMM(7))           # s11 = wgid_x * 128 B
    a.s_lshl_b32(12, 11, IMM(1))           # s12 = wgid_x * 256 B
    a.s_add_u32(12, 12, 11)                # s12 = wgid_x * 384 B
    a.v_lshlrev_b32(6, IMM(2), 0)          # v6 = lane * 4
    a.v_add_nc_u32(1, 11, 6)               # v1 = m * 4
    a.v_add_nc_u32(6, 12, 6)               # v6 = wg * 384 + lane * 4 (sc dword offset)
    a.v_lshlrev_b32(0, IMM(3), 0)          # v0 = lane * 8
    a.v_add_nc_u32(0, 12, 0)               # v0 = wg * 384 + lane * 8 (qh dwordx2 offset)
    a.v_lshlrev_b32(7, IMM(2), 1)          # v7 = m * 16 (W_ql byte offset)
    a.s_lshl_b32(10, 9, IMM(1))            # s10 = M * 8
    a.s_add_u32(10, 10, 9)                 # s10 = M * 12 (W_sc stride)
    a.s_lshl_b32(13, 9, IMM(2))            # s13 = M * 16 (W_ql stride)
    a.s_mov_b32(14, LIT, lit=0xFFFFFFE0)   # s14 = -32 (int32)
    a.v_mov_b32(2, IMM(0))                 # v2 = acc = 0.0
    a.s_mov_b32(15, IMM(0))                # s15 = b_done = 0
    a.s_mov_b32(9, IMM(0))                 # s9  = b_load = 0 (M*4 no longer needed)
    a.s_mov_b32(11, IMM(0))                # s11 = x_off = 0

    def emit_load(v_ql, v_qh, v_sc, s_x):
        a.s_load_dwordx16(s_x, 4, 11)
        a.s_add_u32(12, 11, IMM(64))
        a.s_load_dwordx16(s_x + 16, 4, 12)
        a.global_load_dwordx4(v_ql, 7, 0)
        a.global_load_dwordx2(v_qh, 0, 2, off=0)
        a.global_load_dword(v_sc, 6, 2, off=256)
        a.s_add_u32(2, 2, 10); a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(11, 12, IMM(64))
        a.s_add_u32(9, 9, IMM(1))

    def emit_comp(v_ql, v_qh, v_sc, s_x):
        a.v_lshlrev_b32(22, IMM(16), v_sc)         # v22 = sc0 (f32)
        a.v_and_b32(23, LIT, v_sc, lit=0xFFFF0000) # v23 = sc1 (f32)
        a.v_mov_b32(3, IMM(0))
        for w_i in range(2):
            vr = v_ql + w_i
            for nib in range(8):
                k = w_i * 8 + nib
                sx = s_x + k
                if nib == 0:
                    a.v_and_b32(4, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(4, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(4, IMM(nib * 4), vr)
                    a.v_and_b32(4, IMM(15), 4)
                a.v_and_b32(5, IMM(3), v_qh)
                if k < 15:
                    a.v_lshrrev_b32(v_qh, IMM(2), v_qh)
                a.v_lshlrev_b32(5, IMM(4), 5)
                a.v_add_nc_u32(4, V(4), 5)
                a.v_add_nc_u32(4, 14, 4)
                a.v_cvt_f32_i32(4, V(4))
                a.v_fmac_f32(3, sx, 4)
        a.v_fmac_f32(2, V(22), 3)
        a.v_mov_b32(3, IMM(0))
        for w_i in range(2, 4):
            vr = v_ql + w_i
            for nib in range(8):
                k = w_i * 8 + nib
                sx = s_x + k
                if nib == 0:
                    a.v_and_b32(4, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(4, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(4, IMM(nib * 4), vr)
                    a.v_and_b32(4, IMM(15), 4)
                a.v_and_b32(5, IMM(3), v_qh + 1)
                if k < 31:
                    a.v_lshrrev_b32(v_qh + 1, IMM(2), v_qh + 1)
                a.v_lshlrev_b32(5, IMM(4), 5)
                a.v_add_nc_u32(4, V(4), 5)
                a.v_add_nc_u32(4, 14, 4)
                a.v_cvt_f32_i32(4, V(4))
                a.v_fmac_f32(3, sx, 4)
        a.v_fmac_f32(2, V(23), 3)

    # Prologue: prefetch block 0 into Bank A (v[8:11], v[12:13], v14, s[16:47])
    emit_load(8, 12, 14, 16)

    a.label("pipe_loop")
    a.s_cmp_lt_u32(9, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(15, 19, 21, 48)
    a.s_waitcnt(waitcnt_imm(vmcnt=3))
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    emit_comp(8, 12, 14, 16)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc0("store")

    a.s_cmp_lt_u32(9, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(8, 12, 14, 16)
    a.s_waitcnt(waitcnt_imm(vmcnt=3))
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(15, 19, 21, 48)
    a.s_add_u32(15, 15, IMM(1))
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()

def build_q8_bf16_gemv_x4_argmax():
    return build_q8_bf16_gemv_x4(argmax=True)

def build_q8_bf16_gemv_x4(argmax=False):
    """2-Stage Software-Pipelined signed-int8 GEMV with packed BF16 half-block scale pairs.
       Double-buffers x (s[16:47] vs s[48:79]) and weights+scales (v[8:16] vs v[17:25])
       to overlap next block's GDDR6 fetch with current block's ~112 VALU ops: lgkmcnt(0) before the
       next bank's SMEM loads, vmcnt(3) after them.
       Handles any nb >= 1 (odd or even).
       USER_SGPR=10, TGID_X_EN=1: s[0:1]=W_qs16, s[2:3]=W_sc, s[4:5]=x, s[6:7]=y, s8=nb, s9=M*4, s10=wgid_x.
       VGPRS=3 (32: v0..v25), SGPRS=9 (80: s0..s79).
       argmax=True (greedy LM head): USER_SGPR=11, s10=M (valid rows), s11=wgid_x; s[6:7] receives the
       wave's argmax pair (see _emit_gemv_argmax_epilogue) instead of 32 values. VGPRS=3 (v0..v30)."""
    a = Asm()
    if argmax:
        a.s_mov_b32(15, 10)                # s15 = M
        a.s_lshl_b32(12, 11, IMM(2))
        a.v_mov_b32(30, 12)                # v30 = wgid * 4
        a.s_lshl_b32(11, 11, IMM(7))
    else:
        a.s_lshl_b32(11, 10, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 11, 1)
    a.v_lshlrev_b32(7, IMM(2), 1)
    a.s_lshl_b32(13, 9, IMM(2))
    a.v_mov_b32(2, IMM(0))
    a.s_mov_b32(10, IMM(0))                # s10 = b_done = 0
    a.s_mov_b32(14, IMM(0))                # s14 = b_load = 0
    a.s_mov_b32(11, IMM(0))                # s11 = x_off = 0

    def emit_load(v_qs, v_sc, s_x):
        a.s_load_dwordx16(s_x, 4, 11)
        a.s_add_u32(12, 11, IMM(64))
        a.s_load_dwordx16(s_x + 16, 4, 12)
        a.global_load_dwordx4(v_qs, 7, 0)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.global_load_dwordx4(v_qs + 4, 7, 0)
        a.global_load_dword(v_sc, 1, 2)
        a.s_add_u32(0, 0, 13); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(11, 12, IMM(64))
        a.s_add_u32(14, 14, IMM(1))

    def emit_comp(v_qs, v_sc, s_x):
        a.v_and_b32(5, LIT, v_sc, lit=0xFFFF0000) # v5 = sc1 (f32)
        a.v_lshlrev_b32(6, IMM(16), v_sc)         # v6 = sc0 (f32)
        a.v_mov_b32(3, IMM(0))
        for w_i in range(4):
            vr = v_qs + w_i
            for b_i in range(4):
                sx = s_x + w_i * 4 + b_i
                if b_i < 3:
                    a.v_lshlrev_b32(4, IMM((3 - b_i) * 8), vr)
                    a.v_ashrrev_i32(4, IMM(24), 4)
                else:
                    a.v_ashrrev_i32(4, IMM(24), vr)
                a.v_cvt_f32_i32(4, V(4))
                a.v_fmac_f32(3, sx, 4)
        a.v_fmac_f32(2, V(6), 3)
        a.v_mov_b32(3, IMM(0))
        for w_i in range(4, 8):
            vr = v_qs + w_i
            for b_i in range(4):
                sx = s_x + w_i * 4 + b_i
                if b_i < 3:
                    a.v_lshlrev_b32(4, IMM((3 - b_i) * 8), vr)
                    a.v_ashrrev_i32(4, IMM(24), 4)
                else:
                    a.v_ashrrev_i32(4, IMM(24), vr)
                a.v_cvt_f32_i32(4, V(4))
                a.v_fmac_f32(3, sx, 4)
        a.v_fmac_f32(2, V(5), 3)

    # Prologue: prefetch block 0 into Bank A
    emit_load(8, 16, 16)

    a.label("pipe_loop")
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))    # Bank A x (SMEM returns out of order)
    emit_load(17, 25, 48)
    a.s_waitcnt(waitcnt_imm(vmcnt=3))      # Bank A weights+scales; Bank B's 3 VMEM loads stay in flight
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    emit_comp(8, 16, 16)
    a.s_add_u32(10, 10, IMM(1))
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc0("store")

    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(8, 16, 16)
    a.s_waitcnt(waitcnt_imm(vmcnt=3))
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(17, 25, 48)
    a.s_add_u32(10, 10, IMM(1))
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    if argmax:
        _emit_gemv_argmax_epilogue(a, 15, 30, 12)
    else:
        a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


def q6_bf16_pack(t):
    """Q6_BF16 encoding of the 32 signed 6-bit weights t[0..31] (each in -32..31) of one row and block:
    6 dwords d0..d5. Weight i < 30 is field i % 5 (bits 6*(i % 5) .. +5) of d[i // 5]. Weight 30 is
    split over bits 31:30 of d0 (bits 5:4 of the weight), d1 (3:2) and d2 (1:0); weight 31 likewise
    over d3, d4, d5."""
    d = [0] * 6
    for i in range(30):
        d[i // 5] |= (t[i] & 63) << (6 * (i % 5))
    for i, k in ((30, 0), (31, 3)):
        f = t[i] & 63
        d[k] |= (f >> 4) << 30
        d[k + 1] |= ((f >> 2) & 3) << 30
        d[k + 2] |= (f & 3) << 30
    return d

Q6_BF16_TILE = 896                     # bytes per wave (32 rows) and block (32 weights)

def q6_bf16_tile_offsets(Mp, nb, m, b):
    """Byte offsets of row m, block b in the Q6_BF16 layout: one 896-byte tile per wave w = m // 32 and
    block b at ((w * nb) + b) * 896, so each wave reads one contiguous stream. In a tile, lane l = m % 32
    has d0..d3 at l*16, d4..d5 at 512 + l*8 and the BF16 scale pair at 768 + l*4."""
    base = ((m // 32) * nb + b) * Q6_BF16_TILE
    ln = m % 32
    return base + ln * 16, base + 512 + ln * 8, base + 768 + ln * 4

def build_q6_bf16_gemv_x4_argmax():
    return build_q6_bf16_gemv_x4(argmax=True)

def build_q6_bf16_gemv_x4(argmax=False):
    """GEMV over the Q6_BF16 layout (q6_bf16_pack, q6_bf16_tile_offsets): the int8 weights and BF16 scale
    pairs of q8_bf16_gemv_x4 stored in 6 bits per weight, 28 bytes per row and block (0.875 bytes per
    weight instead of 1.125), in one contiguous 896-byte tile per wave and block. Each weight is extracted
    as a sign-extended 6-bit integer and the multiply-add sequence is the one of q8_bf16_gemv_x4, so for the
    same weights, scales and x the output bits are equal. Same 2-stage pipeline (lgkmcnt(0) before the
    next bank's SMEM loads, vmcnt(3) after them). Split-K is not supported (s8 = all blocks).
    USER_SGPR=10, TGID_X_EN=1: s[0:1]=W tiles, s[2:3] unused, s[4:5]=x, s[6:7]=y, s8=nb, s9=Mp*4, s10=wgid_x.
    argmax=True: USER_SGPR=11, s10=M (valid rows), s11=wgid_x; s[6:7] receives the wave's argmax pair.
    VGPRS=3 (32: v0..v30), SGPRS=9 (80: s0..s79)."""
    a = Asm()
    s_wg = 11 if argmax else 10
    if argmax:
        a.s_mov_b32(15, 10)                # s15 = M
        a.s_lshl_b32(12, 11, IMM(2))
        a.v_mov_b32(30, 12)                # v30 = wgid * 4
    a.s_mul_i32(12, s_wg, 8)               # s12 = wgid * nb
    a.s_mul_i32(12, 12, LIT, lit=Q6_BF16_TILE)
    a.s_add_u32(0, 0, 12); a.s_addc_u32(1, 1, IMM(0))   # s[0:1] = tile of (wave, block 0)
    a.s_lshl_b32(11, s_wg, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 11, 1)               # v1 = row * 4
    a.v_lshlrev_b32(7, IMM(4), 0)          # v7 = lane * 16
    a.v_lshlrev_b32(8, IMM(3), 0)
    a.v_add_nc_u32(8, LIT, 8, lit=512)     # v8 = 512 + lane * 8
    a.v_lshlrev_b32(9, IMM(2), 0)
    a.v_add_nc_u32(9, LIT, 9, lit=768)     # v9 = 768 + lane * 4
    a.v_mov_b32(2, IMM(0))
    a.s_mov_b32(10, IMM(0))                # s10 = b_done
    a.s_mov_b32(14, IMM(0))                # s14 = b_load
    a.s_mov_b32(11, IMM(0))                # s11 = x_off

    def emit_load(v_q, v_sc, s_x):
        a.s_load_dwordx16(s_x, 4, 11)
        a.s_add_u32(12, 11, IMM(64))
        a.s_load_dwordx16(s_x + 16, 4, 12)
        a.global_load_dwordx4(v_q, 7, 0)
        a.global_load_dwordx2(v_q + 4, 8, 0)
        a.global_load_dword(v_sc, 9, 0)
        a.s_add_u32(0, 0, LIT, lit=Q6_BF16_TILE); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(11, 12, IMM(64))
        a.s_add_u32(14, 14, IMM(1))

    def emit_weight(v_q, i):
        """v4 = sign-extended weight i (int32)."""
        if i < 30:
            f = i % 5
            a.v_lshlrev_b32(4, IMM(26 - 6 * f), v_q + i // 5)
            a.v_ashrrev_i32(4, IMM(26), 4)
            return
        k = 0 if i == 30 else 3
        a.v_and_b32(24, LIT, v_q + k, lit=0xC0000000)
        a.v_ashrrev_i32(24, IMM(26), 24)   # bits 5:4, sign-extended
        a.v_lshrrev_b32(25, IMM(30), v_q + k + 1)
        a.v_lshlrev_b32(25, IMM(2), 25)    # bits 3:2
        a.v_or_b32(24, V(24), 25)
        a.v_lshrrev_b32(25, IMM(30), v_q + k + 2)
        a.v_or_b32(4, V(24), 25)           # bits 1:0

    def emit_comp(v_q, v_sc, s_x):
        a.v_and_b32(5, LIT, v_sc, lit=0xFFFF0000) # v5 = sc1 (f32)
        a.v_lshlrev_b32(6, IMM(16), v_sc)         # v6 = sc0 (f32)
        a.v_mov_b32(3, IMM(0))
        for i in range(16):
            emit_weight(v_q, i)
            a.v_cvt_f32_i32(4, V(4))
            a.v_fmac_f32(3, s_x + i, 4)
        a.v_fmac_f32(2, V(6), 3)
        a.v_mov_b32(3, IMM(0))
        for i in range(16, 32):
            emit_weight(v_q, i)
            a.v_cvt_f32_i32(4, V(4))
            a.v_fmac_f32(3, s_x + i, 4)
        a.v_fmac_f32(2, V(5), 3)

    emit_load(10, 16, 16)                  # prologue: block 0 into bank A (v10..v15, v16)

    a.label("pipe_loop")
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_A")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(17, 23, 48)                  # bank B: v17..v22, v23
    a.s_waitcnt(waitcnt_imm(vmcnt=3))
    a.s_branch("comp_A")
    a.label("wait0_A")
    a.s_waitcnt(0)
    a.label("comp_A")
    emit_comp(10, 16, 16)
    a.s_add_u32(10, 10, IMM(1))
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc0("store")

    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("wait0_B")
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    emit_load(10, 16, 16)
    a.s_waitcnt(waitcnt_imm(vmcnt=3))
    a.s_branch("comp_B")
    a.label("wait0_B")
    a.s_waitcnt(0)
    a.label("comp_B")
    emit_comp(17, 23, 48)
    a.s_add_u32(10, 10, IMM(1))
    a.s_cmp_lt_u32(10, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    if argmax:
        _emit_gemv_argmax_epilogue(a, 15, 30, 12)
    else:
        a.global_store_dword(1, 2, 6, glc=1)
    a.s_endpgm()
    return a.resolve()


# ----------------------------------------------------------------- Batched GEMM & Prefill Shaders

def _emit_gemm4_prologue(a, s_wgx, s_wgy):
    """Common setup for 4-token-per-weight-load GEMM shaders (grid=(Mp/32, B_pad/4, 1)).
    s[4:5]=X, s[6:7]=Y, s9=Mp*4, s10=K*4.
    Sets v1=m*4, v7=m*16, s[6:7]=Y[t0], s[16:23]=X[t0..t3], s11=Mp*16, v[2:5]=0, s4=b=0, s5=x_off=0."""
    a.s_lshl_b32(14, s_wgx, IMM(7))
    a.v_lshlrev_b32(1, IMM(2), 0)
    a.v_add_nc_u32(1, 14, 1)
    a.v_lshlrev_b32(7, IMM(2), 1)
    a.s_lshl_b32(14, s_wgy, IMM(2))
    a.s_mul_i32(15, 14, 9)
    a.s_add_u32(6, 6, 15); a.s_addc_u32(7, 7, IMM(0))
    a.s_mul_i32(15, 14, 10)
    a.s_add_u32(16, 4, 15); a.s_addc_u32(17, 5, IMM(0))
    a.s_add_u32(18, 16, 10); a.s_addc_u32(19, 17, IMM(0))
    a.s_add_u32(20, 18, 10); a.s_addc_u32(21, 19, IMM(0))
    a.s_add_u32(22, 20, 10); a.s_addc_u32(23, 21, IMM(0))
    a.s_lshl_b32(11, 9, IMM(2))
    for t in range(4):
        a.v_mov_b32(2 + t, IMM(0))
    a.s_mov_b32(4, IMM(0))
    a.s_mov_b32(5, IMM(0))

def _emit_gemm4_load_x16(a):
    """Load 16 floats (64 B) for each of the 4 tokens into s[24:87] and advance s5 += 64."""
    a.s_load_dwordx16(24, 16, 5)
    a.s_load_dwordx16(40, 18, 5)
    a.s_load_dwordx16(56, 20, 5)
    a.s_load_dwordx16(72, 22, 5)
    a.s_add_u32(5, 5, IMM(64))

def _emit_gemm4_epilogue(a):
    for t in range(4):
        a.global_store_dword(1, 2 + t, 6, glc=1)
        if t < 3:
            a.s_add_u32(6, 6, 9); a.s_addc_u32(7, 7, IMM(0))
    a.s_endpgm()


def build_q8_0_gemm4():
    """4-Token-Per-Weight-Load Q8_0 GEMM (packed FP16 scale pairs). Handles any nb >= 1.
    Grid: (Mp/32, B_pad/4, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=W_qs16, s[2:3]=W_sc, s[4:5]=X, s[6:7]=Y, s8=nb, s9=Mp*4, s10=K*4, s11=0, s12=wgid_x, s13=wgid_y.
    VGPRS=2 (24: v0..v21), SGPRS=10 (88: s0..s87)."""
    a = Asm()
    _emit_gemm4_prologue(a, 12, 13)

    def emit_q8_block(is_even):
        _emit_gemm4_load_x16(a)
        a.global_load_dwordx4(8, 7, 0)
        a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
        a.global_load_dwordx4(12, 7, 0)
        a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
        if is_even:
            a.global_load_dword(6, 1, 2)
            a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
        a.s_waitcnt(0)
        if is_even:
            a.v_lshrrev_b32(20, IMM(16), 6)
            a.v_cvt_f32_f16(20, V(20))         # v20 = odd scale
            a.v_cvt_f32_f16(6, V(6))           # v6  = even scale
        v_sc = 6 if is_even else 20
        for t in range(4):
            a.v_mov_b32(16 + t, IMM(0))
        for half in range(2):
            if half == 1:
                _emit_gemm4_load_x16(a)
                a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
            for w_i in range(4):
                vr = 8 + half * 4 + w_i
                for b_i in range(4):
                    k = w_i * 4 + b_i
                    if b_i < 3:
                        a.v_lshlrev_b32(21, IMM((3 - b_i) * 8), vr)
                        a.v_ashrrev_i32(21, IMM(24), 21)
                    else:
                        a.v_ashrrev_i32(21, IMM(24), vr)
                    a.v_cvt_f32_i32(21, V(21))
                    for t in range(4):
                        a.v_fmac_f32(16 + t, 24 + t * 16 + k, 21)
        for t in range(4):
            a.v_fmac_f32(2 + t, V(v_sc), 16 + t)
        a.s_add_u32(4, 4, IMM(1))

    a.label("pair_loop")
    emit_q8_block(True)
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc0("store")
    emit_q8_block(False)
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc1("pair_loop")

    a.label("store")
    _emit_gemm4_epilogue(a)
    return a.resolve()


def build_q8_bf16_gemm4():
    """4-Token-Per-Weight-Load Q8_BF16 GEMM (signed int8 + BF16 half-block scale pairs).
    Grid: (Mp/32, B_pad/4, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1. VGPRS=2 (24: v0..v21), SGPRS=10 (88: s0..s87)."""
    a = Asm()
    _emit_gemm4_prologue(a, 12, 13)

    a.label("blk_loop")
    _emit_gemm4_load_x16(a)
    a.global_load_dwordx4(8, 7, 0)
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.global_load_dwordx4(12, 7, 0)
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.global_load_dword(6, 1, 2)
    a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    a.v_and_b32(20, LIT, 6, lit=0xFFFF0000)    # v20 = sc1
    a.v_lshlrev_b32(6, IMM(16), 6)             # v6  = sc0
    for half in range(2):
        if half == 1:
            _emit_gemm4_load_x16(a)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for t in range(4):
            a.v_mov_b32(16 + t, IMM(0))
        for w_i in range(4):
            vr = 8 + half * 4 + w_i
            for b_i in range(4):
                k = w_i * 4 + b_i
                if b_i < 3:
                    a.v_lshlrev_b32(21, IMM((3 - b_i) * 8), vr)
                    a.v_ashrrev_i32(21, IMM(24), 21)
                else:
                    a.v_ashrrev_i32(21, IMM(24), vr)
                a.v_cvt_f32_i32(21, V(21))
                for t in range(4):
                    a.v_fmac_f32(16 + t, 24 + t * 16 + k, 21)
        v_sc = 6 if half == 0 else 20
        for t in range(4):
            a.v_fmac_f32(2 + t, V(v_sc), 16 + t)
    a.s_add_u32(4, 4, IMM(1))
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm4_epilogue(a)
    return a.resolve()


def build_q4_0_gemm4():
    """4-Token-Per-Weight-Load Q4_0 GEMM (low nibbles=0..15, high nibbles=16..31, FP32 scale).
    Grid: (Mp/32, B_pad/4, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1. VGPRS=2 (24: v0..v20), SGPRS=10 (88: s0..s87)."""
    a = Asm()
    _emit_gemm4_prologue(a, 12, 13)

    a.label("blk_loop")
    _emit_gemm4_load_x16(a)
    a.global_load_dwordx4(8, 7, 0)
    a.global_load_dword(6, 1, 2)
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    for t in range(4):
        a.v_mov_b32(16 + t, IMM(0))
    for half in range(2):
        if half == 1:
            _emit_gemm4_load_x16(a)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        nibs = (0, 2, 4, 6) if half == 0 else (1, 3, 5, 7)
        for w_i in range(4):
            vr = 8 + w_i
            for j, nib in enumerate(nibs):
                k = w_i * 4 + j
                if nib == 0:
                    a.v_and_b32(20, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(20, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(20, IMM(nib * 4), vr)
                    a.v_and_b32(20, IMM(15), 20)
                a.v_add_nc_u32(20, IMM(-8), 20)
                a.v_cvt_f32_i32(20, V(20))
                for t in range(4):
                    a.v_fmac_f32(16 + t, 24 + t * 16 + k, 20)
    for t in range(4):
        a.v_fmac_f32(2 + t, V(6), 16 + t)
    a.s_add_u32(4, 4, IMM(1))
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm4_epilogue(a)
    return a.resolve()


def build_q4_k32_gemm4():
    """4-Token-Per-Weight-Load Q4_K sub-block GEMM (asymmetric 4-bit + BF16 {+d, -m} scales).
    Grid: (Mp/32, B_pad/4, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1. VGPRS=2 (24: v0..v23), SGPRS=10 (88: s0..s87)."""
    a = Asm()
    _emit_gemm4_prologue(a, 12, 13)

    a.label("blk_loop")
    _emit_gemm4_load_x16(a)
    a.global_load_dwordx4(8, 7, 0)
    a.global_load_dword(6, 1, 2)
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    a.v_and_b32(12, LIT, 6, lit=0xFFFF0000)    # v12 = -m_sub
    a.v_lshlrev_b32(6, IMM(16), 6)             # v6  = +d_sub
    for t in range(4):
        a.v_mov_b32(16 + t, IMM(0))
    for half in range(2):
        if half == 1:
            _emit_gemm4_load_x16(a)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for sub_w in range(2):
            vr = 8 + half * 2 + sub_w
            for nib in range(8):
                k = sub_w * 8 + nib
                if half == 0 and k == 0:
                    for t in range(4):
                        a.v_mov_b32(20 + t, 24 + t * 16)
                else:
                    for t in range(4):
                        a.v_add_f32(20 + t, 24 + t * 16 + k, 20 + t)
                if nib == 0:
                    a.v_and_b32(13, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(13, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(13, IMM(nib * 4), vr)
                    a.v_and_b32(13, IMM(15), 13)
                a.v_cvt_f32_u32(13, V(13))
                for t in range(4):
                    a.v_fmac_f32(16 + t, 24 + t * 16 + k, 13)
    for t in range(4):
        a.v_fmac_f32(2 + t, V(6), 16 + t)
        a.v_fmac_f32(2 + t, V(12), 20 + t)
    a.s_add_u32(4, 4, IMM(1))
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm4_epilogue(a)
    return a.resolve()


def build_iq4_xs_gemm4():
    """4-Token-Per-Weight-Load IQ4_XS & IQ4_NL GEMM (packed BF16 scale pairs + ds_bpermute LUT).
    Grid: (Mp/32, B_pad/4, 1), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=W_q4, s[2:3]=W_sc, s[4:5]=X, s[6:7]=Y, s8=nb, s9=Mp*4, s10=K*4, s11=0,
      s[12:13]=lut_f32_va, s14=wgid_x, s15=wgid_y.
    VGPRS=4 (40: v0..v35), SGPRS=10 (88: s0..s87)."""
    a = Asm()
    a.v_and_b32(20, IMM(15), 0)
    a.v_lshlrev_b32(20, IMM(2), 20)
    a.global_load_dword(15, 20, 12)            # v15 = float(kvalues_iq4nl[lane & 15])
    _emit_gemm4_prologue(a, 14, 15)
    a.s_waitcnt(0)                             # ensure v15 LUT ready

    def emit_iq4_block(is_even):
        _emit_gemm4_load_x16(a)
        a.global_load_dwordx4(8, 7, 0)
        a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
        if is_even:
            a.global_load_dword(12, 1, 2)
            a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
        a.s_waitcnt(0)
        if is_even:
            a.v_lshlrev_b32(6, IMM(16), 12)            # v6  = dl_even
            a.v_and_b32(13, LIT, 12, lit=0xFFFF0000)   # v13 = dl_odd
        v_sc = 6 if is_even else 13
        for t in range(4):
            a.v_mov_b32(16 + t, IMM(0))
        for half in range(2):
            if half == 1:
                _emit_gemm4_load_x16(a)
            for sub_w in range(2):
                vr = 8 + half * 2 + sub_w
                for nib in range(8):
                    va = 20 + sub_w * 8 + nib
                    if nib == 0:
                        a.v_lshlrev_b32(va, IMM(2), vr)
                        a.v_and_b32(va, IMM(60), va)
                    elif nib == 7:
                        a.v_lshrrev_b32(va, IMM(28), vr)
                        a.v_lshlrev_b32(va, IMM(2), va)
                    else:
                        a.v_lshrrev_b32(va, IMM(nib * 4 - 2), vr)
                        a.v_and_b32(va, IMM(60), va)
            for i in range(16):
                a.ds_bpermute_b32(20 + i, 20 + i, 15)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0)) # covers both bpermute and half-1 SMEM loads
            for i in range(16):
                for t in range(4):
                    a.v_fmac_f32(16 + t, 24 + t * 16 + i, 20 + i)
        for t in range(4):
            a.v_fmac_f32(2 + t, V(v_sc), 16 + t)
        a.s_add_u32(4, 4, IMM(1))

    a.label("pair_loop")
    emit_iq4_block(True)
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc0("store")
    emit_iq4_block(False)
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc1("pair_loop")

    a.label("store")
    _emit_gemm4_epilogue(a)
    return a.resolve()


def build_q5_k32_gemm4():
    """4-Token-Per-Weight-Load Q5_K sub-block GEMM (dwordx2 {qh, BF16 scales}).
    Grid: (Mp/32, B_pad/4, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1. VGPRS=2 (24: v0..v23), SGPRS=10 (88: s0..s87)."""
    a = Asm()
    _emit_gemm4_prologue(a, 12, 13)
    a.v_lshlrev_b32(0, IMM(1), 1)              # v0  = m * 8 (W_sc dwordx2 offset)
    a.s_lshl_b32(10, 9, IMM(1))                # s10 = Mp * 8 (W_sc stride)

    a.label("blk_loop")
    _emit_gemm4_load_x16(a)
    a.global_load_dwordx4(8, 7, 0)
    a.global_load_dwordx2(12, 0, 2)            # v12=qh, v13=sc
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 10); a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    a.v_lshlrev_b32(6, IMM(16), 13)            # v6  = +d_sub
    a.v_and_b32(13, LIT, 13, lit=0xFFFF0000)   # v13 = -m_sub
    for t in range(4):
        a.v_mov_b32(16 + t, IMM(0))
    for half in range(2):
        if half == 1:
            _emit_gemm4_load_x16(a)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for sub_w in range(2):
            vr = 8 + half * 2 + sub_w
            for nib in range(8):
                k = sub_w * 8 + nib
                gk = half * 16 + k
                if gk == 0:
                    for t in range(4):
                        a.v_mov_b32(20 + t, 24 + t * 16)
                else:
                    for t in range(4):
                        a.v_add_f32(20 + t, 24 + t * 16 + k, 20 + t)
                if nib == 0:
                    a.v_and_b32(14, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(14, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(14, IMM(nib * 4), vr)
                    a.v_and_b32(14, IMM(15), 14)
                a.v_and_b32(15, IMM(1), 12)
                if gk < 31:
                    a.v_lshrrev_b32(12, IMM(1), 12)
                a.v_lshlrev_b32(15, IMM(4), 15)
                a.v_add_nc_u32(14, V(14), 15)
                a.v_cvt_f32_u32(14, V(14))
                for t in range(4):
                    a.v_fmac_f32(16 + t, 24 + t * 16 + k, 14)
    for t in range(4):
        a.v_fmac_f32(2 + t, V(6), 16 + t)
        a.v_fmac_f32(2 + t, V(13), 20 + t)
    a.s_add_u32(4, 4, IMM(1))
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm4_epilogue(a)
    return a.resolve()


def build_q6_k32_gemm4():
    """4-Token-Per-Weight-Load Q6_K GEMM (tile-contiguous dwordx2 qh + BF16 scales).
    Grid: (Mp/32, B_pad/4, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1. VGPRS=2 (24: v0..v21), SGPRS=10 (88: s0..s87)."""
    a = Asm()
    a.s_lshl_b32(14, 12, IMM(7))               # s14 = wg * 128
    a.s_lshl_b32(15, 14, IMM(1))               # s15 = wg * 256
    a.s_add_u32(15, 15, 14)                    # s15 = wg * 384
    a.v_lshlrev_b32(6, IMM(2), 0)              # v6 = lane * 4
    a.v_add_nc_u32(1, 14, 6)                   # v1 = m * 4
    a.v_add_nc_u32(6, 15, 6)                   # v6 = wg * 384 + lane * 4 (sc offset)
    a.v_lshlrev_b32(0, IMM(3), 0)              # v0 = lane * 8
    a.v_add_nc_u32(0, 15, 0)                   # v0 = wg * 384 + lane * 8 (qh offset)
    a.v_lshlrev_b32(7, IMM(2), 1)              # v7 = m * 16 (W_ql offset)
    a.s_lshl_b32(14, 13, IMM(2))               # s14 = t0 = wgid_y * 4
    a.s_mul_i32(15, 14, 9)
    a.s_add_u32(6, 6, 15); a.s_addc_u32(7, 7, IMM(0))
    a.s_mul_i32(15, 14, 10)
    a.s_add_u32(16, 4, 15); a.s_addc_u32(17, 5, IMM(0))
    a.s_add_u32(18, 16, 10); a.s_addc_u32(19, 17, IMM(0))
    a.s_add_u32(20, 18, 10); a.s_addc_u32(21, 19, IMM(0))
    a.s_add_u32(22, 20, 10); a.s_addc_u32(23, 21, IMM(0))
    a.s_lshl_b32(10, 9, IMM(1))                # s10 = Mp * 8
    a.s_add_u32(10, 10, 9)                     # s10 = Mp * 12 (W_sc stride)
    a.s_lshl_b32(11, 9, IMM(2))                # s11 = Mp * 16 (W_ql stride)
    a.s_mov_b32(12, LIT, lit=0xFFFFFFE0)       # s12 = -32
    for t in range(4):
        a.v_mov_b32(2 + t, IMM(0))
    a.s_mov_b32(4, IMM(0))
    a.s_mov_b32(5, IMM(0))

    a.label("blk_loop")
    _emit_gemm4_load_x16(a)
    a.global_load_dwordx4(8, 7, 0)
    a.global_load_dwordx2(12, 0, 2, off=0)
    a.global_load_dword(14, 6, 2, off=256)
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 10); a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    a.v_and_b32(15, LIT, 14, lit=0xFFFF0000)   # v15 = sc1
    a.v_lshlrev_b32(14, IMM(16), 14)           # v14 = sc0
    for half in range(2):
        if half == 1:
            _emit_gemm4_load_x16(a)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for t in range(4):
            a.v_mov_b32(16 + t, IMM(0))
        v_qh = 12 + half
        for sub_w in range(2):
            vr = 8 + half * 2 + sub_w
            for nib in range(8):
                k = sub_w * 8 + nib
                if nib == 0:
                    a.v_and_b32(20, IMM(15), vr)
                elif nib == 7:
                    a.v_lshrrev_b32(20, IMM(28), vr)
                else:
                    a.v_lshrrev_b32(20, IMM(nib * 4), vr)
                    a.v_and_b32(20, IMM(15), 20)
                a.v_and_b32(21, IMM(3), v_qh)
                if k < 15:
                    a.v_lshrrev_b32(v_qh, IMM(2), v_qh)
                a.v_lshlrev_b32(21, IMM(4), 21)
                a.v_add_nc_u32(20, V(20), 21)
                a.v_add_nc_u32(20, 12, 20)
                a.v_cvt_f32_i32(20, V(20))
                for t in range(4):
                    a.v_fmac_f32(16 + t, 24 + t * 16 + k, 20)
        v_sc = 14 + half
        for t in range(4):
            a.v_fmac_f32(2 + t, V(v_sc), 16 + t)
    a.s_add_u32(4, 4, IMM(1))
    a.s_cmp_lt_u32(4, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm4_epilogue(a)
    return a.resolve()


# ----------------------------------------------------------------- 8-Token-Per-Weight-Load Dot2 (FP16x2 -> FP32) GEMM Shaders

def build_pack_f16_xsum_batch_f32():
    """Pack FP32 X[B, K] -> FP16x2 X_f16[B, K/2] (coalesced 64B/block) + optional transposed X_xsum[nb, B_pad].
    Grid: (nb, B_pad, 1), Local: (32, 1, 1).
    USER_SGPR=10, TGID_X_EN=1, TGID_Y_EN=1:
      s[0:1]=X_f32, s[2:3]=X_f16, s[4:5]=X_xsum (or 0), s6=x_f32_stride, s7=nb*64, s8=B_pad*4, s9=0,
      s10=wgid_x (b), s11=wgid_y (t). VGPRS=1 (8: v0..v6), SGPRS=2 (16: s0..s13)."""
    a = Asm()
    a.s_mul_i32(12, 11, 6)                      # t * x_f32_stride
    a.s_lshl_b32(13, 10, IMM(7))                # b * 128
    a.s_add_u32(12, 12, 13)
    a.s_add_u32(0, 0, 12); a.s_addc_u32(1, 1, IMM(0))
    a.s_mul_i32(12, 11, 7)                      # t * (nb * 64)
    a.s_lshl_b32(13, 10, IMM(6))                # b * 64
    a.s_add_u32(12, 12, 13)
    a.s_add_u32(2, 2, 12); a.s_addc_u32(3, 3, IMM(0))
    a.v_lshlrev_b32(1, IMM(2), 0)               # v1 = lane * 4
    a.global_load_dword(2, 1, 0)                # v2 = X_f32[t, b*32 + lane]
    a.v_lshlrev_b32(3, IMM(3), 0)               # v3 = (2 * lane) * 4
    a.v_add_nc_u32(4, IMM(4), 3)                # v4 = (2 * lane + 1) * 4
    a.s_waitcnt(0)
    a.ds_bpermute_b32(5, 3, 2)                  # lane j<16: v5 = X[2*j]
    a.ds_bpermute_b32(6, 4, 2)                  # lane j<16: v6 = X[2*j + 1]
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    a.v_cvt_f16_f32(5, V(5))                    # unbiased IEEE RNE f16(X[2*j]) in v5[15:0] (preserves v5[31:16]!)
    a.v_cvt_f16_f32(6, V(6))                    # unbiased IEEE RNE f16(X[2*j + 1]) in v6[15:0]
    a.v_and_b32(5, LIT, 5, lit=0x0000FFFF)      # clear preserved upper 16 bits of v5
    a.v_lshl_or_b32(5, V(6), IMM(16), V(5))     # lane j<16: v5 = pack_f16_rne(X[2*j], X[2*j + 1])
    for mask in (16, 8, 4, 2, 1):
        a.ds_swizzle_b32_xor(6, 2, mask)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        a.v_add_f32(2, V(2), 6)                 # v2 = sum_{k=0..31} X[t, b*32 + k]
    a.s_mov_b32(126, LIT, lit=0x0000FFFF)       # lanes 0..15 write 16 FP16x2 dwords = 64 B
    a.global_store_dword(1, 5, 2, glc=1)
    a.s_cmp_eq_u32(4, IMM(0))
    a.s_cbranch_scc0("store_xsum")
    a.s_cmp_eq_u32(5, IMM(0))
    a.s_cbranch_scc1("done")
    a.label("store_xsum")
    a.s_mul_i32(12, 10, 8)                      # b * B_pad * 4
    a.s_lshl_b32(13, 11, IMM(2))                # t * 4
    a.s_add_u32(12, 12, 13)
    a.s_add_u32(4, 4, 12); a.s_addc_u32(5, 5, IMM(0))
    a.s_mov_b32(126, IMM(1))                    # lane 0 writes xsum[b, t]
    a.v_mov_b32(1, IMM(0))
    a.global_store_dword(1, 2, 4, glc=1)
    a.label("done")
    a.s_endpgm()
    return a.resolve()


def _emit_gemm8_dot2_prologue(a, s_wgx, s_wgy, v_m16, has_xsum=False):
    """Common setup for 8-token-per-weight-load dot2 GEMM shaders (grid=(Mp/32, B8/8, 1), local=(32,1,1)).
    Inputs: s[0:1]=W_qs, s[2:3]=W_sc, s[4:5]=X_f16, s[6:7]=Y, s8=nb, s9=Mp*4, s10=x_f16_stride, s11=xsum_stride.
    If has_xsum: s[12:13]=X_xsum[nb, B_pad], sets s[88:89]=X_xsum[0, t0], s90=0, s91=xsum_stride.
    Sets: v1=m*4, v_m16=m*16, s[6:7]=Y[t0], s[4:5]=X_f16[t0], s[16..23]=0..7*x_f16_stride,
          s11=Mp*16, s12=b=0, v[2..9]=0. Scratch s[92..93] during setup (SGPRS=11 -> 96 SGPRs)."""
    a.s_lshl_b32(92, s_wgx, IMM(7))             # s92 = wgid_x * 128
    a.v_lshlrev_b32(1, IMM(2), 0)               # v1  = lane * 4
    a.v_add_nc_u32(1, 92, 1)                    # v1  = m * 4
    a.v_lshlrev_b32(v_m16, IMM(2), 1)           # v_m16 = m * 16
    a.s_lshl_b32(92, s_wgy, IMM(3))             # s92 = t0 = wgid_y * 8
    a.s_mul_i32(93, 92, 9)
    a.s_add_u32(6, 6, 93); a.s_addc_u32(7, 7, IMM(0))
    a.s_mul_i32(93, 92, 10)
    a.s_add_u32(4, 4, 93); a.s_addc_u32(5, 5, IMM(0))
    a.s_mov_b32(16, IMM(0))
    for t in range(1, 8):
        a.s_add_u32(16 + t, 16 + t - 1, 10)
    if has_xsum:
        a.s_mov_b32(91, 11)                     # s91 = B_pad * 4 (xsum row stride)
        a.s_lshl_b32(93, 92, IMM(2))            # t0 * 4
        a.s_add_u32(88, 12, 93); a.s_addc_u32(89, 13, IMM(0))
        a.s_mov_b32(90, IMM(0))                 # s90 = xsum byte offset
    a.s_lshl_b32(11, 9, IMM(2))                 # s11 = Mp * 16
    a.s_mov_b32(12, IMM(0))                     # s12 = b = 0
    for t in range(8):
        a.v_mov_b32(2 + t, IMM(0))


def _emit_gemm8_load_x8(a):
    """Load 8 FP16x2 dwords (16 elements = 32 B) per token for all 8 tokens into s[24..87], advance s[16..23] += 32."""
    for t in range(8):
        a.s_load_dwordx8(24 + t * 8, 4, 16 + t)
    for t in range(8):
        a.s_add_u32(16 + t, 16 + t, IMM(32))


def _emit_gemm8_epilogue(a):
    for t in range(8):
        a.global_store_dword(1, 2 + t, 6, glc=1)
        if t < 7:
            a.s_add_u32(6, 6, 9); a.s_addc_u32(7, 7, IMM(0))
    a.s_endpgm()


def build_q8_0_gemm8_dot2():
    """2-Stage Weight-Pipelined 8-Token Q8_0 GEMM using 2x-rate v_dot2c_f32_f16 + Split-K (grid_z).
    Double-buffers W_qs (v[18..25] even vs v[32..39] odd) to overlap next block's VMEM loads with
    210 VALU cycles of dot2 compute, and supports even-aligned Split-K via grid_z (S=1 or S>1).
    Grid: (Mp/32, B8/8, S), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1, TGID_Z_EN=1:
      s[0:1]=W_qs, s[2:3]=W_sc, s[4:5]=X_f16, s[6:7]=Y_out, s8=nb, s9=Mp*4, s10=nb*64,
      s11=split_nb (must be even when S>1), s12=Y_slice_bytes (B8*Mp*4, 0 if S==1), s13=0,
      s14=wgid_x, s15=wgid_y, s16=wgid_z.
    VGPRS=4 (40: v0..v39), SGPRS=12 (104: s0..s97)."""
    a = Asm()
    a.s_mov_b32(92, 14)                         # s92 = wgid_x
    a.s_mov_b32(93, 15)                         # s93 = wgid_y
    a.s_mov_b32(94, 16)                         # s94 = wgid_z
    a.s_mul_i32(95, 94, 11)                     # s95 = b_start = wgid_z * split_nb (always even)
    a.s_cmp_lt_u32(95, 8)
    a.s_cbranch_scc1("q8_active")
    a.s_endpgm()
    a.label("q8_active")
    a.s_add_u32(96, 95, 11)                     # s96 = b_start + split_nb
    a.s_cmp_lt_u32(96, 8)
    a.s_cbranch_scc0("q8_bend_ok")
    a.s_mov_b32(8, 96)                          # s8 = b_end = min(b_start + split_nb, nb)
    a.label("q8_bend_ok")
    # Advance Y_out += wgid_z * Y_slice_bytes
    a.s_mul_i32(96, 94, 12)
    a.s_add_u32(6, 6, 96); a.s_addc_u32(7, 7, IMM(0))
    # Advance W_qs += b_start * Mp * 32 = (b_start * (Mp * 4)) << 3
    a.s_mul_i32(96, 95, 9)
    a.s_lshl_b32(96, 96, IMM(3))
    a.s_add_u32(0, 0, 96); a.s_addc_u32(1, 1, IMM(0))
    # Advance W_sc += (b_start >> 1) * (Mp * 4)
    a.s_lshr_b32(96, 95, IMM(1))
    a.s_mul_i32(96, 96, 9)
    a.s_add_u32(2, 2, 96); a.s_addc_u32(3, 3, IMM(0))
    # Advance X_f16 += b_start * 64
    a.s_lshl_b32(96, 95, IMM(6))
    a.s_add_u32(4, 4, 96); a.s_addc_u32(5, 5, IMM(0))
    # Standard gemm8 setup (m*4, m*16, t0, token offsets s[16..23])
    a.s_lshl_b32(96, 92, IMM(7))                # wgid_x * 128
    a.v_lshlrev_b32(1, IMM(2), 0)               # lane * 4
    a.v_add_nc_u32(1, 96, 1)                    # v1 = m * 4
    a.v_lshlrev_b32(28, IMM(2), 1)              # v28 = m * 16
    a.s_lshl_b32(96, 93, IMM(3))                # s96 = t0 = wgid_y * 8
    a.s_mul_i32(97, 96, 9)
    a.s_add_u32(6, 6, 97); a.s_addc_u32(7, 7, IMM(0))
    a.s_mul_i32(97, 96, 10)
    a.s_add_u32(4, 4, 97); a.s_addc_u32(5, 5, IMM(0))
    a.s_mov_b32(16, IMM(0))
    for t in range(1, 8):
        a.s_add_u32(16 + t, 16 + t - 1, 10)
    a.s_lshl_b32(11, 9, IMM(2))                 # s11 = Mp * 16 (W_qs half-block stride)
    a.s_mov_b32(12, 95)                         # s12 = b_done = b_start
    a.s_mov_b32(14, 95)                         # s14 = b_load = b_start
    for t in range(8):
        a.v_mov_b32(2 + t, IMM(0))

    def emit_q8_ld(v_qs, with_sc):
        a.global_load_dwordx4(v_qs, 28, 0)
        a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
        a.global_load_dwordx4(v_qs + 4, 28, 0)
        a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
        if with_sc:
            a.global_load_dword(26, 1, 2)
            a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(14, 14, IMM(1))

    def emit_q8_comp(v_qs, v_sc):
        for t in range(8):
            a.v_mov_b32(10 + t, IMM(0))
        for half in range(2):
            if half == 1:
                _emit_gemm8_load_x8(a)
                a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
            for w_i in range(4):
                vr = v_qs + half * 4 + w_i
                for pair in range(2):
                    p = w_i * 2 + pair
                    a.v_bfe_i32(30, V(vr), IMM(pair * 16), IMM(8))
                    a.v_bfe_i32(31, V(vr), IMM(pair * 16 + 8), IMM(8))
                    a.v_cvt_f32_i32(30, V(30))
                    a.v_cvt_f32_i32(31, V(31))
                    a.v_cvt_pkrtz_f16_f32(30, V(30), 31)
                    for t in range(8):
                        a.v_dot2c_f32_f16(10 + t, 24 + t * 8 + p, 30)
        for t in range(8):
            a.v_fmac_f32(2 + t, V(v_sc), 10 + t)

    # Prologue: prefetch first even block into Bank A (v[18..25], v26)
    emit_q8_ld(18, True)

    a.label("pipe_loop")
    _emit_gemm8_load_x8(a)
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("q8_wait0_A")
    emit_q8_ld(32, False)                       # prefetch next odd block into Bank B (2 VMEM loads)
    a.s_waitcnt(waitcnt_imm(vmcnt=2, lgkmcnt=0))
    a.s_branch("q8_comp_A")
    a.label("q8_wait0_A")
    a.s_waitcnt(0)
    a.label("q8_comp_A")
    a.v_lshrrev_b32(27, IMM(16), 26)
    a.v_cvt_f32_f16(27, V(27))                  # v27 = odd scale
    a.v_cvt_f32_f16(29, V(26))                  # v29 = even scale
    emit_q8_comp(18, 29)
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc0("store")

    _emit_gemm8_load_x8(a)
    a.s_cmp_lt_u32(14, 8)
    a.s_cbranch_scc0("q8_wait0_B")
    emit_q8_ld(18, True)                        # prefetch next even block into Bank A (3 VMEM loads)
    a.s_waitcnt(waitcnt_imm(vmcnt=3, lgkmcnt=0))
    a.s_branch("q8_comp_B")
    a.label("q8_wait0_B")
    a.s_waitcnt(0)
    a.label("q8_comp_B")
    emit_q8_comp(32, 27)
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    _emit_gemm8_epilogue(a)
    return a.resolve()


def build_q4_k32_gemm8_dot2():
    """8-Token-Per-Weight-Load Q4_K GEMM using 2x-rate v_dot2c_f32_f16 + precomputed X_xsum (zero xsum VALU!).
    Grid: (Mp/32, B8/8, 1), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1: s[12:13]=X_xsum[nb, B_pad], s11=B_pad*4, s14=wgid_x, s15=wgid_y.
    VGPRS=3 (32: v0..v27), SGPRS=11 (96: s0..s93)."""
    a = Asm()
    _emit_gemm8_dot2_prologue(a, 14, 15, 24, has_xsum=True)    # v24 = m * 16

    a.label("blk_loop")
    _emit_gemm8_load_x8(a)
    a.global_load_dwordx4(18, 24, 0)            # v[18..21] = 32 x 4-bit nibbles
    a.global_load_dword(22, 1, 2)               # v22 = BF16 {+d, -m}
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    a.v_and_b32(23, LIT, 22, lit=0xFFFF0000)    # v23 = -m_sub
    a.v_lshlrev_b32(22, IMM(16), 22)            # v22 = +d_sub
    for t in range(8):
        a.v_mov_b32(10 + t, IMM(0))
    for half in range(2):
        if half == 1:
            _emit_gemm8_load_x8(a)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for sub_w in range(2):
            vr = 18 + half * 2 + sub_w
            for pair in range(4):
                p = sub_w * 4 + pair
                a.v_bfe_u32(25, V(vr), IMM(pair * 8), IMM(4))
                a.v_bfe_u32(26, V(vr), IMM(pair * 8 + 4), IMM(4))
                a.v_cvt_f32_u32(25, V(25))
                a.v_cvt_f32_u32(26, V(26))
                a.v_cvt_pkrtz_f16_f32(25, V(25), 26)
                for t in range(8):
                    a.v_dot2c_f32_f16(10 + t, 24 + t * 8 + p, 25)
    a.s_load_dwordx8(24, 88, 90)                # s[24..31] = X_xsum[b, t0..t0+7]
    a.s_add_u32(90, 90, 91)
    for t in range(8):
        a.v_fmac_f32(2 + t, V(22), 10 + t)      # acc += d_sub * bacc (overlaps xsum SMEM load!)
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    for t in range(8):
        a.v_fmac_f32(2 + t, 24 + t, 23)         # acc += (-m_sub) * xsum[t]
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm8_epilogue(a)
    return a.resolve()


def build_q5_k32_gemm8_dot2():
    """2-Stage Weight-Pipelined 8-Token Q5_K GEMM using 2x-rate v_dot2c_f32_f16 + precomputed X_xsum.
    Double-buffers W_q4 + {qh, sc} (v[18..23] vs v[32..37]) to overlap next block's VMEM loads with
    280 VALU cycles of compute.
    Grid: (Mp/32, B8/8, 1), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1: s[12:13]=X_xsum[nb, B_pad], s11=B_pad*4, s14=wgid_x, s15=wgid_y.
    VGPRS=4 (40: v0..v37), SGPRS=11 (96: s0..s93)."""
    a = Asm()
    _emit_gemm8_dot2_prologue(a, 14, 15, 26, has_xsum=True)    # v26 = m * 16
    a.v_lshlrev_b32(0, IMM(1), 1)               # v0  = m * 8 (W_sc dwordx2 offset)
    a.s_lshl_b32(10, 9, IMM(1))                 # s10 = Mp * 8 (W_sc stride)
    a.s_mov_b32(15, IMM(0))                     # s15 = b_load = 0

    def emit_q5_ld(v_q4, v_sc):
        a.global_load_dwordx4(v_q4, 26, 0)
        a.global_load_dwordx2(v_sc, 0, 2)
        a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
        a.s_add_u32(2, 2, 10); a.s_addc_u32(3, 3, IMM(0))
        a.s_add_u32(15, 15, IMM(1))

    def emit_q5_comp(v_q4, v_qh, v_sc):
        a.v_lshlrev_b32(24, IMM(16), v_sc)      # v24 = +d_sub
        a.v_and_b32(25, LIT, v_sc, lit=0xFFFF0000) # v25 = -m_sub
        for t in range(8):
            a.v_mov_b32(10 + t, IMM(0))
        for half in range(2):
            if half == 1:
                _emit_gemm8_load_x8(a)
                a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
            for sub_w in range(2):
                vr = v_q4 + half * 2 + sub_w
                for pair in range(4):
                    p = sub_w * 4 + pair
                    gk0 = half * 16 + p * 2
                    a.v_bfe_u32(27, V(vr), IMM(pair * 8), IMM(4))
                    a.v_bfe_u32(28, V(v_qh), IMM(gk0), IMM(1))
                    a.v_lshl_or_b32(27, V(28), IMM(4), V(27))
                    a.v_bfe_u32(29, V(vr), IMM(pair * 8 + 4), IMM(4))
                    a.v_bfe_u32(30, V(v_qh), IMM(gk0 + 1), IMM(1))
                    a.v_lshl_or_b32(29, V(30), IMM(4), V(29))
                    a.v_cvt_f32_u32(27, V(27))
                    a.v_cvt_f32_u32(29, V(29))
                    a.v_cvt_pkrtz_f16_f32(27, V(27), 29)
                    for t in range(8):
                        a.v_dot2c_f32_f16(10 + t, 24 + t * 8 + p, 27)
        a.s_load_dwordx8(24, 88, 90)            # s[24..31] = X_xsum[b, t0..t0+7]
        a.s_add_u32(90, 90, 91)
        for t in range(8):
            a.v_fmac_f32(2 + t, V(24), 10 + t)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for t in range(8):
            a.v_fmac_f32(2 + t, 24 + t, 25)

    # Prologue: prefetch block 0 weights into Bank A (v[18..23])
    emit_q5_ld(18, 22)

    a.label("pipe_loop")
    _emit_gemm8_load_x8(a)
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc0("q5_wait0_A")
    emit_q5_ld(32, 36)                          # prefetch next block into Bank B (2 VMEM loads)
    a.s_waitcnt(waitcnt_imm(vmcnt=2, lgkmcnt=0))
    a.s_branch("q5_comp_A")
    a.label("q5_wait0_A")
    a.s_waitcnt(0)
    a.label("q5_comp_A")
    emit_q5_comp(18, 22, 23)
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc0("store")

    _emit_gemm8_load_x8(a)
    a.s_cmp_lt_u32(15, 8)
    a.s_cbranch_scc0("q5_wait0_B")
    emit_q5_ld(18, 22)                          # prefetch next block into Bank A (2 VMEM loads)
    a.s_waitcnt(waitcnt_imm(vmcnt=2, lgkmcnt=0))
    a.s_branch("q5_comp_B")
    a.label("q5_wait0_B")
    a.s_waitcnt(0)
    a.label("q5_comp_B")
    emit_q5_comp(32, 36, 37)
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("pipe_loop")

    a.label("store")
    _emit_gemm8_epilogue(a)
    return a.resolve()


def build_iq4_xs_gemm8_dot2():
    """8-Token-Per-Weight-Load IQ4_XS & IQ4_NL GEMM using 16-wide ds_bpermute LUT + 2x-rate v_dot2c_f32_f16.
    Grid: (Mp/32, B8/8, 1), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1: s[12:13]=lut_f32_va, s14=wgid_x, s15=wgid_y.
    VGPRS=5 (48: v0..v42), SGPRS=11 (96: s0..s93)."""
    a = Asm()
    a.v_and_b32(27, IMM(15), 0)
    a.v_lshlrev_b32(27, IMM(2), 27)
    a.global_load_dword(24, 27, 12)             # v24 = float(kvalues_iq4nl[lane & 15])
    _emit_gemm8_dot2_prologue(a, 14, 15, 25, has_xsum=False)   # v25 = m * 16
    a.s_waitcnt(0)                              # ensure v24 LUT ready

    a.label("blk_loop")
    _emit_gemm8_load_x8(a)
    a.global_load_dwordx4(18, 25, 0)            # v[18..21] = 32 x 4-bit nibbles
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_and_b32(13, 12, IMM(1))
    a.s_cbranch_scc1("iq4_odd_skip_ld")
    a.global_load_dword(22, 1, 2)               # even block: BF16 scale pair
    a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
    a.label("iq4_odd_skip_ld")
    a.s_waitcnt(0)
    a.s_cmp_eq_u32(13, IMM(0))
    a.s_cbranch_scc0("iq4_use_odd")
    a.v_and_b32(23, LIT, 22, lit=0xFFFF0000)    # v23 = dl_odd
    a.v_lshlrev_b32(22, IMM(16), 22)            # v22 = dl_even
    a.v_mov_b32(26, V(22))                      # v26 = active scale
    a.s_branch("iq4_sc_ready")
    a.label("iq4_use_odd")
    a.v_mov_b32(26, V(23))
    a.label("iq4_sc_ready")
    for t in range(8):
        a.v_mov_b32(10 + t, IMM(0))
    for half in range(2):
        if half == 1:
            _emit_gemm8_load_x8(a)
        for sub_w in range(2):
            vr = 18 + half * 2 + sub_w
            for nib in range(8):
                va = 27 + sub_w * 8 + nib
                if nib == 0:
                    a.v_lshlrev_b32(va, IMM(2), vr)
                    a.v_and_b32(va, IMM(60), va)
                elif nib == 7:
                    a.v_lshrrev_b32(va, IMM(28), vr)
                    a.v_lshlrev_b32(va, IMM(2), va)
                else:
                    a.v_lshrrev_b32(va, IMM(nib * 4 - 2), vr)
                    a.v_and_b32(va, IMM(60), va)
        for i in range(16):
            a.ds_bpermute_b32(27 + i, 27 + i, 24)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))     # covers all 16 bpermutes + half-1 SMEM X loads
        for p in range(8):
            a.v_cvt_pkrtz_f16_f32(27 + p, V(27 + p * 2), 27 + p * 2 + 1)
            for t in range(8):
                a.v_dot2c_f32_f16(10 + t, 24 + t * 8 + p, 27 + p)
    for t in range(8):
        a.v_fmac_f32(2 + t, V(26), 10 + t)
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm8_epilogue(a)
    return a.resolve()


def build_q6_k32_gemm8_dot2():
    """8-Token-Per-Weight-Load Q6_K GEMM using 2x-rate v_dot2c_f32_f16 (FP16x2 X -> FP32 acc).
    Grid: (Mp/32, B8/8, 1), Local: (32, 1, 1).
    USER_SGPR=12, TGID_X_EN=1, TGID_Y_EN=1. VGPRS=3 (32: v0..v31), SGPRS=11 (96: s0..s93)."""
    a = Asm()
    a.s_lshl_b32(92, 12, IMM(7))                # s92 = wg * 128
    a.s_lshl_b32(93, 92, IMM(1))                # s93 = wg * 256
    a.s_add_u32(93, 93, 92)                     # s93 = wg * 384
    a.v_lshlrev_b32(26, IMM(2), 0)              # v26 = lane * 4
    a.v_add_nc_u32(1, 92, 26)                   # v1  = m * 4
    a.v_add_nc_u32(26, 93, 26)                  # v26 = wg * 384 + lane * 4 (sc offset)
    a.v_lshlrev_b32(0, IMM(3), 0)               # v0  = lane * 8
    a.v_add_nc_u32(0, 93, 0)                    # v0  = wg * 384 + lane * 8 (qh offset)
    a.v_lshlrev_b32(27, IMM(2), 1)              # v27 = m * 16 (W_ql offset)
    a.s_lshl_b32(92, 13, IMM(3))                # s92 = t0 = wgid_y * 8
    a.s_mul_i32(93, 92, 9)
    a.s_add_u32(6, 6, 93); a.s_addc_u32(7, 7, IMM(0))
    a.s_mul_i32(93, 92, 10)
    a.s_add_u32(4, 4, 93); a.s_addc_u32(5, 5, IMM(0))
    a.s_mov_b32(16, IMM(0))
    for t in range(1, 8):
        a.s_add_u32(16 + t, 16 + t - 1, 10)
    a.s_lshl_b32(10, 9, IMM(1))                 # s10 = Mp * 8
    a.s_add_u32(10, 10, 9)                      # s10 = Mp * 12 (W_sc stride)
    a.s_lshl_b32(11, 9, IMM(2))                 # s11 = Mp * 16 (W_ql stride)
    a.s_mov_b32(13, LIT, lit=0xFFFFFFE0)        # s13 = -32
    a.s_mov_b32(12, IMM(0))                     # s12 = b = 0
    for t in range(8):
        a.v_mov_b32(2 + t, IMM(0))

    a.label("blk_loop")
    _emit_gemm8_load_x8(a)
    a.global_load_dwordx4(18, 27, 0)            # v[18..21] = W_ql
    a.global_load_dwordx2(22, 0, 2, off=0)      # v[22..23] = qh0, qh1
    a.global_load_dword(24, 26, 2, off=256)     # v24 = BF16 {sc0, sc1}
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 10); a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    a.v_and_b32(25, LIT, 24, lit=0xFFFF0000)    # v25 = sc1
    a.v_lshlrev_b32(24, IMM(16), 24)            # v24 = sc0
    for half in range(2):
        if half == 1:
            _emit_gemm8_load_x8(a)
            a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for t in range(8):
            a.v_mov_b32(10 + t, IMM(0))
        v_qh = 22 + half
        for sub_w in range(2):
            vr = 18 + half * 2 + sub_w
            for pair in range(4):
                p = sub_w * 4 + pair
                k0 = p * 2
                a.v_bfe_u32(28, V(vr), IMM(pair * 8), IMM(4))
                a.v_bfe_u32(29, V(v_qh), IMM(k0 * 2), IMM(2))
                a.v_lshl_or_b32(28, V(29), IMM(4), V(28))
                a.v_add_nc_u32(28, 13, 28)
                a.v_bfe_u32(30, V(vr), IMM(pair * 8 + 4), IMM(4))
                a.v_bfe_u32(31, V(v_qh), IMM((k0 + 1) * 2), IMM(2))
                a.v_lshl_or_b32(30, V(31), IMM(4), V(30))
                a.v_add_nc_u32(30, 13, 30)
                a.v_cvt_f32_i32(28, V(28))
                a.v_cvt_f32_i32(30, V(30))
                a.v_cvt_pkrtz_f16_f32(28, V(28), 30)
                for t in range(8):
                    a.v_dot2c_f32_f16(10 + t, 24 + t * 8 + p, 28)
        v_sc = 24 + half
        for t in range(8):
            a.v_fmac_f32(2 + t, V(v_sc), 10 + t)
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm8_epilogue(a)
    return a.resolve()


def _emit_gemm4_dot2_prologue(a, s_wgx, s_wgy, v_m16, has_xsum=False):
    """Setup for 4-token-per-weight-load dot2 GEMM (loads all 32 FP16 elements in ONE 4x s_load_dwordx16 burst!).
    Grid: (Mp/32, B4/4, 1), Local: (32, 1, 1). SGPRS=11 (96: s0..s93)."""
    a.s_lshl_b32(92, s_wgx, IMM(7))             # s92 = wgid_x * 128
    a.v_lshlrev_b32(1, IMM(2), 0)               # v1  = lane * 4
    a.v_add_nc_u32(1, 92, 1)                    # v1  = m * 4
    a.v_lshlrev_b32(v_m16, IMM(2), 1)           # v_m16 = m * 16
    a.s_lshl_b32(92, s_wgy, IMM(2))             # s92 = t0 = wgid_y * 4
    a.s_mul_i32(93, 92, 9)
    a.s_add_u32(6, 6, 93); a.s_addc_u32(7, 7, IMM(0))
    a.s_mul_i32(93, 92, 10)
    a.s_add_u32(4, 4, 93); a.s_addc_u32(5, 5, IMM(0))
    a.s_mov_b32(16, IMM(0))
    for t in range(1, 4):
        a.s_add_u32(16 + t, 16 + t - 1, 10)
    if has_xsum:
        a.s_mov_b32(91, 11)                     # s91 = xsum row stride
        a.s_lshl_b32(93, 92, IMM(2))            # t0 * 4
        a.s_add_u32(88, 12, 93); a.s_addc_u32(89, 13, IMM(0))
        a.s_mov_b32(90, IMM(0))
    a.s_lshl_b32(11, 9, IMM(2))                 # s11 = Mp * 16
    a.s_mov_b32(12, IMM(0))                     # s12 = b = 0
    for t in range(4):
        a.v_mov_b32(2 + t, IMM(0))


def _emit_gemm4_dot2_load_x16(a):
    """Load ALL 16 FP16x2 dwords (all 32 elements = 64 B) for all 4 tokens in ONE burst, advance s[16..19] += 64."""
    for t in range(4):
        a.s_load_dwordx16(24 + t * 16, 4, 16 + t)
    for t in range(4):
        a.s_add_u32(16 + t, 16 + t, IMM(64))


def build_q4_k32_gemm4_dot2():
    """4-Token-Per-Weight-Load Q4_K dot2 GEMM (1 SMEM burst/block, zero xsum VALU, 24 VGPRs!).
    Grid: (Mp/32, B4/4, 1), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1: s[12:13]=X_xsum, s11=xsum_stride, s14=wgid_x, s15=wgid_y.
    VGPRS=2 (24: v0..v18), SGPRS=11 (96: s0..s93)."""
    a = Asm()
    _emit_gemm4_dot2_prologue(a, 14, 15, 16, has_xsum=True)    # v16 = m * 16

    a.label("blk_loop")
    _emit_gemm4_dot2_load_x16(a)
    a.global_load_dwordx4(10, 16, 0)            # v[10..13] = 32 x 4-bit nibbles
    a.global_load_dword(14, 1, 2)               # v14 = BF16 {+d, -m}
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_add_u32(2, 2, 9);  a.s_addc_u32(3, 3, IMM(0))
    a.s_waitcnt(0)
    a.v_and_b32(15, LIT, 14, lit=0xFFFF0000)    # v15 = -m_sub
    a.v_lshlrev_b32(14, IMM(16), 14)            # v14 = +d_sub
    for t in range(4):
        a.v_mov_b32(6 + t, IMM(0))              # v[6..9] = bacc[0..3]
    for sub_w in range(4):
        vr = 10 + sub_w
        for pair in range(4):
            p = sub_w * 4 + pair
            a.v_bfe_u32(17, V(vr), IMM(pair * 8), IMM(4))
            a.v_bfe_u32(18, V(vr), IMM(pair * 8 + 4), IMM(4))
            a.v_cvt_f32_u32(17, V(17))
            a.v_cvt_f32_u32(18, V(18))
            a.v_cvt_pkrtz_f16_f32(17, V(17), 18)
            for t in range(4):
                a.v_dot2c_f32_f16(6 + t, 24 + t * 16 + p, 17)
    a.s_load_dwordx4(24, 88, 90)                # s[24..27] = X_xsum[b, t0..t0+3]
    a.s_add_u32(90, 90, 91)
    for t in range(4):
        a.v_fmac_f32(2 + t, V(14), 6 + t)
    a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
    for t in range(4):
        a.v_fmac_f32(2 + t, 24 + t, 15)
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm4_epilogue(a)
    return a.resolve()


def build_iq4_xs_gemm4_dot2():
    """4-Token-Per-Weight-Load IQ4_XS dot2 GEMM (1 SMEM burst/block, 16-wide ds_bpermute, 40 VGPRs!).
    Grid: (Mp/32, B4/4, 1), Local: (32, 1, 1).
    USER_SGPR=14, TGID_X_EN=1, TGID_Y_EN=1: s[12:13]=lut_f32_va, s14=wgid_x, s15=wgid_y.
    VGPRS=4 (40: v0..v34), SGPRS=11 (96: s0..s93)."""
    a = Asm()
    a.v_and_b32(19, IMM(15), 0)
    a.v_lshlrev_b32(19, IMM(2), 19)
    a.global_load_dword(16, 19, 12)             # v16 = float(kvalues_iq4nl[lane & 15])
    _emit_gemm4_dot2_prologue(a, 14, 15, 17, has_xsum=False)   # v17 = m * 16
    a.s_waitcnt(0)

    a.label("blk_loop")
    _emit_gemm4_dot2_load_x16(a)
    a.global_load_dwordx4(10, 17, 0)            # v[10..13] = 32 x 4-bit nibbles
    a.s_add_u32(0, 0, 11); a.s_addc_u32(1, 1, IMM(0))
    a.s_and_b32(13, 12, IMM(1))
    a.s_cbranch_scc1("iq4_4_odd_skip")
    a.global_load_dword(14, 1, 2)
    a.s_add_u32(2, 2, 9); a.s_addc_u32(3, 3, IMM(0))
    a.label("iq4_4_odd_skip")
    a.s_waitcnt(0)
    a.s_cmp_eq_u32(13, IMM(0))
    a.s_cbranch_scc0("iq4_4_use_odd")
    a.v_and_b32(15, LIT, 14, lit=0xFFFF0000)    # v15 = dl_odd
    a.v_lshlrev_b32(14, IMM(16), 14)            # v14 = dl_even
    a.v_mov_b32(18, V(14))
    a.s_branch("iq4_4_sc_ready")
    a.label("iq4_4_use_odd")
    a.v_mov_b32(18, V(15))
    a.label("iq4_4_sc_ready")
    for t in range(4):
        a.v_mov_b32(6 + t, IMM(0))
    for half in range(2):
        for sub_w in range(2):
            vr = 10 + half * 2 + sub_w
            for nib in range(8):
                va = 19 + sub_w * 8 + nib
                if nib == 0:
                    a.v_lshlrev_b32(va, IMM(2), vr)
                    a.v_and_b32(va, IMM(60), va)
                elif nib == 7:
                    a.v_lshrrev_b32(va, IMM(28), vr)
                    a.v_lshlrev_b32(va, IMM(2), va)
                else:
                    a.v_lshrrev_b32(va, IMM(nib * 4 - 2), vr)
                    a.v_and_b32(va, IMM(60), va)
        for i in range(16):
            a.ds_bpermute_b32(19 + i, 19 + i, 16)
        a.s_waitcnt(waitcnt_imm(lgkmcnt=0))
        for p in range(8):
            a.v_cvt_pkrtz_f16_f32(19 + p, V(19 + p * 2), 19 + p * 2 + 1)
            for t in range(4):
                a.v_dot2c_f32_f16(6 + t, 24 + t * 16 + half * 8 + p, 19 + p)
    for t in range(4):
        a.v_fmac_f32(2 + t, V(18), 6 + t)
    a.s_add_u32(12, 12, IMM(1))
    a.s_cmp_lt_u32(12, 8)
    a.s_cbranch_scc1("blk_loop")

    _emit_gemm4_epilogue(a)
    return a.resolve()
