/* shimfix.c -- PetraOS Live Compatibility Self-Diagnostics & TCC Shim Builder.
 *
 * Inspects the kernel's structured compatibility diagnostic ring buffer
 * (PetraDiagQuery), generates a C shim (either via \\.\pipe\ai with --ai or a
 * clean safe template), compiles C:\PetraOS\shims\<dll>_shim.dll via TinyCC,
 * and optionally re-launches the program to verify the fix. The same without
 * commands: Settings, Compatibility, and the tool fix_program of the assistant.
 *
 * Usage:
 *   shimfix                  Show latest diagnostic and build shim interactively / automatically
 *   shimfix --list           List recent kernel compatibility diagnostics
 *   shimfix --show [idx]     Print JSON diagnostic at index idx (default 0)
 *   shimfix --auto [--ai] [--ret N] [--run]
 *   shimfix --dll <dll> --fn <fn> [--ret N] [--ai]     --ret or --ai replace an earlier version
 *   shimfix --remove --dll <dll> --fn <fn>
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#define MINI_HAVE_CRT
#include "ui.h"
#include "ai_client.h"

typedef unsigned __int64 u64;
typedef unsigned __int32 u32;

typedef u64(WINAPI *FnDiagQuery)(u32 index, char *out_buf, u32 cap);
static FnDiagQuery pfn_diag;

static int valid_ident(const char *s)
{
    if (!s || (!isalpha((unsigned char)s[0]) && s[0] != '_')) {
        return 0;
    }

    for (const char *p = s; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_') {
            return 0;
        }
    }
    return 1;
}

/* DLL stems become part of file paths and command lines: ASCII alnum, '_' or '-',
 * and must start with alnum or '_' (never empty or leading '-'). */
static int valid_dll_stem(const char *stem)
{
    if (!stem || (!isalnum((unsigned char)stem[0]) && stem[0] != '_')) {
        return 0;
    }

    for (const char *p = stem + 1; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') {
            return 0;
        }
    }
    return 1;
}

static void dll_stem(const char *dll, char *out, size_t cap)
{
    const char *base = dll;
    for (const char *p = dll; *p; p++) {
        if (*p == '\\' || *p == '/') {
            base = p + 1;
        }
    }

    size_t n = strlen(base);
    if (n > 4 && _stricmp(base + n - 4, ".dll") == 0) {
        n -= 4;
    }

    if (n >= cap) {
        n = cap - 1;
    }

    for (size_t i = 0; i < n; i++) {
        out[i] = (char)tolower((unsigned char)base[i]);
    }
    out[n] = 0;
}

static int run_process_wait(const char *cmdline, DWORD *exit_code)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "%s", cmdline);

    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return 0;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (exit_code) {
        *exit_code = code;
    }

    return 1;
}

static int is_ident_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

static int match_sym_value(const char *p, unsigned long long *out)
{
    static const struct {
        const char *name;
        unsigned long long val;
    } syms[] = {
        {"S_OK", 0ULL},
        {"FALSE", 0ULL},
        {"NULL", 0ULL},
        {"ERROR_SUCCESS", 0ULL},
        {"TRUE", 1ULL},
        {"S_FALSE", 1ULL},
        {"INVALID_HANDLE_VALUE", 0xFFFFFFFFFFFFFFFFULL},
        {"E_NOTIMPL", (unsigned long long)(DWORD)E_NOTIMPL},
        {"E_FAIL", (unsigned long long)(DWORD)E_FAIL},
        {"E_INVALIDARG", (unsigned long long)(DWORD)E_INVALIDARG},
        {"E_ACCESSDENIED", (unsigned long long)(DWORD)E_ACCESSDENIED},
        {"ERROR_NOT_SUPPORTED", ERROR_NOT_SUPPORTED},
        {"ERROR_CALL_NOT_IMPLEMENTED", ERROR_CALL_NOT_IMPLEMENTED},
    };
    for (size_t i = 0; i < sizeof syms / sizeof *syms; i++) {
        size_t n = strlen(syms[i].name);
        if (strncmp(p, syms[i].name, n) == 0 && !is_ident_char(p[n])) {
            *out = syms[i].val;
            return 1;
        }
    }
    return 0;
}

