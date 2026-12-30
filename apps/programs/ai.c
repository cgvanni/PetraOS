/* ai.c -- PetraOS System AI Bus daemon (\\.\pipe\ai) and CLI client.
 *
 * Usage:
 *   ai --daemon [--once] [--pipe \\.\pipe\ai] [--cfg <path>]
 *   ai --status [--pipe \\.\pipe\ai]
 *   ai --shutdown [--pipe \\.\pipe\ai]
 *   ai [--tier auto|fast|deep] [--system "..."] [--max-tokens N] [--pipe ...] <prompt>
 *
 * Requests are one line of JSON. {"prompt":...,"system":...,"messages":[{"role","content"}...]}
 * asks (messages: the whole conversation, the last one is the prompt).
 * "feature":"chat|quick|app|fix" takes the instructions and limits of that feature (ai_defaults.h,
 * ai.cfg) where the request has none of its own ("system", "max_tokens", "context", "temperature").
 * "private":true keeps the question on this PC. {"op":...} controls: status   what runs, and the
 * settings the user chose start    loads the local model (it is loaded by the first question
 * otherwise) stop     ends the local model server and frees its memory test     sends one short
 * question to the cloud provider shutdown ends this service
 *
 * Config file (C:\PetraOS\config\ai.cfg, fallback C:\ai.cfg):
 *   provider=local|openai|anthropic|gemini|http|mock
 *   api_key=...
 *   model=...
 *   endpoint=https://...
 *   local_pipe=\\.\pipe\petra_llm
 *   default_tier=auto|fast|deep
 *   mode=local|ask|cloud          (local: never the cloud; ask: only when the request says
 * "cloud":true) local_model=C:\models\....gguf enabled=0|1                   (0: answers nothing)
 *   ctx=N                         (size of the local model's window in tokens; empty: as the model
 * is made) <feature>.system=, .max_tokens=, .context=, .temperature= local_only=0|1
 *   ca_bundle=C:\certs.pem
 *   insecure=0|1
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "tls.h"
#include "ai_defaults.h"

typedef unsigned __int64 u64;
typedef unsigned __int32 u32;

typedef u64(WINAPI *FnPetraPrivacyQuery)(u32 *out_blocked, char *out_reason, u32 cap);
typedef u64(WINAPI *FnPetraPipePeerPrivacy)(HANDLE hPipe, char *out_reason, u32 cap);

static FnPetraPrivacyQuery pfn_privacy_query;
static FnPetraPipePeerPrivacy pfn_pipe_peer_privacy;

static void init_petra_privacy_fns(void)
{
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) {
        return;
    }

    pfn_privacy_query = (FnPetraPrivacyQuery)GetProcAddress(k32, "PetraPrivacyQuery");
    pfn_pipe_peer_privacy = (FnPetraPipePeerPrivacy)GetProcAddress(k32, "PetraPipePeerPrivacy");
}

/* ------------------------------------------------------------------ config */

typedef struct AiConfig {
    char provider[32];
    char api_key[256];
    char model[128];
    char endpoint[512];
    char local_pipe[128];
    char default_tier[16];
    char ca_bundle[260];
    char mode[16];
    char local_model[260];
    int local_only;
    int insecure;
    int enabled;
    int ctx;
    /* of the feature that was asked for */
    int max_tokens, context;
    char temperature[16];
    char system[AI_SYSTEM_CAP];
} AiConfig;

#define DEFAULT_MODEL "C:\\models\\qwen2.5-1.5b-instruct-q8_0.gguf"

static void trim_inplace(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = 0;
    }
    char *p = s;
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (p != s) {
        memmove(s, p, strlen(p) + 1);
    }
}

static void cfg_defaults(AiConfig *c)
{
    memset(c, 0, sizeof *c);
    strcpy(c->provider, "local");
    c->enabled = 1;
    strcpy(c->local_pipe, "\\\\.\\pipe\\petra_llm");
    strcpy(c->default_tier, "auto");
}

/* "\n" in a value is a line break. */
static void unescape_text(char *dst, size_t cap, const char *s)
{
    size_t o = 0;
    for (; *s && o + 1 < cap; s++) {
        if (*s == '\\' && s[1] == 'n') {
            dst[o++] = '\n';
            s++;
        } else if (*s == '\\' && s[1] == '\\') {
            dst[o++] = '\\';
            s++;
        } else {
            dst[o++] = *s;
        }
    }
    dst[o] = 0;
}

static int cfg_load_file(AiConfig *c, const char *path, const char *feature)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return 0;
    }

    size_t fl = strlen(feature), lcap = AI_SYSTEM_CAP * 2 + 64;

    char *line = (char *)malloc(lcap);
    if (!line) {
        fclose(f);
        return 0;
    }

    while (fgets(line, (int)lcap, f)) {
        trim_inplace(line);

        if (!line[0] || line[0] == '#' || line[0] == ';') {
            continue;
        }

        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }

        *eq = 0;
        char *k = line, *v = eq + 1;
        trim_inplace(k);
        trim_inplace(v);

        if (_strnicmp(k, feature, fl) == 0 && k[fl] == '.') {
            const char *what = k + fl + 1;
            if (_stricmp(what, "system") == 0) {
                unescape_text(c->system, sizeof c->system, v);
            } else if (_stricmp(what, "max_tokens") == 0) {
                c->max_tokens = atoi(v);
            } else if (_stricmp(what, "context") == 0) {
                c->context = atoi(v);
            } else if (_stricmp(what, "temperature") == 0) {
                snprintf(c->temperature, sizeof c->temperature, "%s", v);
            }
        } else if (_stricmp(k, "ctx") == 0) {
            c->ctx = atoi(v);
        } else if (_stricmp(k, "provider") == 0) {
            snprintf(c->provider, sizeof c->provider, "%s", v);
        } else if (_stricmp(k, "api_key") == 0) {
            snprintf(c->api_key, sizeof c->api_key, "%s", v);
        } else if (_stricmp(k, "model") == 0) {
            snprintf(c->model, sizeof c->model, "%s", v);
        } else if (_stricmp(k, "endpoint") == 0) {
            snprintf(c->endpoint, sizeof c->endpoint, "%s", v);
        } else if (_stricmp(k, "local_pipe") == 0) {
            snprintf(c->local_pipe, sizeof c->local_pipe, "%s", v);
        } else if (_stricmp(k, "default_tier") == 0) {
            snprintf(c->default_tier, sizeof c->default_tier, "%s", v);
        } else if (_stricmp(k, "ca_bundle") == 0) {
            snprintf(c->ca_bundle, sizeof c->ca_bundle, "%s", v);
        } else if (_stricmp(k, "enabled") == 0) {
            c->enabled = atoi(v) != 0;
        } else if (_stricmp(k, "mode") == 0) {
            snprintf(c->mode, sizeof c->mode, "%s", v);
        } else if (_stricmp(k, "local_model") == 0) {
            snprintf(c->local_model, sizeof c->local_model, "%s", v);
        } else if (_stricmp(k, "local_only") == 0) {
            c->local_only = (atoi(v) != 0 || _stricmp(v, "true") == 0);
        } else if (_stricmp(k, "insecure") == 0) {
            c->insecure = (atoi(v) != 0 || _stricmp(v, "true") == 0);
        }
    }
    free(line);
    fclose(f);
    return 1;
}

static void cfg_load(AiConfig *c, const char *override_path, const char *feature)
{
    const AiFeature *ft = &k_ai_features[AIF_OTHER];
    cfg_defaults(c);
    for (int i = 0; i < AIF_COUNT; i++) {
        if (strcmp(k_ai_features[i].id, feature) == 0) {
            ft = &k_ai_features[i];
        }
    }
    c->max_tokens = ft->max_tokens;
    c->context = ft->context;
    snprintf(c->system, sizeof c->system, "%s", ft->system);

    if (override_path && override_path[0]) {
        cfg_load_file(c, override_path, ft->id);
    } else if (!cfg_load_file(c, "C:\\PetraOS\\config\\ai.cfg", ft->id)) {
        cfg_load_file(c, "C:\\ai.cfg", ft->id);
    }

    if (_stricmp(c->mode, "local") == 0) {
        c->local_only = 1;
    }
}

/* ------------------------------------------------------------------ JSON helpers */

static size_t json_escape(const char *src, size_t slen, char *dst, size_t dcap)
{
    size_t o = 0;
    for (size_t i = 0; i < slen && o + 8 < dcap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"') {
            dst[o++] = '\\';
            dst[o++] = '"';
        } else if (c == '\\') {
            dst[o++] = '\\';
            dst[o++] = '\\';
        } else if (c == '\n') {
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if (c == '\r') {
            dst[o++] = '\\';
            dst[o++] = 'r';
        } else if (c == '\t') {
            dst[o++] = '\\';
            dst[o++] = 't';
        } else if (c < 0x20) {
            o += (size_t)snprintf(dst + o, dcap - o, "\\u%04x", (unsigned)c);
        } else {
            dst[o++] = (char)c;
        }
    }

    if (dcap) {
        dst[o < dcap ? o : dcap - 1] = 0;
    }

    return o;
}

