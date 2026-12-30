/* browser_lh_css.inl -- strings, style sheet cache, CSS preprocessor.
   Part of browser_lh.cpp, which includes it once, inside its namespace. */

/* --------------------------------------------------------- string helpers */

static void scpy_safe(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }

    if (!src) {
        dst[0] = 0;
        return;
    }

    size_t i = 0;
    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static inline char ascii_lo(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static inline char ascii_up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

static bool str_icontains_local(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) {
        return false;
    }

    size_t nlen = std::strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && ascii_lo(p[i]) == ascii_lo(needle[i])) {
            i++;
        }

        if (i == nlen) {
            return true;
        }
    }
    return false;
}

/* Convert UTF-8 string to Latin-1 for PetraOS GDI32 TextOutA / GetTextExtentPoint32A. */
static void utf8_to_latin1(const char *src, std::string &out)
{
    out.clear();

    if (!src) {
        return;
    }

    const unsigned char *p = (const unsigned char *)src;
    while (*p) {
        unsigned char c = *p;
        if (c < 0x80) {
            out.push_back((char)c);
            p++;
            continue;
        }

        uint32_t cp = 0;
        int extra = 0;

        if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            out.push_back(c >= 0xA0 ? (char)c : '?');
            p++;
            continue;
        }

        p++;
        bool valid = true;
        for (int i = 0; i < extra; i++) {
            if ((*p & 0xC0) != 0x80) {
                valid = false;
                break;
            }

            cp = (cp << 6) | (*p & 0x3F);
            p++;
        }

        if (!valid) {
            out.push_back('?');
            continue;
        }

        if (cp == 0x00A0) {
            out.push_back(' ');
        } else if (cp == 0x00AD || cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0xFEFF) {
        } else if (cp >= 0x00A1 && cp <= 0x00FF) {
            out.push_back((char)(unsigned char)cp);
        } else {
            switch (cp) {
            case 0x2010:
            case 0x2011:
            case 0x2012:
            case 0x2013:
            case 0x2014:
            case 0x2015:
            case 0x2212: out.push_back('-'); break;
            case 0x2018:
            case 0x2019:
            case 0x201A:
            case 0x2032: out.push_back('\''); break;
            case 0x201C:
            case 0x201D:
            case 0x201E:
            case 0x2033: out.push_back('"'); break;
            case 0x2026: out.append("..."); break;
            case 0x2022:
            case 0x2023:
            case 0x25CF:
            case 0x25E6:
            case 0x25AA:
            case 0x25AB: out.push_back('*'); break;
            case 0x20AC: out.append("EUR"); break;
            case 0x2122: out.append("(TM)"); break;
            case 0x2190: out.append("<-"); break;
            case 0x2192: out.append("->"); break;
            case 0x2191:
            case 0x25B2:
            case 0x25B4: out.push_back('^'); break;
            case 0x2193:
            case 0x25BC:
            case 0x25BE: out.push_back('v'); break;
            case 0x2261: out.push_back('='); break;
            case 0x2605:
            case 0x2606: out.push_back('*'); break;
            case 0x2713:
            case 0x2714: out.push_back('+'); break;
            case 0x2715:
            case 0x2716: out.push_back('x'); break;
            case 0x2000:
            case 0x2001:
            case 0x2002:
            case 0x2003:
            case 0x2004:
            case 0x2005:
            case 0x2006:
            case 0x2007:
            case 0x2008:
            case 0x2009:
            case 0x200A:
            case 0x3000: out.push_back(' '); break;
            default: out.push_back('?'); break;
            }
        }
    }
}

static std::string trim_ws(const char *s)
{
    if (!s) {
        return std::string();
    }

    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    const char *e = s + std::strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) {
        e--;
    }
    return std::string(s, (size_t)(e - s));
}

static bool rect_intersect(const RECT &a, const RECT &b, RECT &out)
{
    out.left = (std::max)(a.left, b.left);
    out.top = (std::max)(a.top, b.top);
    out.right = (std::min)(a.right, b.right);
    out.bottom = (std::min)(a.bottom, b.bottom);
    return out.left < out.right && out.top < out.bottom;
}

/* ----------------------------------------------------- process-wide CSS cache */

struct CssCacheEntry {
    std::string url;
    std::string text;
    std::string base;            /* address of the file after redirects */
    std::string insecure_origin; /* empty for verified CSS; host:port for untrusted */
    uint64_t stamp;
};

