/* ai_client.h -- what programs with a window need of the AI service (ai.exe, \\.\pipe\ai): start
 * it, ask it, and change its settings file. Used by settings.c and chat.c; no C runtime. Include it
 * after ui.h.
 */
#pragma once

#define AI_CFG_PATH "C:\\PetraOS\\config\\ai.cfg"
#define AI_CFG_CAP  65536 /* six texts of AI_SYSTEM_CAP, and the rest */

/* ----------------------------------------------------------- JSON (one flat object) */

/* Finds the value start after `"key" : ` in a flat JSON object, or NULL if absent. */
static const char *ai_json_find_val(const char *j, const char *key)
{
    int kl = mlen(key);
    for (; *j; j++) {
        int i;
        const char *p;

        if (*j != '"') {
            continue;
        }

        for (i = 0; i < kl && j[1 + i] == key[i]; i++) {
        }

        if (i < kl || j[1 + kl] != '"') {
            continue;
        }

        p = j + 2 + kl;
        while (*p == ' ' || *p == '\t') {
            p++;
        }

        if (*p != ':') {
            continue;
        }

        p++;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        return p;
    }
    return NULL;
}

/* The string value of key, unescaped; 0 if there is none. */
static int ai_json_str(const char *j, const char *key, char *out, int cap)
{
    const char *p;
    int o = 0;

    if (cap > 0) {
        out[0] = 0;
    }

    p = ai_json_find_val(j, key);
    if (!p || *p != '"') {
        return 0;
    }

    p++;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') {
                c = '\n';
            } else if (c == 'r') {
                c = '\r';
            } else if (c == 't') {
                c = '\t';
            } else if (c == 'u') { /* the service sends only control characters this way */
                int k;
                for (k = 0; k < 4 && *p; k++) {
                    p++;
                }
                c = ' ';
            }
        }

        if (o + 1 < cap) {
            out[o++] = c;
        }
    }

    if (cap > 0) {
        out[o] = 0;
    }

    return 1;
}

/* The integer value of key in a flat JSON object, or def if missing or non-numeric. */
static int ai_json_int(const char *j, const char *key, int def)
{
    const char *p = ai_json_find_val(j, key);
    int neg = 0, n = 0;

    if (!p) {
        return def;
    }

    if (*p == '-') {
        neg = 1;
        p++;
    }

    if (*p < '0' || *p > '9') {
        return def;
    }

    while (*p >= '0' && *p <= '9') {
        n = n * 10 + (*p - '0');
        p++;
    }
    return neg ? -n : n;
}

static int ai_has(const char *s, const char *what)
{
    int n = mlen(what), i;
    for (; *s; s++) {
        for (i = 0; i < n && s[i] == what[i]; i++) {
        }

        if (i == n) {
            return 1;
        }
    }
    return 0;
}

/* Appends s to dst escaped for a JSON string; returns the new length. */
static int ai_json_add(char *dst, int o, int cap, const char *s, int n)
{
    int i;
    for (i = 0; i < n && o + 3 < cap; i++) {
        char c = s[i];
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = c;
        } else if (c == '\n') {
            dst[o++] = '\\';
            dst[o++] = 'n';
        } else if (c == '\t') {
            dst[o++] = '\\';
            dst[o++] = 't';
        } else if ((unsigned char)c >= 32) {
            dst[o++] = c;
        }
    }
    dst[o] = 0;
    return o;
}

/* ----------------------------------------------------------- the service */

/* Opens the pipe. start: run the service when it does not run yet. */
static HANDLE ai_connect(int start)
{
    int i;
    for (i = 0; i < 60; i++) {
        HANDLE h = CreateFileA("\\\\.\\pipe\\ai", GENERIC_READ | GENERIC_WRITE, 0, NULL,
                               OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }

        if (!start && i >= 3) {
            break;
        }

        if (start && i == 3) {
            char cmd[] = "C:\\PetraOS\\system\\ai.exe --daemon --quiet";
            STARTUPINFOA si;
            PROCESS_INFORMATION pi;
            memset(&si, 0, sizeof si);
            memset(&pi, 0, sizeof pi);
            si.cb = sizeof si;

            if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si,
                                &pi)) {
                break;
            }

            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }

        Sleep(i < 3 ? 10 : 50);
    }
    return INVALID_HANDLE_VALUE;
}

