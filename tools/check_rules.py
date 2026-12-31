#!/usr/bin/env python3
"""Static source checks run during builds, 'petra check', and tests/suite/test.py.

Checks enforced:
  1. New raw Windows status/error numbers must not appear outside the shared
     constants headers (kernel/core/win_const.h, user/ntdll/ntdll_int.h):
       - raw non-zero literals (including multi-line calls, numeric expressions,
         and ternary result branches) passed to Win32/ntdll/Winsock
         error-reporting helpers
       - raw NTSTATUS / HRESULT hex literals (case-insensitive, with optional
         64-bit sign-extension prefix 0xFFFFFFFF; use '/* not-status: <reason> */'
         on a line whose hex literal is not a Windows status, such as WM_KEYUP
         lParam bits or a CPUID leaf test)
       - kernel or user/ #define of a Windows error/status name (ERROR_*,
         STATUS_*, WSA*, DIERR_*, HRESULT_*, SEC_E_*, CRYPT_E_*, STG_E_*,
         CO_E_*, CLASS_E_*, DISP_E_*, AUDCLNT_E_*, XAUDIO2_E_*, MMSYSERR_*,
         WAVERR_*, JOYERR_*, MIDIERR_*, MIXERR_*, TIMERR_*, etc.; honours
         '/* not-status: <reason> */' for hardware register defines) or kernel
         redefinition of any name already in kernel/core/win_const.h
  2. Hand-written source files over 2,000 lines emit a warning when they newly
     cross 2,000 lines or grow past their recorded baseline.
  3. Stale baseline entries (fixed legacy items, lowered counts, or oversized
     files that shrunk below their baseline) emit a warning so the baseline can
     be tightened with --update-baseline.

CLI options:
  python tools/check_rules.py                    run checks (exit 1 on errors)
  python tools/check_rules.py --all              also list all baseline oversized files
  python tools/check_rules.py --self-test        run built-in regression tests
  python tools/check_rules.py --update-baseline  tighten tools/rules_baseline.json by
                                                 removing/lowering resolved entries only
                                                 (never accepts new violations)
  python tools/check_rules.py --accept-baseline  record new/raised baseline entries and
                                                 print every addition (use only after
                                                 explicitly approving legacy exceptions)

Known gaps:
  - Arbitrary decimal 'return 5;' statements, indirect variables passed to an
    error helper (e.g. 'u32 e = 87; fail(e);'), output-parameter assignments
    (e.g. '*err_out = 10014;'), comparisons against GetLastError(), short
    unpadded hex forms such as '0x102', MASM '.asm' hex literals, non-#define
    declarations (enum / static const), and a few non-prefixed Windows names
    (WAIT_*, SOCKET_ERROR, S_FALSE) are not flagged.
  - Local decimal #defines in apps/ are not flagged (apps/ uses <windows.h> and
    defines UI layout macros such as STATUS_H).
  - 0x40000000 (bit 30 / 1 GB), 0x80000000 (bit 31 / sign bit), 0x80000001
    (float / CPUID), 0xC0000000, and 0x80020000 (Wi-Fi register base)
    are excluded from the hex status scan to avoid hardware and bitmask false
    positives.
"""
import argparse
import collections
import json
import os
import re
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "rules_baseline.json")

MAX_FILE_LINES = 2000

SOURCE_EXTS = {".c", ".h", ".cpp", ".inl", ".asm", ".py"}
C_EXTS = {".c", ".h", ".cpp", ".inl"}
SCAN_ROOTS_SIZE = ("kernel", "user", "apps", "tools", "tests")
SCAN_ROOTS_CONST = ("kernel", "user", "apps")
SKIP_DIRS = {"build", "third_party", "local", ".git", "__pycache__"}

GENERATED_FILES = {
    "kernel/gui/fontdata.h",
    "apps/petrallm/petrallm_shaders.inl",
    "kernel/gpu/amdgpu_comp_shader.h",
}

SHARED_CONST_HEADERS = {
    "kernel/core/win_const.h",
    "user/ntdll/ntdll_int.h",
}

# Matches C/C++ comments and string/char literals in one pass so stripping never
# gets confused by comment delimiters inside strings or quotes inside comments.
_C_TOKEN_RE = re.compile(
    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
    re.DOTALL,
)

# Error-reporting helpers whose argument is a Win32 / Winsock error code.
_ERR_CALL_NAMES = (
    "fail", "fail0", "fail_a", "fail_h", "wait_fail",
    "w32_set_err", "set_err", "SetLastError", "WSASetLastError",
    "nt_set_last_error", "teb_set_last_error", "GAI_FAIL", "RtlSetLastWin32Error",
)
_ERR_CALL_START_RE = re.compile(
    r'\b(' + "|".join(_ERR_CALL_NAMES) + r')\s*\('
)

# Non-zero integer literal (optionally prefixed with a C cast) and simple
# numeric expressions (e.g. 10000 + 35).
_NONZERO_INT_RE = re.compile(
    r'^(?:\(\s*[A-Za-z_][A-Za-z0-9_\s\*]*\s*\)\s*)*'
    r'(0[xX][0-9A-Fa-f]*[1-9A-Fa-f][0-9A-Fa-f]*|[1-9][0-9]*)[uUlL]*$'
)
_LEADING_CAST_RE = re.compile(r'^\(\s*[A-Za-z_][A-Za-z0-9_\s\*]*\s*\)\s*')
_NUM_TOKEN_PAT = r'(?:0[xX][0-9A-Fa-f]+|[0-9]+)[uUlL]*'
_NUMERIC_EXPR_RE = re.compile(
    rf'^\s*(?:[+\-~(]\s*)*{_NUM_TOKEN_PAT}(?:\s*\))*'
    rf'(?:\s*[+\-|&^]\s*(?:[+\-~(]\s*)*{_NUM_TOKEN_PAT}(?:\s*\))*)*\s*$'
)
_ANY_NONZERO_NUM_RE = re.compile(r'(?:0[xX][0-9A-Fa-f]*[1-9A-Fa-f][0-9A-Fa-f]*|\b[1-9][0-9]*)')

