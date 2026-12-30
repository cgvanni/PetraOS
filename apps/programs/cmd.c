/* cmd.c -- Independently written interactive & /c Win32 command interpreter for PetraOS
 * (X:\cmd.exe). Works seamlessly inside VS Code's ConPTY integrated terminal, Node.js
 * child_process.exec(), and the PetraOS Terminal window.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define LINE_MAX_LEN 8192
#define HIST_MAX     64

static HANDLE g_in, g_out, g_err;
static int g_is_pipe_tty = 0;
static int g_last_code = 0;
static int g_quit = 0;
static char g_hist[HIST_MAX][512];
static int g_nhist = 0;

static void out_str(HANDLE h, const char *s)
{
    DWORD n = (DWORD)strlen(s), wr = 0;
    if (n) {
        WriteFile(h, s, n, &wr, NULL);
    }
}

static void out_fmt(HANDLE h, const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (n > 0) {
        DWORD wr = 0;

        if ((size_t)n >= sizeof buf) {
            n = (int)sizeof buf - 1;
        }

        WriteFile(h, buf, (DWORD)n, &wr, NULL);
    }
}

static int ieq(const char *a, const char *b) { return _stricmp(a, b) == 0; }

/* Expand %VAR% and %ERRORLEVEL% / %CD% into dst (CON-7: preserve undefined %VAR%
   literally and support env values up to 32 KB). */
static void expand_vars(const char *src, char *dst, size_t cap)
{
    static char val[32768];
    size_t di = 0;
    for (size_t i = 0; src[i] && di + 1 < cap;) {
        if (src[i] == '%') {
            const char *end = strchr(src + i + 1, '%');
            if (end && end > src + i + 1 && (size_t)(end - (src + i + 1)) < 128) {
                char name[128];
                size_t nl = (size_t)(end - (src + i + 1));
                memcpy(name, src + i + 1, nl);
                name[nl] = 0;
                int defined = 1;
                val[0] = 0;

                if (ieq(name, "ERRORLEVEL")) {
                    snprintf(val, sizeof val, "%d", g_last_code);
                } else if (ieq(name, "CD")) {
                    GetCurrentDirectoryA((DWORD)sizeof val, val);
                } else {
                    DWORD n = GetEnvironmentVariableA(name, val, (DWORD)sizeof val);
                    if (n == 0 || n >= sizeof val) {
                        defined = 0;
                    }
                }

                if (defined) {
                    for (size_t k = 0; val[k] && di + 1 < cap; k++) {
                        dst[di++] = val[k];
                    }
                    i = (size_t)(end - src) + 1;
                    continue;
                }

                /* Undefined %name%: keep literal '%' and continue scanning at i+1
                   so subsequent %VAR% spans (e.g. "10% and %PATH%") still expand. */
                dst[di++] = src[i++];
                continue;
            }

            if (src[i + 1] == '%') {
                dst[di++] = '%';
                i += 2;
                continue;
            }
        }

        dst[di++] = src[i++];
    }
    dst[di] = 0;
}

static char *trim_ws(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = 0;
    }
    return s;
}

static int split_args(char *line, char **argv, int max_args)
{
    int argc = 0;
    char *p = line;
    while (*p && argc < max_args) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (!*p) {
            break;
        }

        char *dst = p;
        argv[argc++] = dst;
        int in_q = 0;
        while (*p && (in_q || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                in_q = !in_q;
                p++;
                continue;
            }

            *dst++ = *p++;
        }

        if (*p) {
            p++;
        }

        *dst = 0;
    }
    return argc;
}

/* ----------------------------------------------------- Built-in Commands */

static int cmd_dir(HANDLE out, int argc, char **argv)
{
    char pat[MAX_PATH];

    if (argc >= 2) {
        DWORD attr = GetFileAttributesA(argv[1]);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            size_t l = strlen(argv[1]);
            snprintf(pat, sizeof pat, "%s%s*", argv[1],
                     (l && (argv[1][l - 1] == '\\' || argv[1][l - 1] == '/')) ? "" : "\\");
        } else {
            snprintf(pat, sizeof pat, "%s", argv[1]);
        }
    } else {
        char cwd[MAX_PATH];
        GetCurrentDirectoryA(sizeof cwd, cwd);
        size_t l = strlen(cwd);
        snprintf(pat, sizeof pat, "%s%s*", cwd, (l && cwd[l - 1] == '\\') ? "" : "\\");
    }

    WIN32_FIND_DATAA fd;

    HANDLE hf = FindFirstFileA(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        out_fmt(out, "File Not Found: %s\r\n", pat);
        return 1;
    }

    unsigned long files = 0, dirs = 0;
    unsigned long long total = 0;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) {
            continue;
        }

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            out_fmt(out, "  %-14s  %s\r\n", "<DIR>", fd.cFileName);
            dirs++;
        } else {
            unsigned long long sz = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            out_fmt(out, "  %14llu  %s\r\n", sz, fd.cFileName);
            total += sz;
            files++;
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
    out_fmt(out, "  %lu file(s), %llu bytes, %lu dir(s)\r\n", files, total, dirs);
    return 0;
}

