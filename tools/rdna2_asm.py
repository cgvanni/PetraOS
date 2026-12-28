#!/usr/bin/env python3
"""RDNA 2 (gfx1030) Wave32 Assembler & Bit-Exact Functional ISA Simulator.

Every instruction encoding is cross-checked against:
  1. Upstream LLVM 18.1.8 AMDGPU TableGen (VOP1/VOP2/VOPC/SOP/DS/FLAT/SMEM).
  2. Byte-for-byte reproduction of the existing bare-metal RX 6900 XT proven
     shaders in kernel/gpu/amdgpu_compute.c and apps/petrallm/petrallm_shaders.inl.
  3. Full Wave32 functional simulation against FP32 reference implementations.
"""
import os, re, sys

from rdna2.shaders_ops import (
    build_add_f32, build_add_rmsnorm_f32, build_argmax_p1_f32, build_argmax_p2_f32, build_flash_gqa_f32,
    build_gdn_conv_silu_f32, build_gdn_norm_gate_f32, build_gdn_step_f32, build_hc_collapse_f32,
    build_hc_combine_f32, build_hc_combine_rmsnorm_f32, build_hc_silu_scale_f32,
    build_qsa_flash_gqa_bf16_gate, build_qsa_flash_gqa_combine_gate, build_qsa_flash_gqa_split_bf16,
    build_qsa_qk_norm_rope_kv_bf16, build_rmsnorm_f32, build_rmsnorm_wg_f32, build_rope_neox_f32,
    build_splitk_add_rmsnorm_f32, build_splitk_hc_silu_scale_f32, build_splitk_reduce_bias_f32,
    build_splitk_reduce_f32, build_swiglu_f32)
from rdna2.shaders_gemv import (
    build_iq4_xs_gemm4, build_iq4_xs_gemm4_dot2, build_iq4_xs_gemm8_dot2, build_iq4_xs_gemv_x4,
    build_pack_f16_xsum_batch_f32, build_q4_0_gemm4, build_q4_0_gemv_x4, build_q4_k32_gemm4,
    build_q4_k32_gemm4_dot2, build_q4_k32_gemm8_dot2, build_q4_k32_gemv_x4, build_q5_k32_gemm4,
    build_q5_k32_gemm8_dot2, build_q5_k32_gemv_x4, build_q6_bf16_gemv_x4, build_q6_bf16_gemv_x4_argmax,
    build_q6_k32_gemm4, build_q6_k32_gemm8_dot2, build_q6_k32_gemv_x4, build_q8_0_gemm4, build_q8_0_gemm8_dot2,
    build_q8_0_gemv_x4, build_q8_bf16_gemm4, build_q8_bf16_gemv_x4, build_q8_bf16_gemv_x4_argmax)
from rdna2.shaders_batch import (
    build_add_bias_batch_f32, build_add_rmsnorm_batch_f32, build_argmax_pairs_f32,
    build_flash_gqa_batch_f32, build_iq4_xs_moe_gemv_x4, build_moe_reduce_f32, build_moe_topk_route_f32,
    build_q4_k32_moe_gemv_x4, build_rmsnorm_batch_f32, build_rope_neox_batch_f32)
from rdna2.shaders_qwen4_batch import (
    build_gdn_conv_silu_batch_f32, build_gdn_norm_gate_batch_f32, build_gdn_step_batch_f32,
    build_hc_collapse_batch_f32, build_hc_combine_batch_f32, build_hc_rmsnorm_batch_f32,
    build_hc_silu_scale_batch_f32, build_moe_gather_f32, build_moe_scatter_add_f32,
    build_qsa_flash_gqa_bf16_gate_batch, build_qsa_qk_norm_rope_kv_bf16_batch)