static const char *json_find_value(const char *json, const char *key)
{
    char pat[80];
    snprintf(pat, sizeof pat, "\"%s\"", key);

    const char *p = strstr(json, pat);
    if (!p) {
        return NULL;
    }

    p += strlen(pat);
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (*p != ':') {
        return NULL;
    }

    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static int parse_hex4(const char *p, unsigned *out)
{
    if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1]) ||
        !isxdigit((unsigned char)p[2]) || !isxdigit((unsigned char)p[3])) {
        return 0;
    }

    char hex[5] = {p[0], p[1], p[2], p[3], 0};
    *out = (unsigned)strtoul(hex, NULL, 16);
    return 1;
}

static int utf8_encode(unsigned cp, char out[4])
{
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }

    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 63));
        return 2;
    }

    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 63));
        out[2] = (char)(0x80 | (cp & 63));
        return 3;
    }

    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 63));
    out[2] = (char)(0x80 | ((cp >> 6) & 63));
    out[3] = (char)(0x80 | (cp & 63));
    return 4;
}

static int json_get_str(const char *json, const char *key, char *out, size_t cap)
{
    const char *p = json_find_value(json, key);
    if (!p || *p != '"') {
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
            } else if (c == 'u') {
                unsigned v = 0;
                if (parse_hex4(p + 1, &v)) {
                    p += 4;

                    if (v >= HIGH_SURROGATE_START && v < LOW_SURROGATE_START && p[1] == '\\' &&
                        p[2] == 'u') {
                        unsigned w = 0;
                        if (parse_hex4(p + 3, &w) && w >= LOW_SURROGATE_START &&
                            w < LOW_SURROGATE_END + 1) {
                            v = 0x10000 + ((v - HIGH_SURROGATE_START) << 10) +
                                (w - LOW_SURROGATE_START);
                            p += 6;
                        }
                    }

                    char u8[4];

                    int un = utf8_encode(v, u8);
                    if (o + (size_t)un < cap) {
                        for (int k = 0; k < un; k++) {
                            out[o++] = u8[k];
                        }
                    }

                    p++;
                    continue;
                }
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

static int json_get_int(const char *json, const char *key, int *out)
{
    const char *p = json_find_value(json, key);
    if (!p || !*p) {
        return 0;
    }

    char *end = NULL;
    long v = strtol(p, &end, 10);

    if (end == p) {
        return 0;
    }

    *out = (int)v;
    return 1;
}

static int json_get_double(const char *json, const char *key, double *out)
{
    const char *p = json_find_value(json, key);
    if (!p || !*p) {
        return 0;
    }

    char *end = NULL;
    double v = strtod(p, &end);

    if (end == p) {
        return 0;
    }

    *out = v;
    return 1;
}

/* The value of "messages": the text from [ to ], or NULL. Contents hold their quotes escaped, so
   the key cannot be found inside a message. */
static const char *json_messages(const char *json, size_t *len)
{
    const char *p = strstr(json, "\"messages\":[");
    if (!p) {
        return NULL;
    }

    p += 11;
    int depth = 0, in_str = 0;
    for (const char *q = p; *q; q++) {
        if (in_str) {
            if (*q == '\\' && q[1]) {
                q++;
            } else if (*q == '"') {
                in_str = 0;
            }
        } else if (*q == '"') {
            in_str = 1;
        } else if (*q == '[' || *q == '{') {
            depth++;
        } else if ((*q == ']' || *q == '}') && --depth == 0) {
            *len = (size_t)(q + 1 - p);
            return p;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ pipe I/O */

static int pipe_write_all(HANDLE h, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t off = 0;
    while (off < len) {
        DWORD wr = 0;
        if (!WriteFile(h, p + off, (DWORD)(len - off), &wr, NULL) || wr == 0) {
            return 0;
        }

        off += wr;
    }
    return 1;
}

static int pipe_send_delta(HANDLE h, const char *text, size_t len)
{
    if (!len) {
        return 1;
    }

    size_t cap = len * 6 + 32;

    char *buf = (char *)malloc(cap);
    if (!buf) {
        return 0;
    }

    memcpy(buf, "{\"delta\":\"", 10);
    size_t n = json_escape(text, len, buf + 10, cap - 16);
    memcpy(buf + 10 + n, "\"}\n", 3);
    int ok = pipe_write_all(h, buf, 10 + n + 3);
    free(buf);
    return ok;
}

static int pipe_send_error(HANDLE h, const char *msg)
{
    char esc[512], line[600];
    json_escape(msg, strlen(msg), esc, sizeof esc);
    int n = snprintf(line, sizeof line, "{\"error\":\"%s\"}\n", esc);
    return n > 0 ? pipe_write_all(h, line, (size_t)n) : 0;
}

static int pipe_read_line(HANDLE h, char *out, size_t cap)
{
    size_t n = 0;
    while (n + 1 < cap) {
        char c = 0;

        DWORD got = 0;
        if (!ReadFile(h, &c, 1, &got, NULL) || got == 0) {
            break;
        }

        out[n++] = c;

        if (c == '\n') {
            break;
        }
    }
    out[n] = 0;
    return (int)n;
}

static void pipe_wait_client_close(HANDLE h)
{
    for (int i = 0; i < 200; i++) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) {
            break;
        }

        Sleep(1);
    }
}

/* ------------------------------------------------------------------ local petrallm bridge */

static HANDLE open_pipe_retry(const char *pipe_name, int attempts)
{
    for (int i = 0; i < attempts; i++) {
        HANDLE h =
            CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }

        if (i + 1 < attempts) {
            Sleep(10);
        }
    }
    return INVALID_HANDLE_VALUE;
}

typedef enum LocalState {
    LOCAL_STATE_IDLE = 0,
    LOCAL_STATE_LOADING = 1,
    LOCAL_STATE_ANSWERING = 2,
} LocalState;

static const char *local_state_name(LONG state, int up)
{
    if (state == LOCAL_STATE_LOADING) {
        return "loading";
    }

    if (state == LOCAL_STATE_ANSWERING) {
        return "answering";
    }

    return up ? "ready" : "stopped";
}

/* petrallm answers one request at a time and its pipe cannot be opened meanwhile, so all use of
   it goes through this lock. */
static CRITICAL_SECTION g_local_cs;
static CRITICAL_SECTION g_cloud_cs; /* tls.c is not safe with several threads */
static volatile LONG g_local_state; /* LocalState */
static HANDLE g_local_proc;
static int g_local_ctx;                /* the window size it was started with */
static volatile LONG g_local_live_ctx; /* live n_ctx last reported by petrallm */

static int file_exists(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* The first model of this PC. Only folders of C:, because looking into a protected folder or
   drive (W:) would cost this service its internet access. */
static void first_model(char out[260])
{
    static const char *const dirs[] = {"C:\\models", "C:\\Home\\models", "C:"};
    for (int d = 0; d < (int)(sizeof dirs / sizeof *dirs) && !out[0]; d++) {
        char pat[64];
        WIN32_FIND_DATAA fd;
        snprintf(pat, sizeof pat, "%s\\*.gguf", dirs[d]);

        HANDLE h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }

        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            snprintf(out, 260, "%s\\%s", dirs[d], fd.cFileName);
        }

        FindClose(h);
    }
}

/* The model to load: the chosen one, the standard one, or the first found. A chosen model in
   another place than the folders above is not looked at here (see first_model). */
static int in_model_dir(const char *path)
{
    return _strnicmp(path, "C:\\models\\", 10) == 0 ||
           _strnicmp(path, "C:\\Home\\models\\", 15) == 0;
}

static int pick_model(const AiConfig *cfg, char out[260])
{
    out[0] = 0;

    if (cfg->local_model[0] && (!in_model_dir(cfg->local_model) || file_exists(cfg->local_model))) {
        snprintf(out, 260, "%s", cfg->local_model);
    } else if (file_exists(DEFAULT_MODEL)) {
        snprintf(out, 260, "%s", DEFAULT_MODEL);
    } else {
        first_model(out);
    }

    return out[0] != 0;
}

/* 1 if petrallm answers; model receives the file it has loaded, ctx_out its n_ctx. */
static int local_ping(const char *pipe_name, int attempts, char *model, size_t mcap, int *ctx_out)
{
    HANDLE h = open_pipe_retry(pipe_name, attempts);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    const char *ping = "{\"op\":\"ping\"}\n";
    char resp[1024] = "";

    int ok = pipe_write_all(h, ping, strlen(ping)) && pipe_read_line(h, resp, sizeof resp) > 0 &&
             strstr(resp, "\"ok\":true") != NULL;
    if (ok && model) {
        json_get_str(resp, "model", model, mcap);
    }

    if (ok && ctx_out) {
        json_get_int(resp, "n_ctx", ctx_out);
    }

    CloseHandle(h);
    return ok;
}

/* The caller holds g_local_cs. */
static void local_stop(const AiConfig *cfg)
{
    int sent = 0;

    HANDLE h = open_pipe_retry(cfg->local_pipe, 60);
    if (h != INVALID_HANDLE_VALUE) {
        const char *req = "{\"op\":\"shutdown\"}\n";
        char resp[256];

        if (pipe_write_all(h, req, strlen(req))) {
            pipe_read_line(h, resp, sizeof resp);
            sent = 1;
        }

        CloseHandle(h);
    }

    if (g_local_proc) {
        if (WaitForSingleObject(g_local_proc, 5000) != WAIT_OBJECT_0) {
            TerminateProcess(g_local_proc, 1);
        }

        CloseHandle(g_local_proc);
        g_local_proc = NULL;
    } else if (sent) {
        for (int i = 0; i < 30; i++) {
            Sleep(50);

            if (!local_ping(cfg->local_pipe, 1, NULL, 0, NULL)) {
                break;
            }
        }
    }

    g_local_ctx = 0;
    InterlockedExchange(&g_local_live_ctx, 0);
}

/* Makes petrallm serve the chosen model, and waits until it is loaded. The caller holds g_local_cs.
   Returns NULL, or what went wrong. */
static const char *local_ensure(const AiConfig *cfg, HANDLE client_pipe)
{
    char want[260], have[260] = "";
    int found = pick_model(cfg, want);

    int live_ctx = 0;
    if (local_ping(cfg->local_pipe, 60, have, sizeof have, &live_ctx)) {
        int model_ok = (!found || !cfg->local_model[0] || _stricmp(have, want) == 0);

        int ctx_ok = (!g_local_proc || g_local_ctx == cfg->ctx) &&
                     !(cfg->ctx > 0 && live_ctx > 0 && live_ctx != cfg->ctx);
        if (model_ok && ctx_ok) {
            if (live_ctx > 0) {
                InterlockedExchange(&g_local_live_ctx, live_ctx);
            }

            return NULL;
        }

        local_stop(cfg); /* another model or size was chosen */
    }

    if (!found || _stricmp(cfg->provider, "mock") == 0) {
        return "no_model"; /* tests load no model */
    }

    char cmd[700];
    snprintf(cmd, sizeof cmd, "\"C:\\PetraOS\\system\\petrallm.exe\" \"%s\" --serve %s", want,
             cfg->local_pipe);

    if (cfg->ctx >= 512) {
        snprintf(cmd + strlen(cmd), sizeof cmd - strlen(cmd), " --ctx %d", cfg->ctx);
    }

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    si.cb = sizeof si;

    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        return "no_petrallm";
    }

    CloseHandle(pi.hThread);

    if (g_local_proc) {
        CloseHandle(g_local_proc);
    }

    g_local_proc = pi.hProcess;
    g_local_ctx = cfg->ctx;
    InterlockedExchange(&g_local_state, LOCAL_STATE_LOADING);

    if (client_pipe) {
        const char *note = "{\"notice\":\"loading\"}\n";
        pipe_write_all(client_pipe, note, strlen(note));
    }

    const char *err = "load_failed";
    for (int i = 0; i < 6000; i++) { /* a large model from a slow disk takes minutes */
        if (WaitForSingleObject(g_local_proc, 100) == WAIT_OBJECT_0) {
            break;
        }

        int booted_ctx = 0;
        if (local_ping(cfg->local_pipe, 1, NULL, 0, &booted_ctx)) {
            InterlockedExchange(&g_local_live_ctx, booted_ctx);
            err = NULL;
            break;
        }
    }
    InterlockedExchange(&g_local_state, LOCAL_STATE_IDLE);
    return err;
}