static int cmd_type(HANDLE out, int argc, char **argv)
{
    if (argc < 2) {
        out_str(out, "Usage: type <file>\r\n");
        return 1;
    }

    int rc = 0;
    for (int i = 1; i < argc; i++) {
        HANDLE hf = CreateFileA(argv[i], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                OPEN_EXISTING, 0, NULL);
        if (hf == INVALID_HANDLE_VALUE) {
            out_fmt(out, "Cannot open %s\r\n", argv[i]);
            rc = 1;
            continue;
        }

        char buf[4096];
        DWORD rd = 0;
        while (ReadFile(hf, buf, sizeof buf, &rd, NULL) && rd > 0) {
            DWORD wr = 0;
            WriteFile(out, buf, rd, &wr, NULL);
        }
        CloseHandle(hf);
    }
    return rc;
}

static int cmd_set(HANDLE out, const char *rest)
{
    while (*rest == ' ' || *rest == '\t') {
        rest++;
    }

    if (!*rest) {
        LPCH env = GetEnvironmentStrings();
        if (env) {
            const char *p = env;
            while (*p) {
                out_fmt(out, "%s\r\n", p);
                p += strlen(p) + 1;
            }
            FreeEnvironmentStringsA(env);
        }

        return 0;
    }

    /* CON-12: support `set "VAR=value"` by stripping surrounding quote pair. */
    char qbuf[LINE_MAX_LEN];

    if (rest[0] == '"') {
        const char *lq = strrchr(rest + 1, '"');
        if (lq && lq > rest + 1) {
            size_t len = (size_t)(lq - (rest + 1));
            if (len >= sizeof qbuf) {
                len = sizeof qbuf - 1;
            }

            memcpy(qbuf, rest + 1, len);
            qbuf[len] = 0;
            rest = qbuf;
        }
    }

    const char *eq = strchr(rest, '=');
    if (eq) {
        char name[256];

        size_t nl = (size_t)(eq - rest);
        if (nl >= sizeof name) {
            nl = sizeof name - 1;
        }

        memcpy(name, rest, nl);
        name[nl] = 0;
        const char *val = eq + 1;
        return SetEnvironmentVariableA(name, val[0] ? val : NULL) ? 0 : 1;
    }

    /* Prefix match */
    size_t pl = strlen(rest);
    int found = 0;

    LPCH env = GetEnvironmentStrings();
    if (env) {
        const char *p = env;
        while (*p) {
            if (_strnicmp(p, rest, pl) == 0) {
                out_fmt(out, "%s\r\n", p);
                found = 1;
            }

            p += strlen(p) + 1;
        }
        FreeEnvironmentStringsA(env);
    }

    if (!found) {
        out_fmt(out, "Environment variable %s not defined\r\n", rest);
        return 1;
    }

    return 0;
}

static int cmd_where(HANDLE out, int argc, char **argv)
{
    if (argc < 2) {
        return 1;
    }

    char full[MAX_PATH];

    DWORD n = SearchPathA(NULL, argv[1], ".exe", sizeof full, full, NULL);
    if (!n) {
        n = SearchPathA(NULL, argv[1], NULL, sizeof full, full, NULL);
    }

    if (n && n < sizeof full) {
        out_fmt(out, "%s\r\n", full);
        return 0;
    }

    out_fmt(out, "INFO: Could not find files for the given pattern(s): %s\r\n", argv[1]);
    return 1;
}

/* ----------------------------------------------------- Command Execution */

enum { RA_IN = 1, RA_OUT, RA_OUT_APP, RA_ERR, RA_ERR_APP, RA_ERR_TO_OUT, RA_OUT_TO_ERR };

typedef struct RedirAct {
    int kind;
    char path[MAX_PATH];
} RedirAct;

#define MAX_REDIR_ACTS  8
#define MAX_PIPE_STAGES 8

/* Parse redirections (<file, >file, >>file, 1>file, 1>>file, 2>file, 2>>file, 2>&1, 1>&2)
   out of src into acts[], writing the cleaned command (preserving quotes) into clean_cmd. */