static int ai_send(HANDLE h, const char *s, int n)
{
    DWORD w = 0;
    while (n > 0) {
        if (!WriteFile(h, s, (DWORD)n, &w, NULL) || !w) {
            return 0;
        }

        s += w;
        n -= (int)w;
    }
    return 1;
}

/* Sends one line and collects the whole answer. Blocks: call it from a thread that is not the
   window's. Returns 0 when the service does not run. */
static int ai_ask(const char *line, int start, char *out, int cap)
{
    HANDLE h = ai_connect(start);
    int n = 0;
    out[0] = 0;

    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    if (ai_send(h, line, mlen(line))) {
        DWORD got = 0;
        while (n + 1 < cap && ReadFile(h, out + n, (DWORD)(cap - 1 - n), &got, NULL) && got) {
            n += (int)got;

            if (out[n - 1] == '\n' && (ai_has(out, "\"ok\":true") || ai_has(out, "\"error\"") ||
                                       ai_has(out, "\"done\":true"))) {
                break;
            }
        }
        out[n] = 0;
    }

    CloseHandle(h);
    return n > 0;
}

/* ----------------------------------------------------------- ai.cfg */

typedef struct AiCfgText {
    char s[AI_CFG_CAP];
    int n;
} AiCfgText;

static void ai_cfg_read(AiCfgText *t)
{
    HANDLE h = CreateFileA(AI_CFG_PATH, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    DWORD got = 0;
    t->n = 0;

    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileA("C:\\ai.cfg", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        OPEN_EXISTING, 0, NULL);
    }

    if (h != INVALID_HANDLE_VALUE) {
        while (t->n < AI_CFG_CAP - 1 &&
               ReadFile(h, t->s + t->n, (DWORD)(AI_CFG_CAP - 1 - t->n), &got, NULL) && got) {
            t->n += (int)got;
        }
        CloseHandle(h);
    }

    t->s[t->n] = 0;
}

/* Start of the line of key, or -1; *end is behind its line break. */
static int ai_cfg_find(const AiCfgText *t, const char *key, int *end)
{
    int i = 0, kl = mlen(key);
    while (i < t->n) {
        int b = i, k = 0;
        while (i < t->n && t->s[i] != '\n') {
            i++;
        }

        if (i < t->n) {
            i++;
        }

        while (k < kl && ch_up(t->s[b + k]) == ch_up(key[k])) {
            k++;
        }

        if (k == kl && t->s[b + k] == '=') {
            *end = i;
            return b;
        }
    }
    return -1;
}

static void ai_cfg_get(const AiCfgText *t, const char *key, char *out, int cap)
{
    int e = 0, b = ai_cfg_find(t, key, &e), o = 0;
    out[0] = 0;

    if (b < 0) {
        return;
    }

    for (b += mlen(key) + 1; b < e && t->s[b] != '\r' && t->s[b] != '\n' && o + 1 < cap; b++) {
        out[o++] = t->s[b];
    }
    out[o] = 0;
}

static int ai_str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int ai_starts_with_ci(const char *s, const char *prefix)
{
    int i;
    for (i = 0; prefix[i]; i++) {
        if (ch_up(s[i]) != ch_up(prefix[i])) {
            return 0;
        }
    }
    return 1;
}

static void ai_cfg_remove(AiCfgText *t, const char *key)
{
    int e = 0;

    int b = ai_cfg_find(t, key, &e);
    if (b >= 0) {
        memmove(t->s + b, t->s + e, (size_t)(t->n - e + 1));
        t->n -= e - b;
    }
}

