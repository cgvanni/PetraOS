/* browser_js.h - QuickJS-NG JavaScript + compact DOM/Web API bridge for PetraOS browser. */
#ifndef PETRA_BROWSER_JS_H
#define PETRA_BROWSER_JS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BrowserJs BrowserJs;

typedef struct BjsLoadOpts {
    const char *ca_path;
    unsigned    tls_flags;
    const char *insecure_origin;
    int         fetch_external;  /* 1 = fetch <script src="..."> via bnet_fetch */
    int         timeout_ms;      /* per-script interrupt limit (0 => 500 ms) */
    int         page_budget_ms;  /* total JS budget during initial load (0 => 2000 ms) */
} BjsLoadOpts;

/* Returns 1 if compiled with QuickJS-NG support, 0 if stubbed. */
int bjs_available(void);

/* Parse HTML into an in-memory DOM, execute inline & external <script> blocks
 * (supporting document.write, DOM manipulation, DOMContentLoaded/load, fetch,
 * timers, and localStorage), and drain immediate microtasks/timers.
 * Returns NULL if QuickJS is unavailable or allocation fails. */
BrowserJs *bjs_create_and_run(const char *page_url, const char *html, size_t html_len,
                              const BjsLoadOpts *opts);

void bjs_destroy(BrowserJs *js);

/* Nonzero if JS mutated the DOM since the last bjs_serialize_html() call. */
int bjs_is_dirty(const BrowserJs *js);

/* Serialize current DOM back into a malloc'd NUL-terminated UTF-8 HTML string
 * (caller must free). Clears the dirty flag. Returns NULL on error. */
char *bjs_serialize_html(BrowserJs *js, size_t *out_len);

/* Dispatch a click event on the element identified by elem_id / data-bjs-id /
 * inline onclick code. Drains microtasks and immediate timers.
 * Returns 1 if DOM became dirty or navigation was requested. */
int bjs_dispatch_click(BrowserJs *js, const char *elem_id, const char *bjs_id,
                       const char *onclick_attr);

/* Fire due setTimeout / setInterval / requestAnimationFrame callbacks.
 * Returns 1 if DOM became dirty or navigation was requested. */
int bjs_tick_timers(BrowserJs *js);

/* Returns nonzero if a script requested navigation (e.g. location.href = ...),
 * writing the resolved URL into out_url[cap] and clearing the pending request. */
int bjs_take_navigation(BrowserJs *js, char *out_url, size_t cap);

/* Current document.title (or "" if unset). */
const char *bjs_title(const BrowserJs *js);

/* Captured console.log / warn / error output (NUL-terminated). */
const char *bjs_console_log(const BrowserJs *js);

/* Number of executed scripts and uncaught JS errors on this page. */
int bjs_script_count(const BrowserJs *js);
int bjs_error_count(const BrowserJs *js);

#ifdef __cplusplus
}
#endif
#endif /* PETRA_BROWSER_JS_H */
