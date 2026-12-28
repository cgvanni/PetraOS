"""Generates build/vpx_gen/{vpx_config.h,vpx_config.c,vpx_config.asm,vpx_version.h,*_rtcd.h}
and resolves libvpx VP9 encoder/decoder sources from third_party/libvpx/*.mk without Perl/bash."""
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VPX_DIR = os.path.join(ROOT, "third_party", "libvpx")
GEN_DIR = os.path.join(ROOT, "build", "vpx_gen")

VPX_MK_MODULES = [
    ("vpx",       "vpx_codec.mk",   "API_SRCS"),
    ("vpx_mem",   "vpx_mem.mk",     "MEM_SRCS"),
    ("vpx_ports", "vpx_ports.mk",   "PORTS_SRCS"),
    ("vpx_scale", "vpx_scale.mk",   "SCALE_SRCS"),
    ("vpx_util",  "vpx_util.mk",    "UTIL_SRCS"),
    ("vpx_dsp",   "vpx_dsp.mk",     "DSP_SRCS"),
    ("vp9",       "vp9_common.mk",  "VP9_COMMON_SRCS"),
    ("vp9",       "vp9cx.mk",       "VP9_CX_SRCS"),
    ("vp9",       "vp9dx.mk",       "VP9_DX_SRCS"),
]

X86_ARCHS = ("mmx", "sse", "sse2", "ssse3", "sse4_1", "avx", "avx2")


def make_config(use_simd):
    s = 1 if use_simd else 0
    return {
        "ARCH_ARM": 0,
        "ARCH_MIPS": 0,
        "ARCH_X86": 0,
        "ARCH_X86_64": 1,
        "ARCH_PPC": 0,
        "ARCH_LOONGARCH": 0,
        "HAVE_NEON": 0,
        "HAVE_NEON_ASM": 0,
        "HAVE_NEON_DOTPROD": 0,
        "HAVE_NEON_I8MM": 0,
        "HAVE_SVE": 0,
        "HAVE_SVE2": 0,
        "HAVE_MIPS32": 0,
        "HAVE_DSPR2": 0,
        "HAVE_MSA": 0,
        "HAVE_MIPS64": 0,
        "HAVE_MMX": s,
        "HAVE_SSE": s,
        "HAVE_SSE2": s,
        "HAVE_SSE3": s,
        "HAVE_SSSE3": s,
        "HAVE_SSE4_1": s,
        "HAVE_AVX": s,
        "HAVE_AVX2": s,
        "HAVE_AVX512": 0,
        "HAVE_X86_ASM": s,
        "HAVE_VSX": 0,
        "HAVE_MMI": 0,
        "HAVE_LSX": 0,
        "HAVE_LASX": 0,
        "HAVE_VPX_PORTS": 1,
        "HAVE_PTHREAD_H": 0,
        "HAVE_UNISTD_H": 0,
        "CONFIG_DEPENDENCY_TRACKING": 0,
        "CONFIG_EXTERNAL_BUILD": 1,
        "CONFIG_INSTALL_DOCS": 0,
        "CONFIG_INSTALL_BINS": 0,
        "CONFIG_INSTALL_LIBS": 1,
        "CONFIG_INSTALL_SRCS": 0,
        "CONFIG_DEBUG": 0,
        "CONFIG_GPROF": 0,
        "CONFIG_GCOV": 0,
        "CONFIG_RVCT": 0,
        "CONFIG_GCC": 0,
        "CONFIG_MSVS": 1,
        "CONFIG_PIC": 0,
        "CONFIG_BIG_ENDIAN": 0,
        "CONFIG_CODEC_SRCS": 0,
        "CONFIG_DEBUG_LIBS": 0,
        "CONFIG_DEQUANT_TOKENS": 0,
        "CONFIG_DC_RECON": 0,
        "CONFIG_RUNTIME_CPU_DETECT": s,
        "CONFIG_POSTPROC": 0,
        "CONFIG_VP9_POSTPROC": 0,
        "CONFIG_MULTITHREAD": 1,
        "CONFIG_INTERNAL_STATS": 0,
        "CONFIG_VP8_ENCODER": 0,
        "CONFIG_VP8_DECODER": 0,
        "CONFIG_VP9_ENCODER": 1,
        "CONFIG_VP9_DECODER": 1,
        "CONFIG_VP8": 0,
        "CONFIG_VP9": 1,
        "CONFIG_ENCODERS": 1,
        "CONFIG_DECODERS": 1,
        "CONFIG_STATIC_MSVCRT": 0,
        "CONFIG_SPATIAL_RESAMPLING": 1,
        "CONFIG_REALTIME_ONLY": 0,
        "CONFIG_ONTHEFLY_BITPACKING": 0,
        "CONFIG_ERROR_CONCEALMENT": 0,
        "CONFIG_SHARED": 0,
        "CONFIG_STATIC": 1,
        "CONFIG_SMALL": 0,
        "CONFIG_POSTPROC_VISUALIZER": 0,
        "CONFIG_OS_SUPPORT": 1,
        "CONFIG_UNIT_TESTS": 0,
        "CONFIG_WEBM_IO": 0,
        "CONFIG_LIBYUV": 0,
        "CONFIG_DECODE_PERF_TESTS": 0,
        "CONFIG_ENCODE_PERF_TESTS": 0,
        "CONFIG_MULTI_RES_ENCODING": 0,
        "CONFIG_TEMPORAL_DENOISING": 0,
        "CONFIG_VP9_TEMPORAL_DENOISING": 0,
        "CONFIG_COEFFICIENT_RANGE_CHECKING": 0,
        "CONFIG_VP9_HIGHBITDEPTH": 0,
        "CONFIG_BETTER_HW_COMPATIBILITY": 0,
        "CONFIG_EXPERIMENTAL": 0,
        "CONFIG_SIZE_LIMIT": 1,
        "CONFIG_ALWAYS_ADJUST_BPM": 0,
        "CONFIG_BITSTREAM_DEBUG": 0,
        "CONFIG_MISMATCH_DEBUG": 0,
        "CONFIG_FP_MB_STATS": 0,
        "CONFIG_EMULATE_HARDWARE": 0,
        "CONFIG_NON_GREEDY_MV": 0,
        "CONFIG_RATE_CTRL": 0,
        "CONFIG_COLLECT_COMPONENT_TIMING": 0,
        # Extra makefile-only aliases
        "VPX_ARCH_X86": 0,
        "VPX_ARCH_X86_64": 1,
        "VPX_ARCH_ARM": 0,
        "VPX_ARCH_AARCH64": 0,
        "VPX_ARCH_PPC": 0,
        "VPX_ARCH_MIPS": 0,
        "VPX_ARCH_LOONGARCH": 0,
    }