from rdna2.shaders_comp import (
    COMP_SHADER_SLOT_BYTES, COMP_SHADER_SPECS, build_wm_alpha_rect, build_wm_blit_rect,
    build_wm_capture_uv, build_wm_capture_y, build_wm_cursor_blend, build_wm_rounded_edge,
    build_wm_scale_blit, build_wm_shadow_rect, comp_shader_reg_usage)
from rdna2.tests import run_tests


# ----------------------------------------------------------------- C++ Shader Table Drift Check (--check)

PETRALLM_SHADERS = [
    ("k_gfx1030_q8_0_gemv_x4",           build_q8_0_gemv_x4),
    ("k_gfx1030_splitk_reduce_f32",      build_splitk_reduce_f32),
    ("k_gfx1030_swiglu_f32",             build_swiglu_f32),
    ("k_gfx1030_q4_0_gemv_x4",           build_q4_0_gemv_x4),
    ("k_gfx1030_add_f32",                build_add_f32),
    ("k_gfx1030_rmsnorm_f32",            build_rmsnorm_f32),
    ("k_gfx1030_add_rmsnorm_f32",        build_add_rmsnorm_f32),
    ("k_gfx1030_rope_neox_f32",          build_rope_neox_f32),
    ("k_gfx1030_flash_gqa_f32",          build_flash_gqa_f32),
    ("k_gfx1030_argmax_p1_f32",          build_argmax_p1_f32),
    ("k_gfx1030_argmax_p2_f32",          build_argmax_p2_f32),
    ("k_gfx1030_splitk_reduce_bias_f32", build_splitk_reduce_bias_f32),
    ("k_gfx1030_splitk_add_rmsnorm_f32", build_splitk_add_rmsnorm_f32),
    ("k_gfx1030_rmsnorm_wg_f32",         build_rmsnorm_wg_f32),
    ("k_gfx1030_q4_k32_gemv_x4",         build_q4_k32_gemv_x4),
    ("k_gfx1030_iq4_xs_gemv_x4",         build_iq4_xs_gemv_x4),
    ("k_gfx1030_gdn_conv_silu_f32",      build_gdn_conv_silu_f32),
    ("k_gfx1030_gdn_step_f32",           build_gdn_step_f32),
    ("k_gfx1030_gdn_norm_gate_f32",      build_gdn_norm_gate_f32),
    ("k_gfx1030_hc_silu_scale_f32",      build_hc_silu_scale_f32),
    ("k_gfx1030_hc_collapse_f32",        build_hc_collapse_f32),
    ("k_gfx1030_hc_combine_f32",         build_hc_combine_f32),
    ("k_gfx1030_q5_k32_gemv_x4",         build_q5_k32_gemv_x4),
    ("k_gfx1030_q6_k32_gemv_x4",         build_q6_k32_gemv_x4),
    ("k_gfx1030_moe_reduce_f32",         build_moe_reduce_f32),
    ("k_gfx1030_q8_bf16_gemv_x4",          build_q8_bf16_gemv_x4),
    ("k_gfx1030_q6_bf16_gemv_x4",          build_q6_bf16_gemv_x4),
    ("k_gfx1030_q8_bf16_gemv_x4_argmax",   build_q8_bf16_gemv_x4_argmax),
    ("k_gfx1030_q6_bf16_gemv_x4_argmax",   build_q6_bf16_gemv_x4_argmax),
    ("k_gfx1030_argmax_pairs_f32",         build_argmax_pairs_f32),
    ("k_gfx1030_hc_combine_rmsnorm_f32",   build_hc_combine_rmsnorm_f32),
    ("k_gfx1030_splitk_hc_silu_scale_f32", build_splitk_hc_silu_scale_f32),
    ("k_gfx1030_qsa_qk_norm_rope_kv_bf16", build_qsa_qk_norm_rope_kv_bf16),
    ("k_gfx1030_qsa_flash_gqa_bf16_gate",  build_qsa_flash_gqa_bf16_gate),
    ("k_gfx1030_qsa_flash_gqa_split_bf16", build_qsa_flash_gqa_split_bf16),
    ("k_gfx1030_qsa_flash_gqa_combine_gate", build_qsa_flash_gqa_combine_gate),
    ("k_gfx1030_moe_topk_route_f32",       build_moe_topk_route_f32),
    ("k_gfx1030_iq4_xs_moe_gemv_x4",       build_iq4_xs_moe_gemv_x4),
    ("k_gfx1030_q4_k32_moe_gemv_x4",       build_q4_k32_moe_gemv_x4),
    ("k_gfx1030_q8_0_gemm4",               build_q8_0_gemm4),
    ("k_gfx1030_q8_bf16_gemm4",            build_q8_bf16_gemm4),
    ("k_gfx1030_q4_0_gemm4",               build_q4_0_gemm4),
    ("k_gfx1030_q4_k32_gemm4",             build_q4_k32_gemm4),
    ("k_gfx1030_iq4_xs_gemm4",             build_iq4_xs_gemm4),
    ("k_gfx1030_q5_k32_gemm4",             build_q5_k32_gemm4),
    ("k_gfx1030_q6_k32_gemm4",             build_q6_k32_gemm4),
    ("k_gfx1030_rmsnorm_batch_f32",        build_rmsnorm_batch_f32),
    ("k_gfx1030_add_rmsnorm_batch_f32",    build_add_rmsnorm_batch_f32),
    ("k_gfx1030_add_bias_batch_f32",       build_add_bias_batch_f32),
    ("k_gfx1030_rope_neox_batch_f32",      build_rope_neox_batch_f32),
    ("k_gfx1030_flash_gqa_batch_f32",      build_flash_gqa_batch_f32),
    ("k_gfx1030_hc_rmsnorm_batch_f32",     build_hc_rmsnorm_batch_f32),
    ("k_gfx1030_hc_combine_batch_f32",     build_hc_combine_batch_f32),
    ("k_gfx1030_hc_silu_scale_batch_f32",  build_hc_silu_scale_batch_f32),
    ("k_gfx1030_hc_collapse_batch_f32",    build_hc_collapse_batch_f32),
    ("k_gfx1030_gdn_conv_silu_batch_f32",  build_gdn_conv_silu_batch_f32),
    ("k_gfx1030_gdn_step_batch_f32",       build_gdn_step_batch_f32),
    ("k_gfx1030_gdn_norm_gate_batch_f32",  build_gdn_norm_gate_batch_f32),
    ("k_gfx1030_qsa_qk_norm_rope_kv_bf16_batch", build_qsa_qk_norm_rope_kv_bf16_batch),
    ("k_gfx1030_qsa_flash_gqa_bf16_gate_batch",  build_qsa_flash_gqa_bf16_gate_batch),
    ("k_gfx1030_moe_gather_f32",           build_moe_gather_f32),
    ("k_gfx1030_moe_scatter_add_f32",      build_moe_scatter_add_f32),
    ("k_gfx1030_pack_f16_xsum_batch_f32",  build_pack_f16_xsum_batch_f32),
    ("k_gfx1030_q8_0_gemm8_dot2",          build_q8_0_gemm8_dot2),
    ("k_gfx1030_q4_k32_gemm8_dot2",        build_q4_k32_gemm8_dot2),
    ("k_gfx1030_iq4_xs_gemm8_dot2",        build_iq4_xs_gemm8_dot2),
    ("k_gfx1030_q5_k32_gemm8_dot2",        build_q5_k32_gemm8_dot2),
    ("k_gfx1030_q6_k32_gemm8_dot2",        build_q6_k32_gemm8_dot2),
    ("k_gfx1030_q4_k32_gemm4_dot2",        build_q4_k32_gemm4_dot2),
    ("k_gfx1030_iq4_xs_gemm4_dot2",        build_iq4_xs_gemm4_dot2),
]