static void ai_cfg_append(AiCfgText *t, const char *key, const char *val)
{
    int kl = mlen(key);
    int vl = mlen(val);

    int need = kl + vl + 3; /* '=' + "\r\n" */
    if (t->n + need + 2 >= AI_CFG_CAP) {
        return; /* reserve up to 2 bytes for a leading "\r\n" */
    }

    if (t->n && t->s[t->n - 1] != '\n') {
        t->s[t->n++] = '\r';
        t->s[t->n++] = '\n';
    }

    memcpy(t->s + t->n, key, (size_t)kl);
    t->n += kl;
    t->s[t->n++] = '=';

    if (vl > 0) {
        memcpy(t->s + t->n, val, (size_t)vl);
        t->n += vl;
    }

    t->s[t->n++] = '\r';
    t->s[t->n++] = '\n';
    t->s[t->n] = 0;
}

/* Sets one line; an empty value removes it. Other lines, comments included, stay as they are. */
static void ai_cfg_set(AiCfgText *t, const char *key, const char *val)
{
    ai_cfg_remove(t, key);

    if (val[0]) {
        ai_cfg_append(t, key, val);
    }
}

/* A text of several lines: "\\n" in the file is a line break. def: what applies without the key. */
static void ai_cfg_get_text(const AiCfgText *t, const char *key, const char *def, char *out,
                            int cap)
{
    int e = 0, b = ai_cfg_find(t, key, &e), o = 0;

    if (b < 0) {
        scpy(out, def, cap);
        return;
    }

    for (b += mlen(key) + 1; b < e && t->s[b] != '\r' && t->s[b] != '\n' && o + 1 < cap; b++) {
        char c = t->s[b];
        if (c == '\\' && b + 1 < e) {
            char next = t->s[b + 1];
            if (next == 'n') {
                c = '\n';
                b++;
            } else if (next == '\\') {
                c = '\\';
                b++;
            }
        }

        out[o++] = c;
    }
    out[o] = 0;
}

static void ai_cfg_set_text(AiCfgText *t, const char *key, const char *def, const char *val)
{
    static char esc[20000];
    int o = 0;

    if (ai_str_eq(val, def)) {
        ai_cfg_remove(t, key);
        return;
    }

    for (; *val && o + 3 < (int)sizeof esc; val++) {
        if (*val == '\n') {
            esc[o++] = '\\';
            esc[o++] = 'n';
        } else if (*val == '\\') {
            esc[o++] = '\\';
            esc[o++] = '\\';
        } else if (*val != '\r') {
            esc[o++] = *val;
        }
    }
    esc[o] = 0;
    /* Write "key=" even when esc is empty so an intentionally blank prompt overrides def. */
    ai_cfg_remove(t, key);
    ai_cfg_append(t, key, esc);
}

static int ai_cfg_int(const AiCfgText *t, const char *key, int def)
{
    char v[16];
    int n = 0, i;
    ai_cfg_get(t, key, v, sizeof v);

    if (!v[0]) {
        return def;
    }

    for (i = 0; v[i] >= '0' && v[i] <= '9'; i++) {
        n = n * 10 + (v[i] - '0');
    }
    return n;
}

/* 0 = off, 1 = ask, 2 = yes */
static int ai_cfg_permission(const AiCfgText *t, const char *id)
{
    char key[32], v[8];
    sfmt(key, sizeof key, "allow.%s", id);
    ai_cfg_get(t, key, v, sizeof v);

    if (sicmp(v, "off") == 0) {
        return 0;
    }

    if (sicmp(v, "yes") == 0) {
        return 2;
    }

    return 1;
}