# Unambiguous raw Windows NTSTATUS / HRESULT hex codes (case-insensitive, with
# optional 64-bit sign-extension prefix 0xFFFFFFFF for 0x8.../0xC... values).
_STATUS_HEX_RE = re.compile(
    r'\b0x(?:'
    r'(0000010[23]|40000[0-9a-f]{3})|'
    r'(?:ffffffff)?('
    r'c0000[0-9a-f]{3}|'
    r'c01500[0-9a-f]{2}|'
    r'800000(?:0[2-6a]|1a)|'
    r'8000400[1-9a-f]|'
    r'8000ffff|'
    r'800101[0-9a-f]{2}|'
    r'800200[0-9a-f]{2}|'
    r'8003[0-9a-f]{4}|'
    r'80040[01][0-9a-f]{2}|'
    r'8007[0-9a-f]{4}|'
    r'80090[0-3][0-9a-f]{2}|'
    r'80092[0-9a-f]{3}|'
    r'800b01[0-9a-f]{2}|'
    r'8876[0-9a-f]{4}|'
    r'887a00[0-9a-f]{2}|'
    r'8889[0-9a-f]{4}|'
    r'8896[0-9a-f]{4}'
    r'))[ul]*\b',
    re.IGNORECASE,
)

# Non-status hex values that collide numerically with the ranges above.
_EXCLUDED_HEX = {"0x40000000", "0xC0000000", "0x80020000"}

# x86 MSRs (0xC0000080..0xC0000104) and extended CPUID leaves (0x80000002..0x80000004)
# share numeric ranges with NTSTATUS values.
_HW_LINE_RE = re.compile(r'\b(MSR_\w+|__readmsr|__writemsr|rdmsr|wrmsr|__cpuid(?:ex)?)\b')

_DEFINE_RE = re.compile(r'^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)(?:\s+(.*))?$')

# Windows error/status #define name prefixes disallowed outside kernel/core/win_const.h.
_WIN_STATUS_DEFINE_NAME_RE = re.compile(
    r'^(?:ERROR_|STATUS_|WSAE|WSA_|WSANO_|WSAHOST_|WSATRY_|WSATYPE_|'
    r'WSAVERNOTSUPPORTED$|WSANOTINITIALISED$|DIERR_|HRESULT_|'
    r'RPC_E_|REGDB_E_|NTE_|TRUST_E_|DXGI_ERROR_|'
    r'SEC_E_|CRYPT_E_|STG_E_|CO_E_|CLASS_E_|DISP_E_|'
    r'AUDCLNT_E_|XAUDIO2_E_|MMSYSERR_|WAVERR_|JOYERR_|MIDIERR_|MIXERR_|TIMERR_)'
)
_WIN_E_DEFINE_NAME_RE = re.compile(r'^E_[A-Z0-9_]+$')
_HEX32_HI8_RE = re.compile(r'\b0x8[0-9a-f]{7}[ul]*\b', re.IGNORECASE)
_PLAIN_NUM_RHS_RE = re.compile(
    r'^\s*(?:\(\s*[A-Za-z_][A-Za-z0-9_\s\*]*\s*\)\s*)*'
    r'\(?\s*-?\s*(?:0[xX][0-9A-Fa-f]+|[0-9]+)[uUlL]*\s*\)?\s*$'
)

_NOT_STATUS_COMMENT_RE = re.compile(r'/\*\s*not-status\s*:\s*(.*?)\*/|//\s*not-status\s*:\s*([^\n]*)', re.IGNORECASE)


def _strip_comments_and_strings(text):
    """Replace C/C++ comments and string/char contents with spaces, preserving newlines."""
    def repl(match):
        s = match.group(0)
        nl = s.count("\n")
        if s[0] == "/":
            return ("\n" * nl) if nl else " "
        return s[0] + (("\n" * nl) if nl else "") + s[-1]
    return _C_TOKEN_RE.sub(repl, text)


def _iter_files(roots, exts):
    for root in roots:
        base = os.path.join(ROOT, root)
        if not os.path.isdir(base):
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = sorted(d for d in dirnames if d not in SKIP_DIRS)
            for name in sorted(filenames):
                _, ext = os.path.splitext(name)
                if ext.lower() not in exts:
                    continue
                full = os.path.join(dirpath, name)
                rel = os.path.relpath(full, ROOT).replace("\\", "/")
                yield rel, full


def _is_generated(rel, lines):
    if rel in GENERATED_FILES:
        return True
    head = " ".join(lines[:3]).lower()
    return ("generated by tools/" in head or "written by tools/rdna2_asm.py" in head
            or "auto-generated" in head)


def _load_baseline():
    if not os.path.exists(BASELINE_PATH):
        return {
            "local_status_defines": [],
            "raw_status_numbers": {},
            "oversized_files": {},
        }
    try:
        with open(BASELINE_PATH, encoding="utf-8") as f:
            data = json.load(f)
    except (OSError, json.JSONDecodeError) as exc:
        rel = os.path.relpath(BASELINE_PATH, ROOT).replace("\\", "/")
        raise RuntimeError(f"{rel}: failed to read baseline JSON ({exc})") from exc
    if not isinstance(data, dict):
        rel = os.path.relpath(BASELINE_PATH, ROOT).replace("\\", "/")
        raise RuntimeError(f"{rel}: baseline JSON root must be an object")
    return data


_NOT_STATUS_TRIVIAL_WORDS = {"todo", "fixme", "ok", "hack", "yes", "true", "stub", "stubs", "noop", "no-op"}


def _line_has_not_status_comment(raw_line):
    for m in _NOT_STATUS_COMMENT_RE.finditer(raw_line):
        reason = (m.group(1) if m.group(1) is not None else m.group(2)).strip()
        words = [w.lower() for w in re.findall(r'[A-Za-z0-9_]+(?:-[A-Za-z0-9_]+)*', reason)]
        meaningful = [w for w in words if w not in _NOT_STATUS_TRIVIAL_WORDS]
        if len(meaningful) >= 2:
            return True
    return False