static int parse_redirs(const char *src, char *clean_cmd, size_t clean_cap, RedirAct *acts,
                        int max_acts)
{
    int nacts = 0;
    size_t di = 0;
    int in_q = 0;
    const char *p = src;

    while (*p) {
        /* CON-12: '^' escapes the next character outside quotes. */
        if (!in_q && *p == '^' && p[1]) {
            if (di + 1 < clean_cap) {
                clean_cmd[di++] = p[1];
            }

            p += 2;
            continue;
        }

        if (*p == '"') {
            in_q = !in_q;

            if (di + 1 < clean_cap) {
                clean_cmd[di++] = *p;
            }

            p++;
            continue;
        }

        if (!in_q) {
            int fd = -1;
            const char *op = NULL;

            if ((*p == '0' || *p == '1' || *p == '2') && (p[1] == '>' || p[1] == '<') &&
                (p == src || p[-1] == ' ' || p[-1] == '\t')) {
                fd = *p - '0';
                op = p + 1;
            } else if (*p == '>') {
                fd = 1;
                op = p;
            } else if (*p == '<') {
                fd = 0;
                op = p;
            }

            if (op) {
                if (*op == '>' && op[1] == '&' && (op[2] == '1' || op[2] == '2')) {
                    int dst_fd = op[2] - '0';

                    if (nacts < max_acts) {
                        acts[nacts].path[0] = 0;

                        if (fd == 2 && dst_fd == 1) {
                            acts[nacts++].kind = RA_ERR_TO_OUT;
                        } else if (fd == 1 && dst_fd == 2) {
                            acts[nacts++].kind = RA_OUT_TO_ERR;
                        }
                    }

                    p = op + 3;
                    continue;
                }

                int is_in = (*op == '<');
                int append = (!is_in && op[1] == '>');
                const char *q = op + (append ? 2 : 1);
                while (*q == ' ' || *q == '\t') {
                    q++;
                }
                char path[MAX_PATH];
                size_t pi = 0;
                int pq = 0;
                while (*q && (pq || (*q != ' ' && *q != '\t' && *q != '>' && *q != '<' &&
                                     *q != '&' && *q != '|'))) {
                    if (*q == '"') {
                        pq = !pq;
                        q++;
                        continue;
                    }

                    if (pi + 1 < sizeof path) {
                        path[pi++] = *q;
                    }

                    q++;
                }
                path[pi] = 0;

                if (pi > 0 && nacts < max_acts) {
                    RedirAct *a = &acts[nacts++];
                    snprintf(a->path, sizeof a->path, "%s", path);

                    if (is_in) {
                        a->kind = RA_IN;
                    } else if (fd == 2) {
                        a->kind = append ? RA_ERR_APP : RA_ERR;
                    } else {
                        a->kind = append ? RA_OUT_APP : RA_OUT;
                    }
                }

                p = q;
                continue;
            }
        }

        if (di + 1 < clean_cap) {
            clean_cmd[di++] = *p;
        }

        p++;
    }
    clean_cmd[di] = 0;
    return nacts;
}

static int apply_redirs(const RedirAct *acts, int nacts, HANDLE *in_h, HANDLE *out_h, HANDLE *err_h,
                        HANDLE *opened, int *nopened)
{
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    for (int i = 0; i < nacts; i++) {
        const RedirAct *a = &acts[i];
        if (a->kind == RA_ERR_TO_OUT) {
            *err_h = *out_h;
        } else if (a->kind == RA_OUT_TO_ERR) {
            *out_h = *err_h;
        } else if (a->kind == RA_IN) {
            HANDLE h = CreateFileA(a->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h == INVALID_HANDLE_VALUE) {
                out_fmt(*err_h, "Cannot open input file: %s\r\n", a->path);
                return 0;
            }

            opened[(*nopened)++] = h;
            *in_h = h;
        } else {
            int app = (a->kind == RA_OUT_APP || a->kind == RA_ERR_APP);

            HANDLE h = CreateFileA(a->path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                   app ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h == INVALID_HANDLE_VALUE) {
                out_fmt(*err_h, "Cannot open output file: %s\r\n", a->path);
                return 0;
            }

            if (app) {
                SetFilePointer(h, 0, NULL, FILE_END);
            }

            opened[(*nopened)++] = h;

            if (a->kind == RA_ERR || a->kind == RA_ERR_APP) {
                *err_h = h;
            } else {
                *out_h = h;
            }
        }
    }
    return 1;
}

/* Run a single command with explicit stdio handles.
   If async_proc != NULL and the command is an external executable, launches it
   without waiting and returns its process handle in *async_proc (return 0). */