static const char *local_error_text(const char *err)
{
    if (!strcmp(err, "no_model")) {
        return "local petrallm daemon not running: no model found. Put a .gguf file into "
               "C:\\models";
    }

    if (!strcmp(err, "no_petrallm")) {
        return "local petrallm daemon not running: petrallm.exe cannot be started";
    }

    return "local petrallm daemon not running: the model could not be loaded";
}

/* Sends the request to petrallm and its answer to the client. NULL, or what went wrong. */
static const char *forward_to_local(HANDLE client_pipe, const AiConfig *cfg, const char *req_line)
{
    EnterCriticalSection(&g_local_cs);
    const char *err = local_ensure(cfg, client_pipe);

    HANDLE lp = err ? INVALID_HANDLE_VALUE : open_pipe_retry(cfg->local_pipe, 100);
    if (lp == INVALID_HANDLE_VALUE) {
        LeaveCriticalSection(&g_local_cs);
        return err ? err : "load_failed";
    }

    InterlockedExchange(&g_local_state, LOCAL_STATE_ANSWERING);
    size_t rlen = strlen(req_line);

    int ok = pipe_write_all(lp, req_line, rlen);
    if (ok && (rlen == 0 || req_line[rlen - 1] != '\n')) {
        ok = pipe_write_all(lp, "\n", 1);
    }

    if (ok) {
        char buf[4096], line[256]; /* line: the start of the current one, enough to tell its kind */
        size_t ln = 0;
        int last = 0;
        while (!last) {
            DWORD got = 0;
            if (!ReadFile(lp, buf, sizeof buf, &got, NULL) || got == 0) {
                break;
            }

            if (!pipe_write_all(client_pipe, buf, got)) {
                break; /* the client is gone: petrallm stops, too */
            }

            for (DWORD i = 0; i < got; i++) {
                if (buf[i] != '\n') {
                    if (ln + 1 < sizeof line) {
                        line[ln++] = buf[i];
                    }

                    continue;
                }

                line[ln] = 0;

                if (strncmp(line, "{\"done\":true", 12) == 0 ||
                    strncmp(line, "{\"error\"", 8) == 0) {
                    last = 1;
                }

                ln = 0;
            }
        }
    }

    CloseHandle(lp);
    InterlockedExchange(&g_local_state, LOCAL_STATE_IDLE);
    LeaveCriticalSection(&g_local_cs);
    return NULL;
}

/* ------------------------------------------------------------------ cloud HTTP/HTTPS SSE */

typedef struct NetStream {
    SOCKET sock;
    TlsConn *tls;
    char buf[8192];
    int pos;
    int len;
} NetStream;

static int parse_url(const char *url, int *is_https, char *host, size_t hcap, int *port, char *path,
                     size_t pcap)
{
    const char *p = url;
    if (_strnicmp(p, "https://", 8) == 0) {
        *is_https = 1;
        *port = INTERNET_DEFAULT_HTTPS_PORT;
        p += 8;
    } else if (_strnicmp(p, "http://", 7) == 0) {
        *is_https = 0;
        *port = INTERNET_DEFAULT_HTTP_PORT;
        p += 7;
    } else {
        return 0;
    }

    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : p + strlen(p);
    const char *colon = NULL;
    for (const char *c = p; c < host_end; c++) {
        if (*c == ':') {
            colon = c;
            break;
        }
    }

    size_t hlen = (size_t)((colon ? colon : host_end) - p);
    if (!hlen || hlen >= hcap) {
        return 0;
    }

    memcpy(host, p, hlen);
    host[hlen] = 0;

    if (colon) {
        *port = atoi(colon + 1);
        if (*port <= 0 || *port > 65535) {
            return 0;
        }
    }

    if (slash) {
        snprintf(path, pcap, "%s", slash);
    } else {
        snprintf(path, pcap, "/");
    }

    return 1;
}

static int ns_write_all(NetStream *ns, const void *data, int len, char *err, size_t ecap)
{
    const char *p = (const char *)data;
    int off = 0;
    while (off < len) {
        int r;

        if (ns->tls) {
            r = tls_write(ns->tls, p + off, len - off, err, ecap);
        } else {
            r = send(ns->sock, p + off, len - off, 0);
            if (r <= 0) {
                snprintf(err, ecap, "socket send failed (%d)", WSAGetLastError());
            }
        }

        if (r <= 0) {
            return 0;
        }

        off += r;
    }
    return 1;
}

static int ns_getc(NetStream *ns)
{
    if (ns->pos >= ns->len) {
        char err[128];

        int r = ns->tls ? tls_read(ns->tls, ns->buf, (int)sizeof ns->buf, err, sizeof err)
                        : recv(ns->sock, ns->buf, (int)sizeof ns->buf, 0);
        if (r <= 0) {
            return -1;
        }

        ns->pos = 0;
        ns->len = r;
    }

    return (unsigned char)ns->buf[ns->pos++];
}

static int ns_readline(NetStream *ns, char *out, size_t cap)
{
    size_t n = 0;
    for (;;) {
        int c = ns_getc(ns);
        if (c < 0) {
            out[n] = 0;
            return n > 0 ? (int)n : -1;
        }

        if (c == '\n') {
            if (n > 0 && out[n - 1] == '\r') {
                n--;
            }

            out[n] = 0;
            return (int)n;
        }

        if (n + 1 < cap) {
            out[n++] = (char)c;
        }
    }
}