def _load_win_const_names():
    path = os.path.join(ROOT, "kernel", "core", "win_const.h")
    names = set()
    if not os.path.exists(path):
        return names
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = _DEFINE_RE.match(line)
            if m:
                names.add(m.group(1))
    return names


def _strip_outer_parens(expr):
    expr = expr.strip()
    while expr.startswith("(") and expr.endswith(")"):
        depth = 0
        matched = True
        for i, ch in enumerate(expr):
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0 and i < len(expr) - 1:
                    matched = False
                    break
        if matched and depth == 0:
            expr = expr[1:-1].strip()
        else:
            break
    return expr


def _has_top_level_comma(expr):
    depth = 0
    for ch in expr:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        elif ch == "," and depth == 0:
            return True
    return False


def _split_top_level_ternary(expr):
    """If expr is 'cond ? t : f' at top-level parens, return (t, f); else None."""
    depth = 0
    q_pos = -1
    q_depth = 0
    for i, ch in enumerate(expr):
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        elif depth == 0:
            if ch == "?":
                if q_pos == -1:
                    q_pos = i
                else:
                    q_depth += 1
            elif ch == ":" and q_pos != -1:
                if q_depth == 0:
                    return expr[q_pos + 1:i].strip(), expr[i + 1:].strip()
                q_depth -= 1
    return None


def _strip_casts_and_parens(expr):
    """Strip outer parentheses and leading C type casts without breaking '(var) + 1'."""
    while True:
        expr = _strip_outer_parens(expr)
        m = _LEADING_CAST_RE.match(expr)
        if not m:
            return expr
        rest = expr[m.end():].strip()
        if not rest or rest[0] in "+-*/%&|^=!<>?:,":
            return expr
        expr = rest


def _find_raw_error_literals(expr):
    """Return raw non-zero integer literals/expressions in an error-code arg (including ternary branches)."""
    expr = _strip_casts_and_parens(expr)
    if not expr:
        return []
    m = _NONZERO_INT_RE.match(expr)
    if m:
        return [m.group(1)]
    branches = _split_top_level_ternary(expr)
    if branches is not None:
        t_branch, f_branch = branches
        return _find_raw_error_literals(t_branch) + _find_raw_error_literals(f_branch)
    if ("<<" not in expr and ">>" not in expr
            and _NUMERIC_EXPR_RE.fullmatch(expr)
            and _ANY_NONZERO_NUM_RE.search(expr)):
        return [re.sub(r'\s+', ' ', expr)]
    return []