static int run_single_io(const char *raw_cmd, HANDLE base_in, HANDLE base_out, HANDLE base_err,
                         HANDLE *async_proc)
{
    if (async_proc) {
        *async_proc = NULL;
    }

    char expanded[LINE_MAX_LEN];
    expand_vars(raw_cmd, expanded, sizeof expanded);

    char *s0 = trim_ws(expanded);
    if (!*s0 || s0[0] == ':' || _strnicmp(s0, "rem ", 4) == 0 || ieq(s0, "rem")) {
        return 0;
    }

    char cleaned[LINE_MAX_LEN];
    RedirAct acts[MAX_REDIR_ACTS];
    int nacts = parse_redirs(s0, cleaned, sizeof cleaned, acts, MAX_REDIR_ACTS);

    HANDLE in_h = base_in, out_h = base_out, err_h = base_err;
    HANDLE opened[MAX_REDIR_ACTS];

    int nopened = 0;
    if (nacts > 0 && !apply_redirs(acts, nacts, &in_h, &out_h, &err_h, opened, &nopened)) {
        for (int i = 0; i < nopened; i++) {
            CloseHandle(opened[i]);
        }
        g_last_code = 1;
        return 1;
    }

    char *s = trim_ws(cleaned);
    if (!*s) {
        for (int i = 0; i < nopened; i++) {
            CloseHandle(opened[i]);
        }
        return 0;
    }

    /* Drive switch: "C:", "X:", "W:" */
    if (isalpha((unsigned char)s[0]) && s[1] == ':' && s[2] == 0) {
        char drv[4] = {s[0], ':', '\\', 0};

        int rc = SetCurrentDirectoryA(drv) ? 0 : 1;
        if (rc) {
            out_fmt(err_h, "The system cannot find the drive specified: %s\r\n", s);
        }

        for (int i = 0; i < nopened; i++) {
            CloseHandle(opened[i]);
        }
        g_last_code = rc;
        return rc;
    }

    /* Keep an intact copy (with original quotes preserved) for CreateProcessA and echo/set */
    char raw_copy[LINE_MAX_LEN];
    snprintf(raw_copy, sizeof raw_copy, "%s", s);

    /* Extract first word for builtin dispatch */
    char *argv[64];

    int argc = split_args(s, argv, 64);
    if (argc == 0) {
        for (int i = 0; i < nopened; i++) {
            CloseHandle(opened[i]);
        }
        return 0;
    }

    const char *cmd = argv[0];
    /* CON-6: when a builtin is a stage in a pipeline (async_proc != NULL), run it in
       a child `cmd.exe /c` so the downstream consumer launches immediately and drains
       the 16 KB pipe concurrently without deadlocking. */
    static const char *const k_builtins[] = {
        "exit",  "cd",  "chdir", "pwd",  "cls",  "clear", "ver",   "help",  "echo",    "echo.",
        "set",   "dir", "ls",    "type", "cat",  "mkdir", "md",    "rmdir", "rd",      "del",
        "erase", "rm",  "copy",  "cp",   "move", "mv",    "where", "kill",  "taskkill"};
    int is_builtin = 0;
    for (size_t bi = 0; bi < sizeof k_builtins / sizeof k_builtins[0]; bi++) {
        if (ieq(cmd, k_builtins[bi])) {
            is_builtin = 1;
            break;
        }
    }

    if (async_proc && is_builtin) {
        char self[MAX_PATH];

        DWORD sl = GetModuleFileNameA(NULL, self, (DWORD)sizeof self);
        if (sl > 0 && sl < sizeof self) {
            char subcmd[LINE_MAX_LEN];

            /* Pass the original unexpanded, caret-intact stage text to child cmd.exe /c
               so escaped metacharacters (e.g. ^|) are not re-parsed as operators. */
            int sn = snprintf(subcmd, sizeof subcmd, "\"%s\" /c %s", self, raw_cmd);
            if (sn < 0 || (size_t)sn >= sizeof subcmd) {
                out_str(err_h, "The input line is too long.\r\n");
                for (int i = 0; i < nopened; i++) {
                    CloseHandle(opened[i]);
                }
                g_last_code = 1;
                return 1;
            }

            STARTUPINFOA si;
            PROCESS_INFORMATION pi;
            memset(&si, 0, sizeof si);
            memset(&pi, 0, sizeof pi);
            si.cb = sizeof si;
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdInput = base_in;
            si.hStdOutput = base_out;
            si.hStdError = base_err;

            if (CreateProcessA(self, subcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
                CloseHandle(pi.hThread);
                *async_proc = pi.hProcess;
                for (int i = 0; i < nopened; i++) {
                    CloseHandle(opened[i]);
                }
                return 0;
            }
        }
    }

    int rc = 0;

    if (ieq(cmd, "exit")) {
        int code = (argc >= 2) ? atoi(argv[1]) : g_last_code;
        g_quit = 1;
        g_last_code = code;
        for (int i = 0; i < nopened; i++) {
            CloseHandle(opened[i]);
        }
        return code;
    } else if (ieq(cmd, "cd") || ieq(cmd, "chdir")) {
        int idx = 1;

        if (argc >= 2 && ieq(argv[1], "/d")) {
            idx = 2;
        }

        if (idx >= argc) {
            char cwd[MAX_PATH];
            GetCurrentDirectoryA(sizeof cwd, cwd);
            out_fmt(out_h, "%s\r\n", cwd);
        } else {
            if (!SetCurrentDirectoryA(argv[idx])) {
                out_fmt(err_h, "The system cannot find the path specified: %s\r\n", argv[idx]);
                rc = 1;
            }
        }
    } else if (ieq(cmd, "pwd")) {
        char cwd[MAX_PATH];
        GetCurrentDirectoryA(sizeof cwd, cwd);
        out_fmt(out_h, "%s\r\n", cwd);
    } else if (ieq(cmd, "cls") || ieq(cmd, "clear")) {
        out_str(out_h, "\x1b[2J\x1b[H");
    } else if (ieq(cmd, "ver")) {
        out_str(out_h, "PetraOS Command Prompt [Version 0.5]\r\n");
    } else if (ieq(cmd, "help")) {
        out_str(
            out_h,
            "Built-in commands:\r\n"
            "  cd, pwd, dir, ls, type, cat, echo, set, cls, mkdir, rmdir,\r\n"
            "  del, copy, move, where, ver, exit\r\n"
            "Any executable on PATH (e.g. tcc, dir, cat, recorder, player) can also be run.\r\n");
    } else if (ieq(cmd, "echo") || ieq(cmd, "echo.")) {
        if (ieq(cmd, "echo.")) {
            out_str(out_h, "\r\n");
        } else {
            const char *p = raw_copy + 4;
            if (*p == ' ' || *p == '\t') {
                p++;
            }

            if (ieq(p, "off") || ieq(p, "on")) { /* silent */
            } else {
                out_str(out_h, p);
                out_str(out_h, "\r\n");
            }
        }
    } else if (ieq(cmd, "set")) {
        const char *p = raw_copy + 3;
        rc = cmd_set(out_h, p);
    } else if (ieq(cmd, "dir") || ieq(cmd, "ls")) {
        rc = cmd_dir(out_h, argc, argv);
    } else if (ieq(cmd, "type") || ieq(cmd, "cat")) {
        rc = cmd_type(out_h, argc, argv);
    } else if (ieq(cmd, "mkdir") || ieq(cmd, "md")) {
        if (argc < 2) {
            rc = 1;
        } else {
            for (int i = 1; i < argc; i++) {
                if (!CreateDirectoryA(argv[i], NULL)) {
                    out_fmt(err_h, "Cannot create directory: %s\r\n", argv[i]);
                    rc = 1;
                }
            }
        }
    } else if (ieq(cmd, "rmdir") || ieq(cmd, "rd")) {
        if (argc < 2) {
            rc = 1;
        } else {
            for (int i = 1; i < argc; i++) {
                if (!RemoveDirectoryA(argv[i])) {
                    out_fmt(err_h, "Cannot remove directory: %s\r\n", argv[i]);
                    rc = 1;
                }
            }
        }
    } else if (ieq(cmd, "del") || ieq(cmd, "erase") || ieq(cmd, "rm")) {
        if (argc < 2) {
            rc = 1;
        } else {
            for (int i = 1; i < argc; i++) {
                if (argv[i][0] == '/' || argv[i][0] == '-') {
                    continue;
                }

                if (!DeleteFileA(argv[i])) {
                    out_fmt(err_h, "Could Not Find %s\r\n", argv[i]);
                    rc = 1;
                }
            }
        }
    } else if (ieq(cmd, "copy") || ieq(cmd, "cp")) {
        if (argc < 3) {
            out_str(err_h, "Usage: copy <src> <dst>\r\n");
            rc = 1;
        } else if (!CopyFileA(argv[1], argv[2], FALSE)) {
            out_str(err_h, "Copy failed.\r\n");
            rc = 1;
        }
    } else if (ieq(cmd, "move") || ieq(cmd, "mv")) {
        if (argc < 3) {
            out_str(err_h, "Usage: move <src> <dst>\r\n");
            rc = 1;
        } else if (!MoveFileExA(argv[1], argv[2], MOVEFILE_REPLACE_EXISTING)) {
            out_str(err_h, "Move failed.\r\n");
            rc = 1;
        }
    } else if (ieq(cmd, "where")) {
        rc = cmd_where(out_h, argc, argv);
    } else if (ieq(cmd, "kill") || ieq(cmd, "taskkill")) {
        for (int i = 1; i < argc; i++) {
            DWORD pid = (DWORD)strtoul(argv[i], NULL, 10);
            if (!pid) {
                continue;
            }

            HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
            if (hp) {
                TerminateProcess(hp, 1);
                CloseHandle(hp);
            } else {
                out_fmt(err_h, "Cannot terminate PID %lu\r\n", (unsigned long)pid);
                rc = 1;
            }
        }
    } else {
        /* External executable */
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        memset(&pi, 0, sizeof pi);
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_h;
        si.hStdOutput = out_h;
        si.hStdError = err_h;

        if (!CreateProcessA(NULL, raw_copy, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
            out_fmt(err_h, "'%s' is not recognized as an internal or external command.\r\n", cmd);
            rc = 9009;
        } else if (async_proc) {
            CloseHandle(pi.hThread);
            *async_proc = pi.hProcess;
            rc = 0;
        } else {
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD ec = 0;
            GetExitCodeProcess(pi.hProcess, &ec);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            rc = (int)ec;
        }
    }

    for (int i = 0; i < nopened; i++) {
        CloseHandle(opened[i]);
    }

    if (!async_proc) {
        g_last_code = rc;
    }

    return rc;
}

/* Execute a single command or a pipe chain (cmd1 | cmd2 | ...). */
static int run_pipeline(const char *segment)
{
    char buf[LINE_MAX_LEN];
    snprintf(buf, sizeof buf, "%s", segment);

    char *stages[MAX_PIPE_STAGES];
    int nstages = 0;
    char *p = buf;
    int in_q = 0;
    stages[nstages++] = p;
    while (*p) {
        if (!in_q && *p == '^' && p[1]) {
            p += 2;
            continue;
        }

        if (*p == '"') {
            in_q = !in_q;
            p++;
            continue;
        }

        if (!in_q && *p == '|' && nstages < MAX_PIPE_STAGES) {
            *p = 0;
            p++;
            stages[nstages++] = p;
            continue;
        }

        p++;
    }

    if (nstages == 1) {
        return run_single_io(stages[0], g_in, g_out, g_err, NULL);
    }

    HANDLE procs[MAX_PIPE_STAGES];
    int stage_rc[MAX_PIPE_STAGES];
    memset(procs, 0, sizeof procs);
    memset(stage_rc, 0, sizeof stage_rc);

    HANDLE prev_rd = INVALID_HANDLE_VALUE;
    for (int i = 0; i < nstages; i++) {
        HANDLE next_rd = INVALID_HANDLE_VALUE, cur_wr = INVALID_HANDLE_VALUE;

        if (i + 1 < nstages) {
            SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
            if (!CreatePipe(&next_rd, &cur_wr, &sa, 0)) {
                out_str(g_err, "Cannot create pipe.\r\n");

                if (prev_rd != INVALID_HANDLE_VALUE) {
                    CloseHandle(prev_rd);
                }

                stage_rc[nstages - 1] = 1;
                break;
            }

            /* Prevent stage i from inheriting the read end meant for stage i+1. */
            SetHandleInformation(next_rd, HANDLE_FLAG_INHERIT, 0);
        }

        HANDLE st_in = (i == 0) ? g_in : prev_rd;
        HANDLE st_out = (i + 1 < nstages) ? cur_wr : g_out;

        if (i > 0) {
            SetHandleInformation(prev_rd, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        }

        stage_rc[i] = run_single_io(stages[i], st_in, st_out, g_err, &procs[i]);

        if (prev_rd != INVALID_HANDLE_VALUE) {
            CloseHandle(prev_rd);
        }

        if (cur_wr != INVALID_HANDLE_VALUE) {
            CloseHandle(cur_wr);
        }

        prev_rd = next_rd;
    }

    if (prev_rd != INVALID_HANDLE_VALUE) {
        CloseHandle(prev_rd);
    }

    int last_rc = stage_rc[nstages - 1];
    for (int i = 0; i < nstages; i++) {
        if (!procs[i]) {
            continue;
        }

        WaitForSingleObject(procs[i], INFINITE);
        DWORD ec = 0;
        GetExitCodeProcess(procs[i], &ec);
        CloseHandle(procs[i]);

        if (i == nstages - 1) {
            last_rc = (int)ec;
        }
    }
    g_last_code = last_rc;
    return last_rc;
}

/* Split command line on &, &&, || outside quotes (never splitting 2>&1 / 1>&2) and run
 * sequentially. */
static int run_line(const char *line)
{
    char buf[LINE_MAX_LEN];
    snprintf(buf, sizeof buf, "%s", line);
    char *p = buf;
    int last_op = 0; /* 0=always, 1=&&, 2=|| */
    int rc = 0;

    while (*p && !g_quit) {
        char *start = p;
        int in_q = 0, next_op = 0;
        while (*p) {
            if (!in_q && *p == '^' && p[1]) {
                p += 2;
                continue;
            }

            if (*p == '"') {
                in_q = !in_q;
                p++;
                continue;
            }

            if (!in_q && p[0] == '&' && p[1] == '&') {
                *p = 0;
                p += 2;
                next_op = 1;
                break;
            }

            if (!in_q && p[0] == '|' && p[1] == '|') {
                *p = 0;
                p += 2;
                next_op = 2;
                break;
            }

            if (!in_q && p[0] == '&') {
                if (p > start && (p[-1] == '>' || p[-1] == '<')) {
                    p++;
                    continue;
                }

                *p = 0;
                p += 1;
                next_op = 0;
                break;
            }

            p++;
        }

        int should_run = (last_op == 0) || (last_op == 1 && rc == 0) || (last_op == 2 && rc != 0);
        if (should_run) {
            rc = run_pipeline(start);
        }

        last_op = next_op;
    }
    return rc;
}

/* ----------------------------------------------------- Interactive Line Editor */

static void hist_push(const char *line)
{
    if (!line[0]) {
        return;
    }

    if (g_nhist > 0 && strcmp(g_hist[g_nhist - 1], line) == 0) {
        return;
    }

    if (g_nhist < HIST_MAX) {
        snprintf(g_hist[g_nhist++], sizeof g_hist[0], "%s", line);
    } else {
        memmove(g_hist[0], g_hist[1], (HIST_MAX - 1) * sizeof g_hist[0]);
        snprintf(g_hist[HIST_MAX - 1], sizeof g_hist[0], "%s", line);
    }
}

static void redraw_line(size_t old_len, const char *buf, size_t len)
{
    for (size_t i = 0; i < old_len; i++) {
        out_str(g_out, "\b \b");
    }

    if (len) {
        DWORD wr = 0;
        WriteFile(g_out, buf, (DWORD)len, &wr, NULL);
    }
}

static int read_interactive_line(char *out, size_t cap)
{
    if (!g_is_pipe_tty) {
        /* Native PetraOS console already handles line editing & local echo. */
        size_t len = 0;
        for (;;) {
            char ch = 0;

            DWORD rd = 0;
            if (!ReadFile(g_in, &ch, 1, &rd, NULL) || rd == 0) {
                return 0;
            }

            if (ch == '\r') {
                continue;
            }

            if (ch == '\n') {
                out[len] = 0;
                return 1;
            }

            if (len + 1 < cap) {
                out[len++] = ch;
            }
        }
    }

    /* ConPTY / pipe mode (e.g. VS Code xterm.js): raw keystrokes + local echo + arrow history.
       Temporarily clear ENABLE_PROCESSED_INPUT while reading raw prompt keystrokes so 0x03
       arrives on stdin and resets the prompt line; restore it before running commands. */
    DWORD orig_mode = 0;
    int restore_mode = 0;

    if (GetConsoleMode(g_in, &orig_mode) && (orig_mode & ENABLE_PROCESSED_INPUT)) {
        if (SetConsoleMode(g_in, orig_mode & ~ENABLE_PROCESSED_INPUT)) {
            restore_mode = 1;
        }
    }

    size_t len = 0;
    int hidx = g_nhist;
    int esc = 0; /* 0=none, 1=ESC, 2=CSI */
    int res = 0;
    for (;;) {
        unsigned char ch = 0;

        DWORD rd = 0;
        if (!ReadFile(g_in, &ch, 1, &rd, NULL) || rd == 0) {
            res = 0;
            break;
        }

        if (esc == 1) {
            if (ch == '[') {
                esc = 2;
                continue;
            }

            esc = 0;
            continue;
        }

        if (esc == 2) {
            esc = 0;

            if (ch == 'A' && g_nhist > 0) { /* Up arrow */
                if (hidx > 0) {
                    hidx--;
                }

                size_t old = len;
                snprintf(out, cap, "%s", g_hist[hidx]);
                len = strlen(out);
                redraw_line(old, out, len);
            } else if (ch == 'B' && g_nhist > 0) { /* Down arrow */
                size_t old = len;

                if (hidx + 1 < g_nhist) {
                    hidx++;
                    snprintf(out, cap, "%s", g_hist[hidx]);
                } else {
                    hidx = g_nhist;
                    out[0] = 0;
                }

                len = strlen(out);
                redraw_line(old, out, len);
            }

            continue;
        }

        if (ch == 0x1B) {
            esc = 1;
            continue;
        }

        if (ch == 0x03) { /* Ctrl+C */
            out_str(g_out, "^C\r\n");
            out[0] = 0;
            res = 1;
            break;
        }

        if (ch == 0x04 && len == 0) {
            res = 0;
            break;
        } /* Ctrl+D on empty line */

        if (ch == '\r' || ch == '\n') {
            out_str(g_out, "\r\n");
            out[len] = 0;
            res = 1;
            break;
        }

        if (ch == 0x08 || ch == 0x7F) { /* Backspace */
            if (len > 0) {
                len--;
                out_str(g_out, "\b \b");
            }

            continue;
        }

        if (ch >= 0x20 && ch < 0x7F && len + 1 < cap) {
            out[len++] = (char)ch;
            DWORD wr = 0;
            WriteFile(g_out, &ch, 1, &wr, NULL);
        }
    }

    if (restore_mode) {
        SetConsoleMode(g_in, orig_mode);
    }

    return res;
}

/* Extract raw remainder after /c or /k directly from GetCommandLineA() so all
   internal quotes are preserved (CON-7). Returns 0=interactive, 1=/c, 2=/k. */
static int parse_raw_cmdline(const char *cl, char *out, size_t cap)
{
    out[0] = 0;

    if (!cl) {
        return 0;
    }

    const char *p = cl;
    /* Skip argv[0] (quoted or unquoted). */
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (*p == '"') {
        p++;
        while (*p && *p != '"') {
            p++;
        }

        if (*p == '"') {
            p++;
        }
    } else {
        while (*p && *p != ' ' && *p != '\t') {
            p++;
        }
    }

    int mode = 0;
    int strip_s = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (!*p) {
            break;
        }

        if (*p == '/' || *p == '-') {
            char sw = (char)tolower((unsigned char)p[1]);
            if ((sw == 'c' || (sw == 'k' && *p == '/')) && !isalnum((unsigned char)p[2])) {
                mode = (sw == 'c') ? 1 : 2;
                p += 2;
                while (*p == ' ' || *p == '\t') {
                    p++;
                }
                break;
            }

            if (sw == 's' && !isalnum((unsigned char)p[2])) {
                strip_s = 1;
                p += 2;
                continue;
            }

            /* Ignore other cmd switches (/d /q /a /u /e:* /v:*). */
            p++;
            while (*p && *p != ' ' && *p != '\t' && *p != '/') {
                p++;
            }
            continue;
        }

        break;
    }

    if (!mode) {
        return 0;
    }

    if (strlen(p) >= cap) {
        out_str(g_err, "The input line is too long.\r\n");
        return -1;
    }

    snprintf(out, cap, "%s", p);
    /* Trim trailing whitespace. */
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == '\t' || out[len - 1] == '\r' ||
                       out[len - 1] == '\n')) {
        out[--len] = 0;
    }

    /* CON-5: Windows cmd.exe /s & /c outer-quote rule.
       - With /s: strip leading and trailing '"' if both present.
       - Without /s: if first char is '"' and there is a closing '"', preserve quotes
         ONLY when there are exactly 2 quotes, no special chars (&<>()@^|) between them,
         at least one whitespace char between them, and the quoted text names an existing
         file/executable. Otherwise strip the first '"' and the last '"', keeping any
         trailing text after the last '"'. */
    if (len >= 2 && out[0] == '"') {
        if (strip_s) {
            if (out[len - 1] == '"') {
                memmove(out, out + 1, len - 2);
                out[len - 2] = 0;
            }
        } else {
            size_t qcount = 0, last_q = 0;
            for (size_t i = 0; i < len; i++) {
                if (out[i] == '"') {
                    qcount++;
                    last_q = i;
                }
            }

            if (last_q > 0) {
                int preserve = 0;

                if (qcount == 2) {
                    int has_ws = 0, has_spec = 0;
                    for (size_t i = 1; i < last_q; i++) {
                        char c = out[i];
                        if (c == ' ' || c == '\t') {
                            has_ws = 1;
                        }

                        if (c == '&' || c == '<' || c == '>' || c == '(' || c == ')' || c == '@' ||
                            c == '^' || c == '|') {
                            has_spec = 1;
                        }
                    }

                    if (has_ws && !has_spec) {
                        char inner[LINE_MAX_LEN];
                        memcpy(inner, out + 1, last_q - 1);
                        inner[last_q - 1] = 0;

                        if (GetFileAttributesA(inner) != INVALID_FILE_ATTRIBUTES) {
                            preserve = 1;
                        }
                    }
                }

                if (!preserve) {
                    /* Remove out[last_q] first, then out[0]. */
                    memmove(out + last_q, out + last_q + 1, len - last_q);
                    len--;
                    memmove(out, out + 1, len);
                }
            }
        }
    }

    return mode;
}