COMP_SHADERS = [
    ("k_gfx1030_wm_blit_rect",             lambda: build_wm_blit_rect("gfx10")),
    ("k_gfx1030_wm_shadow_rect",           lambda: build_wm_shadow_rect("gfx10")),
    ("k_gfx1030_wm_rounded_edge",          lambda: build_wm_rounded_edge("gfx10")),
    ("k_gfx1030_wm_alpha_rect",            lambda: build_wm_alpha_rect("gfx10")),
    ("k_gfx1030_wm_cursor_blend",          lambda: build_wm_cursor_blend("gfx10")),
    ("k_gfx1030_wm_capture_y",             lambda: build_wm_capture_y("gfx10")),
    ("k_gfx1030_wm_capture_uv",            lambda: build_wm_capture_uv("gfx10")),
    ("k_gfx1030_wm_scale_blit",            lambda: build_wm_scale_blit("gfx10")),
    ("k_gfx1103_wm_blit_rect",             lambda: build_wm_blit_rect("gfx11")),
    ("k_gfx1103_wm_shadow_rect",           lambda: build_wm_shadow_rect("gfx11")),
    ("k_gfx1103_wm_rounded_edge",          lambda: build_wm_rounded_edge("gfx11")),
    ("k_gfx1103_wm_alpha_rect",            lambda: build_wm_alpha_rect("gfx11")),
    ("k_gfx1103_wm_cursor_blend",          lambda: build_wm_cursor_blend("gfx11")),
    ("k_gfx1103_wm_capture_y",             lambda: build_wm_capture_y("gfx11")),
    ("k_gfx1103_wm_capture_uv",            lambda: build_wm_capture_uv("gfx11")),
    ("k_gfx1103_wm_scale_blit",            lambda: build_wm_scale_blit("gfx11")),
]