static int parse_u64(const char *s, unsigned long long *out, int allow_trailing)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }

    if (!*s) {
        return 0;
    }

    char *end = NULL;
    unsigned long long val = 0;

    if (*s == '-') {
        if (!isdigit((unsigned char)s[1])) {
            return 0;
        }

        long long sv = _strtoi64(s, &end, 0);

        if (end == s) {
            return 0;
        }

        val = (unsigned long long)sv;
    } else {
        if (*s == '+') {
            s++;
        }

        if (!isdigit((unsigned char)*s)) {
            return 0;
        }

        val = _strtoui64(s, &end, 0);

        if (end == s) {
            return 0;
        }
    }

    int suf = 0;
    while ((*end == 'u' || *end == 'U' || *end == 'l' || *end == 'L') && suf < 3) {
        end++;
        suf++;
    }

    if (is_ident_char(*end)) {
        return 0;
    }

    if (!allow_trailing) {
        while (*end == ' ' || *end == '\t') {
            end++;
        }

        if (*end != 0) {
            return 0;
        }
    }

    *out = val;
    return 1;
}

static void format_u64_literal(unsigned long long v, char *out, size_t cap)
{
    if (v > 0xFFFFULL) {
        snprintf(out, cap, "0x%llXULL", v);
    } else {
        snprintf(out, cap, "%lluULL", v);
    }
}

static int strip_think_blocks(char *s)
{
    for (;;) {
        char *open = strstr(s, "<think>");
        if (!open) {
            break;
        }

        char *close = strstr(open + 7, "</think>");
        if (!close) {
            return 0;
        }

        close += 8;
        memmove(open, close, strlen(close) + 1);
    }

    char *close = strstr(s, "</think>");
    if (close) {
        close += 8;
        memmove(s, close, strlen(close) + 1);
    }

    return 1;
}

static const char *skip_hspace(const char *p)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static int parse_const_value(const char *p, unsigned long long *out)
{
    return match_sym_value(p, out) || parse_u64(p, out, 1);
}

static int parse_return_expr(const char *text, char *value, size_t cap)
{
    for (const char *p = text; (p = strstr(p, "return")) != NULL; p += 6) {
        if (p > text && is_ident_char(p[-1])) {
            continue;
        }

        if (!isspace((unsigned char)p[6]) && p[6] != '(') {
            continue;
        }

        const char *r = p + 6;
        while (*r == ' ' || *r == '\t' || *r == '\r' || *r == '\n') {
            r++;
        }

        /* Unwrap leading parentheses: either a parenthesized literal like `return (0);`
           or a C-style cast like `return (HRESULT)E_NOTIMPL;`. */
        while (*r == '(') {
            const char *inner = skip_hspace(r + 1);

            unsigned long long tmp = 0;
            if (parse_const_value(inner, &tmp)) {
                r = inner;
                break;
            }

            const char *close = inner;
            while (*close && *close != ')' && *close != ';' && *close != '\n' && *close != '\r') {
                close++;
            }

            if (*close != ')') {
                break;
            }

            r = skip_hspace(close + 1);
        }

        unsigned long long v = 0;
        if (parse_const_value(r, &v)) {
            format_u64_literal(v, value, cap);
            return 1;
        }
    }
    return 0;
}

/* Asks the AI for the number that the function returns. Nothing else of its answer is used, so that
   no code of a model gets into the programs that load the shim. */