def _extract_balanced_call_arg(text, open_paren_idx):
    """Given index of '(' in text, return argument text up to matching ')' or None."""
    depth = 0
    for i in range(open_paren_idx, len(text)):
        ch = text[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return text[open_paren_idx + 1:i]
    return None


def _is_local_win_status_define(name, rhs):
    """Return True if '#define <name> <rhs>' defines a Windows error/status constant."""
    rhs = _strip_outer_parens(rhs)
    if not rhs:
        return False
    if _WIN_STATUS_DEFINE_NAME_RE.match(name):
        if _PLAIN_NUM_RHS_RE.match(rhs) is not None:
            return True
        # Also catch simple numeric expressions such as (10000 + 35), while ignoring
        # bit-shift hardware register bits like (1u << 1).
        if "<<" not in rhs and ">>" not in rhs and _NUMERIC_EXPR_RE.match(rhs):
            return True
        return False
    if _WIN_E_DEFINE_NAME_RE.match(name):
        return _HEX32_HI8_RE.search(rhs) is not None
    return False


def scan_raw_status_numbers():
    """Find raw Windows error/status numbers, local kernel/user defines, and duplicate shared defines."""
    shared_names = _load_win_const_names()
    raw_hits = []
    local_defines = []
    dup_defines = []

    for rel, full in _iter_files(SCAN_ROOTS_CONST, C_EXTS):
        if rel in SHARED_CONST_HEADERS or rel in GENERATED_FILES:
            continue
        with open(full, encoding="utf-8", errors="replace") as f:
            raw = f.read()
        raw_lines = raw.splitlines()
        if _is_generated(rel, raw_lines):
            continue
        is_kernel = rel.startswith("kernel/")
        is_kernel_or_user = is_kernel or rel.startswith("user/")
        has_err = any(k in raw for k in _ERR_CALL_NAMES) and (_ERR_CALL_START_RE.search(raw) is not None)
        has_hex = ("0x" in raw or "0X" in raw) and (_STATUS_HEX_RE.search(raw) is not None)
        has_def_cand = is_kernel_or_user and "#" in raw and "define" in raw
        if not (has_err or has_hex or has_def_cand):
            continue

        clean_text = _strip_comments_and_strings(raw)
        clean_lines = clean_text.splitlines()

        if has_def_cand or has_hex:
            idx = 0
            nlines = len(clean_lines)
            while idx < nlines:
                lineno = idx + 1
                cl = clean_lines[idx]
                raw_line = raw_lines[idx]
                not_status = _line_has_not_status_comment(raw_line)
                if has_def_cand:
                    dm = _DEFINE_RE.match(cl)
                    if dm:
                        dname = dm.group(1)
                        drhs = (dm.group(2) or "").strip()
                        # Join backslash-continued #define lines.
                        end_idx = idx
                        while drhs.endswith("\\") and end_idx + 1 < nlines:
                            drhs = drhs[:-1].rstrip() + " " + clean_lines[end_idx + 1].strip()
                            if _line_has_not_status_comment(raw_lines[end_idx + 1]):
                                not_status = True
                            end_idx += 1
                        if is_kernel and dname in shared_names:
                            dup_defines.append((rel, lineno, dname))
                        elif not not_status and _is_local_win_status_define(dname, drhs):
                            local_defines.append((rel, lineno, dname, raw_line.strip()))
                if has_hex and not not_status and not _HW_LINE_RE.search(cl):
                    for hm in _STATUS_HEX_RE.finditer(cl):
                        hex_digits = hm.group(1) or hm.group(2)
                        canon = "0x" + hex_digits.upper()
                        if canon in _EXCLUDED_HEX:
                            continue
                        raw_hits.append((rel, lineno, canon, "hex", raw_line.strip()))
                idx += 1

        if has_err:
            # Scan across whole cleaned text so multi-line helper calls are matched too.
            for cm in _ERR_CALL_START_RE.finditer(clean_text):
                arg = _extract_balanced_call_arg(clean_text, cm.end() - 1)
                if arg is None or _has_top_level_comma(arg):
                    # Skip multi-arg helpers such as kexec.c:set_err(buf, cap, msg).
                    continue
                lits = _find_raw_error_literals(arg)
                if not lits:
                    continue
                lineno = clean_text.count("\n", 0, cm.start()) + 1
                raw_line = raw_lines[lineno - 1].strip()
                for lit in lits:
                    raw_hits.append((rel, lineno, f"{cm.group(1)}({lit})", "helper", raw_line))

    return raw_hits, local_defines, dup_defines


def scan_oversized_files():
    """Return {rel: line_count} for all hand-written source files over MAX_FILE_LINES."""
    oversized = {}
    for rel, full in _iter_files(SCAN_ROOTS_SIZE, SOURCE_EXTS):
        if rel in GENERATED_FILES:
            continue
        with open(full, encoding="utf-8", errors="replace") as f:
            raw = f.read()
        if not raw:
            continue
        nlines = raw.count("\n") + (0 if raw.endswith("\n") else 1)
        if nlines <= MAX_FILE_LINES:
            continue
        if _is_generated(rel, raw.splitlines()[:3]):
            continue
        oversized[rel] = nlines
    return oversized


def scan_wow64_tables():
    """Verify every stub ordinal in win32_table.c has a WoW64 descriptor and no dead/duplicate entries exist."""
    errors = []
    tbl_path = os.path.join(ROOT, "kernel", "win32", "win32_table.c")
    w64_path = os.path.join(ROOT, "kernel", "win32", "wow64.c")
    if not (os.path.exists(tbl_path) and os.path.exists(w64_path)):
        return errors

    with open(tbl_path, "r", encoding="utf-8", errors="replace") as f:
        tbl = f.read()
    with open(w64_path, "r", encoding="utf-8", errors="replace") as f:
        w64 = f.read()

    m_named = re.search(r"k_w64_descs\[\]\s*=\s*\{(.*?)\n\};", w64, re.S)
    m_qual = re.search(r"k_w64_qual_descs\[\]\s*=\s*\{(.*?)\n\};", w64, re.S)
    if not m_named:
        errors.append("kernel/win32/wow64.c: k_w64_descs[] table not found")
        return errors
    if not m_qual:
        errors.append("kernel/win32/wow64.c: k_w64_qual_descs[] table not found")
        return errors
    named_entries = re.findall(r'\{\s*"([^"]+)"', m_named.group(1))
    qual_entries = re.findall(r'\{\s*"([^"]+)"', m_qual.group(1))

    seen_named = set()
    for name in named_entries:
        if "!" in name or name.startswith("#"):
            errors.append(
                f"kernel/win32/wow64.c: k_w64_descs[] contains qualified/ordinal entry '{name}' "
                "(unreachable; move to k_w64_qual_descs[])"
            )
        if name in seen_named:
            errors.append(f"kernel/win32/wow64.c: duplicate entry '{name}' in k_w64_descs[]")
        seen_named.add(name)

    seen_qual = set()
    for name in qual_entries:
        low = name.lower()
        if low in seen_qual:
            errors.append(f"kernel/win32/wow64.c: duplicate entry '{name}' in k_w64_qual_descs[]")
        seen_qual.add(low)

    for m in re.finditer(
        r'STUB(?:_UNREVIEWED)?\(\s*"([^"]+)"\s*,\s*"(#\d+)"\s*,', tbl
    ):
        key = f"{m.group(1)}!{m.group(2)}"
        if key.lower() not in seen_qual:
            errors.append(
                f"kernel/win32/wow64.c: stub ordinal '{key}' from win32_table.c has no entry in "
                "k_w64_qual_descs[]"
            )
    return errors


def build_current_snapshot():
    raw_hits, local_defines, dup_defines = scan_raw_status_numbers()
    if dup_defines:
        raise RuntimeError(f"unexpected duplicate win_const.h defines: {dup_defines[:5]}")
    oversized = scan_oversized_files()

    raw_counts = collections.Counter(f"{rel}:{tok}" for rel, _, tok, _, _ in raw_hits)
    return {
        "local_status_defines": sorted({f"{rel}:{name}" for rel, _, name, _ in local_defines}),
        "raw_status_numbers": dict(sorted(raw_counts.items())),
        "oversized_files": dict(sorted(oversized.items())),
    }


def tighten_baseline(existing, current):
    """Return a tightened copy of existing baseline: only remove or lower entries, never add/raise."""
    cur_defs = set(current["local_status_defines"])
    cur_raw = current["raw_status_numbers"]
    cur_sizes = current["oversized_files"]

    new_defs = sorted(k for k in existing.get("local_status_defines", []) if k in cur_defs)
    new_raw = {}
    for k, old_cnt in sorted(existing.get("raw_status_numbers", {}).items()):
        c = min(old_cnt, cur_raw.get(k, 0))
        if c > 0:
            new_raw[k] = c
    new_sizes = {}
    for k, old_n in sorted(existing.get("oversized_files", {}).items()):
        if k in cur_sizes:
            new_sizes[k] = min(old_n, cur_sizes[k])
    return {
        "local_status_defines": new_defs,
        "raw_status_numbers": new_raw,
        "oversized_files": new_sizes,
    }


def diff_baseline_additions(existing, current):
    """Return list of human-readable descriptions of entries that current adds/raises over existing."""
    added = []
    old_defs = set(existing.get("local_status_defines", []))
    for k in current["local_status_defines"]:
        if k not in old_defs:
            added.append(f"+ local define: {k}")
    old_raw = existing.get("raw_status_numbers", {})
    for k, cnt in sorted(current["raw_status_numbers"].items()):
        if cnt > old_raw.get(k, 0):
            added.append(f"+ raw status: {k} ({old_raw.get(k, 0)} -> {cnt})")
    old_sizes = existing.get("oversized_files", {})
    for k, n in sorted(current["oversized_files"].items()):
        if k not in old_sizes:
            added.append(f"+ oversized file: {k} ({n} lines)")
        elif n > old_sizes[k]:
            added.append(f"+ oversized file grew: {k} ({old_sizes[k]} -> {n} lines)")
    return added


def run_checks(show_all=False):
    """Run all build-time source checks. Returns (errors, warnings)."""
    try:
        baseline = _load_baseline()
    except RuntimeError as exc:
        return [str(exc)], []
    errors = []
    warnings = []

    # 1. Raw Windows status/error numbers, local kernel defines, and duplicate shared defines
    base_local_defs = set(baseline.get("local_status_defines", []))
    base_raw = dict(baseline.get("raw_status_numbers", {}))
    raw_hits, local_defines, dup_defines = scan_raw_status_numbers()
    for rel, lineno, name in dup_defines:
        errors.append(
            f"{rel}:{lineno}: redefines '{name}', which is already in kernel/core/win_const.h"
        )
    current_local_defs = set()
    for rel, lineno, name, src in local_defines:
        key = f"{rel}:{name}"
        current_local_defs.add(key)
        if key not in base_local_defs:
            errors.append(
                f"{rel}:{lineno}: defines Windows status/error constant '{name}' outside "
                f"kernel/core/win_const.h (or add '/* not-status: <reason> */' if hardware): {src}"
            )
    stale_defs = sorted(base_local_defs - current_local_defs)
    if stale_defs:
        warnings.append(
            f"tools/rules_baseline.json: {len(stale_defs)} resolved local status define(s) can be "
            f"removed with --update-baseline (e.g. {stale_defs[0]})"
        )

    hits_by_key = collections.defaultdict(list)
    for rel, lineno, tok, kind, src in raw_hits:
        hits_by_key[f"{rel}:{tok}"].append((rel, lineno, tok, kind, src))
    for key, entries in hits_by_key.items():
        allowed = base_raw.get(key, 0)
        if len(entries) > allowed:
            if allowed == 0:
                for rel, lineno, tok, kind, src in entries:
                    hint = ("use kernel/core/win_const.h, Windows SDK, or '/* not-status: <reason> */'"
                            if kind == "hex" else "use kernel/core/win_const.h or Windows SDK")
                    errors.append(
                        f"{rel}:{lineno}: raw Windows status/error number '{tok}' outside shared header "
                        f"({hint}): {src}"
                    )
            else:
                rel, _, tok, kind, _ = entries[0]
                hint = ("use kernel/core/win_const.h, Windows SDK, or '/* not-status: <reason> */'"
                        if kind == "hex" else "use kernel/core/win_const.h or Windows SDK")
                line_list = ", ".join(str(ln) for _, ln, _, _, _ in entries)
                errors.append(
                    f"{rel}: lines {line_list}: raw Windows status/error number '{tok}' count "
                    f"increased ({len(entries)} found, baseline {allowed}); {hint}"
                )
    stale_raw = [k for k, cnt in sorted(base_raw.items()) if len(hits_by_key.get(k, ())) < cnt]
    if stale_raw:
        warnings.append(
            f"tools/rules_baseline.json: {len(stale_raw)} resolved raw status entry(s) can be "
            f"lowered with --update-baseline (e.g. {stale_raw[0]})"
        )

    # 2. Hand-written source files over MAX_FILE_LINES (warnings only)
    base_sizes = baseline.get("oversized_files", {})
    oversized = scan_oversized_files()
    shrunk_oversized = []
    for rel, nlines in sorted(oversized.items()):
        if rel not in base_sizes:
            warnings.append(
                f"{rel}: {nlines} lines (exceeds {MAX_FILE_LINES}-line guideline; "
                f"consider splitting in a dedicated move-only commit)"
            )
        elif nlines > base_sizes[rel]:
            warnings.append(
                f"{rel}: grew to {nlines} lines (baseline {base_sizes[rel]}, limit {MAX_FILE_LINES})"
            )
        elif nlines < base_sizes[rel]:
            shrunk_oversized.append(f"{rel} ({base_sizes[rel]} -> {nlines})")
        elif show_all:
            warnings.append(f"{rel}: {nlines} lines (recorded baseline {base_sizes[rel]})")
    stale_sizes = sorted(set(base_sizes.keys()) - set(oversized.keys()))
    if stale_sizes:
        warnings.append(
            f"tools/rules_baseline.json: {len(stale_sizes)} file(s) are now <= {MAX_FILE_LINES} "
            f"lines and can be removed with --update-baseline (e.g. {stale_sizes[0]})"
        )
    if shrunk_oversized:
        warnings.append(
            f"tools/rules_baseline.json: {len(shrunk_oversized)} oversized file(s) shrunk and can "
            f"be lowered with --update-baseline (e.g. {shrunk_oversized[0]})"
        )

    # 3. WoW64 ordinal stub coverage and duplicate/dead descriptor checks
    errors.extend(scan_wow64_tables())

    return errors, warnings


def run_self_test():
    """Run isolated synthetic regression tests covering every check, CLI mode, and cmd_build hook."""
    global ROOT, BASELINE_PATH
    orig_root, orig_base = ROOT, BASELINE_PATH
    try:
        with tempfile.TemporaryDirectory() as td:
            ROOT = td
            BASELINE_PATH = os.path.join(td, "rules_baseline.json")
            os.makedirs(os.path.join(td, "kernel", "core"))
            os.makedirs(os.path.join(td, "kernel", "win32"))
            os.makedirs(os.path.join(td, "kernel", "drivers"))
            os.makedirs(os.path.join(td, "user", "ntdll"))

            with open(os.path.join(td, "kernel", "core", "win_const.h"), "w", encoding="utf-8") as f:
                f.write("#define ERROR_ACCESS_DENIED 5\n#define STATUS_NOT_IMPLEMENTED 0xC0000002u\n")

            with open(os.path.join(td, "kernel", "drivers", "nic.c"), "w", encoding="utf-8") as f:
                f.write(
                    "#define STATUS_LU (1u << 1)\n"
                    "#define STATUS_DRIVER_OK 4 /* not-status: VirtIO device status bit */\n"
                )

            with open(os.path.join(td, "kernel", "win32", "sample.c"), "w", encoding="utf-8") as f:
                f.write(
                    '/* Comment with 0xC0000005 and fail(5) must be ignored */\n'
                    'const char *s = "0x80070057 fail(87)";\n'
                    '#define ERROR_ACCESS_DENIED 5\n'
                    '#define ERROR_NO_SYSTEM_RESOURCES 1450\n'
                    '#define ERROR_CONT_LINE \\\n'
                    '    1451\n'
                    '#define ERROR_EXPR_DEF (10000 + 35)\n'
                    '#define ERROR_CAST_PAREN ((DWORD)1455)\n'
                    '#define SEC_E_BAD_TOKEN 0x80090308ull\n'
                    '#define WAVERR_BADFORMAT 32u\n'
                    'u64 f(int n, int e) {\n'
                    '    w32_set_err(0);\n'
                    '    if (n == 98) return fail(e + 1);\n'
                    '    if (n == 99) return fail((n) - 1);\n'
                    '    u64 x = __readmsr(0xC0000080);\n'
                    '    int r[4]; __cpuid(r, 0x80000002);\n'
                    '    u64 lp = 0xC0000001ull; /* not-status: WM_KEYUP transition bits */\n'
                    '    u64 reg = 0x80020000u;\n'
                    '    if (x == 1) return fail(5);\n'
                    '    if (x == 2) return fail0(10014);\n'
                    '    if (x == 3) return fail_a(998);\n'
                    '    if (x == 4) return wait_fail((u32)87);\n'
                    '    if (x == 5) return fail(n == -1 ? 998 : 87);\n'
                    '    if (x == 6) return fail(g(1, 2) ? 122 : 183);\n'
                    '    if (x == 7) return fail(\n'
                    '        112);\n'
                    '    if (x == 8) return GAI_FAIL(11001);\n'
                    '    if (x == 9) return fail(n == 1 ? ERROR_ACCESS_DENIED : 0);\n'
                    '    if (x == 10) return 0xc0000005u;\n'
                    '    if (x == 11) return 0x8000ffffu;\n'
                    '    if (x == 12) return 0x80020006u;\n'
                    '    if (x == 13) return 0x80030002u;\n'
                    '    if (x == 14) return 0x80072ee7u;\n'
                    '    if (x == 15) return 0x887a0005u;\n'
                    '    if (x == 16) return 0x88890001u;\n'
                    '    if (x == 17) return 0x88960001u;\n'
                    '    if (x == 18) return 0xc0150002u;\n'
                    '    if (x == 19) return 0x00000102u;\n'
                    '    if (x == 20) return 0x00000103u;\n'
                    '    if (x == 21) return 0x40000005u;\n'
                    '    if (x == 22) return 0x40000000u;\n'
                    '    if (x == 23) return 0xFFFFFFFF80070057ull;\n'
                    '    if (x == 24) return 0x8000000Au;\n'
                    '    if (x == 25) return 0x80040005u;\n'
                    '    if (x == 26) return 0x88760868u;\n'
                    '    if (x == 27) return fail(10000 + 35);\n'
                    '    if (x == 28) return 0x80070000ull | 5u;\n'
                    '    if (x == 29) return 0x80070000ull | 6u;\n'
                    '    if (x == 30) return 0x80004001u; /* not-status: todo fixme */\n'
                    '    if (x == 31) return 0x80004002u; /* not-status: hardware */\n'
                    '    return lp + reg;\n'
                    '}\n'
                )

            with open(os.path.join(td, "user", "ntdll", "nt_sample.c"), "w", encoding="utf-8") as f:
                f.write(
                    "#define ERROR_USER_LOCAL 1280u\n"
                    "void g(void) {\n"
                    "    nt_set_last_error(87);\n"
                    "    teb_set_last_error(6);\n"
                    "    RtlSetLastWin32Error(5);\n"
                    "}\n"
                )

            with open(os.path.join(td, "kernel", "win32", "big_new.c"), "w", encoding="utf-8") as f:
                f.write("\n".join(["int x;"] * 2005) + "\n")
            with open(os.path.join(td, "kernel", "win32", "big_base.c"), "w", encoding="utf-8") as f:
                f.write("\n".join(["int y;"] * 2010) + "\n")
            with open(os.path.join(td, "kernel", "win32", "big_shrunk_still.c"), "w", encoding="utf-8") as f:
                f.write("\n".join(["int q;"] * 2050) + "\n")
            with open(os.path.join(td, "kernel", "win32", "shrunk.c"), "w", encoding="utf-8") as f:
                f.write("int z;\n")

            initial_base = {
                "local_status_defines": ["kernel/win32/sample.c:ERROR_STALE"],
                "raw_status_numbers": {
                    "kernel/win32/sample.c:0xC0000001": 1,
                    "kernel/win32/sample.c:0x80070000": 1,
                },
                "oversized_files": {
                    "kernel/win32/big_base.c": 2005,
                    "kernel/win32/big_shrunk_still.c": 2500,
                    "kernel/win32/shrunk.c": 2100,
                },
            }
            with open(BASELINE_PATH, "w", encoding="utf-8") as f:
                json.dump(initial_base, f)

            errs, warns = run_checks()
            err_txt = "\n".join(errs)
            warn_txt = "\n".join(warns)

            expected_errs = [
                "redefines 'ERROR_ACCESS_DENIED'",
                "defines Windows status/error constant 'ERROR_NO_SYSTEM_RESOURCES'",
                "defines Windows status/error constant 'ERROR_CONT_LINE'",
                "defines Windows status/error constant 'ERROR_EXPR_DEF'",
                "defines Windows status/error constant 'ERROR_CAST_PAREN'",
                "defines Windows status/error constant 'SEC_E_BAD_TOKEN'",
                "defines Windows status/error constant 'WAVERR_BADFORMAT'",
                "defines Windows status/error constant 'ERROR_USER_LOCAL'",
                "fail(5)",
                "fail0(10014)",
                "fail_a(998)",
                "wait_fail(87)",
                "fail(998)",
                "fail(87)",
                "fail(122)",
                "fail(183)",
                "fail(112)",
                "GAI_FAIL(11001)",
                "fail(10000 + 35)",
                "nt_set_last_error(87)",
                "teb_set_last_error(6)",
                "RtlSetLastWin32Error(5)",
                "0xC0000005",
                "0x8000FFFF",
                "0x80020006",
                "0x80030002",
                "0x80072EE7",
                "0x887A0005",
                "0x88890001",
                "0x88960001",
                "0xC0150002",
                "0x00000102",
                "0x00000103",
                "0x40000005",
                "0x80070057",
                "0x8000000A",
                "0x80040005",
                "0x88760868",
                "0x80090308",
                "0x80004001",
                "0x80004002",
                "lines 47, 48: raw Windows status/error number '0x80070000' count increased (2 found, baseline 1)",
            ]
            for needle in expected_errs:
                assert needle in err_txt, f"missing expected error {needle!r} in:\n{err_txt}"

            # Helper-call errors must not suggest the hex-only /* not-status: ... */ opt-out.
            fail5_errs = [e for e in errs if "fail(5)" in e]
            assert fail5_errs and "not-status:" not in fail5_errs[0], fail5_errs

            forbidden_errs = [
                "STATUS_LU", "STATUS_DRIVER_OK", "w32_set_err(0)", "0xC0000080",
                "0x80000002", "0xC0000001", "0x80020000", "0x40000000",
                "n == 1", "(n) - 1", "e + 1",
            ]
            for needle in forbidden_errs:
                assert needle not in err_txt, f"unexpected error {needle!r} in:\n{err_txt}"

            assert len(errs) == len(expected_errs), (
                f"expected {len(expected_errs)} errors, got {len(errs)}:\n{err_txt}"
            )

            expected_warns = [
                "ERROR_STALE",
                "0xC0000001",
                "big_new.c",
                "big_base.c",
                "big_shrunk_still.c (2500 -> 2050)",
                "shrunk.c",
            ]
            for needle in expected_warns:
                assert needle in warn_txt, f"missing expected warning {needle!r} in:\n{warn_txt}"
            assert len(warns) == len(expected_warns), (
                f"expected {len(expected_warns)} warnings, got {len(warns)}:\n{warn_txt}"
            )

            # Verify RuntimeError handling (duplicate win_const define) in --update-baseline and
            # --accept-baseline: both must exit 1 without altering the baseline file.
            with open(BASELINE_PATH, encoding="utf-8") as f:
                orig_base_txt = f.read()
            orig_stdout = sys.stdout
            with open(os.devnull, "w") as devnull:
                sys.stdout = devnull
                rc_bad_upd = main(["--update-baseline"])
                rc_bad_acc = main(["--accept-baseline"])
            sys.stdout = orig_stdout
            assert rc_bad_upd == 1 and rc_bad_acc == 1, (rc_bad_upd, rc_bad_acc)
            with open(BASELINE_PATH, encoding="utf-8") as f:
                assert f.read() == orig_base_txt, "baseline was modified on error"

            # Verify corrupt baseline JSON reports a clean error instead of a traceback.
            with open(BASELINE_PATH, "w", encoding="utf-8") as f:
                f.write("<<<<<<< HEAD\n{\n")
            j_errs, _ = run_checks()
            assert any("failed to read baseline JSON" in e for e in j_errs), j_errs
            with open(os.devnull, "w") as devnull:
                sys.stdout = devnull
                rc_bad_json = main(["--update-baseline"])
            sys.stdout = orig_stdout
            assert rc_bad_json == 1, rc_bad_json
            with open(BASELINE_PATH, "w", encoding="utf-8") as f:
                f.write(orig_base_txt)

            # Verify scan_wow64_tables() catches missing stub ordinals, duplicates, misplaced # entries, and missing tables.
            tbl_p = os.path.join(td, "kernel", "win32", "win32_table.c")
            w64_p = os.path.join(td, "kernel", "win32", "wow64.c")
            with open(tbl_p, "w", encoding="utf-8") as f:
                f.write(
                    'STUB_UNREVIEWED("foo.dll", "#10", stub_zero),\n'
                    'STUB("foo.dll", "#20", stub_zero, "test"),\n'
                )
            with open(w64_p, "w", encoding="utf-8") as f:
                f.write(
                    'static const W64Desc k_w64_descs[] = {\n'
                    '    {"Foo", 1, 0, 0, 0, NULL},\n'
                    '    {"Foo", 1, 0, 0, 0, NULL},\n'
                    '    {"foo.dll!#10", 0, 0, 0, 0, NULL},\n'
                    '};\n'
                    'static const W64Desc k_w64_qual_descs[] = {\n'
                    '    {"foo.dll!#10", 0, 0, 0, 0, NULL},\n'
                    '    {"foo.dll!#10", 0, 0, 0, 0, NULL},\n'
                    '};\n'
                )
            w64_errs = scan_wow64_tables()
            w64_txt = "\n".join(w64_errs)
            for needle in ("unreachable", "duplicate entry 'Foo'", "duplicate entry 'foo.dll!#10'", "foo.dll!#20"):
                assert needle in w64_txt, f"scan_wow64_tables missing {needle!r} in:\n{w64_txt}"
            with open(w64_p, "w", encoding="utf-8") as f:
                f.write("/* renamed tables */\n")
            missing_tbl_errs = scan_wow64_tables()
            assert any("k_w64_descs[] table not found" in e for e in missing_tbl_errs), missing_tbl_errs
            os.remove(tbl_p)
            os.remove(w64_p)

            # Verify unknown CLI flags are rejected with a non-zero exit code.
            orig_stderr = sys.stderr
            try:
                with open(os.devnull, "w") as devnull:
                    sys.stderr = devnull
                    rc_bad_arg = main(["--selftest"])
            finally:
                sys.stderr = orig_stderr
            assert rc_bad_arg != 0, f"unknown flag should fail, got {rc_bad_arg}"

            # Remove duplicate win_const define, then exercise CLI --update-baseline and --accept-baseline.
            samp_path = os.path.join(td, "kernel", "win32", "sample.c")
            with open(samp_path, encoding="utf-8") as f:
                samp = f.read()
            with open(samp_path, "w", encoding="utf-8") as f:
                f.write(samp.replace("#define ERROR_ACCESS_DENIED 5\n", ""))

            orig_stdout = sys.stdout
            with open(os.devnull, "w") as devnull:
                sys.stdout = devnull
                rc_upd = main(["--update-baseline"])
            sys.stdout = orig_stdout
            assert rc_upd == 0, f"--update-baseline returned {rc_upd}"
            tightened = _load_baseline()
            assert tightened["local_status_defines"] == []
            assert tightened["raw_status_numbers"] == {"kernel/win32/sample.c:0x80070000": 1}
            assert tightened["oversized_files"] == {
                "kernel/win32/big_base.c": 2005,
                "kernel/win32/big_shrunk_still.c": 2050,
            }

            # Verify --accept-baseline records additions and makes run_checks() clean.
            with open(os.devnull, "w") as devnull:
                sys.stdout = devnull
                rc_acc = main(["--accept-baseline"])
            sys.stdout = orig_stdout
            assert rc_acc == 0, f"--accept-baseline returned {rc_acc}"
            acc_errs, acc_warns = run_checks()
            assert not acc_errs and not acc_warns, f"after --accept-baseline: errs={acc_errs}, warns={acc_warns}"

            # Restore failing baseline and verify petra.cmd_build fails with 1 before Ninja.
            with open(BASELINE_PATH, "w", encoding="utf-8") as f:
                json.dump(initial_base, f)
            tools_dir = os.path.dirname(os.path.abspath(__file__))
            if tools_dir not in sys.path:
                sys.path.insert(0, tools_dir)
            import petra
            orig_petra_root = petra.check_rules.ROOT
            orig_petra_base = petra.check_rules.BASELINE_PATH
            orig_find_vs = petra.ninja_gen.find_visual_studio
            called_vs = []
            petra.check_rules.ROOT = td
            petra.check_rules.BASELINE_PATH = BASELINE_PATH
            petra.ninja_gen.find_visual_studio = lambda: (called_vs.append(1), None)[1]
            try:
                with open(os.devnull, "w") as devnull:
                    sys.stdout = devnull
                    rc = petra.cmd_build([])
                sys.stdout = orig_stdout
                assert rc == 1, f"expected cmd_build to return 1 on rule errors, got {rc}"
                assert not called_vs, "cmd_build should fail before invoking Visual Studio / Ninja"
            finally:
                petra.check_rules.ROOT = orig_petra_root
                petra.check_rules.BASELINE_PATH = orig_petra_base
                petra.ninja_gen.find_visual_studio = orig_find_vs
    finally:
        ROOT, BASELINE_PATH = orig_root, orig_base
    return 0


def _write_baseline(data):
    with open(BASELINE_PATH, "w", encoding="utf-8", newline="\n") as f:
        json.dump(data, f, indent=2)
        f.write("\n")


def main(argv=None):
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="backslashreplace")
    parser = argparse.ArgumentParser(
        prog="check_rules.py",
        description="Run static source checks (raw Windows status/error numbers, file sizes).",
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--all", action="store_true", help="also list all baseline oversized files")
    mode.add_argument("--self-test", action="store_true", help="run built-in synthetic regression tests")
    mode.add_argument("--update-baseline", action="store_true",
                      help="tighten tools/rules_baseline.json by removing/lowering resolved entries only")
    mode.add_argument("--accept-baseline", action="store_true",
                      help="record new/raised baseline entries and print each addition")
    try:
        args = parser.parse_args(argv)
    except SystemExit as exc:
        return int(exc.code) if isinstance(exc.code, int) else 1

    if args.self_test:
        run_self_test()
        print("check_rules --self-test: PASS")
        return 0

    if args.update_baseline:
        if not os.path.exists(BASELINE_PATH):
            print("ERROR: tools/rules_baseline.json does not exist; use --accept-baseline to create it")
            return 1
        try:
            existing = _load_baseline()
            current = build_current_snapshot()
        except RuntimeError as exc:
            print(f"ERROR: {exc}")
            return 1
        tightened = tighten_baseline(existing, current)
        _write_baseline(tightened)
        print(
            f"Tightened {os.path.relpath(BASELINE_PATH, ROOT)}: "
            f"{len(tightened['local_status_defines'])} legacy local defines, "
            f"{sum(tightened['raw_status_numbers'].values())} legacy raw status/error hits, "
            f"{len(tightened['oversized_files'])} oversized files"
        )
        return 0

    if args.accept_baseline:
        try:
            existing = _load_baseline()
            current = build_current_snapshot()
        except RuntimeError as exc:
            print(f"ERROR: {exc}")
            return 1
        additions = diff_baseline_additions(existing, current)
        for line in additions:
            print(line)
        _write_baseline(current)
        print(
            f"Accepted {os.path.relpath(BASELINE_PATH, ROOT)} ({len(additions)} addition(s)): "
            f"{len(current['local_status_defines'])} legacy local defines, "
            f"{sum(current['raw_status_numbers'].values())} legacy raw status/error hits, "
            f"{len(current['oversized_files'])} oversized files"
        )
        return 0

    errors, warnings = run_checks(show_all=args.all)
    for w in warnings:
        print("WARNING: " + w)
    for e in errors:
        print("ERROR: " + e)
    if errors:
        print(f"check_rules: FAILED ({len(errors)} error(s), {len(warnings)} warning(s))")
        return 1
    print(f"check_rules: OK (0 errors, {len(warnings)} warning(s))")
    return 0


if __name__ == "__main__":
    sys.exit(main())