static int ns_read_exact(NetStream *ns, char *out, size_t want)
{
    size_t got = 0;
    while (got < want) {
        if (ns->pos < ns->len) {
            size_t take = (size_t)(ns->len - ns->pos);
            if (take > want - got) {
                take = want - got;
            }

            memcpy(out + got, ns->buf + ns->pos, take);
            ns->pos += (int)take;
            got += take;
        } else {
            int c = ns_getc(ns);
            if (c < 0) {
                return (int)got;
            }

            out[got++] = (char)c;
        }
    }
    return (int)got;
}

typedef struct CloudStats {
    DWORD t0, t_first; /* the request, the first word */
    int emitted, prompt_tokens, tokens;
    int gone; /* the client closed its pipe: stop reading */
} CloudStats;

static void cloud_delta(HANDLE client_pipe, const char *delta, CloudStats *st)
{
    if (!st->emitted) {
        st->t_first = GetTickCount();
    }

    st->emitted = 1;

    if (!pipe_send_delta(client_pipe, delta, strlen(delta))) {
        st->gone = 1;
    }
}

static void handle_sse_data(HANDLE client_pipe, const char *provider, const char *payload,
                            CloudStats *st)
{
    if (!payload[0] || strcmp(payload, "[DONE]") == 0) {
        return;
    }

    char delta[4096];
    delta[0] = 0;
    /* Each provider reports the tokens of the request; the numbers for the answer grow until the
     * end. */
    json_get_int(payload, "input_tokens", &st->prompt_tokens);
    json_get_int(payload, "prompt_tokens", &st->prompt_tokens);
    json_get_int(payload, "promptTokenCount", &st->prompt_tokens);
    json_get_int(payload, "output_tokens", &st->tokens);
    json_get_int(payload, "completion_tokens", &st->tokens);
    json_get_int(payload, "candidatesTokenCount", &st->tokens);

    if (_stricmp(provider, "anthropic") == 0) {
        if (strstr(payload, "content_block_delta") &&
            json_get_str(payload, "text", delta, sizeof delta) && delta[0]) {
            cloud_delta(client_pipe, delta, st);
        }
    } else if (_stricmp(provider, "gemini") == 0) {
        if (json_get_str(payload, "text", delta, sizeof delta) && delta[0]) {
            cloud_delta(client_pipe, delta, st);
        }
    } else {
        /* OpenAI / OpenAI-compatible HTTP SSE */
        const char *dp = strstr(payload, "\"delta\"");
        if (dp && json_get_str(dp, "content", delta, sizeof delta) && delta[0]) {
            cloud_delta(client_pipe, delta, st);
        } else if (json_get_str(payload, "delta", delta, sizeof delta) && delta[0]) {
            cloud_delta(client_pipe, delta, st);
        }
    }
}

static void handle_sse_line(HANDLE client_pipe, const char *provider, const char *line,
                            CloudStats *st)
{
    if (strncmp(line, "data:", 5) == 0) {
        const char *p = line + 5;
        while (*p == ' ') {
            p++;
        }
        handle_sse_data(client_pipe, provider, p, st);
    }
}

static void handle_http_line(HANDLE client_pipe, const char *provider, const char *line,
                             CloudStats *st, char *raw, size_t *raw_len, size_t raw_cap)
{
    if (strncmp(line, "data:", 5) == 0) {
        handle_sse_line(client_pipe, provider, line, st);
    } else if (!st->emitted && raw && line[0]) {
        size_t l = strlen(line);

        if (*raw_len > 0 && *raw_len + 1 < raw_cap) {
            raw[(*raw_len)++] = ' ';
        }

        if (*raw_len + 1 < raw_cap) {
            size_t take = raw_cap - 1 - *raw_len;
            if (l < take) {
                take = l;
            }

            memcpy(raw + *raw_len, line, take);
            *raw_len += take;
            raw[*raw_len] = 0;
        }
    }
}

static void try_nonstream_json(HANDLE client_pipe, const char *provider, const char *raw,
                               CloudStats *st)
{
    const char *p = raw;
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (*p != '{') {
        return;
    }

    char delta[4096];
    delta[0] = 0;
    json_get_int(p, "input_tokens", &st->prompt_tokens);
    json_get_int(p, "prompt_tokens", &st->prompt_tokens);
    json_get_int(p, "promptTokenCount", &st->prompt_tokens);
    json_get_int(p, "output_tokens", &st->tokens);
    json_get_int(p, "completion_tokens", &st->tokens);
    json_get_int(p, "candidatesTokenCount", &st->tokens);

    if (_stricmp(provider, "anthropic") == 0) {
        const char *cp = strstr(p, "\"content\"");
        if (cp && json_get_str(cp, "text", delta, sizeof delta) && delta[0]) {
            cloud_delta(client_pipe, delta, st);
        }
    } else if (_stricmp(provider, "gemini") == 0) {
        const char *cp = strstr(p, "\"candidates\"");
        if (cp && json_get_str(cp, "text", delta, sizeof delta) && delta[0]) {
            cloud_delta(client_pipe, delta, st);
        }
    } else {
        const char *cp = strstr(p, "\"choices\"");

        const char *mp = cp ? strstr(cp, "\"message\"") : NULL;
        if (mp && json_get_str(mp, "content", delta, sizeof delta) && delta[0]) {
            cloud_delta(client_pipe, delta, st);
        }
    }
}

/* Gemini has its own form of a conversation: {"role":"model","parts":[{"text":...}]}. */
static char *gemini_contents(const char *msgs, size_t mlen)
{
    char *obj = (char *)malloc(mlen + 1);
    char *text = (char *)malloc(mlen + 1);
    size_t cap = mlen * 6 + 1024;

    char *out = (char *)malloc(cap);
    if (!obj || !text || !out) {
        free(obj);
        free(text);
        free(out);
        return NULL;
    }

    size_t o = 0;
    out[o++] = '[';
    const char *end = msgs + mlen;
    const char *p = msgs;
    while (p < end) {
        while (p < end && *p != '{') {
            p++;
        }

        if (p >= end) {
            break;
        }

        const char *obj_start = p;
        int depth = 0, in_str = 0;
        while (p < end) {
            char c = *p++;

            if (in_str) {
                if (c == '\\' && p < end) {
                    p++;
                } else if (c == '"') {
                    in_str = 0;
                }
            } else if (c == '"') {
                in_str = 1;
            } else if (c == '{') {
                depth++;
            } else if (c == '}' && --depth == 0) {
                break;
            }
        }
        size_t obj_len = (size_t)(p - obj_start);
        memcpy(obj, obj_start, obj_len);
        obj[obj_len] = 0;

        char role[16] = "";
        json_get_str(obj, "role", role, sizeof role);

        if (json_get_str(obj, "content", text, mlen + 1) && o + 64 < cap) {
            const char *gem_role = strcmp(role, "assistant") == 0 ? "model" : "user";
            o += (size_t)snprintf(out + o, cap - o, "%s{\"role\":\"%s\",\"parts\":[{\"text\":\"",
                                  o > 1 ? "," : "", gem_role);
            o += json_escape(text, strlen(text), out + o, cap - o - 8);
            o += (size_t)snprintf(out + o, cap - o, "\"}]}");
        }
    }
    snprintf(out + o, cap - o, "]");
    free(obj);
    free(text);
    return out;
}

typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_append_n(StrBuf *sb, const char *s, size_t n)
{
    if (!sb->data || sb->len + 1 >= sb->cap) {
        return;
    }

    size_t avail = sb->cap - 1 - sb->len;
    if (n > avail) {
        n = avail;
    }

    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = 0;
}

static void sb_append(StrBuf *sb, const char *s) { sb_append_n(sb, s, strlen(s)); }

static void sb_appendf(StrBuf *sb, const char *fmt, ...)
{
    if (!sb->data || sb->len + 1 >= sb->cap) {
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap);
    va_end(ap);

    if (n > 0) {
        size_t add = (size_t)n;
        if (add >= sb->cap - sb->len) {
            sb->len = sb->cap - 1;
        } else {
            sb->len += add;
        }
    }
}

