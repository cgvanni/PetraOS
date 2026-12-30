/* cu.c -- PetraOS Kernel-Native Computer Use CLI & Pipe Bridge.
 *
 * Usage:
 *   cu tree [--term] [--all]
 *   cu click <hwnd_hex> <x> <y>
 *   cu rclick <hwnd_hex> <x> <y>
 *   cu key <hwnd_hex> <vk>
 *   cu type <hwnd_hex> "<text>"
 *   cu serve [--once] [--pipe \\.\pipe\petra_cu]
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned __int64 u64;
typedef unsigned __int32 u32;
typedef __int64 i64;

typedef u64(WINAPI *FnUiTreeQuery)(u32 flags, char *out_buf, u32 cap);
typedef u64(WINAPI *FnUiSendInput)(u64 hwnd, u32 kind, i64 p1, i64 p2);

static FnUiTreeQuery pfn_tree;
static FnUiSendInput pfn_input;

static int init_cu_fns(void)
{
    HMODULE u32m = GetModuleHandleA("user32.dll");
    if (!u32m) {
        u32m = LoadLibraryA("user32.dll");
    }

    if (!u32m) {
        return 0;
    }

    pfn_tree = (FnUiTreeQuery)GetProcAddress(u32m, "PetraUiTreeQuery");
    pfn_input = (FnUiSendInput)GetProcAddress(u32m, "PetraUiSendInput");
    return pfn_tree != NULL && pfn_input != NULL;
}

static u64 parse_u64(const char *s) { return (u64)_strtoui64(s, NULL, 0); }

static int json_get_str(const char *j, const char *key, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);

    const char *p = strstr(j, pat);
    if (!p) {
        return 0;
    }

    p = strchr(p + strlen(pat), ':');
    if (!p) {
        return 0;
    }

    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (*p != '"') {
        return 0;
    }

    p++;
    size_t o = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;

            char c = *p;
            if (c == 'n') {
                c = '\n';
            } else if (c == 'r') {
                c = '\r';
            } else if (c == 't') {
                c = '\t';
            }

            if (o + 1 < cap) {
                out[o++] = c;
            }
        } else {
            if (o + 1 < cap) {
                out[o++] = *p;
            }
        }

        p++;
    }

    if (cap) {
        out[o] = 0;
    }

    return 1;
}

static int json_get_i64(const char *j, const char *key, i64 *out)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);

    const char *p = strstr(j, pat);
    if (!p) {
        return 0;
    }

    p = strchr(p + strlen(pat), ':');
    if (!p) {
        return 0;
    }

    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (!*p) {
        return 0;
    }

    char *end = NULL;
    i64 v = _strtoi64(p, &end, 0);

    if (end == p) {
        return 0;
    }

    *out = v;
    return 1;
}

static int pipe_write_all(HANDLE h, const char *s, size_t len)
{
    size_t off = 0;
    while (off < len) {
        DWORD wr = 0;
        if (!WriteFile(h, s + off, (DWORD)(len - off), &wr, NULL) || wr == 0) {
            return 0;
        }

        off += wr;
    }
    return 1;
}

static int run_serve(const char *pipe_name, int once)
{
    HANDLE hPipe =
        CreateNamedPipeA(pipe_name, PIPE_ACCESS_DUPLEX,
                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, NULL);
    if (hPipe == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "cu serve: CreateNamedPipeA(%s) failed (%lu)\n", pipe_name,
                (unsigned long)GetLastError());
        return 1;
    }

    printf("cu: Computer Use bridge listening on %s\n", pipe_name);
    fflush(stdout);

    char *tree_buf = (char *)malloc(131072);

    char *req = (char *)malloc(8192);
    if (!tree_buf || !req) {
        free(tree_buf);
        free(req);
        CloseHandle(hPipe);
        return 1;
    }

    for (;;) {
        BOOL ok = ConnectNamedPipe(hPipe, NULL);
        if (!ok && GetLastError() != ERROR_PIPE_CONNECTED) {
            Sleep(10);
            continue;
        }

        size_t n = 0;
        while (n + 1 < 8192) {
            char c = 0;

            DWORD got = 0;
            if (!ReadFile(hPipe, &c, 1, &got, NULL) || got == 0) {
                break;
            }

            req[n++] = c;

            if (c == '\n') {
                break;
            }
        }
        req[n] = 0;
        char op[32] = "";
        json_get_str(req, "op", op, sizeof op);

        if (strcmp(op, "tree") == 0) {
            u32 flags = strstr(req, "\"term\":true") ? 1u : 0u;

            if (strstr(req, "\"all\":true")) {
                flags |= 2u;
            }

            u64 len = pfn_tree(flags, tree_buf, 131070);
            tree_buf[len] = '\n';
            pipe_write_all(hPipe, tree_buf, (size_t)len + 1);
        } else if (strcmp(op, "click") == 0 || strcmp(op, "rclick") == 0) {
            char hs[32] = "";
            i64 x = 0, y = 0;
            json_get_str(req, "hwnd", hs, sizeof hs);
            json_get_i64(req, "x", &x);
            json_get_i64(req, "y", &y);
            u64 r = pfn_input(parse_u64(hs), strcmp(op, "rclick") == 0 ? 5u : 4u, x, y);
            const char *resp =
                r ? "{\"ok\":true}\n" : "{\"ok\":false,\"error\":\"send_input_failed\"}\n";
            pipe_write_all(hPipe, resp, strlen(resp));
        } else if (strcmp(op, "key") == 0) {
            char hs[32] = "";
            i64 vk = 0;
            json_get_str(req, "hwnd", hs, sizeof hs);
            json_get_i64(req, "vk", &vk);
            u64 h = parse_u64(hs);
            u64 r = pfn_input(h, 6u, vk, 0) && pfn_input(h, 7u, vk, 0);
            const char *resp =
                r ? "{\"ok\":true}\n" : "{\"ok\":false,\"error\":\"send_input_failed\"}\n";
            pipe_write_all(hPipe, resp, strlen(resp));
        } else if (strcmp(op, "type") == 0) {
            char hs[32] = "", txt[1024] = "";
            json_get_str(req, "hwnd", hs, sizeof hs);
            json_get_str(req, "text", txt, sizeof txt);
            u64 h = parse_u64(hs);
            u64 r = 1;
            for (size_t i = 0; txt[i]; i++) {
                if (!pfn_input(h, 8u, (unsigned char)txt[i], 0)) {
                    r = 0;
                    break;
                }
            }
            const char *resp =
                r ? "{\"ok\":true}\n" : "{\"ok\":false,\"error\":\"send_input_failed\"}\n";
            pipe_write_all(hPipe, resp, strlen(resp));
        } else if (strcmp(op, "shutdown") == 0) {
            const char *resp = "{\"ok\":true}\n";
            pipe_write_all(hPipe, resp, strlen(resp));
            DisconnectNamedPipe(hPipe);
            break;
        } else {
            const char *resp = "{\"ok\":false,\"error\":\"unknown_op\"}\n";
            pipe_write_all(hPipe, resp, strlen(resp));
        }

        DisconnectNamedPipe(hPipe);

        if (once) {
            break;
        }
    }

    free(tree_buf);
    free(req);
    CloseHandle(hPipe);
    return 0;
}

int main(int argc, char **argv)
{
    if (!init_cu_fns()) {
        fprintf(stderr, "cu: PetraUiTreeQuery / PetraUiSendInput not available in user32.dll\n");
        return 1;
    }

    if (argc < 2) {
        printf("Usage:\n"
               "  cu tree [--term] [--all]\n"
               "  cu click <hwnd> <x> <y>\n"
               "  cu rclick <hwnd> <x> <y>\n"
               "  cu key <hwnd> <vk>\n"
               "  cu type <hwnd> \"<text>\"\n"
               "  cu serve [--once] [--pipe \\\\.\\pipe\\petra_cu]\n");
        return 0;
    }

    if (strcmp(argv[1], "tree") == 0) {
        u32 flags = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--term") == 0) {
                flags |= 1u;
            } else if (strcmp(argv[i], "--all") == 0) {
                flags |= 2u;
            }
        }

        char *buf = (char *)malloc(131072);
        if (!buf) {
            return 1;
        }

        pfn_tree(flags, buf, 131072);
        printf("%s\n", buf);
        free(buf);
        return 0;
    }

    if ((strcmp(argv[1], "click") == 0 || strcmp(argv[1], "rclick") == 0) && argc >= 5) {
        u64 h = parse_u64(argv[2]);
        i64 x = _strtoi64(argv[3], NULL, 10);
        i64 y = _strtoi64(argv[4], NULL, 10);

        u64 ok = pfn_input(h, strcmp(argv[1], "rclick") == 0 ? 5u : 4u, x, y);
        if (!ok) {
            fprintf(stderr, "cu: click failed (err=%lu)\n", (unsigned long)GetLastError());
            return 1;
        }

        return 0;
    }

    if (strcmp(argv[1], "key") == 0 && argc >= 4) {
        u64 h = parse_u64(argv[2]);

        i64 vk = _strtoi64(argv[3], NULL, 0);
        if (!pfn_input(h, 6u, vk, 0) || !pfn_input(h, 7u, vk, 0)) {
            fprintf(stderr, "cu: key failed (err=%lu)\n", (unsigned long)GetLastError());
            return 1;
        }

        return 0;
    }

    if (strcmp(argv[1], "type") == 0 && argc >= 4) {
        u64 h = parse_u64(argv[2]);
        const char *txt = argv[3];
        for (size_t i = 0; txt[i]; i++) {
            if (!pfn_input(h, 8u, (unsigned char)txt[i], 0)) {
                fprintf(stderr, "cu: type failed (err=%lu)\n", (unsigned long)GetLastError());
                return 1;
            }
        }
        return 0;
    }

    if (strcmp(argv[1], "serve") == 0) {
        const char *pipe_name = "\\\\.\\pipe\\petra_cu";
        int once = 0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--once") == 0) {
                once = 1;
            } else if (strcmp(argv[i], "--pipe") == 0 && i + 1 < argc) {
                pipe_name = argv[++i];
            }
        }
        return run_serve(pipe_name, once);
    }

    fprintf(stderr, "cu: unknown command '%s'\n", argv[1]);
    return 1;
}