static int ai_cfg_write(const AiCfgText *t)
{
    HANDLE h;
    DWORD w = 0;
    int ok;
    CreateDirectoryA("C:\\PetraOS", NULL);
    CreateDirectoryA("C:\\PetraOS\\config", NULL);

    h = CreateFileA(AI_CFG_PATH, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    ok = WriteFile(h, t->s, (DWORD)t->n, &w, NULL) && (int)w == t->n;
    CloseHandle(h);
    return ok;
}

/* "C:\models\Qwen2.5-1.5B-Instruct-Q8_0.gguf" -> "Qwen2.5-1.5B-Instruct-Q8_0" */
static void ai_model_name(const char *path, char *out, int cap)
{
    const char *b = path, *p;
    int n;
    for (p = path; *p; p++) {
        if (*p == '\\' || *p == '/') {
            b = p + 1;
        }
    }
    scpy(out, b, cap);

    n = mlen(out);
    if (n > 5 && sicmp(out + n - 5, ".gguf") == 0) {
        out[n - 5] = 0;
    }
}

static const char *ai_provider_name(const char *id)
{
    if (sicmp(id, "anthropic") == 0) {
        return "Anthropic";
    }

    if (sicmp(id, "gemini") == 0) {
        return "Google Gemini";
    }

    if (sicmp(id, "openai") == 0) {
        return "OpenAI";
    }

    if (sicmp(id, "http") == 0) {
        return "Custom HTTP";
    }

    return "None";
}

/* ----------------------------------------------------------- models */

typedef struct AiModel {
    char path[260];
    char name[80];
    int mb;
} AiModel;

/* The .gguf files of this PC, and the chosen one if it is somewhere else. sel receives the index of
   the one that answers (as pick_model() in ai.c decides), or -1. Looks only into folders of C:, as
   reading a protected drive (W:) would cost this program its internet access. */
static int ai_models(const AiCfgText *cfg, AiModel *m, int cap, int *sel)
{
    static const char *const dirs[] = {"C:\\models", "C:\\Home\\models", "C:"};
    char chosen[260];
    int n = 0, d, i;
    ai_cfg_get(cfg, "local_model", chosen, sizeof chosen);
    *sel = -1;
    for (d = 0; d < 3; d++) {
        char pat[64];
        WIN32_FIND_DATAA fd;
        HANDLE h;
        sfmt(pat, sizeof pat, "%s\\*.gguf", dirs[d]);

        h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }

        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || n == cap ||
                mlen(dirs[d]) + mlen(fd.cFileName) > MAX_PATH - 3) {
                continue;
            }

            scpy(m[n].path, dirs[d], sizeof m[n].path);
            scat(m[n].path, "\\", sizeof m[n].path);
            scat(m[n].path, fd.cFileName, sizeof m[n].path);
            ai_model_name(m[n].path, m[n].name, sizeof m[n].name);
            m[n].mb = (int)(((U64)fd.nFileSizeHigh << 32 | fd.nFileSizeLow) >> 20);

            if (sicmp(m[n].path, chosen) == 0) {
                *sel = n;
            }

            n++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }

    if (chosen[0] && *sel < 0 && n < cap) {
        int in_scanned_dir = 0; /* a file of these folders that was deleted is no choice */
        static const char *const own[] = {"C:\\models\\", "C:\\Home\\models\\"};
        for (d = 0; d < 2; d++) {
            if (ai_starts_with_ci(chosen, own[d])) {
                in_scanned_dir = 1;
            }
        }

        if (!in_scanned_dir) {
            scpy(m[n].path, chosen, sizeof m[n].path);
            ai_model_name(chosen, m[n].name, sizeof m[n].name);
            m[n].mb = 0;
            *sel = n++;
        }
    }

    if (*sel < 0) {
        for (i = 0; i < n; i++) {
            if (sicmp(m[i].path, "C:\\models\\qwen2.5-1.5b-instruct-q8_0.gguf") == 0) {
                *sel = i;
                break;
            }
        }
    }

    if (*sel < 0 && n > 0) {
        *sel = 0;
    }

    return n;
}

/* "local", "ask" or "cloud"; a settings file from before "mode" means what it did. */
static void ai_mode(const AiCfgText *cfg, char *out, int cap)
{
    char prov[32], only[8], key[8];
    int no_provider, local_only, missing_key;
    ai_cfg_get(cfg, "mode", out, cap);

    if (out[0]) {
        return;
    }

    ai_cfg_get(cfg, "provider", prov, sizeof prov);
    ai_cfg_get(cfg, "local_only", only, sizeof only);
    ai_cfg_get(cfg, "api_key", key, sizeof key);
    no_provider = (!prov[0] || sicmp(prov, "local") == 0);
    local_only = (only[0] == '1');
    missing_key = (!key[0] && sicmp(prov, "http") != 0);
    scpy(out, (no_provider || local_only || missing_key) ? "local" : "cloud", cap);
}