static const size_t kCssCacheCap = 32;
static const size_t kCssMaxBytes = 1024 * 1024;
static const size_t kCssMaxFetchesPerPage = 10;
static const double kCssPageBudgetMs = 8000.0;
static const int kCssThreads = 3;

static SRWLOCK g_css_lock = SRWLOCK_INIT;
static CssCacheEntry g_css_cache[kCssCacheCap];
static uint64_t g_css_clock = 0;

static bool css_cache_get(const std::string &url, const std::string &insecure_origin,
                          std::string &out, std::string &base)
{
    AcquireSRWLockExclusive(&g_css_lock);
    bool found = false;
    for (size_t i = 0; i < kCssCacheCap; i++) {
        if (!g_css_cache[i].url.empty() && g_css_cache[i].url == url) {
            bool ok =
                g_css_cache[i].insecure_origin.empty() ||
                (!insecure_origin.empty() &&
                 bnet_str_ieq(g_css_cache[i].insecure_origin.c_str(), insecure_origin.c_str()));
            if (ok) {
                g_css_cache[i].stamp = ++g_css_clock;
                out = g_css_cache[i].text;
                base = g_css_cache[i].base;
                found = true;
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_css_lock);
    return found;
}

static void css_cache_put(const std::string &url, const std::string &text, const std::string &base,
                          const std::string &insecure_origin)
{
    if (url.empty() || text.size() > kCssMaxBytes) {
        return;
    }

    AcquireSRWLockExclusive(&g_css_lock);
    size_t slot = 0;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < kCssCacheCap; i++) {
        if (g_css_cache[i].url.empty() ||
            (g_css_cache[i].url == url &&
             bnet_str_ieq(g_css_cache[i].insecure_origin.c_str(), insecure_origin.c_str()))) {
            slot = i;
            break;
        }

        if (g_css_cache[i].stamp < oldest) {
            oldest = g_css_cache[i].stamp;
            slot = i;
        }
    }
    g_css_cache[slot].url = url;
    g_css_cache[slot].text = text;
    g_css_cache[slot].base = base;
    g_css_cache[slot].insecure_origin = insecure_origin;
    g_css_cache[slot].stamp = ++g_css_clock;
    ReleaseSRWLockExclusive(&g_css_lock);
}

/* Address of rel, found on a page or in a style sheet whose address is base. */
static std::string resolve_address(const std::string &base, const char *rel)
{
    if (!rel || !rel[0]) {
        return std::string();
    }

    if (bnet_str_iprefix(rel, "data:") || bnet_str_iprefix(rel, "petra-svg:")) {
        return std::string(rel);
    }

    char out[BNET_MAX_URL];
    bnet_resolve_rel_url(base.c_str(), rel, out, sizeof out);
    return std::string(out);
}

/* ------------------------------------------- CSS preprocessor (var/@layer) */

typedef std::unordered_map<std::string, std::string> CssVarMap;
typedef std::unordered_set<std::string> CssVarSet;

static bool selector_is_dark_theme(const std::string &sel)
{
    return str_icontains_local(sel.c_str(), "clientpref-night") ||
           str_icontains_local(sel.c_str(), "color-mode=\"dark\"") ||
           str_icontains_local(sel.c_str(), "color-mode=dark") ||
           str_icontains_local(sel.c_str(), "dark-theme") ||
           str_icontains_local(sel.c_str(), "theme-dark") ||
           str_icontains_local(sel.c_str(), ".dark");
}

static bool selector_is_root_like(const std::string &sel)
{
    return str_icontains_local(sel.c_str(), ":root") ||
           str_icontains_local(sel.c_str(), "clientpref-day") ||
           str_icontains_local(sel.c_str(), "color-mode=\"light\"") ||
           str_icontains_local(sel.c_str(), "color-mode=light") || sel == "html" || sel == "body" ||
           str_icontains_local(sel.c_str(), "html,") || str_icontains_local(sel.c_str(), ",html") ||
           str_icontains_local(sel.c_str(), "html ");
}

static bool selector_is_input_like(const std::string &sel)
{
    return str_icontains_local(sel.c_str(), "checkbox") ||
           str_icontains_local(sel.c_str(), "radio") || str_icontains_local(sel.c_str(), "input") ||
           str_icontains_local(sel.c_str(), "visually-hidden") ||
           str_icontains_local(sel.c_str(), "sr-only");
}

static std::string css_strip_comments(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    size_t i = 0, n = in.size();
    char quote = 0;
    while (i < n) {
        char c = in[i];

        if (quote) {
            out.push_back(c);

            if (c == '\\' && i + 1 < n) {
                out.push_back(in[++i]);
            } else if (c == quote) {
                quote = 0;
            }

            i++;
            continue;
        }

        if (c == '"' || c == '\'') {
            quote = c;
            out.push_back(c);
            i++;
            continue;
        }

        if (c == '/' && i + 1 < n && in[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(in[i] == '*' && in[i + 1] == '/')) {
                i++;
            }
            i = (i + 1 < n) ? (i + 2) : n;
            out.push_back(' ');
            continue;
        }

        out.push_back(c);
        i++;
    }
    return out;
}

static bool val_is_zero_opacity(const std::string &v)
{
    std::string t = trim_ws(v.c_str());

    /* Strip trailing !important */
    size_t bang = t.find('!');
    if (bang != std::string::npos) {
        t = trim_ws(t.substr(0, bang).c_str());
    }

    return t == "0" || t == "0.0" || t == ".0" || t == "0.00";
}

static std::string css_expand_vars_once(const std::string &in, const CssVarMap &vars, bool &changed)
{
    changed = false;

    if (in.find("var(") == std::string::npos && in.find("VAR(") == std::string::npos) {
        return in;
    }

    std::string out;
    out.reserve(in.size());
    size_t i = 0, n = in.size();
    while (i < n) {
        if (i + 4 <= n && (in[i] == 'v' || in[i] == 'V') &&
            (in[i + 1] == 'a' || in[i + 1] == 'A') && (in[i + 2] == 'r' || in[i + 2] == 'R') &&
            in[i + 3] == '(' &&
            (i == 0 ||
             !((in[i - 1] >= 'a' && in[i - 1] <= 'z') || (in[i - 1] >= 'A' && in[i - 1] <= 'Z') ||
               in[i - 1] == '-' || in[i - 1] == '_'))) {
            size_t j = i + 4;
            int depth = 1;
            size_t comma = std::string::npos;
            char q = 0;
            while (j < n && depth > 0) {
                char c = in[j];

                if (q) {
                    if (c == '\\' && j + 1 < n) {
                        j++;
                    } else if (c == q) {
                        q = 0;
                    }
                } else {
                    if (c == '"' || c == '\'') {
                        q = c;
                    } else if (c == '(') {
                        depth++;
                    } else if (c == ')') {
                        depth--;

                        if (depth == 0) {
                            break;
                        }
                    } else if (c == ',' && depth == 1 && comma == std::string::npos) {
                        comma = j;
                    }
                }

                j++;
            }

            if (depth == 0) {
                std::string name = trim_ws(
                    in.substr(i + 4, (comma != std::string::npos ? comma : j) - (i + 4)).c_str());
                std::string fb = (comma != std::string::npos)
                                     ? trim_ws(in.substr(comma + 1, j - comma - 1).c_str())
                                     : std::string();

                auto it = vars.find(name);
                if (it != vars.end() && !it->second.empty()) {
                    out += it->second;
                    changed = true;
                } else if (!fb.empty()) {
                    out += fb;
                    changed = true;
                } else {
                    out.append(in, i, j - i + 1);
                }

                i = j + 1;
                continue;
            }
        }

        out.push_back(in[i++]);
    }
    return out;
}

static size_t css_skip_block(const std::string &src, size_t open_brace)
{
    size_t n = src.size();
    size_t k = open_brace + 1;
    int depth = 1;
    char q = 0;
    while (k < n && depth > 0) {
        char c = src[k];

        if (q) {
            if (c == '\\' && k + 1 < n) {
                k++;
            } else if (c == q) {
                q = 0;
            }
        } else {
            if (c == '"' || c == '\'') {
                q = c;
            } else if (c == '{') {
                depth++;
            } else if (c == '}') {
                depth--;

                if (depth == 0) {
                    return k + 1;
                }
            }
        }

        k++;
    }
    return n;
}

static bool css_url_is_inactive_theme(const std::string &url, int light_theme)
{
    /* Skip inactive GitHub/primer alternate theme token bundles so we don't waste fetches or
     * pollute vars. */
    size_t slash = url.rfind('/');
    std::string base = (slash != std::string::npos) ? url.substr(slash + 1) : url;

    if (str_icontains_local(base.c_str(), "high_contrast") ||
        str_icontains_local(base.c_str(), "colorblind") ||
        str_icontains_local(base.c_str(), "tritanopia") ||
        str_icontains_local(base.c_str(), "protanopia") ||
        str_icontains_local(base.c_str(), "dark_dimmed")) {
        return true;
    }

    if (light_theme &&
        (bnet_str_iprefix(base.c_str(), "dark-") || bnet_str_iprefix(base.c_str(), "dark_"))) {
        return true;
    }

    if (!light_theme &&
        (bnet_str_iprefix(base.c_str(), "light-") || bnet_str_iprefix(base.c_str(), "light_"))) {
        return true;
    }

    return false;
}

static std::string preprocess_css(const std::string &raw, CssVarMap &vars, CssVarSet &root_vars,
                                  int light_theme)
{
    if (raw.empty()) {
        return std::string();
    }

    std::string src = css_strip_comments(raw);
    std::string out;
    out.reserve(src.size());

    enum BlockKind { BK_KEEP = 0, BK_UNWRAP = 1 };
    std::vector<BlockKind> stack;

    size_t i = 0, n = src.size();
    while (i < n) {
        while (i < n && ((unsigned char)src[i] <= ' ')) {
            out.push_back(src[i]);
            i++;
        }

        if (i >= n) {
            break;
        }

        if (src[i] == '}') {
            if (!stack.empty()) {
                BlockKind bk = stack.back();
                stack.pop_back();

                if (bk == BK_KEEP) {
                    out.push_back('}');
                }
            }

            i++;
            continue;
        }

        /* Handle @-rules */
        if (src[i] == '@') {
            size_t start = i;
            size_t j = i;
            char q = 0;
            while (j < n) {
                char c = src[j];

                if (q) {
                    if (c == '\\' && j + 1 < n) {
                        j++;
                    } else if (c == q) {
                        q = 0;
                    }
                } else {
                    if (c == '"' || c == '\'') {
                        q = c;
                    } else if (c == '{' || c == ';') {
                        break;
                    }
                }

                j++;
            }
            std::string hdr = trim_ws(src.substr(start, j - start).c_str());

            if (j >= n || src[j] == ';') {
                /* Statement @-rule (@import, @charset, @layer a, b;) */
                bool is_layer = bnet_str_iprefix(hdr.c_str(), "@layer");

                bool is_ns = bnet_str_iprefix(hdr.c_str(), "@namespace");
                if (!is_layer && !is_ns) {
                    out += hdr;

                    if (j < n) {
                        out.push_back(';');
                    }
                }

                i = (j < n) ? (j + 1) : n;
                continue;
            }

            /* Block @-rule ending in '{': atomically skip dropped/non-nested blocks so stack never
             * desyncs. */
            bool drop_block = false;
            bool unwrap_block = false;

            if (bnet_str_iprefix(hdr.c_str(), "@font-face") ||
                bnet_str_iprefix(hdr.c_str(), "@page") ||
                bnet_str_iprefix(hdr.c_str(), "@keyframes") ||
                bnet_str_iprefix(hdr.c_str(), "@-webkit-keyframes") ||
                bnet_str_iprefix(hdr.c_str(), "@-moz-keyframes") ||
                bnet_str_iprefix(hdr.c_str(), "@property") ||
                bnet_str_iprefix(hdr.c_str(), "@counter-style")) {
                drop_block = true;
            } else if (bnet_str_iprefix(hdr.c_str(), "@layer") ||
                       bnet_str_iprefix(hdr.c_str(), "@container") ||
                       bnet_str_iprefix(hdr.c_str(), "@scope")) {
                unwrap_block = true;
            } else if (bnet_str_iprefix(hdr.c_str(), "@supports")) {
                bool is_not = str_icontains_local(hdr.c_str(), "not ");

                bool is_flex = str_icontains_local(hdr.c_str(), "display:flex") ||
                               str_icontains_local(hdr.c_str(), "display: flex");
                if (!is_not && is_flex) {
                    unwrap_block = true;
                } else {
                    drop_block = true;
                }
            } else if (bnet_str_iprefix(hdr.c_str(), "@media")) {
                bool is_print = str_icontains_local(hdr.c_str(), "print") &&
                                !str_icontains_local(hdr.c_str(), "screen") &&
                                !str_icontains_local(hdr.c_str(), "all");
                bool is_dark_mq = str_icontains_local(hdr.c_str(), "prefers-color-scheme") &&
                                  str_icontains_local(hdr.c_str(), "dark");

                bool is_light_mq = str_icontains_local(hdr.c_str(), "prefers-color-scheme") &&
                                   str_icontains_local(hdr.c_str(), "light");
                if (is_print || (light_theme && is_dark_mq) || (!light_theme && is_light_mq)) {
                    drop_block = true;
                }
            }

            if (drop_block) {
                i = css_skip_block(src, j);
                continue;
            }

            if (unwrap_block) {
                stack.push_back(BK_UNWRAP);
            } else {
                stack.push_back(BK_KEEP);
                out += hdr;
                out.push_back('{');
            }

            i = j + 1;
            continue;
        }

        /* Normal style rule: read selector up to '{' (never swallow closing '}'!) */
        size_t sel_start = i;
        size_t j = i;
        char q = 0;
        while (j < n) {
            char c = src[j];

            if (q) {
                if (c == '\\' && j + 1 < n) {
                    j++;
                } else if (c == q) {
                    q = 0;
                }
            } else {
                if (c == '"' || c == '\'') {
                    q = c;
                } else if (c == '{' || c == '}' || c == ';') {
                    break;
                }
            }

            j++;
        }

        if (j >= n) {
            break;
        }

        if (src[j] == '}') {
            /* Leave '}' for the top-of-loop stack popper. */
            i = j;
            continue;
        }

        if (src[j] != '{') {
            i = j + 1;
            continue;
        }

        std::string sel = trim_ws(src.substr(sel_start, j - sel_start).c_str());

        /* Find matching '}' of this declaration block (handling nested braces safely). */
        size_t body_start = j + 1;
        size_t body_end = css_skip_block(src, j);
        size_t next_i = body_end;

        if (body_end > body_start && src[body_end - 1] == '}') {
            body_end--;
        }

        i = next_i;

        bool dark_sel = selector_is_dark_theme(sel);
        bool root_sel = selector_is_root_like(sel);
        bool input_sel = selector_is_input_like(sel);

        /* Parse declarations inside { ... } */
        std::string rebuilt;
        bool has_abs_pos =
            str_icontains_local(src.substr(body_start, body_end - body_start).c_str(),
                                "position:absolute") ||
            str_icontains_local(src.substr(body_start, body_end - body_start).c_str(),
                                "position: absolute") ||
            str_icontains_local(src.substr(body_start, body_end - body_start).c_str(),
                                "position:fixed") ||
            str_icontains_local(src.substr(body_start, body_end - body_start).c_str(),
                                "position: fixed");
        size_t p = body_start;
        while (p < body_end) {
            while (p < body_end && ((unsigned char)src[p] <= ' ' || src[p] == ';')) {
                p++;
            }

            if (p >= body_end) {
                break;
            }

            size_t dstart = p;
            int pdepth = 0;
            q = 0;
            while (p < body_end) {
                char c = src[p];

                if (q) {
                    if (c == '\\' && p + 1 < body_end) {
                        p++;
                    } else if (c == q) {
                        q = 0;
                    }
                } else {
                    if (c == '"' || c == '\'') {
                        q = c;
                    } else if (c == '(') {
                        pdepth++;
                    } else if (c == ')' && pdepth > 0) {
                        pdepth--;
                    } else if (c == ';' && pdepth == 0) {
                        break;
                    }
                }

                p++;
            }
            size_t dend = p;

            if (p < body_end && src[p] == ';') {
                p++;
            }

            /* Split prop : val */
            size_t colon = std::string::npos;
            for (size_t cpos = dstart; cpos < dend; cpos++) {
                if (src[cpos] == ':') {
                    colon = cpos;
                    break;
                }

                if (src[cpos] == '{' || src[cpos] == '(') {
                    break;
                }
            }

            if (colon == std::string::npos) {
                continue;
            }

            std::string prop = trim_ws(src.substr(dstart, colon - dstart).c_str());
            std::string val = trim_ws(src.substr(colon + 1, dend - colon - 1).c_str());

            if (prop.empty() || val.empty()) {
                continue;
            }

            if (prop.size() > 2 && prop[0] == '-' && prop[1] == '-') {
                if (!(light_theme && dark_sel)) {
                    size_t bang = val.rfind("!important");
                    if (bang != std::string::npos) {
                        val = trim_ws(val.substr(0, bang).c_str());
                    }

                    if (!val.empty()) {
                        if (root_sel) {
                            vars[prop] = val;
                            root_vars.insert(prop);
                        } else if (root_vars.find(prop) == root_vars.end() &&
                                   vars.find(prop) == vars.end()) {
                            vars[prop] = val;
                        }
                    }
                }

                continue;
            }

            if (input_sel && bnet_str_ieq(prop.c_str(), "opacity") && val_is_zero_opacity(val)) {
                rebuilt += "visibility:hidden;";
                continue;
            }

            if (!has_abs_pos && bnet_str_ieq(prop.c_str(), "height")) {
                std::string hv = val;

                size_t bang = hv.find('!');
                if (bang != std::string::npos) {
                    hv = trim_ws(hv.substr(0, bang).c_str());
                }

                if (hv == "100%") {
                    /* litehtml v0.9 resolves height:100% against viewport height even inside
                     * auto-height ancestors, stretching navbars/logos to 720px; omit to use auto.
                     */
                    continue;
                }
            }

            if (bnet_str_ieq(prop.c_str(), "display")) {
                if (bnet_str_iprefix(val.c_str(), "inline-grid")) {
                    rebuilt += "display:inline-block;";
                    continue;
                }

                if (bnet_str_iprefix(val.c_str(), "grid")) {
                    rebuilt += "display:block;";
                    continue;
                }
            }

            rebuilt += prop;
            rebuilt.push_back(':');
            rebuilt += val;
            rebuilt.push_back(';');
        }

        if (!rebuilt.empty() && !sel.empty()) {
            out += sel;
            out.push_back('{');
            out += rebuilt;
            out.push_back('}');
        }
    }

    /* Close any unclosed @-rule blocks defensively */
    while (!stack.empty()) {
        if (stack.back() == BK_KEEP) {
            out.push_back('}');
        }

        stack.pop_back();
    }

    /* Expand var(--name, fallback) up to 4 passes */
    for (int pass = 0; pass < 4; pass++) {
        bool changed = false;
        out = css_expand_vars_once(out, vars, changed);

        if (!changed) {
            break;
        }
    }
    return out;
}

static std::string preprocess_html_inline_styles(const char *html_cstr, CssVarMap &vars,
                                                 CssVarSet &root_vars, int light_theme)
{
    if (!html_cstr || !html_cstr[0]) {
        return std::string();
    }

    std::string in(html_cstr);
    std::string out;
    out.reserve(in.size());

    size_t i = 0, n = in.size();
    while (i < n) {
        size_t pos = in.find('<', i);
        if (pos == std::string::npos) {
            out.append(in, i, n - i);
            break;
        }

        out.append(in, i, pos - i);

        if (pos + 6 < n && (in[pos + 1] == 's' || in[pos + 1] == 'S') &&
            (in[pos + 2] == 't' || in[pos + 2] == 'T') &&
            (in[pos + 3] == 'y' || in[pos + 3] == 'Y') &&
            (in[pos + 4] == 'l' || in[pos + 4] == 'L') &&
            (in[pos + 5] == 'e' || in[pos + 5] == 'E') &&
            (in[pos + 6] == '>' || in[pos + 6] == ' ' || in[pos + 6] == '\t' ||
             in[pos + 6] == '\r' || in[pos + 6] == '\n' || in[pos + 6] == '/')) {
            size_t gt = in.find('>', pos + 6);
            if (gt == std::string::npos) {
                out.append(in, pos, n - pos);
                break;
            }

            out.append(in, pos, gt - pos + 1);

            if (in[gt - 1] == '/') {
                i = gt + 1;
                continue;
            }

            /* Find </style> case-insensitively */
            size_t close = std::string::npos;
            for (size_t s = gt + 1; s + 7 < n; s++) {
                if (in[s] == '<' && in[s + 1] == '/' && (in[s + 2] == 's' || in[s + 2] == 'S') &&
                    (in[s + 3] == 't' || in[s + 3] == 'T') &&
                    (in[s + 4] == 'y' || in[s + 4] == 'Y') &&
                    (in[s + 5] == 'l' || in[s + 5] == 'L') &&
                    (in[s + 6] == 'e' || in[s + 6] == 'E') &&
                    (in[s + 7] == '>' || in[s + 7] == ' ' || in[s + 7] == '\t' ||
                     in[s + 7] == '\r' || in[s + 7] == '\n')) {
                    close = s;
                    break;
                }
            }

            if (close == std::string::npos) {
                out.append(in, gt + 1, n - gt - 1);
                break;
            }

            std::string css_block = in.substr(gt + 1, close - (gt + 1));
            out += preprocess_css(css_block, vars, root_vars, light_theme);
            i = close;
        } else {
            out.push_back('<');
            i = pos + 1;
        }
    }
    return out;
}