static int cloud_connect(const AiConfig *cfg, const char *host, int port, int is_https,
                         NetStream *ns, char *err, size_t ecap)
{
    char port_s[16];
    snprintf(port_s, sizeof port_s, "%d", port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int gai = getaddrinfo(host, port_s, &hints, &res);
    if (gai != 0 || !res) {
        snprintf(err, ecap, "DNS resolution failed for %s (err %d)", host, gai);
        return 0;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        snprintf(err, ecap, "socket() failed");
        return 0;
    }

    DWORD tv = 30000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof tv);

    if (connect(s, res->ai_addr, (int)res->ai_addrlen) != 0) {
        int we = WSAGetLastError();
        freeaddrinfo(res);
        closesocket(s);
        snprintf(err, ecap, "connect failed to %s:%d (wsa %d)", host, port, we);
        return 0;
    }

    freeaddrinfo(res);

    memset(ns, 0, sizeof *ns);
    ns->sock = s;

    if (is_https) {
        char tls_err[256] = "";
        TlsConfig tcfg;
        memset(&tcfg, 0, sizeof tcfg);
        tcfg.timeout_ms = 30000;
        tcfg.alpn = "http/1.1";

        if (cfg->ca_bundle[0]) {
            tcfg.ca_path = cfg->ca_bundle;
        }

        if (cfg->insecure) {
            tcfg.flags |= TLS_OPT_INSECURE;
        }

        ns->tls = tls_connect(s, host, &tcfg, NULL, tls_err, sizeof tls_err);
        if (!ns->tls) {
            closesocket(s);
            ns->sock = INVALID_SOCKET;
            snprintf(err, ecap, "TLS handshake failed: %s", tls_err);
            return 0;
        }
    }

    return 1;
}

static char *cloud_build_body(const AiConfig *cfg, const char *model, const char *prompt,
                              const char *sys_prompt, int max_tokens, const char *msgs, size_t mlen,
                              int *out_len)
{
    int is_gemini = (_stricmp(cfg->provider, "gemini") == 0);
    int is_anthropic = (_stricmp(cfg->provider, "anthropic") == 0);
    int is_openai = (_stricmp(cfg->provider, "openai") == 0);

    size_t p_cap = strlen(prompt) * 6 + 32;
    size_t s_cap = strlen(sys_prompt) * 6 + 32;
    char *p_esc = (char *)malloc(p_cap);
    char *s_esc = (char *)malloc(s_cap);
    char *gem_conv = NULL;
    char *body = NULL;

    if (!p_esc || !s_esc) {
        goto done;
    }

    json_escape(prompt, strlen(prompt), p_esc, p_cap);
    json_escape(sys_prompt, strlen(sys_prompt), s_esc, s_cap);

    if (msgs && is_gemini) {
        gem_conv = gemini_contents(msgs, mlen);
        if (!gem_conv) {
            goto done;
        }
    }

    size_t conv_est = gem_conv ? strlen(gem_conv) : (msgs ? mlen : p_cap + 80);
    size_t b_cap = conv_est + s_cap + 1024;

    body = (char *)malloc(b_cap);
    if (!body) {
        goto done;
    }

    body[0] = 0;

    StrBuf sb = {body, 0, b_cap};

    /* Only include temperature when the user chose a valid value: some models reject it. */
    char temp[48] = "";
    char *te = NULL;

    double heat = strtod(cfg->temperature, &te);
    if (te != cfg->temperature && heat >= 0.0 && heat <= 2.0) {
        snprintf(temp, sizeof temp, ",\"temperature\":%.2f", heat);
    }

    if (is_anthropic) {
        sb_appendf(&sb, "{\"model\":\"%s\",\"max_tokens\":%d%s,\"stream\":true", model, max_tokens,
                   temp);

        if (s_esc[0]) {
            sb_append(&sb, ",\"system\":\"");
            sb_append(&sb, s_esc);
            sb_append(&sb, "\"");
        }

        sb_append(&sb, ",\"messages\":");

        if (msgs) {
            sb_append_n(&sb, msgs, mlen);
        } else {
            sb_append(&sb, "[{\"role\":\"user\",\"content\":\"");
            sb_append(&sb, p_esc);
            sb_append(&sb, "\"}]");
        }

        sb_append(&sb, "}");
    } else if (is_gemini) {
        sb_append(&sb, "{\"contents\":");

        if (gem_conv) {
            sb_append(&sb, gem_conv);
        } else {
            sb_append(&sb, "[{\"role\":\"user\",\"parts\":[{\"text\":\"");
            sb_append(&sb, p_esc);
            sb_append(&sb, "\"}]}]");
        }

        if (s_esc[0]) {
            sb_append(&sb, ",\"systemInstruction\":{\"parts\":[{\"text\":\"");
            sb_append(&sb, s_esc);
            sb_append(&sb, "\"}]}");
        }

        sb_appendf(&sb, ",\"generationConfig\":{\"maxOutputTokens\":%d%s}}", max_tokens, temp);
    } else {
        sb_append(&sb, "{");

        if (model[0]) {
            sb_appendf(&sb, "\"model\":\"%s\",", model);
        }

        sb_appendf(&sb, "\"max_tokens\":%d%s,\"stream\":true", max_tokens, temp);

        if (is_openai) {
            sb_append(&sb, ",\"stream_options\":{\"include_usage\":true}");
        }

        sb_append(&sb, ",\"messages\":[");
        int need_comma = 0;

        if (s_esc[0]) {
            sb_append(&sb, "{\"role\":\"system\",\"content\":\"");
            sb_append(&sb, s_esc);
            sb_append(&sb, "\"}");
            need_comma = 1;
        }

        if (msgs) {
            const char *inner = msgs;

            size_t ilen = mlen;
            if (ilen >= 2 && inner[0] == '[' && inner[ilen - 1] == ']') {
                inner++;
                ilen -= 2;
            }

            if (ilen > 0) {
                if (need_comma) {
                    sb_append(&sb, ",");
                }

                sb_append_n(&sb, inner, ilen);
            }
        } else {
            if (need_comma) {
                sb_append(&sb, ",");
            }

            sb_append(&sb, "{\"role\":\"user\",\"content\":\"");
            sb_append(&sb, p_esc);
            sb_append(&sb, "\"}");
        }

        sb_append(&sb, "]}");
    }

    *out_len = (int)sb.len;

done:
    free(p_esc);
    free(s_esc);
    free(gem_conv);
    return body;
}

static int cloud_build_headers(const AiConfig *cfg, const char *host, const char *path,
                               int body_len, char *hdr, size_t hcap)
{
    if (_stricmp(cfg->provider, "anthropic") == 0) {
        return snprintf(hdr, hcap,
                        "POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\n"
                        "x-api-key: %s\r\nanthropic-version: 2023-06-01\r\n"
                        "Content-Length: %d\r\nConnection: close\r\n\r\n",
                        path, host, cfg->api_key, body_len);
    }

    if (_stricmp(cfg->provider, "gemini") == 0) {
        return snprintf(hdr, hcap,
                        "POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\n"
                        "x-goog-api-key: %s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
                        path, host, cfg->api_key, body_len);
    }

    return snprintf(hdr, hcap,
                    "POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\n"
                    "%s%s%sContent-Length: %d\r\nConnection: close\r\n\r\n",
                    path, host, cfg->api_key[0] ? "Authorization: Bearer " : "",
                    cfg->api_key[0] ? cfg->api_key : "", cfg->api_key[0] ? "\r\n" : "", body_len);
}

static int cloud_read_response(HANDLE client_pipe, NetStream *ns, const char *provider,
                               CloudStats *st)
{
    char line[8192];

    if (ns_readline(ns, line, sizeof line) < 0) {
        pipe_send_error(client_pipe, "empty HTTP response");
        return 0;
    }

    int status = 0, chunked = 0;

    const char *sp = strchr(line, ' ');
    if (sp) {
        status = atoi(sp + 1);
    }

    while (ns_readline(ns, line, sizeof line) > 0) {
        if (_strnicmp(line, "Transfer-Encoding:", 18) == 0 && strstr(line, "chunked")) {
            chunked = 1;
        }
    }

    if (status < 200 || status >= 300) {
        char ebuf[160];
        snprintf(ebuf, sizeof ebuf, "cloud provider HTTP status %d%s", status,
                 status == HTTP_STATUS_DENIED || status == HTTP_STATUS_FORBIDDEN
                     ? ": the API key was not accepted"
                 : status == HTTP_STATUS_NOT_FOUND ? ": the provider does not know this model"
                 : status == 429                   ? ": too many requests, or no credit left"
                                                   : "");
        pipe_send_error(client_pipe, ebuf);
        return 0;
    }

    size_t raw_cap = 32768, raw_len = 0;

    char *raw = (char *)malloc(raw_cap);
    if (raw) {
        raw[0] = 0;
    }

    if (chunked) {
        char acc[8192];
        size_t acc_len = 0;
        while (!st->gone) {
            if (ns_readline(ns, line, sizeof line) < 0) {
                break;
            }

            size_t csz = (size_t)strtoull(line, NULL, 16);
            if (csz == 0 || csz > (16u * 1024u * 1024u)) {
                break;
            }

            char *chunk = (char *)malloc(csz + 1);
            if (!chunk) {
                break;
            }

            int got = ns_read_exact(ns, chunk, csz);
            /* consume trailing CRLF */
            ns_readline(ns, line, sizeof line);
            for (int i = 0; i < got; i++) {
                char ch = chunk[i];
                if (ch == '\n') {
                    if (acc_len > 0 && acc[acc_len - 1] == '\r') {
                        acc_len--;
                    }

                    acc[acc_len] = 0;
                    handle_http_line(client_pipe, provider, acc, st, raw, &raw_len, raw_cap);
                    acc_len = 0;
                } else if (acc_len + 1 < sizeof acc) {
                    acc[acc_len++] = ch;
                }
            }
            free(chunk);
        }

        if (acc_len > 0) {
            acc[acc_len] = 0;
            handle_http_line(client_pipe, provider, acc, st, raw, &raw_len, raw_cap);
        }
    } else {
        while (!st->gone && ns_readline(ns, line, sizeof line) >= 0) {
            handle_http_line(client_pipe, provider, line, st, raw, &raw_len, raw_cap);
        }
    }

    if (!st->emitted && !st->gone && raw && raw_len > 0) {
        try_nonstream_json(client_pipe, provider, raw, st);
    }

    free(raw);
    return 1;
}

