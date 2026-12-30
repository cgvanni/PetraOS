/* tls.c - self-contained TLS 1.3 (RFC 8446) and TLS 1.2 (RFC 5246) client.
 *
 * Implements X.509 v3 DER parsing, PEM CA bundle loading, RFC 6125 hostname
 * matching, certificate chain verification, TLS 1.3 with HelloRetryRequest
 * and KeyUpdate, and TLS 1.2 ECDHE-GCM / ChaCha20-Poly1305 fallback.
 */
#define _CRT_SECURE_NO_WARNINGS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "tls.h"
#include "tls_crypto.h"

#define TLS_REC_CCS       20
#define TLS_REC_ALERT     21
#define TLS_REC_HANDSHAKE 22
#define TLS_REC_APPDATA   23

#define TLS_HS_CLIENT_HELLO    1
#define TLS_HS_SERVER_HELLO    2
#define TLS_HS_NEW_SESSION_TKT 4
#define TLS_HS_ENC_EXTENSIONS  8
#define TLS_HS_CERTIFICATE     11
#define TLS_HS_SERVER_KEY_EXCH 12
#define TLS_HS_CERT_REQUEST    13
#define TLS_HS_SERVER_HELLO_DN 14
#define TLS_HS_CERT_VERIFY     15
#define TLS_HS_CLIENT_KEY_EXCH 16
#define TLS_HS_FINISHED        20
#define TLS_HS_KEY_UPDATE      24

#define TLS_MAX_PT     16384u
#define TLS_MAX_REC    (16384u + 2048u)
#define TLS_MAX_HS_MSG 262144u
#define TLS_MAX_CHAIN  16

/* TLS alert level and description codes (RFC 8446 / schannel.h) */
#ifndef TLS1_ALERT_WARNING
#define TLS1_ALERT_WARNING 1
#endif
#ifndef TLS1_ALERT_CLOSE_NOTIFY
#define TLS1_ALERT_CLOSE_NOTIFY          0
#define TLS1_ALERT_UNEXPECTED_MESSAGE    10
#define TLS1_ALERT_BAD_RECORD_MAC        20
#define TLS1_ALERT_RECORD_OVERFLOW       22
#define TLS1_ALERT_HANDSHAKE_FAILURE     40
#define TLS1_ALERT_BAD_CERTIFICATE       42
#define TLS1_ALERT_UNSUPPORTED_CERT      43
#define TLS1_ALERT_CERTIFICATE_REVOKED   44
#define TLS1_ALERT_CERTIFICATE_EXPIRED   45
#define TLS1_ALERT_CERTIFICATE_UNKNOWN   46
#define TLS1_ALERT_ILLEGAL_PARAMETER     47
#define TLS1_ALERT_UNKNOWN_CA            48
#define TLS1_ALERT_ACCESS_DENIED         49
#define TLS1_ALERT_DECODE_ERROR          50
#define TLS1_ALERT_DECRYPT_ERROR         51
#define TLS1_ALERT_PROTOCOL_VERSION      70
#define TLS1_ALERT_INSUFFICIENT_SECURITY 71
#define TLS1_ALERT_INTERNAL_ERROR        80
#define TLS1_ALERT_USER_CANCELED         90
#define TLS1_ALERT_UNSUPPORTED_EXT       110
#define TLS1_ALERT_NO_APP_PROTOCOL       120
#endif
#define TLS1_ALERT_INAPPROPRIATE_FALLBACK 86
#define TLS1_ALERT_MISSING_EXTENSION      109
#define TLS1_ALERT_UNRECOGNIZED_NAME      112
#define TLS1_ALERT_CERTIFICATE_REQUIRED   116

/* ASN.1 DER tags (ITU-T X.690) */
#define DER_TAG_BOOL         0x01
#define DER_TAG_INTEGER      0x02
#define DER_TAG_BIT_STRING   0x03
#define DER_TAG_OCTET_STRING 0x04
#define DER_TAG_OID          0x06
#define DER_TAG_UTC_TIME     0x17
#define DER_TAG_GEN_TIME     0x18
#define DER_TAG_SEQUENCE     0x30
#define DER_TAG_SET          0x31

/* 1601-01-01 to 1970-01-01 in 100 ns FILETIME ticks */
#define EPOCH_DIFF_100NS 116444736000000000ULL

/* ------------------------------------------------------------------ Helpers */

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (!err || cap == 0) {
        return;
    }

    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t rd24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}
static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static void wr24(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 16);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)v;
}
static void wr64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 7; i >= 0; i--) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}
static char ascii_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static const char *alert_name(uint8_t d)
{
    switch (d) {
    case TLS1_ALERT_CLOSE_NOTIFY: return "close_notify";
    case TLS1_ALERT_UNEXPECTED_MESSAGE: return "unexpected_message";
    case TLS1_ALERT_BAD_RECORD_MAC: return "bad_record_mac";
    case TLS1_ALERT_RECORD_OVERFLOW: return "record_overflow";
    case TLS1_ALERT_HANDSHAKE_FAILURE: return "handshake_failure";
    case TLS1_ALERT_BAD_CERTIFICATE: return "bad_certificate";
    case TLS1_ALERT_UNSUPPORTED_CERT: return "unsupported_certificate";
    case TLS1_ALERT_CERTIFICATE_REVOKED: return "certificate_revoked";
    case TLS1_ALERT_CERTIFICATE_EXPIRED: return "certificate_expired";
    case TLS1_ALERT_CERTIFICATE_UNKNOWN: return "certificate_unknown";
    case TLS1_ALERT_ILLEGAL_PARAMETER: return "illegal_parameter";
    case TLS1_ALERT_UNKNOWN_CA: return "unknown_ca";
    case TLS1_ALERT_ACCESS_DENIED: return "access_denied";
    case TLS1_ALERT_DECODE_ERROR: return "decode_error";
    case TLS1_ALERT_DECRYPT_ERROR: return "decrypt_error";
    case TLS1_ALERT_PROTOCOL_VERSION: return "protocol_version";
    case TLS1_ALERT_INSUFFICIENT_SECURITY: return "insufficient_security";
    case TLS1_ALERT_INTERNAL_ERROR: return "internal_error";
    case TLS1_ALERT_INAPPROPRIATE_FALLBACK: return "inappropriate_fallback";
    case TLS1_ALERT_USER_CANCELED: return "user_canceled";
    case TLS1_ALERT_MISSING_EXTENSION: return "missing_extension";
    case TLS1_ALERT_UNSUPPORTED_EXT: return "unsupported_extension";
    case TLS1_ALERT_UNRECOGNIZED_NAME: return "unrecognized_name";
    case TLS1_ALERT_CERTIFICATE_REQUIRED: return "certificate_required";
    case TLS1_ALERT_NO_APP_PROTOCOL: return "no_application_protocol";
    default: return "alert";
    }
}

typedef struct CipherMeta {
    uint16_t id;
    int is_tls13, is_chacha;
    size_t key_len;
    TlsHashAlg hash;
    const char *name;
} CipherMeta;

static const CipherMeta *lookup_cipher(uint16_t id)
{
    static const CipherMeta tbl[] = {
        {0x1301, 1, 0, 16, TLS_HASH_SHA256, "TLS_AES_128_GCM_SHA256"},
        {0x1303, 1, 1, 32, TLS_HASH_SHA256, "TLS_CHACHA20_POLY1305_SHA256"},
        {0x1302, 1, 0, 32, TLS_HASH_SHA384, "TLS_AES_256_GCM_SHA384"},
        {0xC02F, 0, 0, 16, TLS_HASH_SHA256, "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256"},
        {0xC02B, 0, 0, 16, TLS_HASH_SHA256, "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256"},
        {0xCCA8, 0, 1, 32, TLS_HASH_SHA256, "TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256"},
        {0xCCA9, 0, 1, 32, TLS_HASH_SHA256, "TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256"},
        {0xC030, 0, 0, 32, TLS_HASH_SHA384, "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384"},
        {0xC02C, 0, 0, 32, TLS_HASH_SHA384, "TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384"}};
    size_t i;
    for (i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (tbl[i].id == id) {
            return &tbl[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ ASN.1 DER & X.509 v3 */

typedef struct DerBuf {
    const uint8_t *p;
    size_t len;
} DerBuf;

static int der_read_tlv(DerBuf *b, uint8_t *tag_out, DerBuf *val_out, DerBuf *raw_out)
{
    const uint8_t *start = b->p;
    uint8_t tag, lb;
    size_t vlen = 0, hdr;

    if (b->len < 2) {
        return -1;
    }

    tag = b->p[0];

    lb = b->p[1];
    if ((lb & 0x80u) == 0) {
        vlen = lb;
        hdr = 2;
    } else {
        size_t nb = lb & 0x7fu, i;
        if (nb == 0 || nb > 4 || b->len < 2 + nb) {
            return -1;
        }

        for (i = 0; i < nb; i++) {
            vlen = (vlen << 8) | b->p[2 + i];
        }
        hdr = 2 + nb;
    }

    if (vlen > b->len - hdr) {
        return -1;
    }

    if (tag_out) {
        *tag_out = tag;
    }

    if (val_out) {
        val_out->p = b->p + hdr;
        val_out->len = vlen;
    }

    if (raw_out) {
        raw_out->p = start;
        raw_out->len = hdr + vlen;
    }

    b->p += hdr + vlen;
    b->len -= hdr + vlen;
    return 0;
}

static int oid_eq(const DerBuf *o, const uint8_t *ref, size_t n)
{
    return o->len == n && memcmp(o->p, ref, n) == 0;
}

static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    int64_t yr = y - (m <= 2 ? 1 : 0), era = (yr >= 0 ? yr : yr - 399) / 400;
    uint64_t yoe = (uint64_t)(yr - era * 400);
    uint64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + (int64_t)(yoe * 365 + yoe / 4 - yoe / 100 + doy) - 719468;
}

static int parse_2dig(const uint8_t *p)
{
    return (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9')
               ? -1
               : (p[0] - '0') * 10 + (p[1] - '0');
}

static int parse_x509_time(uint8_t tag, const DerBuf *v, int64_t *unix_out)
{
    int y, mo, d, h, mi, s;
    const uint8_t *p = v->p;

    if (tag == DER_TAG_UTC_TIME) {
        if (v->len < 13 || p[12] != 'Z' || (y = parse_2dig(p)) < 0) {
            return -1;
        }

        y += (y >= 50) ? 1900 : 2000;
        p += 2;
    } else if (tag == DER_TAG_GEN_TIME) {
        int c, yy;

        if (v->len < 15 || p[14] != 'Z' || (c = parse_2dig(p)) < 0 ||
            (yy = parse_2dig(p + 2)) < 0) {
            return -1;
        }

        y = c * 100 + yy;
        p += 4;
    } else {
        return -1;
    }

    mo = parse_2dig(p);
    d = parse_2dig(p + 2);
    h = parse_2dig(p + 4);
    mi = parse_2dig(p + 6);

    s = parse_2dig(p + 8);
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 ||
        s > 60) {
        return -1;
    }

    *unix_out = days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400LL + (int64_t)h * 3600LL +
                (int64_t)mi * 60LL + s;
    return 0;
}

static int64_t current_unix_time(void)
{
    FILETIME ft;
    uint64_t t100;
    GetSystemTimeAsFileTime(&ft);
    t100 = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (t100 < EPOCH_DIFF_100NS) ? 0 : (int64_t)((t100 - EPOCH_DIFF_100NS) / 10000000ULL);
}

enum {
    CERT_SIG_NONE = 0,
    CERT_SIG_RSA_256,
    CERT_SIG_RSA_384,
    CERT_SIG_RSA_512,
    CERT_SIG_RSA_PSS,
    CERT_SIG_EC_256,
    CERT_SIG_EC_384
};
enum { CERT_KEY_NONE = 0, CERT_KEY_RSA, CERT_KEY_EC_P256, CERT_KEY_EC_P384 };

typedef struct TlsCert {
    uint8_t *raw;
    size_t raw_len;
    const uint8_t *tbs;
    size_t tbs_len;
    int sig_alg;
    TlsHashAlg pss_hash;
    size_t pss_salt_len;
    const uint8_t *sig;
    size_t sig_len;
    const uint8_t *issuer_der;
    size_t issuer_der_len;
    const uint8_t *subject_der;
    size_t subject_der_len;
    char issuer_cn[128], subject_cn[128];
    int64_t not_before, not_after;
    int key_type, is_ca;
    const uint8_t *rsa_n;
    size_t rsa_n_len;
    const uint8_t *rsa_e;
    size_t rsa_e_len;
    uint8_t ec_pub[97];
    size_t ec_pub_len;
    const uint8_t *san_der;
    size_t san_der_len;
    int has_dns_san, has_ip_san;
    char san_summary[256];
} TlsCert;

static void cert_free(TlsCert *c)
{
    if (c && c->raw) {
        free(c->raw);
        c->raw = NULL;
    }
}

static void parse_dn_cn(DerBuf name, char *out, size_t cap)
{
    static const uint8_t OID_CN[3] = {0x55, 0x04, 0x03}, OID_O[3] = {0x55, 0x04, 0x0a};
    char fb[128] = {0};
    out[0] = 0;
    while (name.len > 0) {
        uint8_t tag;
        DerBuf setv;

        if (der_read_tlv(&name, &tag, &setv, NULL) != 0 || tag != DER_TAG_SET) {
            break;
        }

        while (setv.len > 0) {
            DerBuf atv, oid, val;
            uint8_t t1, t2;

            if (der_read_tlv(&setv, &t1, &atv, NULL) != 0 || t1 != DER_TAG_SEQUENCE) {
                break;
            }

            if (der_read_tlv(&atv, &t1, &oid, NULL) != 0 || t1 != DER_TAG_OID) {
                continue;
            }

            if (der_read_tlv(&atv, &t2, &val, NULL) != 0) {
                continue;
            }

            if (oid_eq(&oid, OID_CN, 3)) {
                size_t n = val.len < cap - 1 ? val.len : cap - 1;
                memcpy(out, val.p, n);
                out[n] = 0;
                return;
            } else if (oid_eq(&oid, OID_O, 3) && !fb[0]) {
                size_t n = val.len < sizeof(fb) - 1 ? val.len : sizeof(fb) - 1;
                memcpy(fb, val.p, n);
                fb[n] = 0;
            }
        }
    }

    if (!out[0] && fb[0]) {
        snprintf(out, cap, "%s", fb);
    }
}

static void parse_sig_alg(DerBuf seq, int *sa, TlsHashAlg *ph, size_t *ps)
{
    static const uint8_t O_R256[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b};
    static const uint8_t O_R384[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0c};
    static const uint8_t O_R512[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0d};
    static const uint8_t O_PSS[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0a};
    static const uint8_t O_E256[8] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02};
    static const uint8_t O_E384[8] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x03};
    static const uint8_t O_S256[9] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01};
    static const uint8_t O_S384[9] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02};
    static const uint8_t O_S512[9] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03};
    uint8_t tag;
    DerBuf oid, params;
    *sa = CERT_SIG_NONE;
    *ph = TLS_HASH_SHA256;
    *ps = 20;

    if (der_read_tlv(&seq, &tag, &oid, NULL) != 0 || tag != DER_TAG_OID) {
        return;
    }

    if (oid_eq(&oid, O_R256, 9)) {
        *sa = CERT_SIG_RSA_256;
    } else if (oid_eq(&oid, O_R384, 9)) {
        *sa = CERT_SIG_RSA_384;
    } else if (oid_eq(&oid, O_R512, 9)) {
        *sa = CERT_SIG_RSA_512;
    } else if (oid_eq(&oid, O_E256, 8)) {
        *sa = CERT_SIG_EC_256;
    } else if (oid_eq(&oid, O_E384, 8)) {
        *sa = CERT_SIG_EC_384;
    } else if (oid_eq(&oid, O_PSS, 9) && seq.len > 0 &&
               der_read_tlv(&seq, &tag, &params, NULL) == 0 && tag == DER_TAG_SEQUENCE) {
        int got_hash = 0;
        while (params.len > 0) {
            DerBuf f;

            if (der_read_tlv(&params, &tag, &f, NULL) != 0) {
                break;
            }

            if (tag == 0xa0) {
                DerBuf hs, hoid;

                if (der_read_tlv(&f, &tag, &hs, NULL) == 0 && tag == DER_TAG_SEQUENCE &&
                    der_read_tlv(&hs, &tag, &hoid, NULL) == 0 && tag == DER_TAG_OID) {
                    if (oid_eq(&hoid, O_S256, 9)) {
                        *ph = TLS_HASH_SHA256;
                        got_hash = 1;
                    } else if (oid_eq(&hoid, O_S384, 9)) {
                        *ph = TLS_HASH_SHA384;
                        got_hash = 1;
                    } else if (oid_eq(&hoid, O_S512, 9)) {
                        *ph = TLS_HASH_SHA512;
                        got_hash = 1;
                    }
                }
            } else if (tag == 0xa2) {
                DerBuf sl;

                if (der_read_tlv(&f, &tag, &sl, NULL) == 0 && tag == DER_TAG_INTEGER &&
                    sl.len <= 4) {
                    size_t sv = 0, i;
                    for (i = 0; i < sl.len; i++) {
                        sv = (sv << 8) | sl.p[i];
                    }
                    *ps = sv;
                }
            }
        }

        if (got_hash) {
            *sa = CERT_SIG_RSA_PSS;
        }
    }
}