static int ask_ai_value(const char *dll, const char *fn, const char *exe, char *value, size_t cap)
{
    static char text[32768];
    static char line[65536];
    char req[1024], delta[4096];
    int n = 0, len = 0, done = 0, had_err = 0;
    text[0] = 0;

    HANDLE h = ai_connect(1);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "shimfix: the AI service (ai.exe) does not start\n");
        return 0;
    }

    snprintf(req, sizeof req,
             "{\"feature\":\"fix\",\"tier\":\"auto\",\"prompt\":\"%s%s needs the function %s of "
             "%s, which PetraOS does not have.\"}\n",
             exe[0] ? "The program " : "A program", exe, fn, dll);

    if (!ai_send(h, req, (int)strlen(req))) {
        fprintf(stderr, "shimfix: failed to send request to AI service\n");
        CloseHandle(h);
        return 0;
    }

    while (!done) {
        DWORD got = 0;
        char *p = line, *nl;

        if (!ReadFile(h, line + n, (DWORD)(sizeof line - 1 - (size_t)n), &got, NULL) || !got) {
            break;
        }

        n += (int)got;
        line[n] = 0;
        for (; (nl = strchr(p, '\n')) != NULL; p = nl + 1) {
            *nl = 0;

            if (ai_json_str(p, "delta", delta, (int)sizeof delta)) {
                size_t dlen = strlen(delta);
                if ((size_t)len + dlen + 1 < sizeof text) {
                    memcpy(text + len, delta, dlen + 1);
                    len += (int)dlen;
                }
            } else if (ai_json_str(p, "error", delta, (int)sizeof delta)) {
                fprintf(stderr, "shimfix: %s\n", delta);
                had_err = 1;
                done = 1;
            } else if (strstr(p, "\"done\":true")) {
                done = 1;
            }
        }
        n = (int)strlen(p);
        memmove(line, p, (size_t)n + 1);

        if (n >= (int)sizeof line - 1) {
            break;
        }
    }
    CloseHandle(h);

    if (had_err) {
        return 0;
    }

    if (!strip_think_blocks(text)) {
        fprintf(stderr, "shimfix: AI output truncated inside <think> block\n");
        return 0;
    }

    if (!parse_return_expr(text, value, cap)) {
        fprintf(stderr, "shimfix: AI gave no usable return value\n");
        return 0;
    }

    return 1;
}

#define FN_HEAD "SHIM_EXPORT unsigned long long "

/* The definition of fn in the source of a shim: from *a to *b. */
static int find_fn(const char *src, const char *fn, size_t *a, size_t *b)
{
    char pat[200];
    const char *p, *e;
    snprintf(pat, sizeof pat, FN_HEAD "%s(", fn);

    if (!(p = strstr(src, pat))) {
        return 0;
    }

    e = strstr(p, "\n}");
    *a = (size_t)(p - src);

    if (!e) {
        *b = strlen(src);
        return 1;
    }

    for (e += 2; *e == '\r' || *e == '\n'; e++) {
    }
    *b = (size_t)(e - src);
    return 1;
}

static char *read_all(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }

    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = NULL;

    if (n >= 0) {
        s = (char *)malloc((size_t)n + 1);
        if (s) {
            size_t got = fread(s, 1, (size_t)n, f);
            s[got] = 0;
        }
    }

    fclose(f);
    return s;
}

/* Adds, replaces (replace = 1) or removes (remove = 1) fn in the shim of dll. value: C text of a
 * number. */