static int run_cloud_request(HANDLE client_pipe, const AiConfig *cfg, const char *prompt,
                             const char *sys_prompt, int max_tokens, const char *msgs, size_t mlen)
{
    char url[640], host[256], path[384], err[320] = "", hdr[1536];
    int is_https = 1, port = INTERNET_DEFAULT_HTTPS_PORT, blen = 0, result = 0;
    int is_http = (_stricmp(cfg->provider, "http") == 0);
    int is_gemini = (_stricmp(cfg->provider, "gemini") == 0);
    int is_anthropic = (_stricmp(cfg->provider, "anthropic") == 0);
    const char *model = cfg->model[0] ? cfg->model
                                      : (is_anthropic ? "claude-sonnet-4-5"
                                         : is_gemini  ? "gemini-2.5-flash"
                                         : is_http    ? ""
                                                      : "gpt-4o-mini");

    NetStream ns;
    memset(&ns, 0, sizeof ns);
    ns.sock = INVALID_SOCKET;
    char *body = NULL;

    if (is_http) {
        if (!cfg->endpoint[0]) {
            pipe_send_error(client_pipe, "endpoint URL is required in ai.cfg for Custom HTTP");
            goto cleanup;
        }

        snprintf(url, sizeof url, "%s", cfg->endpoint);
    } else if (is_anthropic) {
        snprintf(url, sizeof url, "https://api.anthropic.com/v1/messages");
    } else if (is_gemini) {
        snprintf(url, sizeof url,
                 "https://generativelanguage.googleapis.com/v1beta/models/"
                 "%s:streamGenerateContent?alt=sse",
                 model);
    } else {
        snprintf(url, sizeof url, "https://api.openai.com/v1/chat/completions");
    }

    if (!parse_url(url, &is_https, host, sizeof host, &port, path, sizeof path)) {
        pipe_send_error(client_pipe, "invalid endpoint URL in ai.cfg");
        goto cleanup;
    }

    if (!cloud_connect(cfg, host, port, is_https, &ns, err, sizeof err)) {
        pipe_send_error(client_pipe, err);
        goto cleanup;
    }

    /* Build JSON request body (never print api_key to any log or pipe). */
    body = cloud_build_body(cfg, model, prompt, sys_prompt, max_tokens, msgs, mlen, &blen);
    if (!body) {
        pipe_send_error(client_pipe, "out of memory");
        goto cleanup;
    }

    int hlen = cloud_build_headers(cfg, host, path, blen, hdr, sizeof hdr);
    int ok = ns_write_all(&ns, hdr, hlen, err, sizeof err) &&
             ns_write_all(&ns, body, blen, err, sizeof err);
    memset(hdr, 0, sizeof hdr); /* wipe api_key from stack */
    free(body);
    body = NULL;

    if (!ok) {
        pipe_send_error(client_pipe, err[0] ? err : "failed writing HTTP request");
        goto cleanup;
    }

    CloudStats st;
    memset(&st, 0, sizeof st);
    st.t0 = GetTickCount();

    if (!cloud_read_response(client_pipe, &ns, cfg->provider, &st)) {
        goto cleanup;
    }

    if (!st.emitted) {
        if (!st.gone) {
            pipe_send_error(client_pipe,
                            "cloud endpoint returned HTTP 200 with no assistant response");
        }

        goto cleanup;
    }

    char done[600];
    DWORD now = GetTickCount();
    DWORD ms = st.emitted ? now - st.t_first : 0;
    snprintf(done, sizeof done,
             "{\"done\":true,\"backend\":\"cloud\",\"provider\":\"%s\",\"model\":\"%s\",\"tokens\":"
             "%d,\"tok_s\":%.2f,"
             "\"prompt_tokens\":%d,\"first_ms\":%lu,\"decode_ms\":%lu}\n",
             cfg->provider, model, st.tokens, ms > 0 ? st.tokens * 1000.0 / ms : 0.0,
             st.prompt_tokens, (unsigned long)(st.emitted ? st.t_first - st.t0 : now - st.t0),
             (unsigned long)ms);
    pipe_write_all(client_pipe, done, strlen(done));
    result = 1;

cleanup:
    free(body);

    if (ns.tls) {
        tls_close(ns.tls);
    }

    if (ns.sock != INVALID_SOCKET) {
        closesocket(ns.sock);
    }

    return result;
}

/* ------------------------------------------------------------------ daemon loop */

#define REQ_MAX 262144

/* Answers {"op":...}; returns 0 when the service has to end. */
static int handle_op(HANDLE hPipe, const AiConfig *cfg, const char *op, int peer_priv)
{
    char resp[2048];

    if (strcmp(op, "status") == 0) {
        LONG st = g_local_state;
        char have[260] = "", esc[600], want[260], wesc[600];
        int up = (st == LOCAL_STATE_ANSWERING);
        int live_ctx = (st == LOCAL_STATE_ANSWERING) ? (int)g_local_live_ctx : 0;

        if (st == LOCAL_STATE_IDLE && TryEnterCriticalSection(&g_local_cs)) {
            up = local_ping(cfg->local_pipe, 5, have, sizeof have, &live_ctx);
            if (up && live_ctx > 0) {
                InterlockedExchange(&g_local_live_ctx, live_ctx);
            } else if (!up) {
                live_ctx = 0;
                InterlockedExchange(&g_local_live_ctx, 0);
            }

            LeaveCriticalSection(&g_local_cs);
        }

        pick_model(cfg, want);

        if (up && !have[0]) {
            snprintf(have, sizeof have, "%s", want);
        }

        json_escape(have, strlen(have), esc, sizeof esc);
        json_escape(want, strlen(want), wesc, sizeof wesc);
        snprintf(resp, sizeof resp,
                 "{\"ok\":true,\"provider\":\"%s\",\"model\":\"%s\",\"local_up\":%s,\"local_only\":"
                 "%s,\"peer_private\":%s,"
                 "\"mode\":\"%s\",\"has_key\":%s,\"local_state\":\"%s\",\"local_model\":\"%s\","
                 "\"chosen_model\":\"%s\",\"local_ctx\":%d}\n",
                 cfg->provider, cfg->model, up ? "true" : "false",
                 cfg->local_only ? "true" : "false", peer_priv ? "true" : "false", cfg->mode,
                 cfg->api_key[0] ? "true" : "false", local_state_name(st, up), esc, wesc,
                 up ? live_ctx : 0);
        pipe_write_all(hPipe, resp, strlen(resp));
    } else if (strcmp(op, "start") == 0) {
        EnterCriticalSection(&g_local_cs);
        const char *err = local_ensure(cfg, hPipe);
        LeaveCriticalSection(&g_local_cs);

        if (err) {
            pipe_send_error(hPipe, local_error_text(err));
        } else {
            pipe_write_all(hPipe, "{\"ok\":true}\n", 12);
        }
    } else if (strcmp(op, "stop") == 0) {
        if (g_local_state == LOCAL_STATE_LOADING && g_local_proc) {
            TerminateProcess(g_local_proc, 1); /* do not wait for the load */
        }

        EnterCriticalSection(&g_local_cs);
        local_stop(cfg);
        LeaveCriticalSection(&g_local_cs);
        pipe_write_all(hPipe, "{\"ok\":true}\n", 12);
    } else if (strcmp(op, "test") == 0) {
        if (peer_priv) {
            pipe_send_error(hPipe, "privacy_blocked_cloud: a protected folder was read");
        } else if (_stricmp(cfg->provider, "local") == 0) {
            pipe_send_error(hPipe, "no cloud provider is chosen");
        } else {
            EnterCriticalSection(&g_cloud_cs);
            run_cloud_request(hPipe, cfg, "Reply with the word OK.", "", 16, NULL, 0);
            LeaveCriticalSection(&g_cloud_cs);
        }
    } else if (strcmp(op, "shutdown") == 0) {
        const char *bye = "{\"ok\":true,\"shutting_down\":true}\n";
        pipe_write_all(hPipe, bye, strlen(bye));

        if (g_local_proc) {
            TerminateProcess(g_local_proc, 0); /* nobody could stop it afterwards */
        }

        return 0;
    } else {
        pipe_send_error(hPipe, "unknown op");
    }

    return 1;
}