static void san_append_summary(TlsCert *c, const char *s)
{
    size_t cur = strlen(c->san_summary);
    if (cur + 2 >= sizeof c->san_summary) {
        return;
    }

    snprintf(c->san_summary + cur, sizeof(c->san_summary) - cur, cur ? ", %s" : "%s", s);
}

static void parse_extensions(TlsCert *c, DerBuf seq)
{
    static const uint8_t OID_SAN[3] = {0x55, 0x1d, 0x11}, OID_BC[3] = {0x55, 0x1d, 0x13};
    while (seq.len > 0) {
        uint8_t tag;
        DerBuf ext, oid, oct;

        if (der_read_tlv(&seq, &tag, &ext, NULL) != 0 || tag != DER_TAG_SEQUENCE) {
            break;
        }

        if (der_read_tlv(&ext, &tag, &oid, NULL) != 0 || tag != DER_TAG_OID) {
            continue;
        }

        if (der_read_tlv(&ext, &tag, &oct, NULL) != 0) {
            continue;
        }

        if (tag == DER_TAG_BOOL && der_read_tlv(&ext, &tag, &oct, NULL) != 0) {
            continue;
        }

        if (tag != DER_TAG_OCTET_STRING) {
            continue;
        }

        if (oid_eq(&oid, OID_BC, 3)) {
            DerBuf bc, bv;

            if (der_read_tlv(&oct, &tag, &bc, NULL) == 0 && tag == DER_TAG_SEQUENCE && bc.len > 0 &&
                der_read_tlv(&bc, &tag, &bv, NULL) == 0 && tag == DER_TAG_BOOL && bv.len == 1) {
                c->is_ca = (bv.p[0] != 0);
            }
        } else if (oid_eq(&oid, OID_SAN, 3)) {
            DerBuf san;

            if (der_read_tlv(&oct, &tag, &san, NULL) == 0 && tag == DER_TAG_SEQUENCE) {
                c->san_der = san.p;
                c->san_der_len = san.len;
                while (san.len > 0) {
                    DerBuf ent;

                    if (der_read_tlv(&san, &tag, &ent, NULL) != 0) {
                        break;
                    }

                    if (tag == 0x82 && ent.len > 0 && ent.len < 256) {
                        char tmp[256];
                        c->has_dns_san = 1;
                        memcpy(tmp, ent.p, ent.len);
                        tmp[ent.len] = 0;
                        san_append_summary(c, tmp);
                    } else if (tag == 0x87 && (ent.len == 4 || ent.len == 16)) {
                        c->has_ip_san = 1;

                        if (ent.len == 4) {
                            char ipb[32];
                            snprintf(ipb, sizeof ipb, "%u.%u.%u.%u", ent.p[0], ent.p[1], ent.p[2],
                                     ent.p[3]);
                            san_append_summary(c, ipb);
                        }
                    }
                }
            }
        }
    }
}