static BOOL WINAPI cmd_ctrl_handler(DWORD ev)
{
    if (ev == CTRL_C_EVENT || ev == CTRL_BREAK_EVENT) {
        return TRUE;
    }

    return FALSE;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    g_in = GetStdHandle(STD_INPUT_HANDLE);
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    g_err = GetStdHandle(STD_ERROR_HANDLE);
    g_is_pipe_tty = (GetFileType(g_in) == FILE_TYPE_PIPE);

    char cmd_buf[LINE_MAX_LEN];

    int mode = parse_raw_cmdline(GetCommandLineA(), cmd_buf, sizeof cmd_buf);
    if (mode < 0) {
        return 1;
    }

    if (mode == 1) {
        return run_line(cmd_buf);
    }

    SetConsoleCtrlHandler(cmd_ctrl_handler, TRUE);
    out_str(g_out, "PetraOS Command Prompt [Version 0.5]\r\n");

    if (mode == 2 && cmd_buf[0]) {
        run_line(cmd_buf);
    }

    char line[LINE_MAX_LEN];
    while (!g_quit) {
        char cwd[MAX_PATH];
        GetCurrentDirectoryA(sizeof cwd, cwd);
        out_fmt(g_out, "%s> ", cwd);

        if (!read_interactive_line(line, sizeof line)) {
            break;
        }

        char *t = trim_ws(line);
        if (t[0]) {
            hist_push(t);
            run_line(t);
        }
    }
    return g_last_code;
}