static void mock_reply(HANDLE hPipe, const char *tag, const char *prompt)
{
    char reply[512];
    snprintf(reply, sizeof reply, "[%s] %s", tag, prompt);
    pipe_send_delta(hPipe, reply, strlen(reply));
    const char *done = "{\"done\":true,\"backend\":\"mock\"}\n";
    pipe_write_all(hPipe, done, strlen(done));
}

/* The instructions with {date} and {windows_drive} filled in. */
static char *system_text(const char *s)
{
    SYSTEMTIME t;
    size_t cap = strlen(s) + 256, o = 0;
    char *out = (char *)malloc(cap);
    int has_w = (GetLogicalDrives() & (1u << ('W' - 'A'))) != 0;
    static const char *const day[] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                      "Thursday", "Friday", "Saturday"};

    if (!out) {
        return NULL;
    }

    GetLocalTime(&t);
    while (*s && o + 64 < cap) {
        if (strncmp(s, "{date}", 6) == 0) {
            o += (size_t)snprintf(out + o, cap - o, "%s, %04d-%02d-%02d", day[t.wDayOfWeek % 7],
                                  t.wYear, t.wMonth, t.wDay);
            s += 6;
        } else if (strncmp(s, "{windows_drive}", 15) == 0) {
            if (has_w) {
                o += (size_t)snprintf(out + o, cap - o, "%s", AI_WINDOWS_DRIVE_NOTE);
            }

            s += 15;
        } else {
            out[o++] = *s++;
        }
    }
    out[o] = 0;
    return out;
}

/* The request as petrallm gets it: with the instructions and limits filled in. */
static char *local_request(const AiConfig *cfg, const char *req, const char *prompt,
                           const char *sys, int max_tokens, int context)
{
    size_t mlen = 0, cap = (strlen(prompt) + strlen(sys)) * 6 + 512, o;
    const char *msgs = json_messages(req, &mlen);

    char *out = (char *)malloc(cap + mlen);
    if (!out) {
        return NULL;
    }

    cap += mlen;
    o = (size_t)snprintf(out, cap, "{\"max_tokens\":%d", max_tokens);

    if (context > 0) {
        o += (size_t)snprintf(out + o, cap - o, ",\"context\":%d", context);
    }

    if (cfg->temperature[0]) {
        o += (size_t)snprintf(out + o, cap - o, ",\"temperature\":%.3f",
                              strtod(cfg->temperature, NULL));
    }

    if (strstr(req, "\"raw\":true")) {
        o += (size_t)snprintf(out + o, cap - o, ",\"raw\":true");
    }

    o += (size_t)snprintf(out + o, cap - o, ",\"system\":\"");
    o += json_escape(sys, strlen(sys), out + o, cap - o);
    o += (size_t)snprintf(out + o, cap - o, "\",\"prompt\":\"");
    o += json_escape(prompt, strlen(prompt), out + o, cap - o);
    out[o++] = '"';

    if (msgs) {
        o += (size_t)snprintf(out + o, cap - o, ",\"messages\":");
        memcpy(out + o, msgs, mlen);
        o += mlen;
    }

    memcpy(out + o, "}\n", 3);
    return out;
}

static int should_use_cloud(const AiConfig *cfg, const char *tier, const char *req)
{
    if (_stricmp(cfg->provider, "local") == 0 || cfg->local_only) {
        return 0;
    }

    if (_stricmp(cfg->mode, "ask") == 0) {
        return strstr(req, "\"cloud\":true") != NULL;
    }

    if (_stricmp(tier, "deep") == 0) {
        return 1;
    }

    if (_stricmp(tier, "auto") == 0) {
        return cfg->api_key[0] != 0 || _stricmp(cfg->provider, "http") == 0 ||
               _stricmp(cfg->provider, "mock") == 0;
    }

    return 0;
}

static void handle_question(HANDLE hPipe, AiConfig *cfg, const char *req, int peer_priv,
                            const char *priv_reason)
{
    char tier[32] = "";
    size_t rlen = strlen(req) + 1;
    char *prompt = (char *)calloc(1, rlen);
    char *own = (char *)calloc(1, rlen);
    char *sys_prompt = NULL, *local = NULL;
    int max_tokens = cfg->max_tokens, context = cfg->context;

    if (prompt && own) {
        json_get_str(req, "tier", tier, sizeof tier);

        if (!tier[0]) {
            snprintf(tier, sizeof tier, "%s", cfg->default_tier);
        }

        json_get_str(req, "prompt", prompt, rlen);
        json_get_str(req, "system", own, rlen);
        json_get_int(req, "max_tokens", &max_tokens);
        json_get_int(req, "context", &context);

        double temp_val = 0.0;
        if (json_get_double(req, "temperature", &temp_val)) {
            snprintf(cfg->temperature, sizeof cfg->temperature, "%.3f", temp_val);
        }

        if (max_tokens < 1) {
            max_tokens = 1;
        }

        if (max_tokens > 8192) {
            max_tokens = 8192;
        }

        sys_prompt = system_text(own[0] ? own : cfg->system);
        if (sys_prompt) {
            local = local_request(cfg, req, prompt, sys_prompt, max_tokens, context);
        }
    }

    if (!local) {
        pipe_send_error(hPipe, "out of memory");
        free(prompt);
        free(own);
        free(sys_prompt);
        return;
    }

    int is_mock = (_stricmp(cfg->provider, "mock") == 0);
    int want_cloud = should_use_cloud(cfg, tier, req);

    if (!cfg->enabled) {
        pipe_send_error(hPipe, "Petra AI is turned off in Settings");
    } else if (!prompt[0]) {
        pipe_send_error(hPipe, "missing prompt");
    } else if (peer_priv) {
        /* Kernel privacy tag active: NEVER send to external cloud API. */
        char notice[256], esc_r[128];
        json_escape(priv_reason, strlen(priv_reason), esc_r, sizeof esc_r);
        snprintf(
            notice, sizeof notice,
            "{\"notice\":\"privacy-enforced: local-only routing\",\"privacy_reason\":\"%s\"}\n",
            esc_r);
        pipe_write_all(hPipe, notice, strlen(notice));

        if (forward_to_local(hPipe, cfg, local)) {
            pipe_send_error(hPipe, "privacy_blocked_cloud: local petrallm daemon not running");
        }
    } else if (!want_cloud) {
        const char *err = forward_to_local(hPipe, cfg, local);
        if (err && is_mock) {
            mock_reply(hPipe, "mock-local", prompt);
        } else if (err) {
            pipe_send_error(hPipe, local_error_text(err));
        }
    } else if (is_mock) {
        mock_reply(hPipe, "mock-cloud", prompt);
    } else {
        size_t mlen = 0;
        const char *msgs = json_messages(req, &mlen);
        EnterCriticalSection(&g_cloud_cs);
        run_cloud_request(hPipe, cfg, prompt, sys_prompt, max_tokens, msgs, mlen);
        LeaveCriticalSection(&g_cloud_cs);
    }

    free(prompt);
    free(own);
    free(sys_prompt);
    free(local);
}

static const char *g_cfg_path;

/* One client from its request to its last byte. Returns 0 when the service has to end. */
static int serve_client(HANDLE hPipe)
{
    AiConfig *cfg = (AiConfig *)malloc(sizeof *cfg);
    int go_on = 1;

    char *req = (char *)malloc(REQ_MAX), feature[16] = "";
    if (cfg && req && pipe_read_line(hPipe, req, REQ_MAX) > 0) {
        json_get_str(req, "feature", feature, sizeof feature);
        cfg_load(cfg, g_cfg_path,
                 feature); /* on each request, so that a changed setting applies at once */
        /* Fail-closed kernel privacy verification on peer and self */
        char priv_reason[128] = "", op[32] = "";
        int peer_priv = 0;

        if (pfn_pipe_peer_privacy) {
            u64 pr = pfn_pipe_peer_privacy(hPipe, priv_reason, (u32)sizeof priv_reason);
            if (pr != 0) {
                peer_priv = 1;
            }
        }

        if (!peer_priv && pfn_privacy_query) {
            u32 self_blk = 0;
            if (pfn_privacy_query(&self_blk, priv_reason, (u32)sizeof priv_reason) != 0 ||
                self_blk) {
                peer_priv = 1;
            }
        }

        if (!peer_priv &&
            strstr(req,
                   "\"private\":true")) { /* the client says so itself, about text from elsewhere */
            peer_priv = 1;
            snprintf(priv_reason, sizeof priv_reason, "protected content");
        }

        if (json_get_str(req, "op", op, sizeof op) && op[0]) {
            go_on = handle_op(hPipe, cfg, op, peer_priv);
        } else {
            handle_question(hPipe, cfg, req, peer_priv, priv_reason);
        }

        pipe_wait_client_close(hPipe);
    }

    if (cfg) {
        memset(cfg, 0, sizeof *cfg); /* it holds the API key */
    }

    free(cfg);
    free(req);
    DisconnectNamedPipe(hPipe);
    CloseHandle(hPipe);
    return go_on;
}