static int build_shim(const char *dll, const char *fn, const char *value, int replace, int remove)
{
    char stem[64], src_path[260], tmp_src_path[280], dll_path[260], def_path[260], cmd[800];
    size_t a = 0, b = 0;
    int has, wrote_tmp = 0;
    char *src;
    FILE *wf;
    DWORD code = 1;

    if (!valid_ident(fn)) {
        fprintf(stderr, "shimfix: invalid symbol name '%s'\n", fn);
        return 1;
    }

    dll_stem(dll, stem, sizeof stem);

    if (!valid_dll_stem(stem)) {
        fprintf(stderr, "shimfix: invalid DLL stem '%s'\n", stem);
        return 1;
    }

    CreateDirectoryA("C:\\PetraOS", NULL);
    CreateDirectoryA("C:\\PetraOS\\shims", NULL);
    snprintf(src_path, sizeof src_path, "C:\\PetraOS\\shims\\%s_shim.c", stem);
    snprintf(tmp_src_path, sizeof tmp_src_path, "C:\\PetraOS\\shims\\%s_shim.tmp.c", stem);
    snprintf(dll_path, sizeof dll_path, "C:\\PetraOS\\shims\\%s_shim.dll", stem);
    snprintf(def_path, sizeof def_path, "C:\\PetraOS\\shims\\%s_shim.def", stem);

    src = read_all(src_path);

    has = src && find_fn(src, fn, &a, &b);
    if (remove && !has) {
        fprintf(stderr, "shimfix: there is no shim for %s!%s\n", dll, fn);
        free(src);
        return 1;
    }

    if (remove || !has || replace) {
        if (has) {
            memmove(src + a, src + b, strlen(src + b) + 1);
        }

        if (remove && !strstr(src, FN_HEAD)) { /* it was the last one */
            free(src);

            if (!DeleteFileA(dll_path) && GetLastError() != ERROR_FILE_NOT_FOUND) {
                fprintf(stderr, "shimfix: cannot delete %s\n", dll_path);
                return 1;
            }

            DeleteFileA(src_path);
            DeleteFileA(def_path); /* tcc writes it next to the DLL */
            printf("shimfix: removed %s!%s\n", dll, fn);
            return 0;
        }

        wf = fopen(tmp_src_path, "wb");
        if (!wf) {
            fprintf(stderr, "shimfix: cannot write %s\n", tmp_src_path);
            free(src);
            return 1;
        }

        if (src) {
            fputs(src, wf);
        } else {
            fprintf(wf, "/* Auto-generated PetraOS compatibility shim for %s.dll */\n", stem);
            fprintf(
                wf,
                "#ifdef __TINYC__\n#define SHIM_EXPORT __attribute__((dllexport))\n#else\n#define "
                "SHIM_EXPORT __declspec(dllexport)\n#endif\n");
            fprintf(wf, "int DllMain(void *inst, unsigned int reason, void *res) { (void)inst; "
                        "(void)reason; (void)res; return 1; }\n\n");
        }

        if (!remove) {
            fprintf(wf,
                    FN_HEAD "%s(unsigned long long a0, unsigned long long a1, unsigned long long "
                            "a2, unsigned long long a3)\n{\n"
                            "    (void)a0; (void)a1; (void)a2; (void)a3;\n    return %s;\n}\n\n",
                    fn, value);
        }

        int werr = ferror(wf) != 0;
        if (fclose(wf) != 0 || werr) {
            DeleteFileA(tmp_src_path);
            fprintf(stderr, "shimfix: failed writing %s\n", tmp_src_path);
            free(src);
            return 1;
        }

        wrote_tmp = 1;
    }

    free(src);

    snprintf(cmd, sizeof cmd, "C:\\PetraOS\\system\\tcc.exe -shared -o %s %s", dll_path,
             wrote_tmp ? tmp_src_path : src_path);
    printf("shimfix: compiling %s...\n", dll_path);

    if (!run_process_wait(cmd, &code) || code != 0) {
        if (wrote_tmp) {
            DeleteFileA(tmp_src_path);
        }

        fprintf(stderr, "shimfix: tcc compile failed (exit %lu)\n", (unsigned long)code);
        return 1;
    }

    if (wrote_tmp) {
        if (!MoveFileExA(tmp_src_path, src_path, MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileA(src_path);

            if (!MoveFileA(tmp_src_path, src_path)) {
                DeleteFileA(tmp_src_path);
                fprintf(stderr, "shimfix: failed replacing %s\n", src_path);
                return 1;
            }
        }
    }

    if (remove) {
        printf("shimfix: removed %s!%s\n", dll, fn);
    } else {
        printf("shimfix: installed shim %s for %s!%s\n", dll_path, dll, fn);
    }

    return 0;
}

#define DIAG_BUF_CAP 16384

static void print_usage(void)
{
    printf("Usage:\n"
           "  shimfix --list | --show [idx]\n"
           "  shimfix [--auto] [--ai] [--ret N] [--run]\n"
           "  shimfix --dll <dll> --fn <fn> [--ret N] [--ai]\n"
           "  shimfix --remove --dll <dll> --fn <fn>\n");
}

static int cmd_list_diagnostics(char *buf, u32 cap)
{
    if (!pfn_diag) {
        fprintf(stderr, "shimfix: PetraDiagQuery unavailable\n");
        return 1;
    }

    int any = 0;
    for (u32 i = 0; i < 8; i++) {
        if (pfn_diag(i, buf, cap) == 0) {
            break;
        }

        char exe[128] = "", what[160] = "";
        ai_json_str(buf, "exe", exe, (int)sizeof exe);
        ai_json_str(buf, "what", what, (int)sizeof what);
        printf("  [%u] %s: %s\n", i, exe, what);
        any = 1;
    }

    if (!any) {
        printf("shimfix: no compatibility diagnostics recorded\n");
    }

    return 0;
}

static int cmd_show_diagnostic(int show_idx, char *buf, u32 cap)
{
    if (!pfn_diag || pfn_diag((u32)show_idx, buf, cap) == 0) {
        fprintf(stderr, "shimfix: no diagnostic at index %d\n", show_idx);
        return 1;
    }

    printf("%s\n", buf);
    return 0;
}

int main(int argc, char **argv)
{
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    pfn_diag = k32 ? (FnDiagQuery)GetProcAddress(k32, "PetraDiagQuery") : NULL;

    int list_mode = 0, show_mode = 0, show_idx = 0, use_ai = 0, rerun = 0, remove = 0, has_ret = 0;
    const char *opt_dll = NULL, *opt_fn = NULL;
    unsigned long long ret_val = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--list") == 0) {
            list_mode = 1;
        } else if (strcmp(arg, "--show") == 0) {
            show_mode = 1;

            if (i + 1 < argc && isdigit((unsigned char)argv[i + 1][0])) {
                show_idx = atoi(argv[++i]);
            }
        } else if (strcmp(arg, "--auto") == 0) {
            /* default build mode */
        } else if (strcmp(arg, "--ai") == 0) {
            use_ai = 1;
        } else if (strcmp(arg, "--run") == 0) {
            rerun = 1;
        } else if (strcmp(arg, "--remove") == 0) {
            remove = 1;
        } else if (strcmp(arg, "--dll") == 0 && i + 1 < argc) {
            opt_dll = argv[++i];
        } else if (strcmp(arg, "--fn") == 0 && i + 1 < argc) {
            opt_fn = argv[++i];
        } else if (strcmp(arg, "--ret") == 0 && i + 1 < argc) {
            const char *rv = argv[++i];
            if (!match_sym_value(rv, &ret_val) && !parse_u64(rv, &ret_val, 0)) {
                fprintf(stderr, "shimfix: invalid --ret value '%s'\n", rv);
                return 1;
            }

            has_ret = 1;
        } else if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage();
            return 0;
        }
    }

    char *buf = (char *)malloc(DIAG_BUF_CAP);
    if (!buf) {
        return 1;
    }

    int rc = 1;

    if (list_mode) {
        rc = cmd_list_diagnostics(buf, DIAG_BUF_CAP);
        goto done;
    }

    if (show_mode) {
        rc = cmd_show_diagnostic(show_idx, buf, DIAG_BUF_CAP);
        goto done;
    }

    char dll[128] = "", fn[128] = "", exe_path[260] = "";

    if (opt_dll && opt_fn) {
        snprintf(dll, sizeof dll, "%s", opt_dll);
        snprintf(fn, sizeof fn, "%s", opt_fn);
    } else {
        if (!pfn_diag || pfn_diag(0, buf, DIAG_BUF_CAP) == 0) {
            fprintf(stderr, "shimfix: no compatibility diagnostic available (run a program first "
                            "or pass --dll/--fn)\n");
            goto done;
        }

        ai_json_str(buf, "dll", dll, (int)sizeof dll);
        ai_json_str(buf, "fn", fn, (int)sizeof fn);
        ai_json_str(buf, "path", exe_path, (int)sizeof exe_path);

        if (!dll[0] || !fn[0]) {
            fprintf(stderr, "shimfix: latest diagnostic is not a missing Win32 API\n");
            goto done;
        }

        printf("shimfix: diagnosed missing API %s!%s in %s\n", dll, fn, exe_path);
    }

    char value[48];
    format_u64_literal(ret_val, value, sizeof value);

    if (use_ai && !remove) {
        if (!valid_ident(fn)) {
            fprintf(stderr, "shimfix: invalid symbol name '%s'\n", fn);
            goto done;
        }

        const char *exe_base = "";

        if (exe_path[0]) {
            const char *slash = strrchr(exe_path, '\\');
            exe_base = slash ? slash + 1 : exe_path;
        }

        if (!ask_ai_value(dll, fn, exe_base, value, sizeof value)) {
            goto done;
        }

        printf("shimfix: generated body via \\\\.\\pipe\\ai: return %s\n", value);
    }

    rc = build_shim(dll, fn, value, use_ai || has_ret, remove);
    if (rc == 0 && rerun && exe_path[0]) {
        printf("shimfix: re-running %s...\n", exe_path);

        DWORD code = 0;
        if (!run_process_wait(exe_path, &code)) {
            fprintf(stderr, "shimfix: failed to relaunch %s\n", exe_path);
            rc = 1;
        } else {
            printf("shimfix: %s exited with code %lu\n", exe_path, (unsigned long)code);
            rc = (int)code;
        }
    }

done:
    free(buf);
    return rc;
}
