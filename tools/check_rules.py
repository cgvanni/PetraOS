#!/usr/bin/env python3
"""Static source checks run during builds, 'petra check', and tests/suite/test.py.

Checks enforced:
  1. New stub entries in kernel/win32/win32_table.c (or SOCK32_ORD/WSOCK32_ORD in
     kernel/net/net.h):
       - success/zero stubs (stub_one, stub_s_ok, stub_zero, stub_k32_true,
         stub_k32_null, stub_k32_handle, stub_dummy_accel, stub_ret_a0, di_ok,
         xa_ok, xa_initialize, wsock_async_gethostbyname), or marked is_stub=1
         rows reusing a non-failure handler, must carry a '/* safe: <reason> */'
         comment explaining why returning success/zero is safe.
       - zero-returning fail(...) stubs (stub_unimpl_fail, stub_access_denied,
         stub_inv_handle, stub_not_supported, stub_invalid_func,
         stub_nte_bad_algid) return 0 with SetLastError(), which means success
         for DWORD/LSTATUS/HRESULT/NTSTATUS APIs; new rows using them must carry
         a '/* fail-zero: <reason> */' comment confirming the API's failure value
         is 0/NULL/FALSE (or '/* safe: <reason> */').
       - unknown stub_* handlers and unknown macros inside g_syscalls[] fail.
  2. New raw Windows status/error numbers must not appear outside the shared
     constants headers (kernel/core/win_const.h, user/ntdll/ntdll_int.h):
       - raw non-zero literals (including multi-line calls and ternary result
         branches) passed to Win32/ntdll/Winsock error-reporting helpers
       - raw NTSTATUS / HRESULT hex literals (case-insensitive, with optional
         64-bit sign-extension prefix 0xFFFFFFFF; use '/* not-status: <reason> */'
         on a line whose hex literal is not a Windows status, such as WM_KEYUP
         lParam bits or a CPUID leaf test)
       - kernel or user/ #define of a Windows error/status name (ERROR_*,
         STATUS_*, WSA*, DIERR_*, HRESULT_*, SEC_E_*, CRYPT_E_*, STG_E_*,
         CO_E_*, CLASS_E_*, DISP_E_*, AUDCLNT_E_*, XAUDIO2_E_*, MMSYSERR_*,
         etc.; honours '/* not-status: <reason> */' for hardware register
         defines) or kernel redefinition of any name already in
         kernel/core/win_const.h
  3. Hand-written source files over 2,000 lines emit a warning when they newly
     cross 2,000 lines or grow past their recorded baseline.
  4. Stale baseline entries (fixed legacy items, lowered counts, or oversized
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
  - Any g_syscalls[] row whose handler has the same name as its exported function
    or its A/W partner (whether written via KS(MyFunc) or { "dll", "MyFunc",
    MyFunc, 1 }), or an unmarked row pointing at a custom non-stub_* helper not
    listed in SUCCESS_STUBS or ZERO_FAIL_STUBS, is not inspected for its body.
  - Non-zero failure stubs in KNOWN_FAILURE_STUBS (such as stub_err_unimpl,
    stub_e_notimpl, stub_neg1) are accepted without checking whether the target
    API returns BOOL (where any non-zero value means TRUE).
  - The 'safe:' check enforces >= 2 non-trivial words but does not syntactically
    verify that a specific program name is included in the comment.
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
import bisect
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

# Stub handlers in g_syscalls[] that report success (TRUE, S_OK, 0, or a dummy handle)
# without implementing the requested operation. stub_zero and stub_k32_null are included
# because 0 is S_OK / ERROR_SUCCESS for HRESULT / LSTATUS APIs.
SUCCESS_STUBS = {
    "stub_one",
    "stub_s_ok",
    "stub_zero",
    "stub_k32_true",
    "stub_k32_null",
    "stub_k32_handle",
    "stub_dummy_accel",
    "stub_ret_a0",
    "di_ok",
    "xa_ok",
    "xa_initialize",
    "wsock_async_gethostbyname",
}

# Stub handlers that call fail(...) -> return 0 with SetLastError().
# Returning 0 is failure only for BOOL / HANDLE / pointer APIs, and is ERROR_SUCCESS /
# S_OK for DWORD / LSTATUS / HRESULT / NTSTATUS APIs.
ZERO_FAIL_STUBS = {
    "stub_unimpl_fail",
    "stub_access_denied",
    "stub_inv_handle",
    "stub_not_supported",
    "stub_invalid_func",
    "stub_nte_bad_algid",
}

# Stub handlers that return a non-zero error code / INVALID_HANDLE_VALUE / -1.
KNOWN_FAILURE_STUBS = {
    "stub_e_notimpl",
    "stub_e_notfound",
    "stub_e_invalidarg",
    "stub_inv_h",
    "stub_err_unimpl",
    "stub_err_not_supported",
    "stub_ret_not_supported",
    "stub_status_not_impl",
    "stub_nt_notsup",
    "stub_nte_notsup",
    "stub_mmsys_nodriver",
    "stub_trust_nosig",
    "stub_iphlp_notsup",
    "stub_reg_access_denied",
    "stub_reg_notfound",
    "stub_cr_none",
    "stub_ras_err",
    "stub_esent_err",
    "stub_pdh_err",
    "stub_ldap_down",
    "stub_neg1",
    "stub_clr_none",
    "stub_gdip_unimpl",
    "stub_joy_unplugged",
    "sock_unimpl",
    "sec_unsupported",
    "wsock_cancel_async",
}

# Known table macros allowed directly inside g_syscalls[] in kernel/win32/win32_table.c.
KNOWN_SYSCALL_MACROS = {
    "K", "KS", "U", "UE", "UES", "GE", "GES", "KE", "KES", "SK", "SKS",
    "PE", "NVE", "WSN", "WSNS", "WSO", "WSOCKN", "WSOCKNS", "WSOCKO", "USPE",
    "USER32_LIST", "GDI32_LIST", "USP10_LIST", "FILE32_LIST", "SYNC32_LIST",
    "NLS32_LIST", "PETRAGPU_LIST", "PETRANV_LIST", "SOCK32_LIST",
    "SOCK32_ORD", "WSOCK32_ORD",
}

TRIVIAL_WORDS = {"stub", "stubs", "todo", "fixme", "ok", "noop", "no-op", "safe", "hack", "yes", "true"}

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

_SYSCALL_ENTRY_RE = re.compile(
    r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*([A-Za-z_][A-Za-z0-9_]*)(\s*,\s*1)?\s*\}'
)
_ORDINAL_ENTRY_RE = re.compile(
    r'\b(WSO|WSOCKO)\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*,\s*([0-9]+)\s*\)'
)

_SAFE_COMMENT_RE = re.compile(r'^safe\s*:\s*(.+)', re.IGNORECASE | re.DOTALL)
_FAIL_ZERO_COMMENT_RE = re.compile(r'^(?:fail-zero|safe)\s*:\s*(.+)', re.IGNORECASE | re.DOTALL)
_NOT_STATUS_COMMENT_RE = re.compile(r'^not-status\s*:\s*(.+)', re.IGNORECASE | re.DOTALL)
_BANNER_COMMENT_RE = re.compile(r'^[-=*_\s]+.*\b(?:dll|table|stubs?)\b[-=*_\s]*$|^[-=*_]{3,}', re.IGNORECASE)


def _strip_comments_and_strings(text):
    """Replace C/C++ comments and string/char contents with spaces, preserving newlines."""
    def repl(match):
        s = match.group(0)
        nl = s.count("\n")
        if s[0] == "/":
            return ("\n" * nl) if nl else " "
        return s[0] + (("\n" * nl) if nl else "") + s[-1]
    return _C_TOKEN_RE.sub(repl, text)


def _strip_comments_keep_offsets(text):
    """Replace C/C++ comments with spaces of identical length (preserving every offset)."""
    def repl(match):
        s = match.group(0)
        if s[0] != "/":
            return s
        return "".join("\n" if ch == "\n" else " " for ch in s)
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
            "win32_table_success_stubs": [],
            "win32_table_zero_fail_stubs": [],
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


def _line_starts(text):
    starts = [0]
    for line in text.splitlines(keepends=True):
        starts.append(starts[-1] + len(line))
    return starts


def _offset_to_line_col(line_starts, off):
    idx = bisect.bisect_right(line_starts, off) - 1
    if idx < 0:
        idx = 0
    if idx >= len(line_starts) - 1:
        idx = max(0, len(line_starts) - 2)
    return idx, off - line_starts[idx]


def _iter_comment_bodies(fragment):
    for m in re.finditer(r'/\*(.*?)\*/|//([^\n]*)', fragment, re.DOTALL):
        body = m.group(1) if m.group(1) is not None else m.group(2)
        body = re.sub(r'^\s*\*+\s?', '', body, flags=re.MULTILINE).strip()
        if body:
            yield body


def _has_reason(fragment, marker_re):
    """Return True if any single comment in fragment starts with '<marker>: <reason>' (>= 2 words)."""
    for body in _iter_comment_bodies(fragment):
        if _BANNER_COMMENT_RE.match(body):
            continue
        m = marker_re.match(body)
        if not m:
            continue
        reason = m.group(1).strip()
        words = [w.lower() for w in re.findall(r'[A-Za-z0-9_]+(?:-[A-Za-z0-9_]+)*', reason)]
        meaningful = [w for w in words if w not in TRIVIAL_WORDS]
        if len(meaningful) >= 2:
            return True
    return False


def _line_has_not_status_comment(raw_line):
    return _has_reason(raw_line, _NOT_STATUS_COMMENT_RE)


def _immediate_trailing_comments(text, pos):
    """Collect comments immediately after pos (before any next code token or blank line).

    Allows optional trailing comma, horizontal whitespace, and comments (including
    multi-line /* ... */ comments starting on the same line). Stops at the first
    non-comment token (such as '{', 'X(', 'KS(', '}') or a newline outside a comment.
    """
    n = len(text)
    i = pos
    seen_comma = False
    comments = []
    while i < n:
        ch = text[i]
        if ch in " \t":
            i += 1
            continue
        if ch == "," and not seen_comma and not comments:
            seen_comma = True
            i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i)
            end = n if nl == -1 else nl
            comments.append(text[i:end])
            break
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            end_c = text.find("*/", i + 2)
            if end_c == -1:
                break
            comments.append(text[i:end_c + 2])
            i = end_c + 2
            continue
        break
    return " ".join(comments)


def _entry_has_comment(text, clean, lines, line_starts, start_off, end_off, start_idx, end_idx, marker_re):
    # 1. Immediate trailing comment right after this entry (supports multi-line /* ... */
    #    and stops before any next row/macro token of any form).
    trailing = _immediate_trailing_comments(text, end_off)
    if _has_reason(trailing, marker_re):
        return True
    # 2. Inline comment strictly inside this entry's own span (start_off..end_off).
    if _has_reason(text[start_off:end_off], marker_re):
        return True
    # 3. Contiguous pure-comment lines immediately above, ONLY if this entry is the sole
    #    code entry on its line(s) AND every scanned line above has zero code tokens in clean.
    if clean[line_starts[start_idx]:start_off].strip():
        return False
    line_end = line_starts[end_idx + 1] if end_idx + 1 < len(line_starts) else len(clean)
    after_clean = clean[end_off:line_end].strip().lstrip(",").rstrip("\\").strip()
    if after_clean:
        return False

    def line_is_pure_comment(idx):
        le = line_starts[idx + 1] if idx + 1 < len(line_starts) else len(clean)
        return clean[line_starts[idx]:le].strip() == "" and lines[idx].strip() != ""

    # Walk contiguous pure-comment lines upward; combine adjacent '//' lines into one comment.
    idx = start_idx - 1
    slash_lines = []
    while idx >= 0:
        if not line_is_pure_comment(idx):
            break
        stripped = lines[idx].strip()
        if stripped.startswith("//"):
            body = stripped[2:].strip()
            if _BANNER_COMMENT_RE.match(body):
                break
            slash_lines.append(body)
            idx -= 1
            continue
        if slash_lines:
            slash_lines.reverse()
            if _has_reason("// " + " ".join(slash_lines), marker_re):
                return True
            slash_lines = []
        if stripped.endswith("*/"):
            buf = [lines[idx]]
            j = idx
            while j >= 0 and "/*" not in lines[j]:
                j -= 1
                if j >= 0:
                    if not line_is_pure_comment(j):
                        j = -1
                        break
                    buf.append(lines[j])
            if j < 0:
                break
            buf.reverse()
            block_src = "\n".join(buf)
            if _has_reason(block_src, marker_re):
                return True
            if any(_BANNER_COMMENT_RE.match(b) for b in _iter_comment_bodies(block_src)):
                break
            idx = j - 1
            continue
        break
    if slash_lines:
        slash_lines.reverse()
        if _has_reason("// " + " ".join(slash_lines), marker_re):
            return True
    return False


def _is_same_or_aw_alias(fn, handler):
    if handler == fn:
        return True
    if fn.endswith("A") and handler == fn[:-1] + "W":
        return True
    if fn.endswith("W") and handler == fn[:-1] + "A":
        return True
    return False


def _scan_net_ordinal_macros(table_clean, uncommented, zero_fail, unknown_stubs, parse_errs):
    """Scan SOCK32_ORD(X) and WSOCK32_ORD(X) macro lists in kernel/net/net.h."""
    used_macros = [
        (name, dll)
        for name, dll in (("SOCK32_ORD", "ws2_32.dll"), ("WSOCK32_ORD", "wsock32.dll"))
        if re.search(rf'\b{name}\s*\(', table_clean)
    ]
    if not used_macros:
        return
    rel = "kernel/net/net.h"
    path = os.path.join(ROOT, *rel.split("/"))
    if not os.path.exists(path):
        parse_errs.append(f"{rel}: missing file referenced by g_syscalls[] ordinal macros")
        return
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    clean = _strip_comments_keep_offsets(text)
    lines = text.splitlines()
    line_starts = _line_starts(text)

    for macro_name, dll in used_macros:
        m = re.search(rf'^\s*#\s*define\s+{macro_name}\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)\s*(.*)$', clean, re.MULTILINE)
        if not m:
            parse_errs.append(f"{rel}: could not locate #define {macro_name}(...) macro")
            continue
        param = re.escape(m.group(1))
        start = m.start()
        end = m.end()
        while end < len(clean) and clean[end - 1:end] == "\\":
            nl = clean.find("\n", end)
            if nl == -1:
                end = len(clean)
                break
            next_nl = clean.find("\n", nl + 1)
            end = len(clean) if next_nl == -1 else next_nl
        for xm in re.finditer(rf'\b{param}\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*,\s*([0-9]+)\s*\)', clean[start:end]):
            handler, ordinal = xm.group(1), xm.group(2)
            abs_s, abs_e = start + xm.start(), start + xm.end()
            s_idx, _ = _offset_to_line_col(line_starts, abs_s)
            e_idx, _ = _offset_to_line_col(line_starts, abs_e)
            if handler.startswith("stub_") and handler not in SUCCESS_STUBS and handler not in ZERO_FAIL_STUBS and handler not in KNOWN_FAILURE_STUBS:
                unknown_stubs.append((rel, f"{dll}!#{ordinal}", s_idx + 1, handler))
            elif handler in SUCCESS_STUBS:
                if not _entry_has_comment(text, clean, lines, line_starts, abs_s, abs_e, s_idx, e_idx, _SAFE_COMMENT_RE):
                    uncommented.append((rel, f"{dll}!#{ordinal}={handler}", s_idx + 1, handler))
            elif handler in ZERO_FAIL_STUBS:
                if not _entry_has_comment(text, clean, lines, line_starts, abs_s, abs_e, s_idx, e_idx, _FAIL_ZERO_COMMENT_RE):
                    zero_fail.append((rel, f"{dll}!#{ordinal}={handler}", s_idx + 1, handler))


def scan_win32_table_stubs():
    """Find uncommented success/zero-fail stubs, unknown stub_* handlers, and unknown macros in g_syscalls[]."""
    rel = "kernel/win32/win32_table.c"
    path = os.path.join(ROOT, *rel.split("/"))
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()

    clean = _strip_comments_keep_offsets(text)
    m_start = re.search(r'\bconst\s+SysEntry\s+g_syscalls\s*\[\s*\]\s*=\s*\{', clean)
    if not m_start:
        return [], [], [], [f"{rel}: could not locate g_syscalls[] table"]
    body_start = m_start.end()
    m_end = re.search(r'\n\};', clean[body_start:])
    body_end = body_start + m_end.start() if m_end else len(clean)

    lines = text.splitlines()
    line_starts = _line_starts(text)

    uncommented = []
    zero_fail = []
    unknown_stubs = []
    parse_errs = []

    def check_row(dll, fn, handler, marked_stub, start_off, end_off):
        start_idx, _ = _offset_to_line_col(line_starts, start_off)
        end_idx, _ = _offset_to_line_col(line_starts, end_off)
        if (handler.startswith("stub_") and handler not in SUCCESS_STUBS
                and handler not in ZERO_FAIL_STUBS and handler not in KNOWN_FAILURE_STUBS):
            unknown_stubs.append((rel, f"{dll}!{fn}", start_idx + 1, handler))
            return
        if handler in ZERO_FAIL_STUBS:
            if not _entry_has_comment(text, clean, lines, line_starts, start_off, end_off, start_idx, end_idx, _FAIL_ZERO_COMMENT_RE):
                zero_fail.append((rel, f"{dll}!{fn}={handler}", start_idx + 1, handler))
            return
        needs_safe = False
        if handler in SUCCESS_STUBS:
            needs_safe = True
        elif marked_stub and handler not in KNOWN_FAILURE_STUBS and not _is_same_or_aw_alias(fn, handler):
            needs_safe = True
        if needs_safe and not _entry_has_comment(text, clean, lines, line_starts, start_off, end_off, start_idx, end_idx, _SAFE_COMMENT_RE):
            uncommented.append((rel, f"{dll}!{fn}={handler}", start_idx + 1, handler))

    body_clean = clean[body_start:body_end]

    # Match every '{ ... }' initializer row in g_syscalls[] on comment-stripped text
    # so inline comments inside braces do not hide rows, and report unparsed rows.
    for bm in re.finditer(r'\{[^{}]*\}', body_clean):
        abs_start = body_start + bm.start()
        abs_end = body_start + bm.end()
        m = _SYSCALL_ENTRY_RE.fullmatch(bm.group(0))
        if not m:
            ln, _ = _offset_to_line_col(line_starts, abs_start)
            parse_errs.append(f"{rel}:{ln + 1}: could not parse g_syscalls[] row: {lines[ln].strip()}")
            continue
        check_row(m.group(1), m.group(2), m.group(3), bool(m.group(4)), abs_start, abs_end)

    # Report any unrecognised macro invocation outside '{ ... }' rows in g_syscalls[].
    outside_braces = re.sub(r'\{[^{}]*\}', lambda m: "".join("\n" if c == "\n" else " " for c in m.group(0)), body_clean)
    for mm in re.finditer(r'\b([A-Za-z_][A-Za-z0-9_]*)\s*\(', outside_braces):
        mname = mm.group(1)
        if mname not in KNOWN_SYSCALL_MACROS:
            ln, _ = _offset_to_line_col(line_starts, body_start + mm.start())
            parse_errs.append(
                f"{rel}:{ln + 1}: unrecognised macro '{mname}(...)' in g_syscalls[] "
                f"(add to KNOWN_SYSCALL_MACROS in tools/check_rules.py if intentional)"
            )

    # Also check direct ordinal-macro rows WSO(fn, n) / WSOCKO(fn, n) and net.h ordinal lists.
    for om in _ORDINAL_ENTRY_RE.finditer(clean, body_start, body_end):
        dll = "ws2_32.dll" if om.group(1) == "WSO" else "wsock32.dll"
        check_row(dll, f"#{om.group(3)}", om.group(2), False, om.start(), om.end())
    _scan_net_ordinal_macros(body_clean, uncommented, zero_fail, unknown_stubs, parse_errs)

    return uncommented, zero_fail, unknown_stubs, parse_errs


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


def build_current_snapshot():
    uncommented, zero_fail, unknown_stubs, parse_errs = scan_win32_table_stubs()
    if parse_errs:
        raise RuntimeError("; ".join(parse_errs))
    if unknown_stubs:
        raise RuntimeError(f"unknown stub_* handlers in win32_table.c: {unknown_stubs[:5]}")
    raw_hits, local_defines, dup_defines = scan_raw_status_numbers()
    if dup_defines:
        raise RuntimeError(f"unexpected duplicate win_const.h defines: {dup_defines[:5]}")
    oversized = scan_oversized_files()

    raw_counts = collections.Counter(f"{rel}:{tok}" for rel, _, tok, _, _ in raw_hits)
    return {
        "win32_table_success_stubs": sorted({key for _, key, _, _ in uncommented}),
        "win32_table_zero_fail_stubs": sorted({key for _, key, _, _ in zero_fail}),
        "local_status_defines": sorted({f"{rel}:{name}" for rel, _, name, _ in local_defines}),
        "raw_status_numbers": dict(sorted(raw_counts.items())),
        "oversized_files": dict(sorted(oversized.items())),
    }


def tighten_baseline(existing, current):
    """Return a tightened copy of existing baseline: only remove or lower entries, never add/raise."""
    cur_stubs = set(current["win32_table_success_stubs"])
    cur_zfail = set(current["win32_table_zero_fail_stubs"])
    cur_defs = set(current["local_status_defines"])
    cur_raw = current["raw_status_numbers"]
    cur_sizes = current["oversized_files"]

    new_stubs = sorted(k for k in existing.get("win32_table_success_stubs", []) if k in cur_stubs)
    new_zfail = sorted(k for k in existing.get("win32_table_zero_fail_stubs", []) if k in cur_zfail)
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
        "win32_table_success_stubs": new_stubs,
        "win32_table_zero_fail_stubs": new_zfail,
        "local_status_defines": new_defs,
        "raw_status_numbers": new_raw,
        "oversized_files": new_sizes,
    }


def diff_baseline_additions(existing, current):
    """Return list of human-readable descriptions of entries that current adds/raises over existing."""
    added = []
    old_stubs = set(existing.get("win32_table_success_stubs", []))
    for k in current["win32_table_success_stubs"]:
        if k not in old_stubs:
            added.append(f"+ stub: {k}")
    old_zfail = set(existing.get("win32_table_zero_fail_stubs", []))
    for k in current["win32_table_zero_fail_stubs"]:
        if k not in old_zfail:
            added.append(f"+ zero-fail stub: {k}")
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

    # 1. Uncommented success/zero-fail stubs and unknown stub_* handlers in win32_table.c
    base_stubs = set(baseline.get("win32_table_success_stubs", []))
    base_zfail = set(baseline.get("win32_table_zero_fail_stubs", []))
    uncommented, zero_fail, unknown_stubs, parse_errs = scan_win32_table_stubs()
    errors.extend(parse_errs)
    for rel, key, lineno, handler in unknown_stubs:
        errors.append(
            f"{rel}:{lineno}: {key} uses unclassified stub handler "
            f"'{handler}' (classify in tools/check_rules.py as SUCCESS_STUBS, ZERO_FAIL_STUBS, or KNOWN_FAILURE_STUBS)"
        )
    current_stubs = set()
    for rel, key, lineno, handler in uncommented:
        current_stubs.add(key)
        if key not in base_stubs:
            errors.append(
                f"{rel}:{lineno}: {key} uses stub handler '{handler}' without a "
                f"'/* safe: <reason> */' comment explaining why it is safe (and naming the program that needs it)"
            )
    stale_stubs = sorted(base_stubs - current_stubs)
    if stale_stubs:
        warnings.append(
            f"tools/rules_baseline.json: {len(stale_stubs)} resolved legacy stub entry(s) can be "
            f"removed with --update-baseline (e.g. {stale_stubs[0]})"
        )
    current_zfail = set()
    for rel, key, lineno, handler in zero_fail:
        current_zfail.add(key)
        if key not in base_zfail:
            errors.append(
                f"{rel}:{lineno}: {key} uses zero-returning fail stub '{handler}' without a "
                f"'/* fail-zero: <reason> */' comment confirming 0/NULL/FALSE means failure for this API"
            )
    stale_zfail = sorted(base_zfail - current_zfail)
    if stale_zfail:
        warnings.append(
            f"tools/rules_baseline.json: {len(stale_zfail)} resolved zero-fail stub entry(s) can be "
            f"removed with --update-baseline (e.g. {stale_zfail[0]})"
        )

    # 2. Raw Windows status/error numbers, local kernel defines, and duplicate shared defines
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

    # 3. Hand-written source files over MAX_FILE_LINES (warnings only)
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
            os.makedirs(os.path.join(td, "kernel", "net"))
            os.makedirs(os.path.join(td, "user", "ntdll"))

            with open(os.path.join(td, "kernel", "core", "win_const.h"), "w", encoding="utf-8") as f:
                f.write("#define ERROR_ACCESS_DENIED 5\n#define STATUS_NOT_IMPLEMENTED 0xC0000002u\n")

            with open(os.path.join(td, "kernel", "net", "net.h"), "w", encoding="utf-8") as f:
                f.write(
                    "#define SOCK32_ORD(X) \\\n"
                    "    X(accept, 1) X(stub_one, 201) X(stub_s_ok, 204) /* safe: caller ignores 204 */\n"
                    "#define WSOCK32_ORD(X) \\\n"
                    "    X(accept, 1) X(stub_s_ok, 202)\n"
                )

            with open(os.path.join(td, "kernel", "win32", "win32_table.c"), "w", encoding="utf-8") as f:
                f.write(
                    'const SysEntry g_syscalls[] = {\n'
                    '    SOCK32_ORD(WSO)\n'
                    '    WSOCK32_ORD(WSOCKO)\n'
                    '    { "foo.dll", "LegacyOk", stub_one, 1 },\n'
                    '    { "foo.dll", "HandlerChanged", stub_one, 1 },\n'
                    '    { "foo.dll", "NewBadBare", stub_one, 1 },\n'
                    '    { "foo.dll", "NewBadUnmarkedDiOk", di_ok },\n'
                    '    { "foo.dll", "NewBadZero", stub_zero, 1 },\n'
                    '    { "foo.dll", "NewBadNull", stub_k32_null, 1 },\n'
                    '    { "foo.dll", "NewBadUnknown", stub_mystery_ok },\n'
                    '    { "foo.dll", "NewBadInlineComment", stub_one, 1 /* note */ },\n'
                    '    WSO(stub_one, 200),\n'
                    '    WSOCKO(stub_one, 203),\n'
                    '    { "foo.dll", "NewBadAppOnly", stub_s_ok, 1 }, /* Pale Moon, Brave, WinRAR */\n'
                    '    { "foo.dll", "NewBadNotSafe", stub_s_ok, 1 }, /* not safe: caller reads output */\n'
                    '    { "foo.dll", "NewBadNoOp", stub_one, 1 }, /* safe: no-op */\n'
                    '    { "foo.dll", "NewBadNoOpStub", stub_one, 1 }, /* safe: no-op stub */\n'
                    '    /* safe: Brave ignores result */ { "foo.dll", "NewBadLeading", stub_one, 1 }, /* note */\n'
                    '    { "foo.dll", "NewBadAfterLeading", stub_one, 1 },\n'
                    '    { "foo.dll", "NewBadReused", GetThreadDesktop, 1 },\n'
                    '    { "foo.dll", "NewBadBeforeMacro", stub_one, 1 }, KS(OtherFn), /* safe: comment is on OtherFn */\n'
                    '    { "foo.dll", "NewBadSameLine", stub_one, 1 }, '
                    '{ "foo.dll", "NewGoodSameLine", stub_one, 1 }, /* safe: Brave ignores result */\n'
                    '    { "foo.dll", "NewGoodFirst", stub_one, 1 }, /* safe: Brave ignores result */ '
                    '{ "foo.dll", "NewBadSecond", stub_one, 1 },\n'
                    '    /* safe: single header comment must not approve two stubs on one line */\n'
                    '    { "foo.dll", "NewBadPairA", stub_one, 1 }, { "foo.dll", "NewBadPairB", stub_one, 1 },\n'
                    '    /* safe: app only checks non-zero handle\n'
                    '       and never dereferences it. */\n'
                    '    { "foo.dll", "NewGoodMulti", stub_k32_handle, 1 },\n'
                    '    { "foo.dll", "NewGoodTrailMulti", stub_s_ok, 1 }, /* safe: multi-line trailing\n'
                    '       reason explaining no-op */\n'
                    '    { "foo.dll", "NewGoodInline", stub_s_ok, 1 }, /* safe: trace shutdown is a no-op */\n'
                    '    { "foo.dll", "NewBadZeroFail", stub_unimpl_fail, 1 },\n'
                    '    { "foo.dll", "NewBadZeroFailNoOp", stub_unimpl_fail, 1 }, /* fail-zero: no-op */\n'
                    '    { "foo.dll", "NewGoodZeroFail", stub_unimpl_fail, 1 }, /* fail-zero: returns BOOL FALSE */\n'
                    '    { "foo.dll", "NewFailStub", stub_e_notimpl, 1 },\n'
                    '};\n'
                )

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
                "win32_table_success_stubs": [
                    "foo.dll!LegacyOk=stub_one",
                    "foo.dll!HandlerChanged=stub_zero",
                    "foo.dll!StaleFixed=stub_one",
                ],
                "win32_table_zero_fail_stubs": [],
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
                "foo.dll!HandlerChanged=stub_one",
                "foo.dll!NewBadBare=stub_one",
                "foo.dll!NewBadUnmarkedDiOk=di_ok",
                "foo.dll!NewBadZero=stub_zero",
                "foo.dll!NewBadNull=stub_k32_null",
                "unclassified stub handler 'stub_mystery_ok'",
                "foo.dll!NewBadInlineComment=stub_one",
                "ws2_32.dll!#200=stub_one",
                "wsock32.dll!#203=stub_one",
                "ws2_32.dll!#201=stub_one",
                "wsock32.dll!#202=stub_s_ok",
                "foo.dll!NewBadAppOnly=stub_s_ok",
                "foo.dll!NewBadNotSafe=stub_s_ok",
                "foo.dll!NewBadNoOp=stub_one",
                "foo.dll!NewBadNoOpStub=stub_one",
                "foo.dll!NewBadLeading=stub_one",
                "foo.dll!NewBadAfterLeading=stub_one",
                "foo.dll!NewBadReused=GetThreadDesktop",
                "foo.dll!NewBadBeforeMacro=stub_one",
                "foo.dll!NewBadSameLine=stub_one",
                "foo.dll!NewBadSecond=stub_one",
                "foo.dll!NewBadPairA=stub_one",
                "foo.dll!NewBadPairB=stub_one",
                "foo.dll!NewBadZeroFail=stub_unimpl_fail",
                "foo.dll!NewBadZeroFailNoOp=stub_unimpl_fail",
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
                "lines 47, 48: raw Windows status/error number '0x80070000' count increased (2 found, baseline 1)",
            ]
            for needle in expected_errs:
                assert needle in err_txt, f"missing expected error {needle!r} in:\n{err_txt}"

            # Helper-call errors must not suggest the hex-only /* not-status: ... */ opt-out.
            fail5_errs = [e for e in errs if "fail(5)" in e]
            assert fail5_errs and "not-status:" not in fail5_errs[0], fail5_errs

            forbidden_errs = [
                "LegacyOk", "NewGoodSameLine", "NewGoodFirst", "NewGoodMulti", "NewGoodTrailMulti",
                "NewGoodInline", "NewGoodZeroFail", "NewFailStub", "#204", "STATUS_LU",
                "STATUS_DRIVER_OK", "w32_set_err(0)", "0xC0000080", "0x80000002", "0xC0000001",
                "0x80020000", "0x40000000", "n == 1", "(n) - 1", "e + 1",
            ]
            for needle in forbidden_errs:
                assert needle not in err_txt, f"unexpected error {needle!r} in:\n{err_txt}"

            assert len(errs) == len(expected_errs), (
                f"expected {len(expected_errs)} errors, got {len(errs)}:\n{err_txt}"
            )

            expected_warns = [
                "foo.dll!HandlerChanged=stub_zero",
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

            # Verify malformed row and missing g_syscalls[] table errors, plus RuntimeError handling
            # in --update-baseline and --accept-baseline (must exit 1 without altering baseline).
            tbl_path = os.path.join(td, "kernel", "win32", "win32_table.c")
            with open(tbl_path, encoding="utf-8") as f:
                orig_tbl = f.read()
            with open(BASELINE_PATH, encoding="utf-8") as f:
                orig_base_txt = f.read()
            with open(tbl_path, "w", encoding="utf-8") as f:
                f.write('const SysEntry g_syscalls[] = {\n    { "bad_row_only_one_field" },\n};\n')
            m_errs, _ = run_checks()
            assert any("could not parse g_syscalls[] row" in e for e in m_errs), m_errs
            orig_stdout = sys.stdout
            with open(os.devnull, "w") as devnull:
                sys.stdout = devnull
                rc_bad_upd = main(["--update-baseline"])
                rc_bad_acc = main(["--accept-baseline"])
            sys.stdout = orig_stdout
            assert rc_bad_upd == 1 and rc_bad_acc == 1, (rc_bad_upd, rc_bad_acc)
            with open(BASELINE_PATH, encoding="utf-8") as f:
                assert f.read() == orig_base_txt, "baseline was modified on error"
            with open(tbl_path, "w", encoding="utf-8") as f:
                f.write("const SysEntry g_syscalls[] = {\n    UNKNOWN_MACRO(Foo, stub_one)\n};\n")
            m_errs, _ = run_checks()
            assert any("unrecognised macro 'UNKNOWN_MACRO(...)'" in e for e in m_errs), m_errs
            with open(tbl_path, "w", encoding="utf-8") as f:
                f.write("int no_table_here = 1;\n")
            m_errs, _ = run_checks()
            assert any("could not locate g_syscalls[] table" in e for e in m_errs), m_errs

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

            # Verify unknown CLI flags are rejected with a non-zero exit code.
            orig_stderr = sys.stderr
            try:
                with open(os.devnull, "w") as devnull:
                    sys.stderr = devnull
                    rc_bad_arg = main(["--selftest"])
            finally:
                sys.stderr = orig_stderr
            assert rc_bad_arg != 0, f"unknown flag should fail, got {rc_bad_arg}"

            # Restore table without unclassified stub and without duplicate win_const define,
            # then exercise CLI main(["--update-baseline"]) and main(["--accept-baseline"]).
            with open(tbl_path, "w", encoding="utf-8") as f:
                f.write(orig_tbl.replace("stub_mystery_ok", "stub_one"))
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
            assert tightened["win32_table_success_stubs"] == ["foo.dll!LegacyOk=stub_one"]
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
        description="Run static source checks (stubs, raw Windows status/error numbers, file sizes).",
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
            f"{len(tightened['win32_table_success_stubs'])} legacy stubs, "
            f"{len(tightened['win32_table_zero_fail_stubs'])} legacy zero-fail stubs, "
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
            f"{len(current['win32_table_success_stubs'])} legacy stubs, "
            f"{len(current['win32_table_zero_fail_stubs'])} legacy zero-fail stubs, "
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