static DWORD WINAPI client_thread(LPVOID arg)
{
    if (!serve_client((HANDLE)arg)) {
        ExitProcess(0);
    }

    return 0;
}

static DWORD WINAPI preload_thread(LPVOID arg)
{
    static AiConfig cfg;
    (void)arg;
    cfg_load(&cfg, g_cfg_path, "");
    EnterCriticalSection(&g_local_cs);
    local_ensure(&cfg, NULL);
    LeaveCriticalSection(&g_local_cs);
    return 0;
}

static int run_daemon(const char *pipe_name, const char *cfg_path, int once, int quiet, int preload)
{
    static AiConfig cfg;
    char mtx[160];
    g_cfg_path = cfg_path;
    cfg_load(&cfg, cfg_path, "");

    /* Several clients can be connected, so the pipe itself does not say that a service runs
     * already. */
    snprintf(mtx, sizeof mtx, "petra-ai-%s",
             strrchr(pipe_name, '\\') ? strrchr(pipe_name, '\\') + 1 : pipe_name);

    HANDLE hm = CreateMutexA(NULL, FALSE, mtx);
    if (hm && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!quiet) {
            fprintf(stderr, "ai --daemon: already running on %s\n", pipe_name);
        }

        return 1;
    }

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    InitializeCriticalSection(&g_local_cs);
    InitializeCriticalSection(&g_cloud_cs);

    if (preload &&
        _stricmp(cfg.mode, "cloud") != 0) { /* started with PetraOS: load the model now */
        HANDLE th = CreateThread(NULL, 0, preload_thread, NULL, 0, NULL);
        if (th) {
            CloseHandle(th);
        }
    }

    for (int first = 1;; first = 0) {
        HANDLE hPipe = CreateNamedPipeA(pipe_name, PIPE_ACCESS_DUPLEX,
                                        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                        PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, NULL);
        if (hPipe == INVALID_HANDLE_VALUE) {
            if (!first) {
                Sleep(100);
                continue;
            } /* too many clients at the moment */

            fprintf(stderr, "ai --daemon: CreateNamedPipeA(%s) failed (%lu)\n", pipe_name,
                    (unsigned long)GetLastError());
            return 1;
        }

        if (first && !quiet) {
            printf("ai: daemon listening on %s (provider=%s, local_only=%d)\n", pipe_name,
                   cfg.provider, cfg.local_only);
            fflush(stdout);
        }

        if (!ConnectNamedPipe(hPipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(hPipe);
            Sleep(10);
            continue;
        }

        if (once) {
            serve_client(hPipe);
            break;
        }

        HANDLE th = CreateThread(NULL, 0, client_thread, hPipe, 0, NULL);
        if (th) {
            CloseHandle(th);
        } else if (!serve_client(hPipe)) {
            break;
        }
    }
    WSACleanup();
    return 0;
}

/* ------------------------------------------------------------------ CLI client */

static int run_client(const char *pipe_name, const char *op, const char *tier,
                      const char *sys_prompt, int max_tokens, const char *prompt,
                      const char *feature)
{
    HANDLE h =
        CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE && !(op && op[0]) && strcmp(pipe_name, "\\\\.\\pipe\\ai") == 0) {
        char cmd[] = "C:\\PetraOS\\system\\ai.exe --daemon --quiet";
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;

        if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    for (int attempt = 0; attempt < 40 && h == INVALID_HANDLE_VALUE; attempt++) {
        h = CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            break;
        }

        Sleep(50);
    }

    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "ai: cannot connect to %s (start daemon with: ai --daemon &)\n", pipe_name);
        return 1;
    }

    char *req = (char *)malloc(65536);
    if (!req) {
        CloseHandle(h);
        return 1;
    }

    if (op && op[0]) {
        snprintf(req, 65536, "{\"op\":\"%s\"}\n", op);
    } else {
        char *p_esc = (char *)malloc(32768);

        char *s_esc = (char *)malloc(8192);
        if (!p_esc || !s_esc) {
            free(p_esc);
            free(s_esc);
            free(req);
            CloseHandle(h);
            return 1;
        }

        json_escape(prompt, strlen(prompt), p_esc, 32768);
        json_escape(sys_prompt ? sys_prompt : "", sys_prompt ? strlen(sys_prompt) : 0, s_esc, 8192);
        char lim[32] = "";

        if (max_tokens > 0) {
            snprintf(lim, sizeof lim, ",\"max_tokens\":%d", max_tokens);
        }

        snprintf(req, 65536,
                 "{\"feature\":\"%s\",\"prompt\":\"%s\",\"system\":\"%s\",\"tier\":\"%s\"%s%s}\n",
                 feature, p_esc, s_esc, tier, lim, strcmp(tier, "deep") ? "" : ",\"cloud\":true");
        free(p_esc);
        free(s_esc);
    }

    if (!pipe_write_all(h, req, strlen(req))) {
        fprintf(stderr, "ai: write to %s failed\n", pipe_name);
        free(req);
        CloseHandle(h);
        return 1;
    }

    free(req);

    char line[8192];
    int had_err = 0;
    int printed_any = 0;
    while (pipe_read_line(h, line, sizeof line) > 0) {
        if (op && op[0]) {
            printf("%s", line);
            fflush(stdout);
            continue;
        }

        char val[4096];

        if (json_get_str(line, "delta", val, sizeof val)) {
            fwrite(val, 1, strlen(val), stdout);
            fflush(stdout);
            printed_any = 1;
        } else if (json_get_str(line, "error", val, sizeof val)) {
            fprintf(stderr, "ai: error: %s\n", val);
            had_err = 1;
        } else if (strstr(line, "\"done\":true")) {
            break;
        }
    }

    if (printed_any) {
        printf("\n");
    }

    CloseHandle(h);
    return had_err ? 1 : 0;
}

int main(int argc, char **argv)
{
    init_petra_privacy_fns();
    const char *pipe_name = "\\\\.\\pipe\\ai";
    const char *cfg_path = NULL;
    const char *tier = "auto";
    const char *sys_prompt = "", *feature = "other";
    int max_tokens = 0;
    int daemon = 0, once = 0, quiet = 0, preload = 0, status = 0, shutdown_req = 0;
    char prompt[16384] = "";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--daemon") == 0) {
            daemon = 1;
        } else if (strcmp(argv[i], "--once") == 0) {
            once = 1;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            quiet = 1;
        } else if (strcmp(argv[i], "--preload") == 0) {
            preload = 1;
        } else if (strcmp(argv[i], "--status") == 0) {
            status = 1;
        } else if (strcmp(argv[i], "--shutdown") == 0) {
            shutdown_req = 1;
        } else if (strcmp(argv[i], "--pipe") == 0 && i + 1 < argc) {
            pipe_name = argv[++i];
        } else if (strcmp(argv[i], "--cfg") == 0 && i + 1 < argc) {
            cfg_path = argv[++i];
        } else if (strcmp(argv[i], "--tier") == 0 && i + 1 < argc) {
            tier = argv[++i];
        } else if (strcmp(argv[i], "--system") == 0 && i + 1 < argc) {
            sys_prompt = argv[++i];
        } else if (strcmp(argv[i], "--feature") == 0 && i + 1 < argc) {
            feature = argv[++i];
        } else if (strcmp(argv[i], "--max-tokens") == 0 && i + 1 < argc) {
            max_tokens = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage:\n"
                   "  ai --daemon [--once] [--pipe \\\\.\\pipe\\ai] [--cfg <path>]\n"
                   "  ai --status | --shutdown\n"
                   "  ai [--tier auto|fast|deep] [--system \"...\"] [--max-tokens N] <prompt>\n");
            return 0;
        } else {
            if (prompt[0]) {
                strncat(prompt, " ", sizeof prompt - strlen(prompt) - 1);
            }

            strncat(prompt, argv[i], sizeof prompt - strlen(prompt) - 1);
        }
    }

    if (daemon) {
        return run_daemon(pipe_name, cfg_path, once, quiet, preload);
    }

    if (status) {
        return run_client(pipe_name, "status", tier, sys_prompt, max_tokens, "", "");
    }

    if (shutdown_req) {
        return run_client(pipe_name, "shutdown", tier, sys_prompt, max_tokens, "", "");
    }

    if (!prompt[0]) {
        fprintf(stderr, "ai: missing prompt (try: ai --help)\n");
        return 1;
    }

    return run_client(pipe_name, NULL, tier, sys_prompt, max_tokens, prompt, feature);
}