static int cert_parse(TlsCert *c, const uint8_t *der, size_t der_len)
{
    static const uint8_t OID_RSA[9] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01};
    static const uint8_t OID_EC[7] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01};
    static const uint8_t OID_P256[8] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07};
    static const uint8_t OID_P384[5] = {0x2b, 0x81, 0x04, 0x00, 0x22};
    DerBuf top, cert, tbs, tbs_raw, sa, sb, f, iss_r, sub_r, val, spki, salg, soid, sbits;
    uint8_t tag;
    memset(c, 0, sizeof *c);

    if (der_len == 0 || der_len > 65536) {
        return -1;
    }

    c->raw = (uint8_t *)malloc(der_len);
    if (!c->raw) {
        return -1;
    }

    memcpy(c->raw, der, der_len);
    c->raw_len = der_len;
    top.p = c->raw;
    top.len = c->raw_len;

    if (der_read_tlv(&top, &tag, &cert, NULL) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    if (der_read_tlv(&cert, &tag, &tbs, &tbs_raw) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    if (der_read_tlv(&cert, &tag, &sa, NULL) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    if (der_read_tlv(&cert, &tag, &sb, NULL) != 0 || tag != DER_TAG_BIT_STRING || sb.len < 2 ||
        sb.p[0] != 0) {
        goto fail;
    }

    c->tbs = tbs_raw.p;
    c->tbs_len = tbs_raw.len;
    parse_sig_alg(sa, &c->sig_alg, &c->pss_hash, &c->pss_salt_len);
    c->sig = sb.p + 1;
    c->sig_len = sb.len - 1;

    if (tbs.len > 0 && tbs.p[0] == 0xa0 && der_read_tlv(&tbs, &tag, &f, NULL) != 0) {
        goto fail;
    }

    if (der_read_tlv(&tbs, &tag, &f, NULL) != 0 || tag != DER_TAG_INTEGER) {
        goto fail;
    }

    if (der_read_tlv(&tbs, &tag, &f, NULL) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    if (der_read_tlv(&tbs, &tag, &f, &iss_r) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    c->issuer_der = iss_r.p;
    c->issuer_der_len = iss_r.len;
    parse_dn_cn(f, c->issuer_cn, sizeof c->issuer_cn);

    if (der_read_tlv(&tbs, &tag, &val, NULL) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    {
        DerBuf t1, t2;
        uint8_t tg1, tg2;

        if (der_read_tlv(&val, &tg1, &t1, NULL) || der_read_tlv(&val, &tg2, &t2, NULL) ||
            parse_x509_time(tg1, &t1, &c->not_before) || parse_x509_time(tg2, &t2, &c->not_after)) {
            goto fail;
        }
    }

    if (der_read_tlv(&tbs, &tag, &f, &sub_r) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    c->subject_der = sub_r.p;
    c->subject_der_len = sub_r.len;
    parse_dn_cn(f, c->subject_cn, sizeof c->subject_cn);

    if (der_read_tlv(&tbs, &tag, &spki, NULL) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    if (der_read_tlv(&spki, &tag, &salg, NULL) != 0 || tag != DER_TAG_SEQUENCE) {
        goto fail;
    }

    if (der_read_tlv(&spki, &tag, &sbits, NULL) != 0 || tag != DER_TAG_BIT_STRING ||
        sbits.len < 2 || sbits.p[0] != 0) {
        goto fail;
    }

    if (der_read_tlv(&salg, &tag, &soid, NULL) == 0 && tag == DER_TAG_OID) {
        if (oid_eq(&soid, OID_RSA, 9)) {
            DerBuf rk = {sbits.p + 1, sbits.len - 1}, rseq, rn, re;
            if (der_read_tlv(&rk, &tag, &rseq, NULL) == 0 && tag == DER_TAG_SEQUENCE &&
                der_read_tlv(&rseq, &tag, &rn, NULL) == 0 && tag == DER_TAG_INTEGER &&
                der_read_tlv(&rseq, &tag, &re, NULL) == 0 && tag == DER_TAG_INTEGER) {
                while (rn.len > 0 && rn.p[0] == 0) {
                    rn.p++;
                    rn.len--;
                }
                while (re.len > 0 && re.p[0] == 0) {
                    re.p++;
                    re.len--;
                }

                if (rn.len >= 64 && rn.len <= 512 && re.len > 0 && re.len <= 8) {
                    c->key_type = CERT_KEY_RSA;
                    c->rsa_n = rn.p;
                    c->rsa_n_len = rn.len;
                    c->rsa_e = re.p;
                    c->rsa_e_len = re.len;
                }
            }
        } else if (oid_eq(&soid, OID_EC, 7)) {
            DerBuf crv;

            if (der_read_tlv(&salg, &tag, &crv, NULL) == 0 && tag == DER_TAG_OID) {
                if (oid_eq(&crv, OID_P256, 8) && sbits.len - 1 == 65 && sbits.p[1] == 0x04) {
                    c->key_type = CERT_KEY_EC_P256;
                    c->ec_pub_len = 65;
                    memcpy(c->ec_pub, sbits.p + 1, 65);
                } else if (oid_eq(&crv, OID_P384, 5) && sbits.len - 1 == 97 && sbits.p[1] == 0x04) {
                    c->key_type = CERT_KEY_EC_P384;
                    c->ec_pub_len = 97;
                    memcpy(c->ec_pub, sbits.p + 1, 97);
                }
            }
        }
    }

    while (tbs.len > 0) {
        DerBuf ew, exts;

        if (der_read_tlv(&tbs, &tag, &ew, NULL) != 0) {
            break;
        }

        if (tag == 0xa3) {
            if (der_read_tlv(&ew, &tag, &exts, NULL) == 0 && tag == DER_TAG_SEQUENCE) {
                parse_extensions(c, exts);
            }

            break;
        }
    }
    return 0;
fail:
    cert_free(c);
    return -1;
}

static int ecdsa_der_verify(int key_type, const uint8_t *pub, const uint8_t *hash, size_t hash_len,
                            const uint8_t *der_sig, size_t der_sig_len)
{
    DerBuf b = {der_sig, der_sig_len}, seq, r, s;
    uint8_t tag;

    if (der_read_tlv(&b, &tag, &seq, NULL) != 0 || tag != DER_TAG_SEQUENCE) {
        return -1;
    }

    if (der_read_tlv(&seq, &tag, &r, NULL) != 0 || tag != DER_TAG_INTEGER) {
        return -1;
    }

    if (der_read_tlv(&seq, &tag, &s, NULL) != 0 || tag != DER_TAG_INTEGER) {
        return -1;
    }

    while (r.len > 0 && r.p[0] == 0) {
        r.p++;
        r.len--;
    }
    while (s.len > 0 && s.p[0] == 0) {
        s.p++;
        s.len--;
    }

    if (key_type == CERT_KEY_EC_P256) {
        return tls_p256_ecdsa_verify(pub, hash, hash_len, r.p, r.len, s.p, s.len);
    }

    if (key_type == CERT_KEY_EC_P384) {
        return tls_p384_ecdsa_verify(pub, hash, hash_len, r.p, r.len, s.p, s.len);
    }

    return -1;
}

static int verify_pub_sig(const TlsCert *key, int is_ec, int is_pss, TlsHashAlg alg,
                          size_t salt_len, const uint8_t *msg, size_t msg_len, const uint8_t *sig,
                          size_t sig_len)
{
    uint8_t dg[64];
    tls_hash_oneshot(alg, msg, msg_len, dg);

    if (is_ec) {
        return (key->key_type == CERT_KEY_EC_P256 || key->key_type == CERT_KEY_EC_P384)
                   ? ecdsa_der_verify(key->key_type, key->ec_pub, dg, (size_t)alg, sig, sig_len)
                   : -1;
    }

    if (key->key_type != CERT_KEY_RSA) {
        return -1;
    }

    return is_pss ? tls_rsa_pss_verify(key->rsa_n, key->rsa_n_len, key->rsa_e, key->rsa_e_len, alg,
                                       salt_len, dg, sig, sig_len)
                  : tls_rsa_pkcs1_verify(key->rsa_n, key->rsa_n_len, key->rsa_e, key->rsa_e_len,
                                         alg, dg, sig, sig_len);
}

static int cert_verify_sig(const TlsCert *ch, const TlsCert *iss)
{
    switch (ch->sig_alg) {
    case CERT_SIG_RSA_256:
        return verify_pub_sig(iss, 0, 0, TLS_HASH_SHA256, 0, ch->tbs, ch->tbs_len, ch->sig,
                              ch->sig_len);
    case CERT_SIG_RSA_384:
        return verify_pub_sig(iss, 0, 0, TLS_HASH_SHA384, 0, ch->tbs, ch->tbs_len, ch->sig,
                              ch->sig_len);
    case CERT_SIG_RSA_512:
        return verify_pub_sig(iss, 0, 0, TLS_HASH_SHA512, 0, ch->tbs, ch->tbs_len, ch->sig,
                              ch->sig_len);
    case CERT_SIG_RSA_PSS:
        return verify_pub_sig(iss, 0, 1, ch->pss_hash, ch->pss_salt_len, ch->tbs, ch->tbs_len,
                              ch->sig, ch->sig_len);
    case CERT_SIG_EC_256:
        return verify_pub_sig(iss, 1, 0, TLS_HASH_SHA256, 0, ch->tbs, ch->tbs_len, ch->sig,
                              ch->sig_len);
    case CERT_SIG_EC_384:
        return verify_pub_sig(iss, 1, 0, TLS_HASH_SHA384, 0, ch->tbs, ch->tbs_len, ch->sig,
                              ch->sig_len);
    default: return -1;
    }
}

static int verify_handshake_sig(const TlsCert *leaf, uint16_t scheme, const uint8_t *msg,
                                size_t msg_len, const uint8_t *sig, size_t sig_len)
{
    switch (scheme) {
    case 0x0403: return verify_pub_sig(leaf, 1, 0, TLS_HASH_SHA256, 0, msg, msg_len, sig, sig_len);
    case 0x0503: return verify_pub_sig(leaf, 1, 0, TLS_HASH_SHA384, 0, msg, msg_len, sig, sig_len);
    case 0x0804: return verify_pub_sig(leaf, 0, 1, TLS_HASH_SHA256, 32, msg, msg_len, sig, sig_len);
    case 0x0805: return verify_pub_sig(leaf, 0, 1, TLS_HASH_SHA384, 48, msg, msg_len, sig, sig_len);
    case 0x0806: return verify_pub_sig(leaf, 0, 1, TLS_HASH_SHA512, 64, msg, msg_len, sig, sig_len);
    case 0x0401: return verify_pub_sig(leaf, 0, 0, TLS_HASH_SHA256, 0, msg, msg_len, sig, sig_len);
    case 0x0501: return verify_pub_sig(leaf, 0, 0, TLS_HASH_SHA384, 0, msg, msg_len, sig, sig_len);
    case 0x0601: return verify_pub_sig(leaf, 0, 0, TLS_HASH_SHA512, 0, msg, msg_len, sig, sig_len);
    default: return -1;
    }
}

/* ------------------------------------------------------------------ Hostname & CA Bundle */

static int parse_ip_literal(const char *host, uint8_t out[16])
{
    struct in_addr v4;
    struct in6_addr v6;

    if (inet_pton(AF_INET, host, &v4) == 1) {
        memcpy(out, &v4, 4);
        return 4;
    }

    if (inet_pton(AF_INET6, host, &v6) == 1) {
        memcpy(out, &v6, 16);
        return 16;
    }

    return 0;
}

static int dns_match(const char *pat, const char *host)
{
    size_t plen = strlen(pat), hlen = strlen(host), i;
    if (plen > 0 && pat[plen - 1] == '.') {
        plen--;
    }

    if (hlen > 0 && host[hlen - 1] == '.') {
        hlen--;
    }

    if (plen == 0 || hlen == 0) {
        return 0;
    }

    if (plen > 2 && pat[0] == '*' && pat[1] == '.') {
        const char *psuf = pat + 2, *dot = NULL;

        size_t slen = plen - 2, flen;
        if (!memchr(psuf, '.', slen) || memchr(psuf, '*', slen)) {
            return 0;
        }

        for (i = 0; i < hlen; i++) {
            if (host[i] == '.') {
                dot = host + i;
                break;
            }
        }

        if (!dot || dot == host) {
            return 0;
        }

        flen = (size_t)(dot - host);
        if (hlen - flen - 1 != slen) {
            return 0;
        }

        for (i = 0; i < slen; i++) {
            if (ascii_lower(dot[1 + i]) != ascii_lower(psuf[i])) {
                return 0;
            }
        }
        return 1;
    }

    if (memchr(pat, '*', plen) || plen != hlen) {
        return 0;
    }

    for (i = 0; i < plen; i++) {
        if (ascii_lower(pat[i]) != ascii_lower(host[i])) {
            return 0;
        }
    }
    return 1;
}

static int cert_match_host(const TlsCert *c, const char *host)
{
    uint8_t ip[16];
    int ip_len = parse_ip_literal(host, ip);

    if (c->san_der && c->san_der_len > 0) {
        DerBuf san = {c->san_der, c->san_der_len};
        while (san.len > 0) {
            uint8_t tag;
            DerBuf ent;

            if (der_read_tlv(&san, &tag, &ent, NULL) != 0) {
                break;
            }

            if (ip_len > 0) {
                if (tag == 0x87 && ent.len == (size_t)ip_len &&
                    memcmp(ent.p, ip, (size_t)ip_len) == 0) {
                    return 1;
                }
            } else {
                if (tag == 0x82 && ent.len > 0 && ent.len < 256) {
                    char pat[256];
                    memcpy(pat, ent.p, ent.len);
                    pat[ent.len] = 0;

                    if (dns_match(pat, host)) {
                        return 1;
                    }
                }
            }
        }

        if (ip_len > 0 || c->has_dns_san) {
            return 0;
        }
    }

    if (ip_len > 0) {
        return 0;
    }

    return c->subject_cn[0] ? dns_match(c->subject_cn, host) : 0;
}

typedef struct CaBundle {
    TlsCert *certs;
    size_t count, cap;
} CaBundle;

static void ca_bundle_free(CaBundle *b)
{
    size_t i;
    for (i = 0; i < b->count; i++) {
        cert_free(&b->certs[i]);
    }
    free(b->certs);
    b->certs = NULL;
    b->count = b->cap = 0;
}

static size_t b64_decode(const char *src, size_t slen, uint8_t *dst, size_t dcap)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t i, out = 0;
    for (i = 0; i < slen; i++) {
        int c = (unsigned char)src[i], v;
        if (c >= 'A' && c <= 'Z') {
            v = c - 'A';
        } else if (c >= 'a' && c <= 'z') {
            v = c - 'a' + 26;
        } else if (c >= '0' && c <= '9') {
            v = c - '0' + 52;
        } else if (c == '+') {
            v = 62;
        } else if (c == '/') {
            v = 63;
        } else {
            continue;
        }

        acc = (acc << 6) | (uint32_t)v;
        bits += 6;

        if (bits >= 8) {
            bits -= 8;

            if (out < dcap) {
                dst[out++] = (uint8_t)((acc >> bits) & 0xffu);
            }
        }
    }
    return out;
}

static int ca_bundle_load_file(CaBundle *b, const char *path)
{
    HANDLE h;
    LARGE_INTEGER sz;
    char *pem;
    const char *p, *end;
    DWORD rd = 0;
    uint8_t *der;

    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return -1;
    }

    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(h);
        return -1;
    }

    pem = (char *)malloc((size_t)sz.QuadPart + 1);

    der = (uint8_t *)malloc(65536);
    if (!pem || !der || !ReadFile(h, pem, (DWORD)sz.QuadPart, &rd, NULL) || rd == 0) {
        free(pem);
        free(der);
        CloseHandle(h);
        return -1;
    }

    CloseHandle(h);
    pem[rd] = 0;
    p = pem;
    end = pem + rd;
    while (p < end) {
        const char *beg = strstr(p, "-----BEGIN CERTIFICATE-----"), *fin;
        size_t dlen;
        TlsCert parsed;

        if (!beg) {
            break;
        }

        beg += 27;

        fin = strstr(beg, "-----END CERTIFICATE-----");
        if (!fin) {
            break;
        }

        dlen = b64_decode(beg, (size_t)(fin - beg), der, 65536);
        if (dlen > 0 && cert_parse(&parsed, der, dlen) == 0) {
            if (b->count == b->cap) {
                size_t ncap = b->cap ? b->cap * 2 : 64;

                TlsCert *nc = (TlsCert *)realloc(b->certs, ncap * sizeof(TlsCert));
                if (!nc) {
                    cert_free(&parsed);
                    break;
                }

                b->certs = nc;
                b->cap = ncap;
            }

            b->certs[b->count++] = parsed;
        }

        p = fin + 25;
    }
    free(pem);
    free(der);
    return b->count > 0 ? 0 : -1;
}

static SRWLOCK g_ca_lock = SRWLOCK_INIT;
static CaBundle g_ca_cache = {0};
static char g_ca_cache_path[260] = "";
static int g_ca_cache_loaded = 0;

static int ca_bundle_get_cached(const char *path)
{
    AcquireSRWLockShared(&g_ca_lock);

    if (g_ca_cache_loaded && strcmp(g_ca_cache_path, path) == 0) {
        ReleaseSRWLockShared(&g_ca_lock);
        return g_ca_cache.count > 0 ? 0 : -1;
    }

    ReleaseSRWLockShared(&g_ca_lock);

    CaBundle nb = {0};
    if (ca_bundle_load_file(&nb, path) != 0) {
        return -1;
    }

    AcquireSRWLockExclusive(&g_ca_lock);
    ca_bundle_free(&g_ca_cache);
    g_ca_cache = nb;
    snprintf(g_ca_cache_path, sizeof g_ca_cache_path, "%s", path);
    g_ca_cache_loaded = 1;
    ReleaseSRWLockExclusive(&g_ca_lock);
    return 0;
}

static int name_eq(const TlsCert *a_iss, const TlsCert *b_sub)
{
    return a_iss->issuer_der_len == b_sub->subject_der_len &&
           memcmp(a_iss->issuer_der, b_sub->subject_der, a_iss->issuer_der_len) == 0;
}

static int verify_cert_chain(const TlsCert *chain, int chain_len, const char *host,
                             const TlsConfig *cfg, TlsInfo *info, char *err, size_t err_cap)
{
    int has_ca = 0, i;
    int64_t now = current_unix_time();
    int check_dates = (now >= 1704067200LL);
    const TlsCert *leaf = &chain[0];

    if (cfg && cfg->ca_path && cfg->ca_path[0]) {
        if (ca_bundle_get_cached(cfg->ca_path) != 0) {
            info->verify_status = TLS_VERIFY_FAILED;
            snprintf(info->verify_detail, sizeof info->verify_detail, "cannot load CA bundle %s",
                     cfg->ca_path);
            set_err(err, err_cap, "%s", info->verify_detail);
            return -1;
        }

        has_ca = 1;
    } else if (!(cfg && (cfg->flags & TLS_OPT_NO_CA)) &&
               (ca_bundle_get_cached("C:\\PetraOS\\system\\certs.pem") == 0 ||
                ca_bundle_get_cached("C:\\certs.pem") == 0)) {
        has_ca = 1;
    }

    if (!cert_match_host(leaf, host)) {
        info->verify_status = TLS_VERIFY_FAILED;
        snprintf(info->verify_detail, sizeof info->verify_detail, "hostname mismatch for %s", host);
        goto failed;
    }

    if (check_dates && (now < leaf->not_before || now > leaf->not_after)) {
        info->verify_status = TLS_VERIFY_FAILED;
        snprintf(info->verify_detail, sizeof info->verify_detail,
                 "certificate expired or not yet valid");
        goto failed;
    }

    for (i = 0; i + 1 < chain_len; i++) {
        if (!chain[i + 1].is_ca || !name_eq(&chain[i], &chain[i + 1]) ||
            cert_verify_sig(&chain[i], &chain[i + 1]) != 0) {
            info->verify_status = TLS_VERIFY_FAILED;
            snprintf(info->verify_detail, sizeof info->verify_detail,
                     "invalid intermediate certificate at depth %d", i);
            goto failed;
        }

        if (check_dates && (now < chain[i + 1].not_before || now > chain[i + 1].not_after)) {
            info->verify_status = TLS_VERIFY_FAILED;
            snprintf(info->verify_detail, sizeof info->verify_detail,
                     "intermediate certificate expired");
            goto failed;
        }
    }

    if (!has_ca) {
        info->verify_status = TLS_UNVERIFIED_NO_CA;
        snprintf(info->verify_detail, sizeof info->verify_detail,
                 "verified hostname/dates/signature; no CA bundle");
        return 0;
    }

    {
        int trusted = 0;
        AcquireSRWLockShared(&g_ca_lock);
        for (i = chain_len - 1; i >= 0 && !trusted; i--) {
            size_t j;
            for (j = 0; j < g_ca_cache.count; j++) {
                const TlsCert *rt = &g_ca_cache.certs[j];
                if (chain[i].raw_len == rt->raw_len &&
                    memcmp(chain[i].raw, rt->raw, rt->raw_len) == 0) {
                    trusted = 1;
                    break;
                }

                if (name_eq(&chain[i], rt) && (rt->is_ca || i == 0) &&
                    cert_verify_sig(&chain[i], rt) == 0 &&
                    (!check_dates || (now >= rt->not_before && now <= rt->not_after))) {
                    trusted = 1;
                    break;
                }
            }
        }
        ReleaseSRWLockShared(&g_ca_lock);

        if (!trusted) {
            info->verify_status = TLS_VERIFY_FAILED;
            snprintf(info->verify_detail, sizeof info->verify_detail,
                     "certificate issuer is not trusted");
            goto failed;
        }
    }
    info->verify_status = TLS_VERIFIED;
    snprintf(info->verify_detail, sizeof info->verify_detail, "verified");
    return 0;
failed:
    if (cfg && (cfg->flags & TLS_OPT_INSECURE)) {
        return 0;
    }

    set_err(err, err_cap, "certificate verification failed: %s", info->verify_detail);
    return -1;
}

/* ------------------------------------------------------------------ Connection & Record Layer */

typedef struct TlsCipherState {
    int active, is_tls13, is_chacha;
    size_t key_len;
    uint8_t key[32], iv[12];
    uint64_t seq;
} TlsCipherState;

struct TlsConn {
    SOCKET sock;
    int timeout_ms, is_tls13, eof;
    int (*is_canceled)(void *);
    void *cancel_ctx;
    TlsHashAlg hash_alg;
    TlsCipherState rd, wr;
    uint8_t s_app_secret[64], c_app_secret[64];
    uint8_t *hs_buf;
    size_t hs_len, hs_pos, hs_cap;
    uint8_t app_buf[TLS_MAX_PT];
    size_t app_pos, app_len;
    uint8_t rec_buf[TLS_MAX_REC + 32], out_buf[TLS_MAX_REC + 32];
};

static int sock_wait(TlsConn *c, int for_write, uint64_t deadline, char *err, size_t cap)
{
    for (;;) {
        fd_set fds;
        struct timeval tv;
        uint64_t now;
        int r;

        if (c->is_canceled && c->is_canceled(c->cancel_ctx)) {
            set_err(err, cap, "canceled");
            return -2;
        }

        now = GetTickCount64();
        if (now >= deadline) {
            set_err(err, cap, "time-out");
            return -1;
        }

        FD_ZERO(&fds);
        FD_SET(c->sock, &fds);
        tv.tv_sec = 0;
        tv.tv_usec = (long)((deadline - now < 200 ? deadline - now : 200) * 1000);

        r = select(0, for_write ? NULL : &fds, for_write ? &fds : NULL, NULL, &tv);
        if (r > 0) {
            return 0;
        }

        if (r < 0) {
            set_err(err, cap, "socket select failed (%d)", WSAGetLastError());
            return -1;
        }
    }
}

static int sock_read_exact(TlsConn *c, uint8_t *buf, size_t n, int allow_eof, char *err, size_t cap)
{
    uint64_t deadline = GetTickCount64() + (uint64_t)c->timeout_ms;
    size_t got = 0;
    while (got < n) {
        int r = sock_wait(c, 0, deadline, err, cap);
        if (r < 0) {
            return -1;
        }

        r = recv(c->sock, (char *)(buf + got), (int)(n - got), 0);
        if (r == 0) {
            if (got == 0 && allow_eof) {
                return 0;
            }

            set_err(err, cap, "connection closed unexpectedly");
            return -1;
        }

        if (r < 0) {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) {
                continue;
            }

            set_err(err, cap, "socket recv failed (%d)", e);
            return -1;
        }

        got += (size_t)r;
    }
    return 1;
}

static int sock_write_all(TlsConn *c, const uint8_t *buf, size_t n, char *err, size_t cap)
{
    uint64_t deadline = GetTickCount64() + (uint64_t)c->timeout_ms;
    size_t sent = 0;
    while (sent < n) {
        int r = sock_wait(c, 1, deadline, err, cap);
        if (r < 0) {
            return -1;
        }

        r = send(c->sock, (const char *)(buf + sent), (int)(n - sent), 0);
        if (r <= 0) {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) {
                continue;
            }

            set_err(err, cap, "socket send failed (%d)", e);
            return -1;
        }

        sent += (size_t)r;
    }
    return 0;
}

static void xor_nonce(const uint8_t iv[12], uint64_t seq, uint8_t nonce[12])
{
    uint8_t sb[8];
    int i;
    memcpy(nonce, iv, 12);
    wr64(sb, seq);
    for (i = 0; i < 8; i++) {
        nonce[4 + i] ^= sb[i];
    }
}

static void aead_seal(const TlsCipherState *st, const uint8_t nonce[12], const uint8_t *aad,
                      size_t aad_len, const uint8_t *pt, size_t pt_len, uint8_t *ct,
                      uint8_t tag[16])
{
    if (st->is_chacha) {
        tls_chacha20_poly1305_encrypt(st->key, nonce, aad, aad_len, pt, pt_len, ct, tag);
    } else {
        tls_aes_gcm_encrypt(st->key, st->key_len, nonce, aad, aad_len, pt, pt_len, ct, tag);
    }
}

static int aead_open(const TlsCipherState *st, const uint8_t nonce[12], const uint8_t *aad,
                     size_t aad_len, const uint8_t *ct, size_t ct_len, const uint8_t tag[16],
                     uint8_t *pt)
{
    if (st->is_chacha) {
        return tls_chacha20_poly1305_decrypt(st->key, nonce, aad, aad_len, ct, ct_len, tag, pt);
    }

    return tls_aes_gcm_decrypt(st->key, st->key_len, nonce, aad, aad_len, ct, ct_len, tag, pt);
}

static int rec_send(TlsConn *c, uint8_t type, const uint8_t *data, size_t len, char *err,
                    size_t cap)
{
    uint8_t *out = c->out_buf, nonce[12], aad[13];

    if (len > TLS_MAX_PT) {
        set_err(err, cap, "record too large");
        return -1;
    }

    if (!c->wr.active) {
        out[0] = type;
        out[1] = 0x03;
        out[2] =
            (type == TLS_REC_HANDSHAKE && len > 0 && data[0] == TLS_HS_CLIENT_HELLO) ? 0x01 : 0x03;
        wr16(out + 3, (uint16_t)len);

        if (len) {
            memcpy(out + 5, data, len);
        }

        return sock_write_all(c, out, 5 + len, err, cap);
    }

    if (c->wr.seq == 0xffffffffffffffffULL) {
        set_err(err, cap, "write sequence overflow");
        return -1;
    }

    if (c->wr.is_tls13) {
        size_t inner_len = len + 1;
        out[0] = TLS_REC_APPDATA;
        out[1] = 0x03;
        out[2] = 0x03;
        wr16(out + 3, (uint16_t)(inner_len + 16));

        if (len) {
            memcpy(out + 5, data, len);
        }

        out[5 + len] = type;
        xor_nonce(c->wr.iv, c->wr.seq++, nonce);
        aead_seal(&c->wr, nonce, out, 5, out + 5, inner_len, out + 5, out + 5 + inner_len);
        return sock_write_all(c, out, 5 + inner_len + 16, err, cap);
    }

    wr64(aad, c->wr.seq);
    aad[8] = type;
    aad[9] = 0x03;
    aad[10] = 0x03;
    wr16(aad + 11, (uint16_t)len);
    out[0] = type;
    out[1] = 0x03;
    out[2] = 0x03;

    if (c->wr.is_chacha) {
        xor_nonce(c->wr.iv, c->wr.seq++, nonce);
        wr16(out + 3, (uint16_t)(len + 16));
        aead_seal(&c->wr, nonce, aad, 13, data, len, out + 5, out + 5 + len);
        return sock_write_all(c, out, 5 + len + 16, err, cap);
    }

    memcpy(nonce, c->wr.iv, 4);
    wr64(nonce + 4, c->wr.seq++);
    wr16(out + 3, (uint16_t)(8 + len + 16));
    memcpy(out + 5, nonce + 4, 8);
    aead_seal(&c->wr, nonce, aad, 13, data, len, out + 13, out + 13 + len);
    return sock_write_all(c, out, 5 + 8 + len + 16, err, cap);
}

static int rec_recv(TlsConn *c, uint8_t *type_out, uint8_t **data_out, size_t *len_out,
                    int allow_eof, char *err, size_t cap)
{
    uint8_t hdr[5], nonce[12], aad[13];
    uint16_t rlen;

    int r = sock_read_exact(c, hdr, 5, allow_eof, err, cap);
    if (r <= 0) {
        return r;
    }

    rlen = rd16(hdr + 3);
    if (rlen > TLS_MAX_REC) {
        set_err(err, cap, "TLS record overflow (%u)", rlen);
        return -1;
    }

    if (rlen > 0 && sock_read_exact(c, c->rec_buf, rlen, 0, err, cap) <= 0) {
        return -1;
    }

    if (!c->rd.active ||
        (c->rd.is_tls13 && hdr[0] == TLS_REC_CCS && rlen == 1 && c->rec_buf[0] == 1) ||
        (c->rd.is_tls13 && hdr[0] == TLS_REC_ALERT && rlen == 2)) {
        *type_out = hdr[0];
        *data_out = c->rec_buf;
        *len_out = rlen;
        return 1;
    }

    if (c->rd.seq == 0xffffffffffffffffULL) {
        set_err(err, cap, "read sequence overflow");
        return -1;
    }

    if (c->rd.is_tls13) {
        size_t pt_len;

        if (hdr[0] != TLS_REC_APPDATA || rlen < 17) {
            set_err(err, cap, "bad TLS 1.3 encrypted record");
            return -1;
        }

        pt_len = rlen - 16;
        xor_nonce(c->rd.iv, c->rd.seq++, nonce);

        if (aead_open(&c->rd, nonce, hdr, 5, c->rec_buf, pt_len, c->rec_buf + pt_len, c->rec_buf) !=
            0) {
            set_err(err, cap, "TLS 1.3 record decryption failed (bad_record_mac)");
            return -1;
        }

        while (pt_len > 0 && c->rec_buf[pt_len - 1] == 0) {
            pt_len--;
        }

        if (pt_len == 0) {
            set_err(err, cap, "empty TLS 1.3 inner record");
            return -1;
        }

        *type_out = c->rec_buf[--pt_len];
        *data_out = c->rec_buf;
        *len_out = pt_len;
        return 1;
    }

    {
        size_t ct_off, pt_len;

        if (c->rd.is_chacha) {
            if (rlen < 16) {
                set_err(err, cap, "short TLS 1.2 record");
                return -1;
            }

            ct_off = 0;
            pt_len = rlen - 16;
            xor_nonce(c->rd.iv, c->rd.seq, nonce);
        } else {
            if (rlen < 24) {
                set_err(err, cap, "short TLS 1.2 GCM record");
                return -1;
            }

            ct_off = 8;
            pt_len = rlen - 24;
            memcpy(nonce, c->rd.iv, 4);
            memcpy(nonce + 4, c->rec_buf, 8);
        }

        wr64(aad, c->rd.seq++);
        aad[8] = hdr[0];
        aad[9] = hdr[1];
        aad[10] = hdr[2];
        wr16(aad + 11, (uint16_t)pt_len);

        if (aead_open(&c->rd, nonce, aad, 13, c->rec_buf + ct_off, pt_len,
                      c->rec_buf + ct_off + pt_len, c->rec_buf) != 0) {
            set_err(err, cap, "TLS 1.2 record decryption failed (bad_record_mac)");
            return -1;
        }

        *type_out = hdr[0];
        *data_out = c->rec_buf;
        *len_out = pt_len;
        return 1;
    }
}

static int hs_buf_append(TlsConn *c, const uint8_t *p, size_t n, char *err, size_t cap)
{
    if (c->hs_pos > 0 && c->hs_pos == c->hs_len) {
        c->hs_pos = c->hs_len = 0;
    }

    if (c->hs_pos > 0 && c->hs_len + n > c->hs_cap) {
        memmove(c->hs_buf, c->hs_buf + c->hs_pos, c->hs_len - c->hs_pos);
        c->hs_len -= c->hs_pos;
        c->hs_pos = 0;
    }

    if (c->hs_len + n > TLS_MAX_HS_MSG + 16) {
        set_err(err, cap, "handshake message too large");
        return -1;
    }

    if (c->hs_len + n > c->hs_cap) {
        size_t ncap = c->hs_cap ? c->hs_cap * 2 : 16384;
        uint8_t *nb;
        while (ncap < c->hs_len + n) {
            ncap *= 2;
        }

        nb = (uint8_t *)realloc(c->hs_buf, ncap);
        if (!nb) {
            set_err(err, cap, "out of memory");
            return -1;
        }

        c->hs_buf = nb;
        c->hs_cap = ncap;
    }

    memcpy(c->hs_buf + c->hs_len, p, n);
    c->hs_len += n;
    return 0;
}

static int hs_read_msg(TlsConn *c, uint8_t *type_out, const uint8_t **raw_out, size_t *raw_len_out,
                       char *err, size_t cap)
{
    for (;;) {
        size_t avail = c->hs_len - c->hs_pos;
        if (avail >= 4) {
            uint32_t mlen = rd24(c->hs_buf + c->hs_pos + 1);
            if (mlen > TLS_MAX_HS_MSG) {
                set_err(err, cap, "handshake message exceeds limit");
                return -1;
            }

            if (avail >= 4 + mlen) {
                *type_out = c->hs_buf[c->hs_pos];
                *raw_out = c->hs_buf + c->hs_pos;
                *raw_len_out = 4 + mlen;
                c->hs_pos += 4 + mlen;
                return 0;
            }
        }

        {
            uint8_t rtype, *rdata;
            size_t rlen;

            if (rec_recv(c, &rtype, &rdata, &rlen, 0, err, cap) <= 0) {
                return -1;
            }

            if (rtype == TLS_REC_CCS) {
                if (rlen == 1 && rdata[0] == 1) {
                    continue;
                }

                set_err(err, cap, "invalid ChangeCipherSpec");
                return -1;
            }

            if (rtype == TLS_REC_ALERT) {
                if (rlen >= 2) {
                    set_err(err, cap, "TLS alert: %s (%u)", alert_name(rdata[1]), rdata[1]);
                } else {
                    set_err(err, cap, "TLS alert");
                }

                return -1;
            }

            if (rtype != TLS_REC_HANDSHAKE) {
                set_err(err, cap, "unexpected record type %u", rtype);
                return -1;
            }

            if (hs_buf_append(c, rdata, rlen, err, cap) != 0) {
                return -1;
            }
        }
    }
}

static int hs_send_msg(TlsConn *c, const uint8_t *msg, size_t len, char *err, size_t cap)
{
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off > TLS_MAX_PT ? TLS_MAX_PT : len - off;
        if (rec_send(c, TLS_REC_HANDSHAKE, msg + off, chunk, err, cap) != 0) {
            return -1;
        }

        off += chunk;
    }
    return 0;
}

static void tls13_install_keys(TlsCipherState *st, const CipherMeta *cm, const uint8_t *secret)
{
    memset(st, 0, sizeof *st);
    st->active = 1;
    st->is_tls13 = 1;
    st->is_chacha = cm->is_chacha;
    st->key_len = cm->key_len;
    tls_hkdf_expand_label(cm->hash, secret, (size_t)cm->hash, "key", NULL, 0, st->key, cm->key_len);
    tls_hkdf_expand_label(cm->hash, secret, (size_t)cm->hash, "iv", NULL, 0, st->iv, 12);
}

/* ------------------------------------------------------------------ ClientHello & ServerHello */

static size_t build_client_hello(uint8_t *buf, size_t cap, const char *host,
                                 const uint8_t client_rnd[32], const uint8_t sess_id[32],
                                 int allow_tls12, const char *alpn, uint16_t ks_group,
                                 const uint8_t *ks_pub, size_t ks_len, const uint8_t *cookie,
                                 size_t cookie_len)
{
    static const uint16_t CS13[3] = {0x1301, 0x1303, 0x1302};
    static const uint16_t CS12[6] = {0xC02F, 0xC02B, 0xCCA8, 0xCCA9, 0xC030, 0xC02C};
    static const uint16_t SIGS[8] = {0x0403, 0x0503, 0x0804, 0x0805,
                                     0x0806, 0x0401, 0x0501, 0x0601};
    uint8_t ip_tmp[16];
    size_t p = 4, cs_pos, ext_len_pos, ext_start, hlen = strlen(host), i;
    int is_ip = parse_ip_literal(host, ip_tmp) > 0;

    if (cap < 1024 + cookie_len) {
        return 0;
    }

    buf[0] = TLS_HS_CLIENT_HELLO;
    buf[p++] = 0x03;
    buf[p++] = 0x03;
    memcpy(buf + p, client_rnd, 32);
    p += 32;
    buf[p++] = 32;
    memcpy(buf + p, sess_id, 32);
    p += 32;

    cs_pos = p;
    p += 2;
    for (i = 0; i < 3; i++) {
        wr16(buf + p, CS13[i]);
        p += 2;
    }

    if (allow_tls12) {
        for (i = 0; i < 6; i++) {
            wr16(buf + p, CS12[i]);
            p += 2;
        }
    }

    wr16(buf + cs_pos, (uint16_t)(p - cs_pos - 2));
    buf[p++] = 1;
    buf[p++] = 0;

    ext_len_pos = p;
    p += 2;
    ext_start = p;

    if (!is_ip && hlen > 0 && hlen <= 253) { /* SNI (omit for IP literals) */
        wr16(buf + p, 0x0000);
        wr16(buf + p + 2, (uint16_t)(hlen + 5));
        wr16(buf + p + 4, (uint16_t)(hlen + 3));
        buf[p + 6] = 0;
        wr16(buf + p + 7, (uint16_t)hlen);
        memcpy(buf + p + 9, host, hlen);
        p += 9 + hlen;
    }

    wr16(buf + p, 0x002B);
    p += 2; /* supported_versions */

    if (allow_tls12) {
        wr16(buf + p, 5);
        buf[p + 2] = 4;
        wr16(buf + p + 3, TLS_VER_1_3);
        wr16(buf + p + 5, TLS_VER_1_2);
        p += 7;
    } else {
        wr16(buf + p, 3);
        buf[p + 2] = 2;
        wr16(buf + p + 3, TLS_VER_1_3);
        p += 5;
    }

    /* supported_groups (x25519, secp256r1) + ec_point_formats (uncompressed) */
    wr16(buf + p, 0x000A);
    wr16(buf + p + 2, 6);
    wr16(buf + p + 4, 4);
    wr16(buf + p + 6, 0x001D);
    wr16(buf + p + 8, 0x0017);
    p += 10;
    wr16(buf + p, 0x000B);
    wr16(buf + p + 2, 2);
    buf[p + 4] = 1;
    buf[p + 5] = 0;
    p += 6;

    /* signature_algorithms */
    wr16(buf + p, 0x000D);
    wr16(buf + p + 2, 18);
    wr16(buf + p + 4, 16);
    p += 6;
    for (i = 0; i < 8; i++) {
        wr16(buf + p, SIGS[i]);
        p += 2;
    }

    /* key_share */
    wr16(buf + p, 0x0033);
    wr16(buf + p + 2, (uint16_t)(ks_len + 6));
    wr16(buf + p + 4, (uint16_t)(ks_len + 4));
    wr16(buf + p + 6, ks_group);
    wr16(buf + p + 8, (uint16_t)ks_len);
    memcpy(buf + p + 10, ks_pub, ks_len);
    p += 10 + ks_len;

    if (cookie && cookie_len > 0) {
        wr16(buf + p, 0x002C);
        wr16(buf + p + 2, (uint16_t)(cookie_len + 2));
        wr16(buf + p + 4, (uint16_t)cookie_len);
        memcpy(buf + p + 6, cookie, cookie_len);
        p += 6 + cookie_len;
    }

    if (alpn && alpn[0] && strlen(alpn) <= 250) {
        size_t al = strlen(alpn);
        wr16(buf + p, 0x0010);
        wr16(buf + p + 2, (uint16_t)(al + 3));
        wr16(buf + p + 4, (uint16_t)(al + 1));
        buf[p + 6] = (uint8_t)al;
        memcpy(buf + p + 7, alpn, al);
        p += 7 + al;
    }

    wr16(buf + ext_len_pos, (uint16_t)(p - ext_start));
    wr24(buf + 1, (uint32_t)(p - 4));
    return p;
}

typedef struct ParsedSH {
    uint16_t legacy_ver, ext_ver, cipher, ks_group;
    uint8_t random[32], ks_pub[65];
    size_t ks_len, cookie_len;
    uint8_t *cookie;
    int is_hrr, sess_echoed;
} ParsedSH;

static int parse_server_hello(const uint8_t *msg, size_t len, const uint8_t client_sess[32],
                              ParsedSH *sh, char *err, size_t cap)
{
    static const uint8_t HRR_MAGIC[32] = {0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11,
                                          0xbe, 0x1d, 0x8c, 0x02, 0x1e, 0x65, 0xb8, 0x91,
                                          0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb, 0x8c, 0x5e,
                                          0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c};
    size_t p = 4, sid_len;
    memset(sh, 0, sizeof *sh);

    if (len < 42) {
        set_err(err, cap, "truncated ServerHello");
        return -1;
    }

    sh->legacy_ver = rd16(msg + p);
    p += 2;
    memcpy(sh->random, msg + p, 32);
    p += 32;
    sh->is_hrr = (memcmp(sh->random, HRR_MAGIC, 32) == 0);

    sid_len = msg[p++];
    if (p + sid_len + 3 > len) {
        set_err(err, cap, "bad ServerHello session id");
        return -1;
    }

    sh->sess_echoed = (sid_len == 32 && memcmp(msg + p, client_sess, 32) == 0);
    p += sid_len;
    sh->cipher = rd16(msg + p);
    p += 2;

    if (msg[p++] != 0) {
        set_err(err, cap, "unsupported compression");
        return -1;
    }

    if (p + 2 <= len) {
        size_t ext_len = rd16(msg + p), ext_end;
        p += 2;

        if (p + ext_len > len) {
            set_err(err, cap, "bad ServerHello extensions");
            return -1;
        }

        ext_end = p + ext_len;
        while (p + 4 <= ext_end) {
            uint16_t et = rd16(msg + p), el = rd16(msg + p + 2);
            const uint8_t *ed = msg + p + 4;
            p += 4;

            if (p + el > ext_end) {
                set_err(err, cap, "truncated ServerHello extension");
                return -1;
            }

            if (et == 0x002B && el == 2) {
                sh->ext_ver = rd16(ed);
            } else if (et == 0x0033) {
                if (sh->is_hrr && el == 2) {
                    sh->ks_group = rd16(ed);
                } else if (!sh->is_hrr && el >= 4) {
                    sh->ks_group = rd16(ed);

                    sh->ks_len = rd16(ed + 2);
                    if (4 + sh->ks_len == el && sh->ks_len <= sizeof sh->ks_pub) {
                        memcpy(sh->ks_pub, ed + 4, sh->ks_len);
                    }
                }
            } else if (et == 0x002C && el >= 2) {
                size_t cl = rd16(ed);
                if (2 + cl == el && cl > 0 && cl <= 4096 &&
                    (sh->cookie = (uint8_t *)malloc(cl)) != NULL) {
                    memcpy(sh->cookie, ed + 2, cl);
                    sh->cookie_len = cl;
                }
            }

            p += el;
        }
    }

    return 0;
}

static void fill_cert_info(TlsInfo *info, const TlsCert *leaf)
{
    snprintf(info->cert_subject, sizeof info->cert_subject, "%s", leaf->subject_cn);
    snprintf(info->cert_issuer, sizeof info->cert_issuer, "%s", leaf->issuer_cn);
    snprintf(info->cert_san, sizeof info->cert_san, "%s", leaf->san_summary);
}

static int parse_cert_list(const uint8_t *body, size_t len, int is_tls13, TlsCert *chain,
                           int *count_out, char *err, size_t cap)
{
    size_t p = 0, list_len, list_end;
    int count = 0;

    if (is_tls13) {
        if (len < 1 || 1 + (size_t)body[0] + 3 > len) {
            set_err(err, cap, "bad TLS 1.3 Certificate");
            return -1;
        }

        p = 1 + (size_t)body[0];
    }

    if (p + 3 > len) {
        set_err(err, cap, "truncated Certificate list");
        return -1;
    }

    list_len = rd24(body + p);
    p += 3;

    if (p + list_len > len || list_len == 0) {
        set_err(err, cap, "invalid Certificate list");
        return -1;
    }

    list_end = p + list_len;
    while (p < list_end) {
        size_t clen;

        if (p + 3 > list_end) {
            set_err(err, cap, "truncated cert entry");
            return -1;
        }

        clen = rd24(body + p);
        p += 3;

        if (p + clen > list_end) {
            set_err(err, cap, "cert entry overflow");
            return -1;
        }

        if (count < TLS_MAX_CHAIN) {
            if (cert_parse(&chain[count], body + p, clen) != 0) {
                set_err(err, cap, "failed to parse X.509 certificate %d", count);
                return -1;
            }

            count++;
        }

        p += clen;

        if (is_tls13) {
            size_t elen;

            if (p + 2 > list_end) {
                set_err(err, cap, "truncated cert extensions");
                return -1;
            }

            elen = rd16(body + p);
            p += 2;

            if (p + elen > list_end) {
                set_err(err, cap, "cert extensions overflow");
                return -1;
            }

            p += elen;
        }
    }

    if (count == 0) {
        set_err(err, cap, "no certificates in chain");
        return -1;
    }

    *count_out = count;
    return 0;
}

/* ------------------------------------------------------------------ TLS 1.3 & TLS 1.2 Handshakes
 */

static int run_tls13_handshake(TlsConn *c, const char *host, const TlsConfig *cfg,
                               const CipherMeta *cm, const ParsedSH *sh, int sent_ccs,
                               TlsHashCtx *th, const uint8_t *priv_key, TlsInfo *info, char *err,
                               size_t cap)
{
    static const uint8_t ZEROS[64] = {0};
    uint8_t shared[32], early[64], d1[64], hs_sec[64], c_hs[64], s_hs[64], d2[64], master[64];
    uint8_t empty_h[64], th_h[64], fin_k[64], exp_fin[64], htype;
    TlsCert chain[TLS_MAX_CHAIN];
    const uint8_t *hraw;
    size_t hlen, hs = (size_t)cm->hash;
    int chain_len = 0, got_cert = 0, got_cv = 0, got_cr = 0, i, rc = -1;

    memset(chain, 0, sizeof chain);
    c->is_tls13 = 1;
    c->hash_alg = cm->hash;

    if (sh->ks_group == 0x001D && sh->ks_len == 32) {
        if (tls_x25519(shared, priv_key, sh->ks_pub) != 0) {
            set_err(err, cap, "X25519 key exchange failed");
            goto done;
        }
    } else if (sh->ks_group == 0x0017 && sh->ks_len == 65) {
        if (tls_p256_ecdh(shared, priv_key, sh->ks_pub) != 0) {
            set_err(err, cap, "P-256 key exchange failed");
            goto done;
        }
    } else {
        set_err(err, cap, "unsupported server key_share group 0x%04x", sh->ks_group);
        goto done;
    }

    tls_hash_oneshot(cm->hash, "", 0, empty_h);
    tls_hkdf_extract(cm->hash, ZEROS, hs, ZEROS, hs, early);
    tls_hkdf_expand_label(cm->hash, early, hs, "derived", empty_h, hs, d1, hs);
    tls_hkdf_extract(cm->hash, d1, hs, shared, 32, hs_sec);
    tls_hash_snapshot(th, th_h);
    tls_hkdf_expand_label(cm->hash, hs_sec, hs, "c hs traffic", th_h, hs, c_hs, hs);
    tls_hkdf_expand_label(cm->hash, hs_sec, hs, "s hs traffic", th_h, hs, s_hs, hs);

    if (c->hs_pos != c->hs_len) {
        set_err(err, cap, "trailing plaintext handshake bytes");
        goto done;
    }

    tls13_install_keys(&c->rd, cm, s_hs);

    if (hs_read_msg(c, &htype, &hraw, &hlen, err, cap) != 0) {
        goto done;
    }

    if (htype != TLS_HS_ENC_EXTENSIONS) {
        set_err(err, cap, "expected EncryptedExtensions, got %u", htype);
        goto done;
    }

    tls_hash_update(th, hraw, hlen);

    for (;;) {
        if (hs_read_msg(c, &htype, &hraw, &hlen, err, cap) != 0) {
            goto done;
        }

        if (htype == TLS_HS_CERT_REQUEST) {
            got_cr = 1;
            tls_hash_update(th, hraw, hlen);
        } else if (htype == TLS_HS_CERTIFICATE) {
            if (got_cert ||
                parse_cert_list(hraw + 4, hlen - 4, 1, chain, &chain_len, err, cap) != 0) {
                goto done;
            }

            fill_cert_info(info, &chain[0]);
            got_cert = 1;
            tls_hash_update(th, hraw, hlen);
        } else if (htype == TLS_HS_CERT_VERIFY) {
            uint16_t scheme;
            size_t slen;
            uint8_t cv[64 + 34 + 64];

            if (!got_cert || got_cv || hlen < 8) {
                set_err(err, cap, "bad CertificateVerify");
                goto done;
            }

            scheme = rd16(hraw + 4);

            slen = rd16(hraw + 6);
            if (8 + slen != hlen) {
                set_err(err, cap, "bad CertificateVerify length");
                goto done;
            }

            tls_hash_snapshot(th, th_h);
            memset(cv, 0x20, 64);
            memcpy(cv + 64, "TLS 1.3, server CertificateVerify", 34);
            memcpy(cv + 98, th_h, hs);

            if (verify_handshake_sig(&chain[0], scheme, cv, 98 + hs, hraw + 8, slen) != 0) {
                info->verify_status = TLS_VERIFY_FAILED;
                snprintf(info->verify_detail, sizeof info->verify_detail,
                         "CertificateVerify signature invalid (0x%04x)", scheme);
                set_err(err, cap, "%s", info->verify_detail);
                goto done;
            }

            got_cv = 1;
            tls_hash_update(th, hraw, hlen);
        } else if (htype == TLS_HS_FINISHED) {
            if (!got_cert || !got_cv || hlen - 4 != hs) {
                set_err(err, cap, "invalid server Finished");
                goto done;
            }

            tls_hash_snapshot(th, th_h);
            tls_hkdf_expand_label(cm->hash, s_hs, hs, "finished", NULL, 0, fin_k, hs);
            tls_hmac(cm->hash, fin_k, hs, th_h, hs, exp_fin);

            if (!tls_ct_memeq(exp_fin, hraw + 4, hs)) {
                set_err(err, cap, "server Finished MAC mismatch");
                goto done;
            }

            tls_hash_update(th, hraw, hlen);
            break;
        } else {
            set_err(err, cap, "unexpected TLS 1.3 handshake message %u", htype);
            goto done;
        }
    }

    if (verify_cert_chain(chain, chain_len, host, cfg, info, err, cap) != 0) {
        goto done;
    }

    tls_hash_snapshot(th, th_h);
    tls_hkdf_expand_label(cm->hash, hs_sec, hs, "derived", empty_h, hs, d2, hs);
    tls_hkdf_extract(cm->hash, d2, hs, ZEROS, hs, master);
    tls_hkdf_expand_label(cm->hash, master, hs, "c ap traffic", th_h, hs, c->c_app_secret, hs);
    tls_hkdf_expand_label(cm->hash, master, hs, "s ap traffic", th_h, hs, c->s_app_secret, hs);

    if (!sent_ccs && sh->sess_echoed) {
        uint8_t ccs[1] = {1};

        if (rec_send(c, TLS_REC_CCS, ccs, 1, err, cap) != 0) {
            goto done;
        }
    }

    tls13_install_keys(&c->wr, cm, c_hs);

    if (got_cr) {
        uint8_t ec[8] = {TLS_HS_CERTIFICATE, 0, 0, 4, 0, 0, 0, 0};

        if (hs_send_msg(c, ec, 8, err, cap) != 0) {
            goto done;
        }

        tls_hash_update(th, ec, 8);
    }

    {
        uint8_t cfin[4 + 64];
        tls_hash_snapshot(th, th_h);
        tls_hkdf_expand_label(cm->hash, c_hs, hs, "finished", NULL, 0, fin_k, hs);
        cfin[0] = TLS_HS_FINISHED;
        wr24(cfin + 1, (uint32_t)hs);
        tls_hmac(cm->hash, fin_k, hs, th_h, hs, cfin + 4);

        if (hs_send_msg(c, cfin, 4 + hs, err, cap) != 0) {
            goto done;
        }
    }

    if (c->hs_pos != c->hs_len) {
        set_err(err, cap, "trailing handshake bytes at key switch");
        goto done;
    }

    tls13_install_keys(&c->rd, cm, c->s_app_secret);
    tls13_install_keys(&c->wr, cm, c->c_app_secret);
    rc = 0;
done:
    for (i = 0; i < chain_len; i++) {
        cert_free(&chain[i]);
    }
    tls_memzero(shared, sizeof shared);
    tls_memzero(early, sizeof early);
    tls_memzero(hs_sec, sizeof hs_sec);
    tls_memzero(c_hs, sizeof c_hs);
    tls_memzero(s_hs, sizeof s_hs);
    tls_memzero(master, sizeof master);
    tls_memzero(fin_k, sizeof fin_k);
    return rc;
}

static int run_tls12_handshake(TlsConn *c, const char *host, const TlsConfig *cfg,
                               const CipherMeta *cm, const uint8_t client_rnd[32],
                               const ParsedSH *sh, TlsHashCtx *th, TlsInfo *info, char *err,
                               size_t cap)
{
    static const uint8_t DG13[8] = {0x44, 0x4f, 0x57, 0x4e, 0x47, 0x52, 0x44, 0x01};
    static const uint8_t DG12[8] = {0x44, 0x4f, 0x57, 0x4e, 0x47, 0x52, 0x44, 0x00};
    TlsCert chain[TLS_MAX_CHAIN];
    int chain_len = 0, got_cr = 0, i, rc = -1;
    uint8_t htype, pms[32], c_pub[65], master[48], seed[64], kb[128], th_h[64];
    const uint8_t *hraw;
    size_t hlen, c_pub_len = 0, iv_len = cm->is_chacha ? 12 : 4;

    memset(chain, 0, sizeof chain);
    c->is_tls13 = 0;
    c->hash_alg = cm->hash;

    if (memcmp(sh->random + 24, DG13, 8) == 0 || memcmp(sh->random + 24, DG12, 8) == 0) {
        set_err(err, cap, "TLS downgrade attack detected");
        goto done;
    }

    if (hs_read_msg(c, &htype, &hraw, &hlen, err, cap) != 0) {
        goto done;
    }

    if (htype != TLS_HS_CERTIFICATE) {
        set_err(err, cap, "expected Certificate, got %u", htype);
        goto done;
    }

    if (parse_cert_list(hraw + 4, hlen - 4, 0, chain, &chain_len, err, cap) != 0) {
        goto done;
    }

    fill_cert_info(info, &chain[0]);
    tls_hash_update(th, hraw, hlen);

    if (hs_read_msg(c, &htype, &hraw, &hlen, err, cap) != 0) {
        goto done;
    }

    if (htype != TLS_HS_SERVER_KEY_EXCH) {
        set_err(err, cap, "expected ServerKeyExchange, got %u", htype);
        goto done;
    }

    {
        const uint8_t *b = hraw + 4;
        size_t blen = hlen - 4, plen, params_len, slen;
        uint16_t curve, scheme;
        uint8_t sb[64 + 4 + 65], priv[32];

        if (blen < 8 || b[0] != 3) {
            set_err(err, cap, "unsupported ServerKeyExchange");
            goto done;
        }

        curve = rd16(b + 1);
        plen = b[3];

        params_len = 4 + plen;
        if (params_len + 4 > blen || plen > 65) {
            set_err(err, cap, "truncated ServerKeyExchange");
            goto done;
        }

        scheme = rd16(b + params_len);

        slen = rd16(b + params_len + 2);
        if (params_len + 4 + slen != blen) {
            set_err(err, cap, "bad ServerKeyExchange signature length");
            goto done;
        }

        memcpy(sb, client_rnd, 32);
        memcpy(sb + 32, sh->random, 32);
        memcpy(sb + 64, b, params_len);

        if (verify_handshake_sig(&chain[0], scheme, sb, 64 + params_len, b + params_len + 4,
                                 slen) != 0) {
            info->verify_status = TLS_VERIFY_FAILED;
            snprintf(info->verify_detail, sizeof info->verify_detail,
                     "ServerKeyExchange signature invalid (0x%04x)", scheme);
            set_err(err, cap, "%s", info->verify_detail);
            goto done;
        }

        if (curve == 0x001D && plen == 32) {
            tls_x25519_keygen(priv, c_pub);
            c_pub_len = 32;

            if (tls_x25519(pms, priv, b + 4) != 0) {
                set_err(err, cap, "TLS 1.2 X25519 failed");
                goto done;
            }
        } else if (curve == 0x0017 && plen == 65) {
            tls_p256_keygen(priv, c_pub);
            c_pub_len = 65;

            if (tls_p256_ecdh(pms, priv, b + 4) != 0) {
                set_err(err, cap, "TLS 1.2 P-256 ECDH failed");
                goto done;
            }
        } else {
            set_err(err, cap, "unsupported TLS 1.2 curve 0x%04x", curve);
            goto done;
        }

        tls_memzero(priv, sizeof priv);
    }
    tls_hash_update(th, hraw, hlen);

    if (hs_read_msg(c, &htype, &hraw, &hlen, err, cap) != 0) {
        goto done;
    }

    if (htype == TLS_HS_CERT_REQUEST) {
        got_cr = 1;
        tls_hash_update(th, hraw, hlen);

        if (hs_read_msg(c, &htype, &hraw, &hlen, err, cap) != 0) {
            goto done;
        }
    }

    if (htype != TLS_HS_SERVER_HELLO_DN) {
        set_err(err, cap, "expected ServerHelloDone, got %u", htype);
        goto done;
    }

    tls_hash_update(th, hraw, hlen);

    if (verify_cert_chain(chain, chain_len, host, cfg, info, err, cap) != 0) {
        goto done;
    }

    memcpy(seed, client_rnd, 32);
    memcpy(seed + 32, sh->random, 32);
    tls_prf(cm->hash, pms, 32, "master secret", seed, 64, master, 48);
    memcpy(seed, sh->random, 32);
    memcpy(seed + 32, client_rnd, 32);
    tls_prf(cm->hash, master, 48, "key expansion", seed, 64, kb, 2 * cm->key_len + 2 * iv_len);

    if (got_cr) {
        uint8_t ec[7] = {TLS_HS_CERTIFICATE, 0, 0, 3, 0, 0, 0};

        if (hs_send_msg(c, ec, 7, err, cap) != 0) {
            goto done;
        }

        tls_hash_update(th, ec, 7);
    }

    {
        uint8_t cke[70], ccs[1] = {1}, cfin[16];
        cke[0] = TLS_HS_CLIENT_KEY_EXCH;
        wr24(cke + 1, (uint32_t)(1 + c_pub_len));
        cke[4] = (uint8_t)c_pub_len;
        memcpy(cke + 5, c_pub, c_pub_len);

        if (hs_send_msg(c, cke, 5 + c_pub_len, err, cap) != 0) {
            goto done;
        }

        tls_hash_update(th, cke, 5 + c_pub_len);

        if (rec_send(c, TLS_REC_CCS, ccs, 1, err, cap) != 0) {
            goto done;
        }

        memset(&c->wr, 0, sizeof c->wr);
        c->wr.active = 1;
        c->wr.is_chacha = cm->is_chacha;
        c->wr.key_len = cm->key_len;
        memcpy(c->wr.key, kb, cm->key_len);
        memcpy(c->wr.iv, kb + 2 * cm->key_len, iv_len);

        tls_hash_snapshot(th, th_h);
        cfin[0] = TLS_HS_FINISHED;
        wr24(cfin + 1, 12);
        tls_prf(cm->hash, master, 48, "client finished", th_h, (size_t)cm->hash, cfin + 4, 12);

        if (hs_send_msg(c, cfin, 16, err, cap) != 0) {
            goto done;
        }

        tls_hash_update(th, cfin, 16);
    }
    {
        uint8_t rtype, *rdata;
        size_t rlen;

        if (rec_recv(c, &rtype, &rdata, &rlen, 0, err, cap) <= 0) {
            goto done;
        }

        if (rtype == TLS_REC_ALERT && rlen >= 2) {
            set_err(err, cap, "TLS alert: %s (%u)", alert_name(rdata[1]), rdata[1]);
            goto done;
        }

        if (rtype != TLS_REC_CCS || rlen != 1 || rdata[0] != 1) {
            set_err(err, cap, "expected server ChangeCipherSpec, got type %u", rtype);
            goto done;
        }
    }
    memset(&c->rd, 0, sizeof c->rd);
    c->rd.active = 1;
    c->rd.is_chacha = cm->is_chacha;
    c->rd.key_len = cm->key_len;
    memcpy(c->rd.key, kb + cm->key_len, cm->key_len);
    memcpy(c->rd.iv, kb + 2 * cm->key_len + iv_len, iv_len);

    if (hs_read_msg(c, &htype, &hraw, &hlen, err, cap) != 0) {
        goto done;
    }

    if (htype != TLS_HS_FINISHED || hlen != 16) {
        set_err(err, cap, "expected server Finished");
        goto done;
    }

    {
        uint8_t exp_fin[12];
        tls_hash_snapshot(th, th_h);
        tls_prf(cm->hash, master, 48, "server finished", th_h, (size_t)cm->hash, exp_fin, 12);

        if (!tls_ct_memeq(exp_fin, hraw + 4, 12)) {
            set_err(err, cap, "TLS 1.2 server Finished mismatch");
            goto done;
        }
    }
    rc = 0;
done:
    for (i = 0; i < chain_len; i++) {
        cert_free(&chain[i]);
    }
    tls_memzero(pms, sizeof pms);
    tls_memzero(master, sizeof master);
    tls_memzero(kb, sizeof kb);
    return rc;
}

/* ------------------------------------------------------------------ Public API */

TlsConn *tls_connect(SOCKET sock, const char *host, const TlsConfig *cfg, TlsInfo *info_out,
                     char *err, size_t err_cap)
{
    TlsConn *c;
    TlsInfo local_info, *info = info_out ? info_out : &local_info;
    uint8_t client_rnd[32], sess_id[32], x_priv[32], x_pub[32], p_priv[32], p_pub[65], ch_buf[2048],
        htype;
    const uint8_t *hraw, *ks_priv = x_priv;
    size_t ch_len, hlen;
    TlsHashCtx th256, th384, *th_sel;
    ParsedSH sh;
    const CipherMeta *cm;
    int allow_tls12 = !(cfg && (cfg->flags & TLS_OPT_NO_TLS12)), sent_ccs = 0;
    const char *alpn = cfg ? cfg->alpn : NULL;
    uint16_t ks_group = 0x001D;

    memset(info, 0, sizeof *info);
    memset(&sh, 0, sizeof sh);

    if (!host || !host[0]) {
        set_err(err, err_cap, "empty host name");
        return NULL;
    }

    c = (TlsConn *)calloc(1, sizeof(TlsConn));
    if (!c) {
        set_err(err, err_cap, "out of memory");
        return NULL;
    }

    c->sock = sock;
    c->timeout_ms = (cfg && cfg->timeout_ms > 0) ? cfg->timeout_ms : 15000;

    if (cfg) {
        c->is_canceled = cfg->is_canceled;
        c->cancel_ctx = cfg->cancel_ctx;
    }

    tls_random_bytes(client_rnd, 32);
    tls_random_bytes(sess_id, 32);
    tls_x25519_keygen(x_priv, x_pub);

    ch_len = build_client_hello(ch_buf, sizeof ch_buf, host, client_rnd, sess_id, allow_tls12, alpn,
                                0x001D, x_pub, 32, NULL, 0);
    if (ch_len == 0) {
        set_err(err, err_cap, "failed to build ClientHello");
        goto fail;
    }

    tls_hash_init(&th256, TLS_HASH_SHA256);
    tls_hash_init(&th384, TLS_HASH_SHA384);
    tls_hash_update(&th256, ch_buf, ch_len);
    tls_hash_update(&th384, ch_buf, ch_len);

    if (hs_send_msg(c, ch_buf, ch_len, err, err_cap) != 0) {
        goto fail;
    }

    if (hs_read_msg(c, &htype, &hraw, &hlen, err, err_cap) != 0) {
        goto fail;
    }

    if (htype != TLS_HS_SERVER_HELLO) {
        set_err(err, err_cap, "expected ServerHello, got %u", htype);
        goto fail;
    }

    if (parse_server_hello(hraw, hlen, sess_id, &sh, err, err_cap) != 0) {
        goto fail;
    }

    if (sh.is_hrr) {
        uint8_t ch1_h[64], mhh[4 + 64], *cookie = sh.cookie;
        const uint8_t *ks_pub = x_pub;
        size_t ks_pub_len = 32, cookie_len = sh.cookie_len;
        sh.cookie = NULL;

        cm = lookup_cipher(sh.cipher);
        if (!cm || !cm->is_tls13) {
            free(cookie);
            set_err(err, err_cap, "unsupported HRR cipher 0x%04x", sh.cipher);
            goto fail;
        }

        th_sel = (cm->hash == TLS_HASH_SHA384) ? &th384 : &th256;
        tls_hash_final(th_sel, ch1_h);
        mhh[0] = 0xfe;
        mhh[1] = 0;
        mhh[2] = 0;
        mhh[3] = (uint8_t)cm->hash;
        memcpy(mhh + 4, ch1_h, (size_t)cm->hash);
        tls_hash_init(th_sel, cm->hash);
        tls_hash_update(th_sel, mhh, 4 + (size_t)cm->hash);
        tls_hash_update(th_sel, hraw, hlen);

        if (sh.ks_group == 0x0017) {
            tls_p256_keygen(p_priv, p_pub);
            ks_group = 0x0017;
            ks_pub = p_pub;
            ks_pub_len = 65;
            ks_priv = p_priv;
        } else if (sh.ks_group != 0 && sh.ks_group != 0x001D) {
            free(cookie);
            set_err(err, err_cap, "unsupported HRR group 0x%04x", sh.ks_group);
            goto fail;
        }

        if (sh.sess_echoed) {
            uint8_t ccs[1] = {1};

            if (rec_send(c, TLS_REC_CCS, ccs, 1, err, err_cap) != 0) {
                free(cookie);
                goto fail;
            }

            sent_ccs = 1;
        }

        ch_len = build_client_hello(ch_buf, sizeof ch_buf, host, client_rnd, sess_id, allow_tls12,
                                    alpn, ks_group, ks_pub, ks_pub_len, cookie, cookie_len);
        free(cookie);

        if (ch_len == 0) {
            set_err(err, err_cap, "failed to build ClientHello2");
            goto fail;
        }

        tls_hash_update(th_sel, ch_buf, ch_len);

        if (hs_send_msg(c, ch_buf, ch_len, err, err_cap) != 0) {
            goto fail;
        }

        if (hs_read_msg(c, &htype, &hraw, &hlen, err, err_cap) != 0) {
            goto fail;
        }

        if (htype != TLS_HS_SERVER_HELLO) {
            set_err(err, err_cap, "expected ServerHello after HRR");
            goto fail;
        }

        if (parse_server_hello(hraw, hlen, sess_id, &sh, err, err_cap) != 0) {
            goto fail;
        }

        if (sh.is_hrr) {
            set_err(err, err_cap, "unexpected second HelloRetryRequest");
            goto fail;
        }

        tls_hash_update(th_sel, hraw, hlen);
    } else {
        cm = lookup_cipher(sh.cipher);
        if (!cm) {
            set_err(err, err_cap, "unsupported cipher suite 0x%04x", sh.cipher);
            goto fail;
        }

        th_sel = (cm->hash == TLS_HASH_SHA384) ? &th384 : &th256;
        tls_hash_update(th_sel, hraw, hlen);
    }

    if (sh.cookie) {
        free(sh.cookie);
        sh.cookie = NULL;
    }

    cm = lookup_cipher(sh.cipher);
    if (!cm) {
        set_err(err, err_cap, "unsupported cipher suite 0x%04x", sh.cipher);
        goto fail;
    }

    info->cipher_suite = cm->id;
    snprintf(info->cipher_name, sizeof info->cipher_name, "%s", cm->name);

    if (sh.ext_ver == TLS_VER_1_3) {
        if (!cm->is_tls13) {
            set_err(err, err_cap, "TLS 1.3 server chose non-TLS-1.3 cipher");
            goto fail;
        }

        info->version = TLS_VER_1_3;

        if (run_tls13_handshake(c, host, cfg, cm, &sh, sent_ccs, th_sel, ks_priv, info, err,
                                err_cap) != 0) {
            goto fail;
        }
    } else if (allow_tls12 && sh.legacy_ver == TLS_VER_1_2 && !cm->is_tls13) {
        info->version = TLS_VER_1_2;

        if (run_tls12_handshake(c, host, cfg, cm, client_rnd, &sh, th_sel, info, err, err_cap) !=
            0) {
            goto fail;
        }
    } else {
        set_err(err, err_cap, "unsupported TLS version (legacy=0x%04x ext=0x%04x)", sh.legacy_ver,
                sh.ext_ver);
        goto fail;
    }

    tls_memzero(x_priv, sizeof x_priv);
    tls_memzero(p_priv, sizeof p_priv);
    return c;
fail:
    if (sh.cookie) {
        free(sh.cookie);
    }

    tls_memzero(x_priv, sizeof x_priv);
    tls_memzero(p_priv, sizeof p_priv);
    tls_close(c);
    return NULL;
}

static int handle_post_handshake(TlsConn *c, const uint8_t *data, size_t len, char *err, size_t cap)
{
    if (hs_buf_append(c, data, len, err, cap) != 0) {
        return -1;
    }

    while (c->hs_len - c->hs_pos >= 4) {
        uint8_t mtype = c->hs_buf[c->hs_pos];
        uint32_t mlen = rd24(c->hs_buf + c->hs_pos + 1);
        const uint8_t *body;

        if (mlen > TLS_MAX_HS_MSG) {
            set_err(err, cap, "post-handshake message too large");
            return -1;
        }

        if (c->hs_len - c->hs_pos < 4 + mlen) {
            break;
        }

        body = c->hs_buf + c->hs_pos + 4;
        c->hs_pos += 4 + mlen;

        if (mtype == TLS_HS_KEY_UPDATE && mlen == 1) {
            size_t hs = (size_t)c->hash_alg;
            uint8_t ns[64];
            tls_hkdf_expand_label(c->hash_alg, c->s_app_secret, hs, "traffic upd", NULL, 0, ns, hs);
            memcpy(c->s_app_secret, ns, hs);
            tls_hkdf_expand_label(c->hash_alg, c->s_app_secret, hs, "key", NULL, 0, c->rd.key,
                                  c->rd.key_len);
            tls_hkdf_expand_label(c->hash_alg, c->s_app_secret, hs, "iv", NULL, 0, c->rd.iv, 12);
            c->rd.seq = 0;

            if (body[0] == 1) {
                uint8_t ku[5] = {TLS_HS_KEY_UPDATE, 0, 0, 1, 0};

                if (rec_send(c, TLS_REC_HANDSHAKE, ku, 5, err, cap) != 0) {
                    return -1;
                }

                tls_hkdf_expand_label(c->hash_alg, c->c_app_secret, hs, "traffic upd", NULL, 0, ns,
                                      hs);
                memcpy(c->c_app_secret, ns, hs);
                tls_hkdf_expand_label(c->hash_alg, c->c_app_secret, hs, "key", NULL, 0, c->wr.key,
                                      c->wr.key_len);
                tls_hkdf_expand_label(c->hash_alg, c->c_app_secret, hs, "iv", NULL, 0, c->wr.iv,
                                      12);
                c->wr.seq = 0;
            }

            tls_memzero(ns, sizeof ns);
        }
    }
    return 0;
}

int tls_read(TlsConn *c, void *buf, int len, char *err, size_t err_cap)
{
    if (!c || len <= 0) {
        return 0;
    }

    if (c->app_pos < c->app_len) {
        size_t take = c->app_len - c->app_pos;
        if (take > (size_t)len) {
            take = (size_t)len;
        }

        memcpy(buf, c->app_buf + c->app_pos, take);
        c->app_pos += take;
        return (int)take;
    }

    if (c->eof) {
        return 0;
    }

    for (;;) {
        uint8_t rtype, *rdata;
        size_t rlen;

        int r = rec_recv(c, &rtype, &rdata, &rlen, 1, err, err_cap);
        if (r == 0) {
            c->eof = 1;
            return 0;
        }

        if (r < 0) {
            return -1;
        }

        if (rtype == TLS_REC_APPDATA) {
            if (rlen == 0) {
                continue;
            }

            if (rlen <= (size_t)len) {
                memcpy(buf, rdata, rlen);
                return (int)rlen;
            }

            memcpy(buf, rdata, (size_t)len);
            memcpy(c->app_buf, rdata + len, rlen - (size_t)len);
            c->app_pos = 0;
            c->app_len = rlen - (size_t)len;
            return len;
        } else if (rtype == TLS_REC_ALERT) {
            if (rlen >= 2 && rdata[1] == TLS1_ALERT_CLOSE_NOTIFY) {
                c->eof = 1;
                return 0;
            }

            if (rlen >= 2 && rdata[0] == TLS1_ALERT_WARNING) {
                continue;
            }

            set_err(err, err_cap, "TLS alert: %s (%u)", rlen >= 2 ? alert_name(rdata[1]) : "alert",
                    rlen >= 2 ? rdata[1] : 0);
            return -1;
        } else if (rtype == TLS_REC_HANDSHAKE && c->is_tls13) {
            if (handle_post_handshake(c, rdata, rlen, err, err_cap) != 0) {
                return -1;
            }
        } else if (rtype == TLS_REC_CCS && c->is_tls13) {
            continue;
        } else {
            set_err(err, err_cap, "unexpected TLS record type %u", rtype);
            return -1;
        }
    }
}

int tls_write(TlsConn *c, const void *buf, int len, char *err, size_t err_cap)
{
    const uint8_t *p = (const uint8_t *)buf;
    int left = len;

    if (!c || len < 0) {
        return -1;
    }

    while (left > 0) {
        size_t chunk = (size_t)left > TLS_MAX_PT ? TLS_MAX_PT : (size_t)left;
        if (rec_send(c, TLS_REC_APPDATA, p, chunk, err, err_cap) != 0) {
            return -1;
        }

        p += chunk;
        left -= (int)chunk;
    }
    return len;
}

void tls_set_cancel(TlsConn *c, int (*is_canceled)(void *ctx), void *cancel_ctx)
{
    c->is_canceled = is_canceled;
    c->cancel_ctx = cancel_ctx;
}

int tls_pending(const TlsConn *c) { return (int)(c->app_len - c->app_pos); }

void tls_close(TlsConn *c)
{
    if (!c) {
        return;
    }

    if (c->wr.active) {
        uint8_t alert[2] = {TLS1_ALERT_WARNING, TLS1_ALERT_CLOSE_NOTIFY};
        char dummy[32];
        c->timeout_ms = 500;
        (void)rec_send(c, TLS_REC_ALERT, alert, 2, dummy, sizeof dummy);
    }

    free(c->hs_buf);
    tls_memzero(c, sizeof *c);
    free(c);
}

int tls_selftest(char *err, size_t err_cap)
{
    if (tls_crypto_selftest(err, err_cap) != 0) {
        return -1;
    }

    if (!dns_match("example.com", "example.com") || !dns_match("Example.COM", "example.com") ||
        !dns_match("*.example.com", "www.example.com") ||
        !dns_match("*.example.com", "API.EXAMPLE.COM") ||
        dns_match("*.example.com", "example.com") ||
        dns_match("*.example.com", "a.b.example.com") || dns_match("*.com", "example.com") ||
        dns_match("w*.example.com", "www.example.com") ||
        dns_match("example.com", "evil-example.com")) {
        set_err(err, err_cap, "X.509 hostname matching selftest failed");
        return -1;
    }

    return 0;
}