def _write_if_changed(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8", newline="") as f:
            if f.read() == text:
                return
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def _eval_rtcd_cond(expr, cfg):
    # Handle ||-separated vpx_config("KEY") eq/ne "yes" clauses
    for part in expr.split("||"):
        part = part.strip()
        m = re.match(r'^vpx_config\("([^"]+)"\)\s*(eq|ne)\s*"yes"$', part)
        if not m:
            raise ValueError(f"vpx_gen: unsupported rtcd condition: {expr!r}")
        key, op = m.group(1), m.group(2)
        val = bool(cfg.get(key, 0))
        ok = val if op == "eq" else (not val)
        if ok:
            return True
    return False


def _generate_rtcd_header(defs_path, sym, cfg, use_simd):
    enabled = set(X86_ARCHS) if use_simd else set()
    x64_vars = {
        "$mmx_x86_64": "mmx",
        "$sse2_x86_64": "sse2",
        "$ssse3_x86_64": "ssse3",
        "$avx_x86_64": "avx",
        "$avx2_x86_64": "avx2",
        "$avx512_x86_64": "avx512",
        "$sse2_asm": "sse2",
        "$ssse3_asm": "ssse3",
        "$avx2_asm": "avx2",
        "$sse2_x86_64_asm": "sse2",
        "$ssse3_x86_64_asm": "ssse3",
    }

    with open(defs_path, "r", encoding="utf-8") as f:
        lines = f.readlines()

    fwd_decls = []
    funcs = {}       # name -> (ret, args)
    func_order = []
    specs = {}       # name -> set of archs
    in_eof = False
    cond_stack = []  # list of [active_branch, had_true_branch]

    for raw in lines:
        if in_eof:
            if raw.strip() == "EOF":
                in_eof = False
            else:
                fwd_decls.append(raw.rstrip("\r\n"))
            continue
        if "print <<EOF" in raw:
            in_eof = True
            continue

        s = raw.strip()
        if not s or s.startswith("#"):
            continue
        # Strip inline # comments outside quotes
        if "#" in s and not s.startswith("add_proto"):
            s = s.split("#", 1)[0].strip()

        # Skip boilerplate Perl arch variable setup
        if s.startswith("sub ") or s.startswith("forward_decls") or s == "1;":
            continue
        if s.startswith("$mmx_x86_64") or "$opts{arch}" in s or re.match(r'^\$[a-z0-9_]+_x86_64\s*=', s):
            if s.endswith("{"):
                cond_stack.append([False, True])
            continue
        if s.startswith("}"):
            if "else" in s and "{" in s:
                if cond_stack:
                    parent = all(c[0] for c in cond_stack[:-1])
                    cond_stack[-1][0] = parent and (not cond_stack[-1][1])
                    cond_stack[-1][1] = True
            else:
                if cond_stack:
                    cond_stack.pop()
            continue
        m_if = re.match(r'^if\s*\((.+)\)\s*\{$', s)
        if m_if:
            parent = all(c[0] for c in cond_stack)
            val = _eval_rtcd_cond(m_if.group(1), cfg) if parent else False
            cond_stack.append([parent and val, val])
            continue

        if not all(c[0] for c in cond_stack):
            continue

        # Ignore neon/mips/loongarch alias assignments
        if s.startswith("$"):
            continue

        m_proto = re.match(r'^add_proto\s+qw/([^/]+)\/,\s*"([^"]*)"\s*;$', s)
        if m_proto:
            parts = m_proto.group(1).split()
            fn = parts[-1]
            rtyp = " ".join(parts[:-1])
            args = m_proto.group(2)
            if fn not in funcs:
                func_order.append(fn)
            funcs[fn] = (rtyp, args)
            specs.setdefault(fn, set())
            continue

        m_proto3 = re.match(r'^add_proto\s+qw/([^/]+)\/,\s*"([^"]+)"\s*,\s*"([^"]*)"\s*;$', s)
        if m_proto3:
            rtyp = m_proto3.group(1).strip()
            fn = m_proto3.group(2).strip()
            args = m_proto3.group(3)
            if fn not in funcs:
                func_order.append(fn)
            funcs[fn] = (rtyp, args)
            specs.setdefault(fn, set())
            continue

        m_spec = re.match(r'^specialize\s+qw/([^/]+)\/\s*;$', s)
        if m_spec:
            toks = m_spec.group(1).split()
            fn = toks[0]
            s_set = specs.setdefault(fn, set())
            for tok in toks[1:]:
                tok = x64_vars.get(tok, tok)
                if tok in enabled:
                    s_set.add(tok)
            continue

        m_spec2 = re.match(r'^specialize\s+qw/([^/]+)\/,\s*(.+);$', s)
        if m_spec2:
            parts = m_spec2.group(1).split()
            fn = parts[0]
            s_set = specs.setdefault(fn, set())
            for tok in parts[1:]:
                tok = x64_vars.get(tok, tok)
                if tok in enabled:
                    s_set.add(tok)
            rest = m_spec2.group(2)
            for tok in re.findall(r'\$[a-z0-9_]+|[a-z0-9_]+', rest):
                tok = x64_vars.get(tok, tok)
                if tok in enabled:
                    s_set.add(tok)
            continue

    guard = sym.upper() + "_H_"
    out = [
        "/* Generated by tools/vpx_gen.py from third_party/libvpx. Do not edit. */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        "#ifdef RTCD_C",
        "#define RTCD_EXTERN",
        "#else",
        "#define RTCD_EXTERN extern",
        "#endif",
        "",
    ]
    out += fwd_decls
    out += ["", "#ifdef __cplusplus", 'extern "C" {', "#endif", ""]

    # Determine which functions need runtime indirection (have >= 1 enabled SIMD specialization
    # beyond the baseline SSE2 guaranteed on x86-64, or any enabled specialization when runtime detect is on).
    indirect = {}
    default_fn = {}
    for fn in func_order:
        rtyp, args = funcs[fn]
        avail = [a for a in X86_ARCHS if a in specs.get(fn, ())]
        out.append(f"{rtyp} {fn}_c({args});")
        for a in avail:
            out.append(f"{rtyp} {fn}_{a}({args});")
        # Baseline on x86-64 with SIMD: SSE2/SSE/MMX are always present, so default can be highest <= sse2
        base_arch = "c"
        if use_simd:
            for a in ("mmx", "sse", "sse2"):
                if a in avail:
                    base_arch = a
        higher = [a for a in avail if a in ("ssse3", "sse4_1", "avx", "avx2")]
        default_fn[fn] = f"{fn}_{base_arch}"
        if higher:
            indirect[fn] = higher
            out.append(f"RTCD_EXTERN {rtyp} (*{fn})({args});")
        else:
            out.append(f"#define {fn} {default_fn[fn]}")
        out.append("")

    out += [f"void {sym}(void);", "", "#ifdef RTCD_C"]
    if use_simd:
        out += ['#include "vpx_ports/x86.h"']
    out += ["static void setup_rtcd_internal(void)", "{"]
    if use_simd:
        out += ["    int flags = x86_simd_caps();", "    (void)flags;", ""]
    for fn in func_order:
        if fn not in indirect:
            continue
        out.append(f"    {fn} = {default_fn[fn]};")
        for a in indirect[fn]:
            out.append(f"    if (flags & HAS_{a.upper()}) {fn} = {fn}_{a};")
    out += [
        "}",
        "#endif",
        "",
        "#ifdef __cplusplus",
        "}  /* extern \"C\" */",
        "#endif",
        "",
        f"#endif  /* {guard} */",
        "",
    ]
    return "\n".join(out)


def _eval_mk_expr(expr, cfg):
    expr = expr.strip()
    if expr == "yes":
        return True
    if expr == "no" or expr == "":
        return False
    m_or = re.match(r'^\$\(or\s+(.+)\)$', expr)
    if m_or:
        return any(_eval_mk_expr(p, cfg) for p in m_or.group(1).split(","))
    m_var = re.match(r'^\$\(([A-Za-z0-9_]+)\)$', expr)
    if m_var:
        return bool(cfg.get(m_var.group(1), 0))
    return False


def _eval_mk_if(kind, arg, cfg):
    # Parse ifeq/ifneq (a,b) splitting on the top-level comma (handling nested $(filter yes,...))
    arg = arg.strip()
    if not (arg.startswith("(") and arg.endswith(")")):
        return False
    inner = arg[1:-1]
    depth = 0
    split_at = -1
    for i, ch in enumerate(inner):
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        elif ch == "," and depth == 0:
            split_at = i
            break
    if split_at < 0:
        return False
    lhs, rhs = inner[:split_at].strip(), inner[split_at + 1:].strip()

    def expand(s):
        def rep(mm):
            return "yes" if cfg.get(mm.group(1), 0) else ""
        mf = re.match(r'^\$\(filter\s+yes,\s*(.+)\)$', s)
        if mf:
            body = re.sub(r'\$\(([A-Za-z0-9_]+)\)', rep, mf.group(1))
            return "yes" if "yes" in body.split() else ""
        return re.sub(r'\$\(([A-Za-z0-9_]+)\)', rep, s)

    eq = (expand(lhs) == expand(rhs))
    return eq if kind == "ifeq" else (not eq)


def _parse_mk_sources(subdir, mk_name, var_prefix, cfg):
    mk_path = os.path.join(VPX_DIR, subdir, mk_name)
    with open(mk_path, "r", encoding="utf-8") as f:
        lines = f.readlines()

    added = []
    removed = set()
    cond_stack = []

    for raw in lines:
        s = raw.split("#", 1)[0].strip()
        if not s:
            continue
        if s.startswith("ifeq "):
            parent = all(c[0] for c in cond_stack)
            v = _eval_mk_if("ifeq", s[5:], cfg) if parent else False
            cond_stack.append([parent and v, v])
            continue
        if s.startswith("ifneq "):
            parent = all(c[0] for c in cond_stack)
            v = _eval_mk_if("ifneq", s[6:], cfg) if parent else False
            cond_stack.append([parent and v, v])
            continue
        if s == "else":
            if cond_stack:
                parent = all(c[0] for c in cond_stack[:-1])
                cond_stack[-1][0] = parent and (not cond_stack[-1][1])
                cond_stack[-1][1] = True
            continue
        if s == "endif":
            if cond_stack:
                cond_stack.pop()
            continue

        if not all(c[0] for c in cond_stack):
            continue

        m = re.match(r'^([A-Za-z0-9_]+)-(.+?)\s*\+=\s*(.+)$', s)
        if not m:
            continue
        vname, cond_expr, rhs = m.group(1), m.group(2).strip(), m.group(3).strip()
        if not _eval_mk_expr(cond_expr, cfg):
            continue
        for tok in rhs.split():
            if "$(" in tok:
                continue
            rel = (subdir + "/" + tok).replace("\\", "/")
            if vname == var_prefix:
                added.append(rel)
            elif vname == var_prefix + "_REMOVE":
                removed.add(rel)

    return [p for p in added if p not in removed]


def generate(use_simd):
    """Write build/vpx_gen headers and return (c_base, c_avx, c_avx2, asm_files) relative to third_party/."""
    if not os.path.isdir(VPX_DIR):
        return [], [], [], []
    cfg = make_config(use_simd)

    # 1. vpx_config.h
    h_lines = [
        "/* Generated by tools/vpx_gen.py. Do not edit. */",
        "#ifndef VPX_CONFIG_H",
        "#define VPX_CONFIG_H",
        "#define RESTRICT",
        "#define INLINE __inline",
        "#define DECODE_WIDTH_LIMIT 8192",
        "#define DECODE_HEIGHT_LIMIT 8192",
        "#define VPX_ARCH_ARM 0",
        "#define VPX_ARCH_AARCH64 0",
        "#define VPX_ARCH_MIPS 0",
        "#define VPX_ARCH_X86 0",
        "#define VPX_ARCH_X86_64 1",
        "#define VPX_ARCH_PPC 0",
        "#define VPX_ARCH_LOONGARCH 0",
    ]
    for k, v in cfg.items():
        if k.startswith("VPX_ARCH_"):
            continue
        h_lines.append(f"#define {k} {v}")
    h_lines += ["#endif /* VPX_CONFIG_H */", ""]
    _write_if_changed(os.path.join(GEN_DIR, "vpx_config.h"), "\n".join(h_lines))

    # 2. vpx_config.c
    c_text = (
        "/* Generated by tools/vpx_gen.py. Do not edit. */\n"
        '#include "vpx/vpx_codec.h"\n'
        'static const char *const cfg = "--target=x86_64-win64-vs --disable-vp8 --enable-vp9";\n'
        "const char *vpx_codec_build_config(void) { return cfg; }\n"
    )
    _write_if_changed(os.path.join(GEN_DIR, "vpx_config.c"), c_text)

    # 3. vpx_config.asm
    asm_lines = ["; Generated by tools/vpx_gen.py. Do not edit."]
    for k, v in cfg.items():
        asm_lines.append(f"%define {k} {v}")
    asm_lines.append("")
    _write_if_changed(os.path.join(GEN_DIR, "vpx_config.asm"), "\n".join(asm_lines))

    # 4. vpx_version.h
    ver_text = (
        "/* Generated by tools/vpx_gen.py. Do not edit. */\n"
        "#define VERSION_MAJOR 1\n"
        "#define VERSION_MINOR 17\n"
        "#define VERSION_PATCH 0\n"
        '#define VERSION_EXTRA ""\n'
        "#define VERSION_PACKED ((VERSION_MAJOR<<16)|(VERSION_MINOR<<8)|(VERSION_PATCH))\n"
        '#define VERSION_STRING_NOSP "v1.17.0"\n'
        '#define VERSION_STRING " v1.17.0"\n'
    )
    _write_if_changed(os.path.join(GEN_DIR, "vpx_version.h"), ver_text)

    # 5. RTCD headers
    for defs_rel, sym, out_name in (
        ("vp9/common/vp9_rtcd_defs.pl", "vp9_rtcd", "vp9_rtcd.h"),
        ("vpx_dsp/vpx_dsp_rtcd_defs.pl", "vpx_dsp_rtcd", "vpx_dsp_rtcd.h"),
        ("vpx_scale/vpx_scale_rtcd.pl", "vpx_scale_rtcd", "vpx_scale_rtcd.h"),
    ):
        txt = _generate_rtcd_header(os.path.join(VPX_DIR, defs_rel), sym, cfg, use_simd)
        _write_if_changed(os.path.join(GEN_DIR, out_name), txt)

    # 6. Collect .c and .asm sources from upstream .mk files
    seen = set()
    c_base, c_avx, c_avx2, asm_files = [], [], [], []
    for subdir, mk_name, var_prefix in VPX_MK_MODULES:
        for rel in _parse_mk_sources(subdir, mk_name, var_prefix, cfg):
            full = os.path.join(VPX_DIR, rel)
            if not os.path.isfile(full) or rel in seen:
                continue
            seen.add(rel)
            tp_rel = "libvpx/" + rel
            if rel.endswith(".c"):
                if "_avx2" in rel:
                    c_avx2.append(tp_rel)
                elif "_avx." in rel or "_avx_" in rel:
                    c_avx.append(tp_rel)
                else:
                    c_base.append(tp_rel)
            elif rel.endswith(".asm") and use_simd:
                if os.path.basename(rel) == "x86_abi_support.asm":
                    continue  # header-only include file, not assembled standalone
                asm_files.append(tp_rel)

    return c_base, c_avx, c_avx2, asm_files


if __name__ == "__main__":
    cb, ca, ca2, af = generate(use_simd=True)
    print(f"vpx_gen OK: {len(cb)} base .c, {len(ca)} avx .c, {len(ca2)} avx2 .c, {len(af)} .asm")