def parse_petrallm_shaders(cpp_path):
    with open(cpp_path, "r", encoding="utf-8") as f:
        text = f.read()
    pattern = re.compile(
        r"static\s+const\s+(?:uint32_t|u32)\s+(k_gfx(?:1030|1103)_[A-Za-z0-9_]+)\s*\[\s*\]\s*=\s*\{(.*?)\};",
        re.DOTALL,
    )
    comment_re = re.compile(r"/\*.*?\*/|//[^\n]*", re.DOTALL)
    hex_re = re.compile(r"0x([0-9A-Fa-f]+)u?\b")
    parsed = {}
    for m in pattern.finditer(text):
        name = m.group(1)
        body = comment_re.sub(" ", m.group(2))
        parsed[name] = [int(h, 16) for h in hex_re.findall(body)]
    return parsed

def check_shader_file(file_path, shader_list):
    if not os.path.isfile(file_path):
        print(f"ERROR: cannot find {file_path}", file=sys.stderr)
        return 0, 1, 0
    cpp_shaders = parse_petrallm_shaders(file_path)
    known_names = set()
    passed = 0
    failures = 0
    for name, builder in shader_list:
        known_names.add(name)
        exp = builder()
        got = cpp_shaders.get(name)
        if got is None:
            print(f"MISMATCH  {name}: missing in {file_path}")
            failures += 1
            continue
        if got == exp:
            print(f"PASS      {name} ({len(exp)} dw)")
            passed += 1
            continue
        failures += 1
        first_diff = None
        for idx in range(min(len(got), len(exp))):
            if got[idx] != exp[idx]:
                first_diff = (idx, got[idx], exp[idx])
                break
        if first_diff is not None:
            idx, gv, ev = first_diff
            print(
                f"MISMATCH  {name}: len cpp={len(got)} asm={len(exp)}; "
                f"first diff at dw[{idx}]: cpp=0x{gv:08X} asm=0x{ev:08X}"
            )
        else:
            print(f"MISMATCH  {name}: length mismatch cpp={len(got)} asm={len(exp)}")

    untracked = [n for n in cpp_shaders if n not in known_names]
    for name in untracked:
        print(
            f"UNTRACKED {name} ({len(cpp_shaders[name])} dw): "
            f"present in {file_path} but not generated by rdna2_asm.py"
        )
        failures += 1
    return passed, failures, len(untracked)

