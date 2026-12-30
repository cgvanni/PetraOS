/* tls.h - self-contained TLS 1.3 and TLS 1.2 client for PetraOS and Windows.
 *
 * Implements RFC 8446 (TLS 1.3) with RFC 5246 (TLS 1.2) fallback over a
 * connected WinSock2 TCP socket. Zero external library dependencies.
 */
#ifndef PETRA_TLS_H
#define PETRA_TLS_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <stddef.h>
#include <stdint.h>

typedef enum TlsVerifyStatus {
    TLS_VERIFIED = 0,         /* CA chain, hostname, dates, and handshake signature verified */
    TLS_UNVERIFIED_NO_CA = 1, /* Handshake signature, hostname, and dates verified; no CA bundle loaded */
    TLS_VERIFY_FAILED = 2     /* Hostname mismatch, expired cert, bad signature, or untrusted CA */
} TlsVerifyStatus;

#define TLS_OPT_INSECURE  0x01u /* Proceed even if CA/hostname/date verification fails */
#define TLS_OPT_NO_TLS12  0x02u /* Require TLS 1.3 only (disable TLS 1.2 fallback) */
#define TLS_OPT_NO_CA     0x04u /* Skip default C:\certs.pem / X:\certs.pem auto-load (still checks host/dates/chain) */

#define TLS_VER_1_2       0x0303
#define TLS_VER_1_3       0x0304

typedef struct TlsConfig {
    unsigned    flags;
    int         timeout_ms;              /* Per-operation socket timeout (0 => 15000 ms) */
    const char *ca_path;                 /* Optional PEM CA bundle path; NULL tries C:\certs.pem then X:\certs.pem */
    const char *alpn;                    /* Optional ALPN protocol (e.g. "http/1.1") */
    int       (*is_canceled)(void *ctx); /* Optional cooperative cancellation callback (nonzero => cancel) */
    void       *cancel_ctx;
} TlsConfig;

typedef struct TlsInfo {
    uint16_t        version;             /* 0x0304 = TLS 1.3, 0x0303 = TLS 1.2 */
    uint16_t        cipher_suite;        /* Negotiated cipher suite ID */
    char            cipher_name[64];
    char            cert_subject[128];
    char            cert_issuer[128];
    char            cert_san[256];
    TlsVerifyStatus verify_status;
    char            verify_detail[160];
} TlsInfo;

typedef struct TlsConn TlsConn;

/* Perform a TLS client handshake over an already-connected TCP socket.
 * Returns an allocated TlsConn on success, or NULL on failure with an
 * explanation written into err[err_cap]. Does not close sock on failure or in
 * tls_close(); the caller retains ownership of sock. */
TlsConn *tls_connect(SOCKET sock, const char *host, const TlsConfig *cfg,
                     TlsInfo *info_out, char *err, size_t err_cap);

/* Read up to len decrypted bytes.
 * Returns >0 bytes read, 0 on clean EOF / close_notify, or -1 on error/cancel. */
int tls_read(TlsConn *c, void *buf, int len, char *err, size_t err_cap);

/* Encrypt and send len bytes of application data.
 * Returns len on success, or -1 on error/cancel. */
int tls_write(TlsConn *c, const void *buf, int len, char *err, size_t err_cap);

/* Replace the cancellation callback given to tls_connect() (NULL: none), for a connection
 * that outlives the request it was opened for. */
void tls_set_cancel(TlsConn *c, int (*is_canceled)(void *ctx), void *cancel_ctx);

/* Number of decrypted bytes that tls_read() returns without reading from the socket. */
int tls_pending(const TlsConn *c);

/* Send a best-effort close_notify alert and free c (safe to call with NULL). */
void tls_close(TlsConn *c);

/* Verify internal crypto primitives (SHA-256, SHA-384, HKDF, AES-128/256-GCM,
 * ChaCha20-Poly1305, X25519, P-256 ECDH/ECDSA, RSA PKCS#1 v1.5 / PSS, X.509
 * hostname matching) against known RFC test vectors.
 * Returns 0 on pass, nonzero on failure with a diagnostic in err[err_cap]. */
int tls_selftest(char *err, size_t err_cap);

#endif /* PETRA_TLS_H */
