/* browser_net.h - HTTP/1.1 + HTTPS/TLS client, URL utilities, gzip/deflate,
 * session cookies, and base64 decoding for Petra Browser.
 */
#ifndef PETRA_BROWSER_NET_H
#define PETRA_BROWSER_NET_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stddef.h>
#include "tls.h"

#define BNET_MAX_URL      2048
#define BNET_MAX_BODY     (4 * 1024 * 1024)
#define BNET_MAX_HDRS     65536
#define BNET_MAX_REDIRECT 8
#define BNET_TIMEOUT_S    15

typedef struct BUrl {
    int            is_https;
    char           host[256];
    unsigned short port;
    char           path[BNET_MAX_URL + 2];
    char           fragment[256];
} BUrl;

/* Sent with every request and returned by navigator.userAgent. It names the real system:
 * servers refuse programs that claim to be a browser of another system. */
#define BNET_USER_AGENT "Mozilla/5.0 (PetraOS; x86_64) PetraBrowser/0.5"

typedef struct FetchOpts {
    const char *method;                                      /* NULL or "GET" or "POST" */
    const char *post_body;
    size_t      post_len;
    const char *ca_path;                                     /* optional PEM CA file */
    unsigned    tls_flags;                                   /* TLS_OPT_* */
    const char *insecure_origin;                             /* optional "host:port" allowed to skip cert verify */
    size_t      max_body;                                    /* 0 => BNET_MAX_BODY */
    int         no_meta_refresh;                             /* 1 for subresource/image fetches */
    int       (*is_canceled)(void *ctx);
    void       *cancel_ctx;
    void      (*on_status)(void *ctx, const char *msg, int pct);
    void       *status_ctx;
} FetchOpts;

typedef struct FetchResult {
    int     ok;
    int     http_status;
    int     is_https;
    int     tls_cert_err;                                    /* 1 if TLS verify rejected cert */
    char    final_url[BNET_MAX_URL];
    char    content_type[128];
    char    error[512];
    TlsInfo tls_info;
    char   *headers;
    size_t  headers_len;
    char   *body;
    size_t  body_len;
    double  elapsed_ms;
} FetchResult;

/* String & buffer helpers */
int    bnet_ch_lo(int c);
int    bnet_str_ieq(const char *a, const char *b);
int    bnet_str_iprefix(const char *s, const char *p);
int    bnet_str_icontains(const char *hay, const char *needle);
double bnet_now_ms(void);
const char *bnet_wsa_name(int e);
int    bnet_append_buf(char **buf, size_t *len, size_t *cap, const void *src, size_t n, size_t max_len);

/* URL parsing, normalization, resolution, encoding */
void bnet_normalize_path(char *path);
int  bnet_parse_url(const char *raw, BUrl *u, char *err, size_t err_cap);
void bnet_format_url(const BUrl *u, char *out, size_t cap, int include_fragment);
void bnet_canon_url(const char *in, char *out, size_t cap);
void bnet_resolve_rel_url(const char *base, const char *rel, char *out, size_t cap);
void bnet_url_encode(const char *in, char *out, size_t cap);
void bnet_split_fragment(const char *url, char *base_out, size_t base_cap, char *frag_out, size_t frag_cap);
int  bnet_url_origin(const char *url, char *out, size_t cap);

/* HTTP/1.1 + HTTPS fetcher (GET, POST, redirects, gzip/deflate, cookies, data: URIs) */
FetchResult *bnet_fetch(const char *url, const FetchOpts *opts);
void         bnet_free_result(FetchResult *r);
/* Closes the connections that bnet_fetch() kept open for later requests. */
void         bnet_close_idle(void);
int          bnet_result_is_html(const FetchResult *r);
void         bnet_cookies_clear(void);

/* Base64 decoder (returns 1 on success, allocates *out_buf with malloc) */
int bnet_decode_base64(const char *in, size_t in_len, unsigned char **out_buf, size_t *out_len);

#endif /* PETRA_BROWSER_NET_H */