def check_comp_defines(comp_path):
    with open(comp_path, "r", encoding="utf-8") as f:
        text = f.read()
    def_re = re.compile(r"#define\s+(COMP_SHADER_[A-Z0-9_]+)\s+(0x[0-9A-Fa-f]+|\d+)[uUlL]*\b")
    got = {m.group(1): int(m.group(2), 0) for m in def_re.finditer(text)}
    expected = {
        "COMP_SHADER_SLOT_BYTES": COMP_SHADER_SLOT_BYTES,
        "COMP_SHADER_TOTAL_BYTES": len(COMP_SHADER_SPECS) * COMP_SHADER_SLOT_BYTES,
    }
    for _cname, tag, builder, usgpr, slot_off in COMP_SHADER_SPECS:
        words = builder()
        vgprs, sgprs, _mv, _ms = comp_shader_reg_usage(words, usgpr)
        expected[f"COMP_SHADER_{tag}_DW"] = len(words)
        expected[f"COMP_SHADER_{tag}_VGPRS"] = vgprs
        expected[f"COMP_SHADER_{tag}_SGPRS"] = sgprs
        expected[f"COMP_SHADER_{tag}_USER_SGPRS"] = usgpr
        expected[f"COMP_SHADER_{tag}_OFF"] = slot_off
    failures = 0
    for k, ev in expected.items():
        gv = got.get(k)
        if gv != ev:
            print(f"MISMATCH  {k}: header={gv} asm={ev}")
            failures += 1
    return failures

def check_petrallm_shaders(cpp_path=None):
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if cpp_path is None:
        cpp_path = os.path.join(repo_root, "apps", "petrallm", "petrallm_shaders.inl")
    p1, f1, u1 = check_shader_file(cpp_path, PETRALLM_SHADERS)
    comp_path = os.path.join(repo_root, "kernel", "gpu", "amdgpu_comp_shader.h")
    p2, f2, u2 = check_shader_file(comp_path, COMP_SHADERS)
    f3 = check_comp_defines(comp_path)
    total = len(PETRALLM_SHADERS) + len(COMP_SHADERS)
    print(
        f"\nrdna2_asm --check: {p1 + p2}/{total} PASS "
        f"({f1 + f2 + f3} failures, {u1 + u2} untracked)"
    )
    return 0 if (f1 + f2 + f3) == 0 else 1

def cpp_array_text(name, words, ctype="uint32_t"):
    lines = [f"static const {ctype} {name}[] = {{ /* {len(words)} dw */"]
    for i in range(0, len(words), 8):
        lines.append("    " + ", ".join(f"0x{w:08X}u" for w in words[i:i+8]) + ",")
    lines.append("};")
    return lines

def write_comp_shaders(out_path=None):
    if out_path is None:
        repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        out_path = os.path.join(repo_root, "kernel", "gpu", "amdgpu_comp_shader.h")
    total_bytes = len(COMP_SHADER_SPECS) * COMP_SHADER_SLOT_BYTES
    lines = [
        "/* amdgpu_comp_shader.h -- GFX10.3 (RDNA 2) & GFX11 (RDNA 3) Wave32 GPU compositor shaders.",
        " * Generated by tools/rdna2_asm.py --write-comp (verified by --check).",
        " */",
        "#pragma once",
        "",
        f"#define COMP_SHADER_SLOT_BYTES             0x{COMP_SHADER_SLOT_BYTES:04X}u",
        f"#define COMP_SHADER_TOTAL_BYTES            0x{total_bytes:04X}u",
        "",
    ]
    for cname, tag, builder, usgpr, slot_off in COMP_SHADER_SPECS:
        words10 = builder("gfx10")
        words11 = builder("gfx11")
        if len(words10) * 4 > COMP_SHADER_SLOT_BYTES:
            raise ValueError(f"{cname}: {len(words10) * 4} B exceeds slot size {COMP_SHADER_SLOT_BYTES} B")
        if len(words11) != len(words10):
            raise ValueError(f"{cname}: gfx11 len {len(words11)} != gfx10 len {len(words10)}")
        vgprs, sgprs, max_v, max_s = comp_shader_reg_usage(words10, usgpr, arch="gfx10")
        vgprs11, sgprs11, _, _ = comp_shader_reg_usage(words11, usgpr, arch="gfx11")
        if (vgprs11, sgprs11) != (vgprs, sgprs):
            raise ValueError(f"{cname}: gfx11 regs {(vgprs11, sgprs11)} != gfx10 regs {(vgprs, sgprs)}")
        cname11 = cname.replace("k_gfx1030_", "k_gfx1103_", 1)
        lines.append(f"#define COMP_SHADER_{tag}_DW         {len(words10)}u")
        lines.append(f"#define COMP_SHADER_{tag}_VGPRS      {vgprs}u  /* v0..v{max_v} */")
        lines.append(f"#define COMP_SHADER_{tag}_SGPRS      {sgprs}u  /* s0..s{max_s} */")
        lines.append(f"#define COMP_SHADER_{tag}_USER_SGPRS {usgpr}u")
        lines.append(f"#define COMP_SHADER_{tag}_OFF        0x{slot_off:04X}ull")
        lines.extend(cpp_array_text(cname, words10, ctype="u32"))
        lines.extend(cpp_array_text(cname11, words11, ctype="u32"))
        lines.append(
            f"typedef char comp_shader_{tag.lower()}_size_assert["
            f"(sizeof({cname}) == COMP_SHADER_{tag}_DW * 4u && "
            f"sizeof({cname11}) == COMP_SHADER_{tag}_DW * 4u && "
            f"sizeof({cname}) <= COMP_SHADER_SLOT_BYTES) ? 1 : -1];"
        )
        lines.append("")
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print(f"rdna2_asm --write-comp: wrote {len(COMP_SHADER_SPECS) * 2} arrays (gfx1030 + gfx1103) to {out_path}")
    return 0

def write_petrallm_shaders(cpp_path=None):
    """Replace every k_gfx1030_* array listed in PETRALLM_SHADERS in apps/petrallm/petrallm_shaders.inl with the
    assembler output (line endings of the file are kept)."""
    if cpp_path is None:
        repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        cpp_path = os.path.join(repo_root, "apps", "petrallm", "petrallm_shaders.inl")
    with open(cpp_path, "r", encoding="utf-8", newline="") as f:
        text = f.read()
    nl = "\r\n" if "\r\n" in text else "\n"
    changed = 0
    for name, builder in PETRALLM_SHADERS:
        pat = re.compile(r"static\s+const\s+uint32_t\s+" + re.escape(name) + r"\s*\[\s*\]\s*=\s*\{.*?\};", re.DOTALL)
        m = pat.search(text)
        if m is None:
            print(f"MISSING   {name}: not found in {cpp_path}", file=sys.stderr)
            return 1
        new = nl.join(cpp_array_text(name, builder()))
        if m.group(0) != new:
            text = text[:m.start()] + new + text[m.end():]
            changed += 1
    with open(cpp_path, "w", encoding="utf-8", newline="") as f:
        f.write(text)
    print(f"rdna2_asm --write: {changed} of {len(PETRALLM_SHADERS)} arrays rewritten in {cpp_path}")
    return 0

if __name__ == "__main__":
    if "--check" in sys.argv[1:]:
        sys.exit(check_petrallm_shaders())
    if "--write" in sys.argv[1:]:
        sys.exit(write_petrallm_shaders())
    if "--write-comp" in sys.argv[1:]:
        sys.exit(write_comp_shaders())
    try:
        run_tests()
    except AssertionError as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
    sys.exit(0)
