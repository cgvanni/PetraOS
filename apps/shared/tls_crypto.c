/* tls_crypto.c - self-contained cryptographic primitives for PetraOS TLS.
 *
 * Implements ChaCha20 DRBG, SHA-256/384/512, HMAC, HKDF, TLS 1.2 PRF,
 * AES-128/256-GCM, ChaCha20-Poly1305, X25519, NIST P-256 ECDH & ECDSA,
 * and RSA PKCS#1 v1.5 / PSS verification (up to 4096-bit moduli).
 */
#define _CRT_SECURE_NO_WARNINGS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include "tls_crypto.h"

/* ------------------------------------------------------------------ Utilities */

static uint32_t load32_be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void store32_be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static uint32_t load32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void store32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static uint64_t load64_be(const uint8_t *p)
{
    return ((uint64_t)load32_be(p) << 32) | load32_be(p + 4);
}
static void store64_be(uint8_t *p, uint64_t v)
{
    store32_be(p, (uint32_t)(v >> 32));
    store32_be(p + 4, (uint32_t)v);
}
static void store64_le(uint8_t *p, uint64_t v)
{
    store32_le(p, (uint32_t)v);
    store32_le(p + 4, (uint32_t)(v >> 32));
}

int tls_ct_memeq(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

void tls_memzero(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) {
        *v++ = 0;
    }
}

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define ROL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define ROR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

/* ------------------------------------------------------------------ SHA-256 */

static const uint32_t K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

static void sha256_block(TlsSha256 *s, const uint8_t p[64])
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    int i;
    for (i = 0; i < 16; i++) {
        w[i] = load32_be(p + 4 * i);
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0];
    b = s->h[1];
    c = s->h[2];
    d = s->h[3];
    e = s->h[4];
    f = s->h[5];
    g = s->h[6];
    h = s->h[7];
    for (i = 0; i < 64; i++) {
        uint32_t t1 =
            h + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

void tls_sha256_init(TlsSha256 *s)
{
    static const uint32_t iv[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->n = 0;
}

void tls_sha256_update(TlsSha256 *s, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    s->len += (uint64_t)n;

    if (s->n) {
        size_t take = 64 - s->n;
        if (take > n) {
            take = n;
        }

        memcpy(s->buf + s->n, p, take);
        s->n += take;
        p += take;
        n -= take;

        if (s->n == 64) {
            sha256_block(s, s->buf);
            s->n = 0;
        }
    }

    while (n >= 64) {
        sha256_block(s, p);
        p += 64;
        n -= 64;
    }

    if (n) {
        memcpy(s->buf, p, n);
        s->n = n;
    }
}

void tls_sha256_final(TlsSha256 *s, uint8_t out[32])
{
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80, z = 0, lenb[8];
    int i;
    tls_sha256_update(s, &pad, 1);
    while (s->n != 56) {
        tls_sha256_update(s, &z, 1);
    }
    store64_be(lenb, bits);
    tls_sha256_update(s, lenb, 8);
    for (i = 0; i < 8; i++) {
        store32_be(out + 4 * i, s->h[i]);
    }
}

void tls_sha256(const void *data, size_t n, uint8_t out[32])
{
    TlsSha256 s;
    tls_sha256_init(&s);
    tls_sha256_update(&s, data, n);
    tls_sha256_final(&s, out);
}

/* ------------------------------------------------------------------ SHA-384 / SHA-512 */

static const uint64_t K512[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};

static void sha512_block(TlsSha512 *s, const uint8_t p[128])
{
    uint64_t w[80], a, b, c, d, e, f, g, h;
    int i;
    for (i = 0; i < 16; i++) {
        w[i] = load64_be(p + 8 * i);
    }
    for (i = 16; i < 80; i++) {
        uint64_t s0 = ROR64(w[i - 15], 1) ^ ROR64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ROR64(w[i - 2], 19) ^ ROR64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0];
    b = s->h[1];
    c = s->h[2];
    d = s->h[3];
    e = s->h[4];
    f = s->h[5];
    g = s->h[6];
    h = s->h[7];
    for (i = 0; i < 80; i++) {
        uint64_t t1 = h + (ROR64(e, 14) ^ ROR64(e, 18) ^ ROR64(e, 41)) + ((e & f) ^ (~e & g)) +
                      K512[i] + w[i];
        uint64_t t2 = (ROR64(a, 28) ^ ROR64(a, 34) ^ ROR64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

void tls_sha384_init(TlsSha512 *s)
{
    static const uint64_t iv[8] = {
        0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
        0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL};
    memcpy(s->h, iv, sizeof iv);
    s->len_lo = s->len_hi = 0;
    s->n = 0;
    s->is384 = 1;
}

void tls_sha512_init(TlsSha512 *s)
{
    static const uint64_t iv[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    memcpy(s->h, iv, sizeof iv);
    s->len_lo = s->len_hi = 0;
    s->n = 0;
    s->is384 = 0;
}

static void sha512_update_core(TlsSha512 *s, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t old_lo = s->len_lo;
    s->len_lo += (uint64_t)n;

    if (s->len_lo < old_lo) {
        s->len_hi++;
    }

    if (s->n) {
        size_t take = 128 - s->n;
        if (take > n) {
            take = n;
        }

        memcpy(s->buf + s->n, p, take);
        s->n += take;
        p += take;
        n -= take;

        if (s->n == 128) {
            sha512_block(s, s->buf);
            s->n = 0;
        }
    }

    while (n >= 128) {
        sha512_block(s, p);
        p += 128;
        n -= 128;
    }

    if (n) {
        memcpy(s->buf, p, n);
        s->n = n;
    }
}

static void sha512_final_core(TlsSha512 *s, uint8_t *out, int words)
{
    uint64_t bits_lo = s->len_lo << 3, bits_hi = (s->len_hi << 3) | (s->len_lo >> 61);
    uint8_t pad = 0x80, z = 0, lenb[16];
    int i;
    sha512_update_core(s, &pad, 1);
    while (s->n != 112) {
        sha512_update_core(s, &z, 1);
    }
    store64_be(lenb, bits_hi);
    store64_be(lenb + 8, bits_lo);
    sha512_update_core(s, lenb, 16);
    for (i = 0; i < words; i++) {
        store64_be(out + 8 * i, s->h[i]);
    }
}

void tls_sha384_update(TlsSha512 *s, const void *d, size_t n) { sha512_update_core(s, d, n); }
void tls_sha512_update(TlsSha512 *s, const void *d, size_t n) { sha512_update_core(s, d, n); }
void tls_sha384_final(TlsSha512 *s, uint8_t out[48]) { sha512_final_core(s, out, 6); }
void tls_sha512_final(TlsSha512 *s, uint8_t out[64]) { sha512_final_core(s, out, 8); }
void tls_sha384(const void *d, size_t n, uint8_t out[48])
{
    TlsSha512 s;
    tls_sha384_init(&s);
    sha512_update_core(&s, d, n);
    sha512_final_core(&s, out, 6);
}
void tls_sha512(const void *d, size_t n, uint8_t out[64])
{
    TlsSha512 s;
    tls_sha512_init(&s);
    sha512_update_core(&s, d, n);
    sha512_final_core(&s, out, 8);
}

void tls_hash_init(TlsHashCtx *ctx, TlsHashAlg alg)
{
    ctx->alg = alg;

    if (alg == TLS_HASH_SHA256) {
        tls_sha256_init(&ctx->u.s256);
    } else if (alg == TLS_HASH_SHA384) {
        tls_sha384_init(&ctx->u.s512);
    } else {
        tls_sha512_init(&ctx->u.s512);
    }
}
void tls_hash_update(TlsHashCtx *ctx, const void *d, size_t n)
{
    if (ctx->alg == TLS_HASH_SHA256) {
        tls_sha256_update(&ctx->u.s256, d, n);
    } else {
        sha512_update_core(&ctx->u.s512, d, n);
    }
}
void tls_hash_final(TlsHashCtx *ctx, uint8_t *out)
{
    if (ctx->alg == TLS_HASH_SHA256) {
        tls_sha256_final(&ctx->u.s256, out);
    } else if (ctx->alg == TLS_HASH_SHA384) {
        tls_sha384_final(&ctx->u.s512, out);
    } else {
        tls_sha512_final(&ctx->u.s512, out);
    }
}
void tls_hash_snapshot(const TlsHashCtx *ctx, uint8_t *out)
{
    TlsHashCtx c = *ctx;
    tls_hash_final(&c, out);
}
void tls_hash_oneshot(TlsHashAlg alg, const void *d, size_t n, uint8_t *out)
{
    TlsHashCtx c;
    tls_hash_init(&c, alg);
    tls_hash_update(&c, d, n);
    tls_hash_final(&c, out);
}

/* ------------------------------------------------------------------ HMAC / HKDF / PRF */

void tls_hmac(TlsHashAlg alg, const uint8_t *key, size_t key_len, const uint8_t *data,
              size_t data_len, uint8_t *out)
{
    size_t bs = (alg == TLS_HASH_SHA256) ? 64u : 128u, hs = (size_t)alg, i;
    uint8_t kbuf[128], pad[128], inner[64];
    TlsHashCtx ctx;
    memset(kbuf, 0, sizeof kbuf);

    if (key_len > bs) {
        tls_hash_oneshot(alg, key, key_len, kbuf);
    } else if (key_len > 0) {
        memcpy(kbuf, key, key_len);
    }

    for (i = 0; i < bs; i++) {
        pad[i] = (uint8_t)(kbuf[i] ^ 0x36u);
    }
    tls_hash_init(&ctx, alg);
    tls_hash_update(&ctx, pad, bs);

    if (data_len) {
        tls_hash_update(&ctx, data, data_len);
    }

    tls_hash_final(&ctx, inner);

    for (i = 0; i < bs; i++) {
        pad[i] = (uint8_t)(kbuf[i] ^ 0x5cu);
    }
    tls_hash_init(&ctx, alg);
    tls_hash_update(&ctx, pad, bs);
    tls_hash_update(&ctx, inner, hs);
    tls_hash_final(&ctx, out);
    tls_memzero(kbuf, sizeof kbuf);
    tls_memzero(pad, sizeof pad);
    tls_memzero(inner, sizeof inner);
}

void tls_hkdf_extract(TlsHashAlg alg, const uint8_t *salt, size_t salt_len, const uint8_t *ikm,
                      size_t ikm_len, uint8_t *prk)
{
    static const uint8_t zeros[64] = {0};

    if (!salt || salt_len == 0) {
        salt = zeros;
        salt_len = (size_t)alg;
    }

    tls_hmac(alg, salt, salt_len, ikm, ikm_len, prk);
}

void tls_hkdf_expand(TlsHashAlg alg, const uint8_t *prk, size_t prk_len, const uint8_t *info,
                     size_t info_len, uint8_t *okm, size_t okm_len)
{
    size_t hs = (size_t)alg, done = 0;
    uint8_t prev[64], buf[512], ctr = 1;
    while (done < okm_len) {
        size_t pos = 0, take;

        if (ctr > 1) {
            memcpy(buf, prev, hs);
            pos = hs;
        }

        if (info_len > 0) {
            size_t il = info_len;
            if (pos + il + 1 > sizeof buf) {
                il = sizeof buf - pos - 1;
            }

            memcpy(buf + pos, info, il);
            pos += il;
        }

        buf[pos++] = ctr++;
        tls_hmac(alg, prk, prk_len, buf, pos, prev);

        take = okm_len - done;
        if (take > hs) {
            take = hs;
        }

        memcpy(okm + done, prev, take);
        done += take;
    }
    tls_memzero(prev, sizeof prev);
    tls_memzero(buf, sizeof buf);
}

void tls_hkdf_expand_label(TlsHashAlg alg, const uint8_t *secret, size_t secret_len,
                           const char *label, const uint8_t *ctx, size_t ctx_len, uint8_t *out,
                           size_t out_len)
{
    uint8_t info[384];

    size_t llen = strlen(label), pos = 0;
    if (llen > 240) {
        llen = 240;
    }

    if (ctx_len > 64) {
        ctx_len = 64;
    }

    info[pos++] = (uint8_t)(out_len >> 8);
    info[pos++] = (uint8_t)(out_len & 0xffu);
    info[pos++] = (uint8_t)(6 + llen);
    memcpy(info + pos, "tls13 ", 6);
    pos += 6;
    memcpy(info + pos, label, llen);
    pos += llen;
    info[pos++] = (uint8_t)ctx_len;

    if (ctx_len) {
        memcpy(info + pos, ctx, ctx_len);
        pos += ctx_len;
    }

    tls_hkdf_expand(alg, secret, secret_len, info, pos, out, out_len);
    tls_memzero(info, sizeof info);
}

void tls_prf(TlsHashAlg alg, const uint8_t *secret, size_t secret_len, const char *label,
             const uint8_t *seed, size_t seed_len, uint8_t *out, size_t out_len)
{
    size_t hs = (size_t)alg, llen = strlen(label), lseed_len, done = 0;
    uint8_t lseed[256], a[64], inbuf[320], dg[64];

    if (llen + seed_len > sizeof lseed) {
        return;
    }

    memcpy(lseed, label, llen);

    if (seed_len) {
        memcpy(lseed + llen, seed, seed_len);
    }

    lseed_len = llen + seed_len;
    tls_hmac(alg, secret, secret_len, lseed, lseed_len, a);
    while (done < out_len) {
        size_t take;
        memcpy(inbuf, a, hs);
        memcpy(inbuf + hs, lseed, lseed_len);
        tls_hmac(alg, secret, secret_len, inbuf, hs + lseed_len, dg);

        take = out_len - done;
        if (take > hs) {
            take = hs;
        }

        memcpy(out + done, dg, take);
        done += take;

        if (done < out_len) {
            tls_hmac(alg, secret, secret_len, a, hs, a);
        }
    }
    tls_memzero(a, sizeof a);
    tls_memzero(inbuf, sizeof inbuf);
    tls_memzero(dg, sizeof dg);
}

/* ------------------------------------------------------------------ ChaCha20 & CSPRNG */

#define CHACHA_QR(a, b, c, d) \
    do {                      \
        (a) += (b);           \
        (d) ^= (a);           \
        (d) = ROL32((d), 16); \
        (c) += (d);           \
        (b) ^= (c);           \
        (b) = ROL32((b), 12); \
        (a) += (b);           \
        (d) ^= (a);           \
        (d) = ROL32((d), 8);  \
        (c) += (d);           \
        (b) ^= (c);           \
        (b) = ROL32((b), 7);  \
    } while (0)

static void chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                           uint8_t out[64])
{
    uint32_t st[16], x[16];
    int i;
    st[0] = 0x61707865u;
    st[1] = 0x3320646eu;
    st[2] = 0x79622d32u;
    st[3] = 0x6b206574u;
    for (i = 0; i < 8; i++) {
        st[4 + i] = load32_le(key + 4 * i);
    }
    st[12] = counter;
    st[13] = load32_le(nonce);
    st[14] = load32_le(nonce + 4);
    st[15] = load32_le(nonce + 8);
    memcpy(x, st, sizeof st);
    for (i = 0; i < 10; i++) {
        CHACHA_QR(x[0], x[4], x[8], x[12]);
        CHACHA_QR(x[1], x[5], x[9], x[13]);
        CHACHA_QR(x[2], x[6], x[10], x[14]);
        CHACHA_QR(x[3], x[7], x[11], x[15]);
        CHACHA_QR(x[0], x[5], x[10], x[15]);
        CHACHA_QR(x[1], x[6], x[11], x[12]);
        CHACHA_QR(x[2], x[7], x[8], x[13]);
        CHACHA_QR(x[3], x[4], x[9], x[14]);
    }
    for (i = 0; i < 16; i++) {
        store32_le(out + 4 * i, x[i] + st[i]);
    }
}

static void chacha20_xor(const uint8_t key[32], uint32_t ctr, const uint8_t nonce[12],
                         const uint8_t *in, uint8_t *out, size_t len)
{
    uint8_t ks[64];
    size_t i;
    while (len > 0) {
        size_t take = len < 64 ? len : 64;
        chacha20_block(key, ctr++, nonce, ks);
        for (i = 0; i < take; i++) {
            out[i] = (uint8_t)(in[i] ^ ks[i]);
        }
        in += take;
        out += take;
        len -= take;
    }
    tls_memzero(ks, sizeof ks);
}

static struct {
    int seeded;
    uint8_t key[32], nonce[12];
    uint64_t calls;
} g_drbg;

static void drbg_seed(void)
{
    uint8_t sys_rnd[32] = {0}, mix[64];
    LARGE_INTEGER qpc;
    ULONGLONG ticks = GetTickCount64();
    DWORD pid = GetCurrentProcessId(), tid = GetCurrentThreadId();
    TlsSha256 sha;
    (void)BCryptGenRandom(NULL, sys_rnd, (ULONG)sizeof sys_rnd, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    QueryPerformanceCounter(&qpc);
    tls_sha256_init(&sha);
    tls_sha256_update(&sha, sys_rnd, sizeof sys_rnd);
    tls_sha256_update(&sha, &qpc.QuadPart, sizeof qpc.QuadPart);
    tls_sha256_update(&sha, &ticks, sizeof ticks);
    tls_sha256_update(&sha, &pid, sizeof pid);
    tls_sha256_update(&sha, &tid, sizeof tid);
    tls_sha256_update(&sha, &g_drbg.calls, sizeof g_drbg.calls);

    if (g_drbg.seeded) {
        tls_sha256_update(&sha, g_drbg.key, 32);
    }

    tls_sha256_final(&sha, mix);
    tls_sha256(mix, 32, mix + 32);
    memcpy(g_drbg.key, mix, 32);
    memcpy(g_drbg.nonce, mix + 32, 12);
    g_drbg.seeded = 1;
    tls_memzero(sys_rnd, sizeof sys_rnd);
    tls_memzero(mix, sizeof mix);
}

void tls_random_bytes(uint8_t *out, size_t n)
{
    uint8_t blk[64];
    uint32_t ctr = 1;

    if (!g_drbg.seeded || (g_drbg.calls & 0xffu) == 0) {
        drbg_seed();
    }

    g_drbg.calls++;
    store64_le(g_drbg.nonce, load64_be(g_drbg.nonce) ^ g_drbg.calls);
    chacha20_block(g_drbg.key, 0, g_drbg.nonce, blk);
    while (n > 0) {
        size_t take = n < 64 ? n : 64;
        uint8_t ks[64];
        chacha20_block(g_drbg.key, ctr++, g_drbg.nonce, ks);
        memcpy(out, ks, take);
        out += take;
        n -= take;
        tls_memzero(ks, sizeof ks);
    }
    memcpy(g_drbg.key, blk, 32);
    memcpy(g_drbg.nonce, blk + 32, 12);
    tls_memzero(blk, sizeof blk);
}

/* ------------------------------------------------------------------ Poly1305 & ChaCha20-Poly1305
 */

typedef struct Poly1305 {
    uint32_t r[5], h[5], pad[4];
    uint8_t buf[16];
    size_t left;
} Poly1305;

static void poly1305_init(Poly1305 *st, const uint8_t k[32])
{
    st->r[0] = (load32_le(k + 0)) & 0x3ffffffu;
    st->r[1] = (load32_le(k + 3) >> 2) & 0x3ffff03u;
    st->r[2] = (load32_le(k + 6) >> 4) & 0x3ffc0ffu;
    st->r[3] = (load32_le(k + 9) >> 6) & 0x3f03fffu;
    st->r[4] = (load32_le(k + 12) >> 8) & 0x00fffffu;
    memset(st->h, 0, sizeof st->h);
    st->pad[0] = load32_le(k + 16);
    st->pad[1] = load32_le(k + 20);
    st->pad[2] = load32_le(k + 24);
    st->pad[3] = load32_le(k + 28);
    st->left = 0;
}

static void poly1305_block(Poly1305 *st, const uint8_t m[16], int fin)
{
    uint32_t hb = fin ? 0u : (1u << 24), c;
    uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
    uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
    uint64_t d0, d1, d2, d3, d4;
    h0 += (load32_le(m + 0)) & 0x3ffffffu;
    h1 += (load32_le(m + 3) >> 2) & 0x3ffffffu;
    h2 += (load32_le(m + 6) >> 4) & 0x3ffffffu;
    h3 += (load32_le(m + 9) >> 6) & 0x3ffffffu;
    h4 += (load32_le(m + 12) >> 8) | hb;
    d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 +
         (uint64_t)h4 * s1;
    d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 +
         (uint64_t)h4 * s2;
    d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 +
         (uint64_t)h4 * s3;
    d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 +
         (uint64_t)h4 * s4;
    d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 +
         (uint64_t)h4 * r0;
    c = (uint32_t)(d0 >> 26);
    h0 = (uint32_t)d0 & 0x3ffffffu;
    d1 += c;
    c = (uint32_t)(d1 >> 26);
    h1 = (uint32_t)d1 & 0x3ffffffu;
    d2 += c;
    c = (uint32_t)(d2 >> 26);
    h2 = (uint32_t)d2 & 0x3ffffffu;
    d3 += c;
    c = (uint32_t)(d3 >> 26);
    h3 = (uint32_t)d3 & 0x3ffffffu;
    d4 += c;
    c = (uint32_t)(d4 >> 26);
    h4 = (uint32_t)d4 & 0x3ffffffu;
    h0 += c * 5;
    c = h0 >> 26;
    h0 &= 0x3ffffffu;
    h1 += c;
    st->h[0] = h0;
    st->h[1] = h1;
    st->h[2] = h2;
    st->h[3] = h3;
    st->h[4] = h4;
}

static void poly1305_update(Poly1305 *st, const uint8_t *m, size_t n)
{
    if (st->left) {
        size_t w = 16 - st->left;
        if (w > n) {
            w = n;
        }

        memcpy(st->buf + st->left, m, w);
        st->left += w;
        m += w;
        n -= w;

        if (st->left == 16) {
            poly1305_block(st, st->buf, 0);
            st->left = 0;
        }
    }

    while (n >= 16) {
        poly1305_block(st, m, 0);
        m += 16;
        n -= 16;
    }

    if (n) {
        memcpy(st->buf, m, n);
        st->left = n;
    }
}

static void poly1305_final(Poly1305 *st, uint8_t mac[16])
{
    uint32_t h0, h1, h2, h3, h4, c, g0, g1, g2, g3, g4, mask;
    uint64_t f;

    if (st->left) {
        size_t i = st->left;
        st->buf[i++] = 1;
        while (i < 16) {
            st->buf[i++] = 0;
        }
        poly1305_block(st, st->buf, 1);
    }

    h0 = st->h[0];
    h1 = st->h[1];
    h2 = st->h[2];
    h3 = st->h[3];
    h4 = st->h[4];
    c = h1 >> 26;
    h1 &= 0x3ffffffu;
    h2 += c;
    c = h2 >> 26;
    h2 &= 0x3ffffffu;
    h3 += c;
    c = h3 >> 26;
    h3 &= 0x3ffffffu;
    h4 += c;
    c = h4 >> 26;
    h4 &= 0x3ffffffu;
    h0 += c * 5;
    c = h0 >> 26;
    h0 &= 0x3ffffffu;
    h1 += c;
    g0 = h0 + 5;
    c = g0 >> 26;
    g0 &= 0x3ffffffu;
    g1 = h1 + c;
    c = g1 >> 26;
    g1 &= 0x3ffffffu;
    g2 = h2 + c;
    c = g2 >> 26;
    g2 &= 0x3ffffffu;
    g3 = h3 + c;
    c = g3 >> 26;
    g3 &= 0x3ffffffu;
    g4 = h4 + c - (1u << 26);
    mask = (g4 >> 31) - 1u;
    g0 &= mask;
    g1 &= mask;
    g2 &= mask;
    g3 &= mask;
    g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;
    h0 = (h0) | (h1 << 26);
    h1 = (h1 >> 6) | (h2 << 20);
    h2 = (h2 >> 12) | (h3 << 14);
    h3 = (h3 >> 18) | (h4 << 8);
    f = (uint64_t)h0 + st->pad[0];
    h0 = (uint32_t)f;
    f = (uint64_t)h1 + st->pad[1] + (f >> 32);
    h1 = (uint32_t)f;
    f = (uint64_t)h2 + st->pad[2] + (f >> 32);
    h2 = (uint32_t)f;
    f = (uint64_t)h3 + st->pad[3] + (f >> 32);
    h3 = (uint32_t)f;
    store32_le(mac, h0);
    store32_le(mac + 4, h1);
    store32_le(mac + 8, h2);
    store32_le(mac + 12, h3);
    tls_memzero(st, sizeof *st);
}

static void chacha_poly_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                            size_t aad_len, const uint8_t *ct, size_t ct_len, uint8_t tag[16])
{
    static const uint8_t z[16] = {0};
    uint8_t otk[64], lens[16];
    Poly1305 p;
    chacha20_block(key, 0, nonce, otk);
    poly1305_init(&p, otk);

    if (aad_len) {
        poly1305_update(&p, aad, aad_len);

        if (aad_len & 15u) {
            poly1305_update(&p, z, 16u - (aad_len & 15u));
        }
    }

    if (ct_len) {
        poly1305_update(&p, ct, ct_len);

        if (ct_len & 15u) {
            poly1305_update(&p, z, 16u - (ct_len & 15u));
        }
    }

    store64_le(lens, (uint64_t)aad_len);
    store64_le(lens + 8, (uint64_t)ct_len);
    poly1305_update(&p, lens, 16);
    poly1305_final(&p, tag);
    tls_memzero(otk, sizeof otk);
}

void tls_chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12],
                                   const uint8_t *aad, size_t aad_len, const uint8_t *pt,
                                   size_t pt_len, uint8_t *ct, uint8_t tag[16])
{
    if (pt_len) {
        chacha20_xor(key, 1, nonce, pt, ct, pt_len);
    }

    chacha_poly_tag(key, nonce, aad, aad_len, ct, pt_len, tag);
}

int tls_chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12],
                                  const uint8_t *aad, size_t aad_len, const uint8_t *ct,
                                  size_t ct_len, const uint8_t tag[16], uint8_t *pt)
{
    uint8_t calc[16];
    chacha_poly_tag(key, nonce, aad, aad_len, ct, ct_len, calc);

    if (!tls_ct_memeq(calc, tag, 16)) {
        if (pt && ct_len) {
            tls_memzero(pt, ct_len);
        }

        return -1;
    }

    if (ct_len) {
        chacha20_xor(key, 1, nonce, ct, pt, ct_len);
    }

    return 0;
}

/* ------------------------------------------------------------------ AES-128/256 & GCM */

static const uint8_t AES_SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};
static const uint8_t AES_RCON[10] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};

typedef struct AesKey {
    uint32_t rk[60];
    int nr;
} AesKey;

static uint32_t aes_subword(uint32_t w)
{
    return ((uint32_t)AES_SBOX[(w >> 24) & 0xffu] << 24) |
           ((uint32_t)AES_SBOX[(w >> 16) & 0xffu] << 16) |
           ((uint32_t)AES_SBOX[(w >> 8) & 0xffu] << 8) | (uint32_t)AES_SBOX[w & 0xffu];
}

static void aes_init(AesKey *ak, const uint8_t *key, size_t key_len)
{
    int nk = (key_len == 32) ? 8 : 4, nr = (key_len == 32) ? 14 : 10, i;
    ak->nr = nr;
    for (i = 0; i < nk; i++) {
        ak->rk[i] = load32_be(key + 4 * i);
    }
    for (i = nk; i < 4 * (nr + 1); i++) {
        uint32_t t = ak->rk[i - 1];

        if (i % nk == 0) {
            t = aes_subword(ROL32(t, 8)) ^ ((uint32_t)AES_RCON[i / nk - 1] << 24);
        } else if (nk > 6 && (i % nk) == 4) {
            t = aes_subword(t);
        }

        ak->rk[i] = ak->rk[i - nk] ^ t;
    }
}

static uint8_t aes_xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0)); }

static void aes_encrypt_block(const AesKey *ak, const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16], t[16];
    int r, i;
    for (i = 0; i < 4; i++) {
        uint32_t k = ak->rk[i];
        s[4 * i] = (uint8_t)(in[4 * i] ^ (k >> 24));
        s[4 * i + 1] = (uint8_t)(in[4 * i + 1] ^ (k >> 16));
        s[4 * i + 2] = (uint8_t)(in[4 * i + 2] ^ (k >> 8));
        s[4 * i + 3] = (uint8_t)(in[4 * i + 3] ^ k);
    }
    for (r = 1; r <= ak->nr; r++) {
        t[0] = AES_SBOX[s[0]];
        t[1] = AES_SBOX[s[5]];
        t[2] = AES_SBOX[s[10]];
        t[3] = AES_SBOX[s[15]];
        t[4] = AES_SBOX[s[4]];
        t[5] = AES_SBOX[s[9]];
        t[6] = AES_SBOX[s[14]];
        t[7] = AES_SBOX[s[3]];
        t[8] = AES_SBOX[s[8]];
        t[9] = AES_SBOX[s[13]];
        t[10] = AES_SBOX[s[2]];
        t[11] = AES_SBOX[s[7]];
        t[12] = AES_SBOX[s[12]];
        t[13] = AES_SBOX[s[1]];
        t[14] = AES_SBOX[s[6]];
        t[15] = AES_SBOX[s[11]];

        if (r < ak->nr) {
            for (i = 0; i < 4; i++) {
                uint8_t a0 = t[4 * i], a1 = t[4 * i + 1], a2 = t[4 * i + 2], a3 = t[4 * i + 3],
                        xr = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                s[4 * i] = (uint8_t)(a0 ^ xr ^ aes_xtime((uint8_t)(a0 ^ a1)));
                s[4 * i + 1] = (uint8_t)(a1 ^ xr ^ aes_xtime((uint8_t)(a1 ^ a2)));
                s[4 * i + 2] = (uint8_t)(a2 ^ xr ^ aes_xtime((uint8_t)(a2 ^ a3)));
                s[4 * i + 3] = (uint8_t)(a3 ^ xr ^ aes_xtime((uint8_t)(a3 ^ a0)));
            }
        } else {
            memcpy(s, t, 16);
        }

        for (i = 0; i < 4; i++) {
            uint32_t k = ak->rk[4 * r + i];
            s[4 * i] ^= (uint8_t)(k >> 24);
            s[4 * i + 1] ^= (uint8_t)(k >> 16);
            s[4 * i + 2] ^= (uint8_t)(k >> 8);
            s[4 * i + 3] ^= (uint8_t)k;
        }
    }
    memcpy(out, s, 16);
}

typedef struct GhashCtx {
    uint64_t th[16], tl[16], yh, yl;
} GhashCtx;
static const uint16_t GHASH_RED4[16] = {0x0000, 0x1c20, 0x3840, 0x2460, 0x7080, 0x6ca0,
                                        0x48c0, 0x54e0, 0xe100, 0xfd20, 0xd940, 0xc560,
                                        0x9180, 0x8da0, 0xa9c0, 0xb5e0};

static void ghash_init(GhashCtx *g, const uint8_t h[16])
{
    int i, j;
    g->th[0] = g->tl[0] = 0;
    g->th[8] = load64_be(h);
    g->tl[8] = load64_be(h + 8);
    for (i = 4; i >= 1; i >>= 1) {
        uint64_t hh = g->th[i << 1], hl = g->tl[i << 1], lsb = hl & 1ULL;
        g->tl[i] = (hl >> 1) | (hh << 63);
        g->th[i] = (hh >> 1) ^ (lsb ? 0xe100000000000000ULL : 0ULL);
    }
    for (i = 2; i < 16; i <<= 1) {
        for (j = 1; j < i; j++) {
            g->th[i + j] = g->th[i] ^ g->th[j];
            g->tl[i + j] = g->tl[i] ^ g->tl[j];
        }
    }
    g->yh = g->yl = 0;
}

static void ghash_mul_block(GhashCtx *g, const uint8_t blk[16])
{
    uint64_t xh = g->yh ^ load64_be(blk), xl = g->yl ^ load64_be(blk + 8), zh = 0, zl = 0;
    int i;
    for (i = 0; i < 32; i++) {
        uint32_t nib = (i < 16) ? (uint32_t)((xl >> (4 * i)) & 0xfu)
                                : (uint32_t)((xh >> (4 * (i - 16))) & 0xfu);
        uint32_t rem = (uint32_t)(zl & 0xfu);
        zl = (zl >> 4) | (zh << 60);
        zh = (zh >> 4) ^ ((uint64_t)GHASH_RED4[rem] << 48);
        zh ^= g->th[nib];
        zl ^= g->tl[nib];
    }
    g->yh = zh;
    g->yl = zl;
}

static void ghash_update_padded(GhashCtx *g, const uint8_t *p, size_t n)
{
    uint8_t blk[16];
    while (n >= 16) {
        ghash_mul_block(g, p);
        p += 16;
        n -= 16;
    }

    if (n) {
        memset(blk, 0, 16);
        memcpy(blk, p, n);
        ghash_mul_block(g, blk);
    }
}

static void aes_gcm_crypt_ctr(const AesKey *ak, const uint8_t iv[12], const uint8_t *in,
                              uint8_t *out, size_t len)
{
    uint8_t ctr[16], ks[16];
    uint32_t c = 2;
    size_t i;
    memcpy(ctr, iv, 12);
    while (len > 0) {
        size_t take = len < 16 ? len : 16;
        store32_be(ctr + 12, c++);
        aes_encrypt_block(ak, ctr, ks);
        for (i = 0; i < take; i++) {
            out[i] = (uint8_t)(in[i] ^ ks[i]);
        }
        in += take;
        out += take;
        len -= take;
    }
    tls_memzero(ks, sizeof ks);
}

static void aes_gcm_tag(const AesKey *ak, const uint8_t iv[12], const uint8_t *aad, size_t aad_len,
                        const uint8_t *ct, size_t ct_len, uint8_t tag[16])
{
    uint8_t zero[16] = {0}, h[16], j0[16], e_j0[16], lens[16];
    GhashCtx g;
    int i;
    aes_encrypt_block(ak, zero, h);
    ghash_init(&g, h);

    if (aad_len) {
        ghash_update_padded(&g, aad, aad_len);
    }

    if (ct_len) {
        ghash_update_padded(&g, ct, ct_len);
    }

    store64_be(lens, (uint64_t)aad_len * 8);
    store64_be(lens + 8, (uint64_t)ct_len * 8);
    ghash_mul_block(&g, lens);
    memcpy(j0, iv, 12);
    store32_be(j0 + 12, 1);
    aes_encrypt_block(ak, j0, e_j0);
    store64_be(tag, g.yh);
    store64_be(tag + 8, g.yl);
    for (i = 0; i < 16; i++) {
        tag[i] ^= e_j0[i];
    }
    tls_memzero(h, sizeof h);
    tls_memzero(e_j0, sizeof e_j0);
}

void tls_aes_gcm_encrypt(const uint8_t *key, size_t key_len, const uint8_t iv[12],
                         const uint8_t *aad, size_t aad_len, const uint8_t *pt, size_t pt_len,
                         uint8_t *ct, uint8_t tag[16])
{
    AesKey ak;
    aes_init(&ak, key, key_len);

    if (pt_len) {
        aes_gcm_crypt_ctr(&ak, iv, pt, ct, pt_len);
    }

    aes_gcm_tag(&ak, iv, aad, aad_len, ct, pt_len, tag);
    tls_memzero(&ak, sizeof ak);
}

int tls_aes_gcm_decrypt(const uint8_t *key, size_t key_len, const uint8_t iv[12],
                        const uint8_t *aad, size_t aad_len, const uint8_t *ct, size_t ct_len,
                        const uint8_t tag[16], uint8_t *pt)
{
    AesKey ak;
    uint8_t calc[16];
    aes_init(&ak, key, key_len);
    aes_gcm_tag(&ak, iv, aad, aad_len, ct, ct_len, calc);

    if (!tls_ct_memeq(calc, tag, 16)) {
        tls_memzero(&ak, sizeof ak);

        if (pt && ct_len) {
            tls_memzero(pt, ct_len);
        }

        return -1;
    }

    if (ct_len) {
        aes_gcm_crypt_ctr(&ak, iv, ct, pt, ct_len);
    }

    tls_memzero(&ak, sizeof ak);
    return 0;
}

/* ------------------------------------------------------------------ X25519 (RFC 7748) */

typedef int64_t Fe25519[16];

static void fe_car(Fe25519 o)
{
    int i;
    for (i = 0; i < 16; i++) {
        int64_t c;
        o[i] += (1LL << 16);
        c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += (c - 1) + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}

static void fe_sel(Fe25519 p, Fe25519 q, int b)
{
    int64_t c = ~(int64_t)(b - 1);
    int i;
    for (i = 0; i < 16; i++) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void fe_frombytes(Fe25519 o, const uint8_t n[32])
{
    int i;
    for (i = 0; i < 16; i++) {
        o[i] = (int64_t)n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    }
    o[15] &= 0x7fff;
}

static void fe_tobytes(uint8_t o[32], const Fe25519 n)
{
    Fe25519 t, m;
    int i, j;
    for (i = 0; i < 16; i++) {
        t[i] = n[i];
    }
    fe_car(t);
    fe_car(t);
    fe_car(t);
    for (j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        m[14] &= 0xffff;
        fe_sel(t, m, (int)(1 - ((m[15] >> 16) & 1)));
    }
    for (i = 0; i < 16; i++) {
        t[i] &= 0xffff;
        o[2 * i] = (uint8_t)(t[i] & 0xff);
        o[2 * i + 1] = (uint8_t)(t[i] >> 8);
    }
}

static void fe_add(Fe25519 o, const Fe25519 a, const Fe25519 b)
{
    int i;
    for (i = 0; i < 16; i++) {
        o[i] = a[i] + b[i];
    }
}
static void fe_sub(Fe25519 o, const Fe25519 a, const Fe25519 b)
{
    int i;
    for (i = 0; i < 16; i++) {
        o[i] = a[i] - b[i];
    }
}

static void fe_mul(Fe25519 o, const Fe25519 a, const Fe25519 b)
{
    int64_t t[31] = {0};
    int i, j;
    for (i = 0; i < 16; i++) {
        for (j = 0; j < 16; j++) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (i = 0; i < 15; i++) {
        t[i] += 38 * t[i + 16];
    }
    for (i = 0; i < 16; i++) {
        o[i] = t[i];
    }
    fe_car(o);
    fe_car(o);
}

static void fe_sq(Fe25519 o, const Fe25519 a) { fe_mul(o, a, a); }

static void fe_inv(Fe25519 o, const Fe25519 in)
{
    Fe25519 c;
    int a;
    for (a = 0; a < 16; a++) {
        c[a] = in[a];
    }
    for (a = 253; a >= 0; a--) {
        fe_sq(c, c);

        if (a != 2 && a != 4) {
            fe_mul(c, c, in);
        }
    }
    for (a = 0; a < 16; a++) {
        o[a] = c[a];
    }
}

int tls_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t u[32])
{
    uint8_t z[32], nz = 0;
    Fe25519 x, a = {1}, b, c = {0}, d = {1}, e, f, k121665 = {0xdb41, 1};
    int i;
    memcpy(z, scalar, 32);
    z[0] &= 248;
    z[31] = (uint8_t)((z[31] & 127) | 64);
    fe_frombytes(x, u);
    for (i = 0; i < 16; i++) {
        b[i] = x[i];
    }
    for (i = 254; i >= 0; i--) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        fe_sel(a, b, r);
        fe_sel(c, d, r);
        fe_add(e, a, c);
        fe_sub(a, a, c);
        fe_add(c, b, d);
        fe_sub(b, b, d);
        fe_sq(d, e);
        fe_sq(f, a);
        fe_mul(a, c, a);
        fe_mul(c, b, e);
        fe_add(e, a, c);
        fe_sub(a, a, c);
        fe_sq(b, a);
        fe_sub(c, d, f);
        fe_mul(a, c, k121665);
        fe_add(a, a, d);
        fe_mul(c, c, a);
        fe_mul(a, d, f);
        fe_mul(d, b, x);
        fe_sq(b, e);
        fe_sel(a, b, r);
        fe_sel(c, d, r);
    }
    fe_inv(c, c);
    fe_mul(a, a, c);
    fe_tobytes(out, a);
    tls_memzero(z, sizeof z);
    for (i = 0; i < 32; i++) {
        nz |= out[i];
    }
    return nz ? 0 : -1;
}

void tls_x25519_keygen(uint8_t priv[32], uint8_t pub[32])
{
    static const uint8_t base9[32] = {9};
    tls_random_bytes(priv, 32);
    priv[0] &= 248;
    priv[31] = (uint8_t)((priv[31] & 127) | 64);
    (void)tls_x25519(pub, priv, base9);
}

/* ------------------------------------------------------------------ BigInt (up to 4096-bit) */

#define BN_MAX_LIMBS 130
typedef struct BigInt {
    uint32_t d[BN_MAX_LIMBS];
    int n;
} BigInt;

static void bn_zero(BigInt *a)
{
    memset(a->d, 0, sizeof a->d);
    a->n = 0;
}
static void bn_norm(BigInt *a)
{
    while (a->n > 0 && a->d[a->n - 1] == 0) {
        a->n--;
    }
}

static int bn_from_be(BigInt *a, const uint8_t *buf, size_t len)
{
    size_t i;
    bn_zero(a);
    while (len > 0 && *buf == 0) {
        buf++;
        len--;
    }

    if (len > (size_t)(BN_MAX_LIMBS - 2) * 4) {
        return -1;
    }

    for (i = 0; i < len; i++) {
        size_t pos = len - 1 - i;
        a->d[pos / 4] |= (uint32_t)buf[i] << (8 * (pos % 4));
    }
    a->n = (int)((len + 3) / 4);
    bn_norm(a);
    return 0;
}

static void bn_to_be(const BigInt *a, uint8_t *out, size_t len)
{
    size_t i;
    memset(out, 0, len);
    for (i = 0; i < len; i++) {
        size_t pos = len - 1 - i;

        int limb = (int)(pos / 4);
        if (limb < a->n) {
            out[i] = (uint8_t)(a->d[limb] >> (8 * (pos % 4)));
        }
    }
}

static int bn_cmp(const BigInt *a, const BigInt *b)
{
    int i;

    if (a->n != b->n) {
        return a->n < b->n ? -1 : 1;
    }

    for (i = a->n - 1; i >= 0; i--) {
        if (a->d[i] != b->d[i]) {
            return a->d[i] < b->d[i] ? -1 : 1;
        }
    }
    return 0;
}

static int bn_bitlen(const BigInt *a)
{
    uint32_t w;
    int bits;

    if (a->n == 0) {
        return 0;
    }

    w = a->d[a->n - 1];
    bits = (a->n - 1) * 32;
    while (w) {
        bits++;
        w >>= 1;
    }
    return bits;
}

static uint32_t bn_sub_raw(BigInt *out, const BigInt *a, const BigInt *b, int k)
{
    uint64_t brw = 0;
    int i;
    for (i = 0; i < k; i++) {
        uint64_t av = (i < a->n) ? a->d[i] : 0, bv = (i < b->n) ? b->d[i] : 0;
        uint64_t diff = av - bv - brw;
        out->d[i] = (uint32_t)diff;
        brw = (diff >> 63) & 1ULL;
    }
    out->n = k;
    bn_norm(out);
    return (uint32_t)brw;
}

static uint32_t bn_mont_n0(uint32_t m0)
{
    uint32_t t = 1;
    int i;
    for (i = 0; i < 5; i++) {
        t *= 2u - m0 * t;
    }
    return 0u - t;
}

static void bn_mont_r2(BigInt *r2, const BigInt *m)
{
    int k = m->n, steps = 64 * k, s, i;
    bn_zero(r2);
    r2->d[0] = 1;
    r2->n = 1;
    for (s = 0; s < steps; s++) {
        uint32_t carry = 0;
        for (i = 0; i < k; i++) {
            uint32_t v = r2->d[i];
            r2->d[i] = (v << 1) | carry;
            carry = v >> 31;
        }
        r2->n = k;
        bn_norm(r2);

        if (carry || bn_cmp(r2, m) >= 0) {
            bn_sub_raw(r2, r2, m, k);
        }
    }
}

static void bn_mont_mul(BigInt *out, const BigInt *a, const BigInt *b, const BigInt *m, uint32_t n0)
{
    uint32_t t[BN_MAX_LIMBS + 2];
    int k = m->n, i, j;
    memset(t, 0, (size_t)(k + 2) * sizeof(uint32_t));
    for (i = 0; i < k; i++) {
        uint32_t ai = (i < a->n) ? a->d[i] : 0, u;
        uint64_t c = 0, v;
        for (j = 0; j < k; j++) {
            uint32_t bj = (j < b->n) ? b->d[j] : 0;
            v = (uint64_t)t[j] + (uint64_t)ai * bj + c;
            t[j] = (uint32_t)v;
            c = v >> 32;
        }
        v = (uint64_t)t[k] + c;
        t[k] = (uint32_t)v;
        t[k + 1] = (uint32_t)(v >> 32);
        u = t[0] * n0;
        c = ((uint64_t)t[0] + (uint64_t)u * m->d[0]) >> 32;
        for (j = 1; j < k; j++) {
            v = (uint64_t)t[j] + (uint64_t)u * m->d[j] + c;
            t[j - 1] = (uint32_t)v;
            c = v >> 32;
        }
        v = (uint64_t)t[k] + c;
        t[k - 1] = (uint32_t)v;
        t[k] = t[k + 1] + (uint32_t)(v >> 32);
    }
    bn_zero(out);
    memcpy(out->d, t, (size_t)k * sizeof(uint32_t));
    out->n = k;
    bn_norm(out);

    if (t[k] != 0 || bn_cmp(out, m) >= 0) {
        bn_sub_raw(out, out, m, k);
    }
}

static int bn_modexp(BigInt *out, const BigInt *base, const BigInt *exp, const BigInt *mod)
{
    BigInt r2, bm, acc, one;
    uint32_t n0;
    int bits, i;

    if (mod->n == 0 || (mod->d[0] & 1u) == 0 || bn_cmp(base, mod) >= 0) {
        return -1;
    }

    n0 = bn_mont_n0(mod->d[0]);
    bn_mont_r2(&r2, mod);
    bn_zero(&one);
    one.d[0] = 1;
    one.n = 1;
    bn_mont_mul(&bm, base, &r2, mod, n0);
    bn_mont_mul(&acc, &one, &r2, mod, n0);
    bits = bn_bitlen(exp);
    for (i = bits - 1; i >= 0; i--) {
        bn_mont_mul(&acc, &acc, &acc, mod, n0);

        if ((exp->d[i >> 5] >> (i & 31)) & 1u) {
            bn_mont_mul(&acc, &acc, &bm, mod, n0);
        }
    }
    bn_mont_mul(out, &acc, &one, mod, n0);
    return 0;
}

/* ------------------------------------------------------------------ NIST P-256 & P-384 */

static const uint8_t P256_P_BE[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
static const uint8_t P256_N_BE[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84, 0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51};
static const uint8_t P256_B_BE[32] = {
    0x5a, 0xc6, 0x35, 0xd8, 0xaa, 0x3a, 0x93, 0xe7, 0xb3, 0xeb, 0xbd, 0x55, 0x76, 0x98, 0x86, 0xbc,
    0x65, 0x1d, 0x06, 0xb0, 0xcc, 0x53, 0xb0, 0xf6, 0x3b, 0xce, 0x3c, 0x3e, 0x27, 0xd2, 0x60, 0x4b};
static const uint8_t P256_GX_BE[32] = {
    0x6b, 0x17, 0xd1, 0xf2, 0xe1, 0x2c, 0x42, 0x47, 0xf8, 0xbc, 0xe6, 0xe5, 0x63, 0xa4, 0x40, 0xf2,
    0x77, 0x03, 0x7d, 0x81, 0x2d, 0xeb, 0x33, 0xa0, 0xf4, 0xa1, 0x39, 0x45, 0xd8, 0x98, 0xc2, 0x96};
static const uint8_t P256_GY_BE[32] = {
    0x4f, 0xe3, 0x42, 0xe2, 0xfe, 0x1a, 0x7f, 0x9b, 0x8e, 0xe7, 0xeb, 0x4a, 0x7c, 0x0f, 0x9e, 0x16,
    0x2b, 0xce, 0x33, 0x57, 0x6b, 0x31, 0x5e, 0xce, 0xcb, 0xb6, 0x40, 0x68, 0x37, 0xbf, 0x51, 0xf5};

static const uint8_t P384_P_BE[48] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe,
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff};
static const uint8_t P384_N_BE[48] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xc7, 0x63, 0x4d, 0x81, 0xf4, 0x37, 0x2d, 0xdf,
    0x58, 0x1a, 0x0d, 0xb2, 0x48, 0xb0, 0xa7, 0x7a, 0xec, 0xec, 0x19, 0x6a, 0xcc, 0xc5, 0x29, 0x73};
static const uint8_t P384_B_BE[48] = {
    0xb3, 0x31, 0x2f, 0xa7, 0xe2, 0x3e, 0xe7, 0xe4, 0x98, 0x8e, 0x05, 0x6b, 0xe3, 0xf8, 0x2d, 0x19,
    0x18, 0x1d, 0x9c, 0x6e, 0xfe, 0x81, 0x41, 0x12, 0x03, 0x14, 0x08, 0x8f, 0x50, 0x13, 0x87, 0x5a,
    0xc6, 0x56, 0x39, 0x8d, 0x8a, 0x2e, 0xd1, 0x9d, 0x2a, 0x85, 0xc8, 0xed, 0xd3, 0xec, 0x2a, 0xef};
static const uint8_t P384_GX_BE[48] = {
    0xaa, 0x87, 0xca, 0x22, 0xbe, 0x8b, 0x05, 0x37, 0x8e, 0xb1, 0xc7, 0x1e, 0xf3, 0x20, 0xad, 0x74,
    0x6e, 0x1d, 0x3b, 0x62, 0x8b, 0xa7, 0x9b, 0x98, 0x59, 0xf7, 0x41, 0xe0, 0x82, 0x54, 0x2a, 0x38,
    0x55, 0x02, 0xf2, 0x5d, 0xbf, 0x55, 0x29, 0x6c, 0x3a, 0x54, 0x5e, 0x38, 0x72, 0x76, 0x0a, 0xb7};
static const uint8_t P384_GY_BE[48] = {
    0x36, 0x17, 0xde, 0x4a, 0x96, 0x26, 0x2c, 0x6f, 0x5d, 0x9e, 0x98, 0xbf, 0x92, 0x92, 0xdc, 0x29,
    0xf8, 0xf4, 0x1d, 0xbd, 0x28, 0x9a, 0x14, 0x7c, 0xe9, 0xda, 0x31, 0x13, 0xb5, 0xf0, 0xb8, 0xc0,
    0x0a, 0x60, 0xb1, 0xce, 0x1d, 0x7e, 0x81, 0x9d, 0x7a, 0x43, 0x1d, 0x7c, 0x90, 0xea, 0x0e, 0x5f};

typedef struct EcCurve {
    int ready, limbs;
    size_t bytes;
    BigInt p, p_m2, p_r2, n, n_m2, n_r2, b_m, one_m, gx_m, gy_m, one;
    uint32_t p_n0, n_n0;
} EcCurve;

static EcCurve g_p256, g_p384;

static void ec_init_curve(EcCurve *cv, size_t bytes, const uint8_t *p_be, const uint8_t *n_be,
                          const uint8_t *b_be, const uint8_t *gx_be, const uint8_t *gy_be)
{
    BigInt two, b, gx, gy;

    if (cv->ready) {
        return;
    }

    cv->bytes = bytes;
    cv->limbs = (int)(bytes / 4);
    bn_from_be(&cv->p, p_be, bytes);
    bn_from_be(&cv->n, n_be, bytes);
    bn_from_be(&b, b_be, bytes);
    bn_from_be(&gx, gx_be, bytes);
    bn_from_be(&gy, gy_be, bytes);
    bn_zero(&cv->one);
    cv->one.d[0] = 1;
    cv->one.n = 1;
    bn_zero(&two);
    two.d[0] = 2;
    two.n = 1;
    bn_sub_raw(&cv->p_m2, &cv->p, &two, cv->limbs);
    bn_sub_raw(&cv->n_m2, &cv->n, &two, cv->limbs);
    cv->p_n0 = bn_mont_n0(cv->p.d[0]);
    cv->n_n0 = bn_mont_n0(cv->n.d[0]);
    bn_mont_r2(&cv->p_r2, &cv->p);
    bn_mont_r2(&cv->n_r2, &cv->n);
    bn_mont_mul(&cv->b_m, &b, &cv->p_r2, &cv->p, cv->p_n0);
    bn_mont_mul(&cv->one_m, &cv->one, &cv->p_r2, &cv->p, cv->p_n0);
    bn_mont_mul(&cv->gx_m, &gx, &cv->p_r2, &cv->p, cv->p_n0);
    bn_mont_mul(&cv->gy_m, &gy, &cv->p_r2, &cv->p, cv->p_n0);
    cv->ready = 1;
}

static void p256_init_params(void)
{
    ec_init_curve(&g_p256, 32, P256_P_BE, P256_N_BE, P256_B_BE, P256_GX_BE, P256_GY_BE);
}
static void p384_init_params(void)
{
    ec_init_curve(&g_p384, 48, P384_P_BE, P384_N_BE, P384_B_BE, P384_GX_BE, P384_GY_BE);
}

static void fp_add(const EcCurve *cv, BigInt *out, const BigInt *a, const BigInt *b)
{
    BigInt res;
    uint64_t c = 0;
    int i, k = cv->limbs;
    bn_zero(&res);
    for (i = 0; i < k; i++) {
        uint64_t s = (uint64_t)(i < a->n ? a->d[i] : 0) + (i < b->n ? b->d[i] : 0) + c;
        res.d[i] = (uint32_t)s;
        c = s >> 32;
    }
    res.n = k;
    bn_norm(&res);

    if (c || bn_cmp(&res, &cv->p) >= 0) {
        bn_sub_raw(&res, &res, &cv->p, k);
    }

    *out = res;
}

static void fp_sub(const EcCurve *cv, BigInt *out, const BigInt *a, const BigInt *b)
{
    BigInt res;
    uint64_t brw = 0;
    int i, k = cv->limbs;
    bn_zero(&res);
    for (i = 0; i < k; i++) {
        uint64_t d = (uint64_t)(i < a->n ? a->d[i] : 0) - (i < b->n ? b->d[i] : 0) - brw;
        res.d[i] = (uint32_t)d;
        brw = (d >> 63) & 1ULL;
    }

    if (brw) {
        uint64_t c = 0;
        for (i = 0; i < k; i++) {
            uint64_t s = (uint64_t)res.d[i] + cv->p.d[i] + c;
            res.d[i] = (uint32_t)s;
            c = s >> 32;
        }
    }

    res.n = k;
    bn_norm(&res);
    *out = res;
}

static void fp_mul(const EcCurve *cv, BigInt *o, const BigInt *a, const BigInt *b)
{
    bn_mont_mul(o, a, b, &cv->p, cv->p_n0);
}
static void fp_sq(const EcCurve *cv, BigInt *o, const BigInt *a)
{
    bn_mont_mul(o, a, a, &cv->p, cv->p_n0);
}

typedef struct EcJac {
    BigInt X, Y, Z;
    int inf;
} EcJac;

static void ec_double(const EcCurve *cv, EcJac *r, const EcJac *p)
{
    BigInt delta, gamma, beta, t1, t2, alpha, x3, y3, z3;

    if (p->inf || p->Y.n == 0) {
        r->inf = 1;
        return;
    }

    fp_sq(cv, &delta, &p->Z);
    fp_sq(cv, &gamma, &p->Y);
    fp_mul(cv, &beta, &p->X, &gamma);
    fp_sub(cv, &t1, &p->X, &delta);
    fp_add(cv, &t2, &p->X, &delta);
    fp_mul(cv, &alpha, &t1, &t2);
    fp_add(cv, &t1, &alpha, &alpha);
    fp_add(cv, &alpha, &t1, &alpha);
    fp_sq(cv, &x3, &alpha);
    fp_add(cv, &t1, &beta, &beta);
    fp_add(cv, &t1, &t1, &t1);
    fp_add(cv, &t2, &t1, &t1);
    fp_sub(cv, &x3, &x3, &t2);
    fp_add(cv, &t2, &p->Y, &p->Z);
    fp_sq(cv, &z3, &t2);
    fp_sub(cv, &z3, &z3, &gamma);
    fp_sub(cv, &z3, &z3, &delta);
    fp_sub(cv, &t2, &t1, &x3);
    fp_mul(cv, &y3, &alpha, &t2);
    fp_sq(cv, &t1, &gamma);
    fp_add(cv, &t1, &t1, &t1);
    fp_add(cv, &t1, &t1, &t1);
    fp_add(cv, &t1, &t1, &t1);
    fp_sub(cv, &y3, &y3, &t1);
    r->X = x3;
    r->Y = y3;
    r->Z = z3;
    r->inf = 0;
}

static void ec_add(const EcCurve *cv, EcJac *r, const EcJac *p, const EcJac *q)
{
    BigInt z1z1, z2z2, u1, u2, s1, s2, h, rr, hh, hhh, v, t1, x3, y3, z3;

    if (p->inf) {
        *r = *q;
        return;
    }

    if (q->inf) {
        *r = *p;
        return;
    }

    fp_sq(cv, &z1z1, &p->Z);
    fp_sq(cv, &z2z2, &q->Z);
    fp_mul(cv, &u1, &p->X, &z2z2);
    fp_mul(cv, &u2, &q->X, &z1z1);
    fp_mul(cv, &t1, &q->Z, &z2z2);
    fp_mul(cv, &s1, &p->Y, &t1);
    fp_mul(cv, &t1, &p->Z, &z1z1);
    fp_mul(cv, &s2, &q->Y, &t1);
    fp_sub(cv, &h, &u2, &u1);
    fp_sub(cv, &rr, &s2, &s1);

    if (h.n == 0) {
        if (rr.n == 0) {
            ec_double(cv, r, p);
        } else {
            r->inf = 1;
        }

        return;
    }

    fp_sq(cv, &hh, &h);
    fp_mul(cv, &hhh, &h, &hh);
    fp_mul(cv, &v, &u1, &hh);
    fp_sq(cv, &x3, &rr);
    fp_sub(cv, &x3, &x3, &hhh);
    fp_add(cv, &t1, &v, &v);
    fp_sub(cv, &x3, &x3, &t1);
    fp_sub(cv, &t1, &v, &x3);
    fp_mul(cv, &y3, &rr, &t1);
    fp_mul(cv, &t1, &s1, &hhh);
    fp_sub(cv, &y3, &y3, &t1);
    fp_mul(cv, &t1, &p->Z, &q->Z);
    fp_mul(cv, &z3, &h, &t1);
    r->X = x3;
    r->Y = y3;
    r->Z = z3;
    r->inf = 0;
}

static void ec_scalar_mul(const EcCurve *cv, EcJac *out, const BigInt *k, const EcJac *base)
{
    EcJac acc, cur = *base;
    int bits = bn_bitlen(k), i;
    acc.inf = 1;
    for (i = 0; i < bits; i++) {
        if ((k->d[i >> 5] >> (i & 31)) & 1u) {
            ec_add(cv, &acc, &acc, &cur);
        }

        if (i + 1 < bits) {
            ec_double(cv, &cur, &cur);
        }
    }
    *out = acc;
}

static int ec_to_affine(const EcCurve *cv, BigInt *x_out, BigInt *y_out, const EcJac *p)
{
    BigInt z_std, zinv, zinv_m, z2, z3, xm, ym;

    if (p->inf || p->Z.n == 0) {
        return -1;
    }

    bn_mont_mul(&z_std, &p->Z, &cv->one, &cv->p, cv->p_n0);

    if (bn_modexp(&zinv, &z_std, &cv->p_m2, &cv->p) != 0) {
        return -1;
    }

    fp_mul(cv, &zinv_m, &zinv, &cv->p_r2);
    fp_sq(cv, &z2, &zinv_m);
    fp_mul(cv, &z3, &z2, &zinv_m);
    fp_mul(cv, &xm, &p->X, &z2);
    fp_mul(cv, &ym, &p->Y, &z3);
    bn_mont_mul(x_out, &xm, &cv->one, &cv->p, cv->p_n0);
    bn_mont_mul(y_out, &ym, &cv->one, &cv->p, cv->p_n0);
    return 0;
}

static int ec_point_valid(const EcCurve *cv, const uint8_t *pub)
{
    BigInt x, y, xm, ym, lhs, rhs, x2, x3, tx;

    if (pub[0] != 0x04) {
        return 0;
    }

    bn_from_be(&x, pub + 1, cv->bytes);
    bn_from_be(&y, pub + 1 + cv->bytes, cv->bytes);

    if (bn_cmp(&x, &cv->p) >= 0 || bn_cmp(&y, &cv->p) >= 0) {
        return 0;
    }

    fp_mul(cv, &xm, &x, &cv->p_r2);
    fp_mul(cv, &ym, &y, &cv->p_r2);
    fp_sq(cv, &lhs, &ym);
    fp_sq(cv, &x2, &xm);
    fp_mul(cv, &x3, &x2, &xm);
    fp_add(cv, &tx, &xm, &xm);
    fp_add(cv, &tx, &tx, &xm);
    fp_sub(cv, &rhs, &x3, &tx);
    fp_add(cv, &rhs, &rhs, &cv->b_m);
    return bn_cmp(&lhs, &rhs) == 0;
}

static int ec_ecdsa_verify(const EcCurve *cv, const uint8_t *pub, const uint8_t *hash,
                           size_t hash_len, const uint8_t *r_bytes, size_t r_len,
                           const uint8_t *s_bytes, size_t s_len)
{
    BigInt r, s, z, w, wm, zm, rm, u1, u2, qx, qy, rx, ry;
    EcJac g, q, p1, p2, sum;

    if (!ec_point_valid(cv, pub)) {
        return -1;
    }

    if (bn_from_be(&r, r_bytes, r_len) != 0 || bn_from_be(&s, s_bytes, s_len) != 0) {
        return -1;
    }

    if (r.n == 0 || bn_cmp(&r, &cv->n) >= 0 || s.n == 0 || bn_cmp(&s, &cv->n) >= 0) {
        return -1;
    }

    bn_from_be(&z, hash, hash_len > cv->bytes ? cv->bytes : hash_len);

    if (bn_cmp(&z, &cv->n) >= 0) {
        bn_sub_raw(&z, &z, &cv->n, cv->limbs);
    }

    if (bn_modexp(&w, &s, &cv->n_m2, &cv->n) != 0) {
        return -1;
    }

    bn_mont_mul(&wm, &w, &cv->n_r2, &cv->n, cv->n_n0);
    bn_mont_mul(&zm, &z, &cv->n_r2, &cv->n, cv->n_n0);
    bn_mont_mul(&rm, &r, &cv->n_r2, &cv->n, cv->n_n0);
    bn_mont_mul(&u1, &zm, &wm, &cv->n, cv->n_n0);
    bn_mont_mul(&u1, &u1, &cv->one, &cv->n, cv->n_n0);
    bn_mont_mul(&u2, &rm, &wm, &cv->n, cv->n_n0);
    bn_mont_mul(&u2, &u2, &cv->one, &cv->n, cv->n_n0);
    g.X = cv->gx_m;
    g.Y = cv->gy_m;
    g.Z = cv->one_m;
    g.inf = 0;
    bn_from_be(&qx, pub + 1, cv->bytes);
    bn_from_be(&qy, pub + 1 + cv->bytes, cv->bytes);
    fp_mul(cv, &q.X, &qx, &cv->p_r2);
    fp_mul(cv, &q.Y, &qy, &cv->p_r2);
    q.Z = cv->one_m;
    q.inf = 0;
    ec_scalar_mul(cv, &p1, &u1, &g);
    ec_scalar_mul(cv, &p2, &u2, &q);
    ec_add(cv, &sum, &p1, &p2);

    if (ec_to_affine(cv, &rx, &ry, &sum) != 0) {
        return -1;
    }

    if (bn_cmp(&rx, &cv->n) >= 0) {
        bn_sub_raw(&rx, &rx, &cv->n, cv->limbs);
    }

    return (bn_cmp(&rx, &r) == 0) ? 0 : -1;
}

int tls_p256_point_valid(const uint8_t pub[65])
{
    p256_init_params();
    return ec_point_valid(&g_p256, pub);
}
int tls_p384_point_valid(const uint8_t pub[97])
{
    p384_init_params();
    return ec_point_valid(&g_p384, pub);
}

void tls_p256_keygen(uint8_t priv[32], uint8_t pub[65])
{
    BigInt k, x, y;
    EcJac g, q;
    p256_init_params();
    do {
        tls_random_bytes(priv, 32);
        bn_from_be(&k, priv, 32);
    } while (k.n == 0 || bn_cmp(&k, &g_p256.n) >= 0);
    g.X = g_p256.gx_m;
    g.Y = g_p256.gy_m;
    g.Z = g_p256.one_m;
    g.inf = 0;
    ec_scalar_mul(&g_p256, &q, &k, &g);
    (void)ec_to_affine(&g_p256, &x, &y, &q);
    pub[0] = 0x04;
    bn_to_be(&x, pub + 1, 32);
    bn_to_be(&y, pub + 33, 32);
}

int tls_p256_ecdh(uint8_t shared[32], const uint8_t priv[32], const uint8_t peer_pub[65])
{
    BigInt k, px, py, sx, sy;
    EcJac pt, res;
    p256_init_params();

    if (!ec_point_valid(&g_p256, peer_pub)) {
        return -1;
    }

    bn_from_be(&k, priv, 32);

    if (k.n == 0 || bn_cmp(&k, &g_p256.n) >= 0) {
        return -1;
    }

    bn_from_be(&px, peer_pub + 1, 32);
    bn_from_be(&py, peer_pub + 33, 32);
    fp_mul(&g_p256, &pt.X, &px, &g_p256.p_r2);
    fp_mul(&g_p256, &pt.Y, &py, &g_p256.p_r2);
    pt.Z = g_p256.one_m;
    pt.inf = 0;
    ec_scalar_mul(&g_p256, &res, &k, &pt);

    if (ec_to_affine(&g_p256, &sx, &sy, &res) != 0) {
        return -1;
    }

    bn_to_be(&sx, shared, 32);
    return 0;
}

int tls_p256_ecdsa_verify(const uint8_t pub[65], const uint8_t *hash, size_t hash_len,
                          const uint8_t *r_bytes, size_t r_len, const uint8_t *s_bytes,
                          size_t s_len)
{
    p256_init_params();
    return ec_ecdsa_verify(&g_p256, pub, hash, hash_len, r_bytes, r_len, s_bytes, s_len);
}

int tls_p384_ecdsa_verify(const uint8_t pub[97], const uint8_t *hash, size_t hash_len,
                          const uint8_t *r_bytes, size_t r_len, const uint8_t *s_bytes,
                          size_t s_len)
{
    p384_init_params();
    return ec_ecdsa_verify(&g_p384, pub, hash, hash_len, r_bytes, r_len, s_bytes, s_len);
}

/* ------------------------------------------------------------------ RSA Verification */

static int rsa_raw_verify(const uint8_t *n, size_t n_len, const uint8_t *e, size_t e_len,
                          const uint8_t *sig, size_t sig_len, uint8_t *em, size_t *em_len,
                          int *bits_out)
{
    BigInt bn_n, bn_e, bn_s, bn_m;
    int bits;
    size_t k;
    while (n_len > 0 && *n == 0) {
        n++;
        n_len--;
    }

    if (n_len < 64 || n_len > 512 || sig_len > 512) {
        return -1;
    }

    if (bn_from_be(&bn_n, n, n_len) || bn_from_be(&bn_e, e, e_len) ||
        bn_from_be(&bn_s, sig, sig_len)) {
        return -1;
    }

    if (bn_e.n == 0 || (bn_n.d[0] & 1u) == 0 || bn_cmp(&bn_s, &bn_n) >= 0) {
        return -1;
    }

    bits = bn_bitlen(&bn_n);
    k = (size_t)((bits + 7) / 8);

    if (bn_modexp(&bn_m, &bn_s, &bn_e, &bn_n) != 0) {
        return -1;
    }

    bn_to_be(&bn_m, em, k);
    *em_len = k;
    *bits_out = bits;
    return 0;
}

int tls_rsa_pkcs1_verify(const uint8_t *n, size_t n_len, const uint8_t *e, size_t e_len,
                         TlsHashAlg alg, const uint8_t *hash, const uint8_t *sig, size_t sig_len)
{
    static const uint8_t DI_256[19] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                       0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
    static const uint8_t DI_384[19] = {0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                       0x65, 0x03, 0x04, 0x02, 0x02, 0x05, 0x00, 0x04, 0x30};
    static const uint8_t DI_512[19] = {0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                       0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04, 0x40};
    const uint8_t *di = (alg == TLS_HASH_SHA256)   ? DI_256
                        : (alg == TLS_HASH_SHA384) ? DI_384
                                                   : DI_512;
    uint8_t em[512];
    size_t k = 0, hs = (size_t)alg, tlen = 19 + hs, ps_len, i;

    int bits = 0;
    if (rsa_raw_verify(n, n_len, e, e_len, sig, sig_len, em, &k, &bits) != 0) {
        return -1;
    }

    if (k < tlen + 11 || em[0] != 0x00 || em[1] != 0x01) {
        return -1;
    }

    ps_len = k - tlen - 3;
    for (i = 0; i < ps_len; i++) {
        if (em[2 + i] != 0xff) {
            return -1;
        }
    }

    if (em[2 + ps_len] != 0x00) {
        return -1;
    }

    return (tls_ct_memeq(em + 3 + ps_len, di, 19) && tls_ct_memeq(em + 22 + ps_len, hash, hs)) ? 0
                                                                                               : -1;
}

static void mgf1_xor(TlsHashAlg alg, const uint8_t *seed, size_t seed_len, uint8_t *buf,
                     size_t buf_len)
{
    uint8_t in[68], dg[64];
    size_t hs = (size_t)alg, done = 0, i;
    uint32_t ctr = 0;

    if (seed_len > 64) {
        return;
    }

    memcpy(in, seed, seed_len);
    while (done < buf_len) {
        size_t take = buf_len - done;
        if (take > hs) {
            take = hs;
        }

        store32_be(in + seed_len, ctr++);
        tls_hash_oneshot(alg, in, seed_len + 4, dg);
        for (i = 0; i < take; i++) {
            buf[done + i] ^= dg[i];
        }
        done += take;
    }
}

int tls_rsa_pss_verify(const uint8_t *n, size_t n_len, const uint8_t *e, size_t e_len,
                       TlsHashAlg alg, size_t salt_len, const uint8_t *hash, const uint8_t *sig,
                       size_t sig_len)
{
    uint8_t em_raw[512], db[512], mprime[8 + 64 + 128], hprime[64];
    const uint8_t *em, *h;
    size_t k = 0, hs = (size_t)alg, em_len, db_len, ps_len, i;
    int bits = 0, em_bits;
    uint8_t top_mask;

    if (salt_len > 128 ||
        rsa_raw_verify(n, n_len, e, e_len, sig, sig_len, em_raw, &k, &bits) != 0) {
        return -1;
    }

    em_bits = bits - 1;

    em_len = (size_t)((em_bits + 7) / 8);
    if (em_len < k) {
        if (em_raw[0] != 0) {
            return -1;
        }

        em = em_raw + (k - em_len);
    } else {
        em = em_raw;
    }

    if (em_len < hs + salt_len + 2 || em[em_len - 1] != 0xbc) {
        return -1;
    }

    top_mask = (uint8_t)(0xffu >> ((8 * em_len - (size_t)em_bits) & 7u));
    if ((em[0] & (uint8_t)(~top_mask)) != 0) {
        return -1;
    }

    db_len = em_len - hs - 1;
    h = em + db_len;
    memcpy(db, em, db_len);
    mgf1_xor(alg, h, hs, db, db_len);
    db[0] &= top_mask;
    ps_len = db_len - salt_len - 1;
    for (i = 0; i < ps_len; i++) {
        if (db[i] != 0x00) {
            return -1;
        }
    }

    if (db[ps_len] != 0x01) {
        return -1;
    }

    memset(mprime, 0, 8);
    memcpy(mprime + 8, hash, hs);

    if (salt_len) {
        memcpy(mprime + 8 + hs, db + ps_len + 1, salt_len);
    }

    tls_hash_oneshot(alg, mprime, 8 + hs + salt_len, hprime);
    return tls_ct_memeq(h, hprime, hs) ? 0 : -1;
}

/* ------------------------------------------------------------------ Self-Tests (RFC Vectors) */

static int hex_decode(const char *hex, uint8_t *out, size_t max_out)
{
    size_t len = strlen(hex), i;
    if ((len & 1u) != 0 || len / 2 > max_out) {
        return -1;
    }

    for (i = 0; i < len / 2; i++) {
        int hi = hex[2 * i], lo = hex[2 * i + 1];
        int a = (hi >= '0' && hi <= '9') ? hi - '0' : ((hi | 32) - 'a' + 10);
        int b = (lo >= '0' && lo <= '9') ? lo - '0' : ((lo | 32) - 'a' + 10);
        out[i] = (uint8_t)((a << 4) | b);
    }
    return (int)(len / 2);
}

static int st_fail(char *err, size_t cap, const char *msg)
{
    if (err && cap) {
        snprintf(err, cap, "%s", msg);
    }

    return -1;
}

int tls_crypto_selftest(char *err, size_t err_cap)
{
    /* 1. SHA-256 & SHA-384 ("abc", FIPS 180-4) */
    {
        uint8_t d256[32], e256[32], d384[48], e384[48];
        tls_sha256("abc", 3, d256);
        hex_decode("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", e256, 32);

        if (!tls_ct_memeq(d256, e256, 32)) {
            return st_fail(err, err_cap, "SHA-256 vector failed");
        }

        tls_sha384("abc", 3, d384);
        hex_decode("cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
                   "8086072ba1e7cc2358baeca134c825a7",
                   e384, 48);

        if (!tls_ct_memeq(d384, e384, 48)) {
            return st_fail(err, err_cap, "SHA-384 vector failed");
        }
    }
    /* 2. HKDF-SHA256 (RFC 5869 TC 1) */
    {
        uint8_t ikm[22], salt[13], info[10], prk[32], okm[42], eprk[32], eokm[42];
        memset(ikm, 0x0b, 22);
        hex_decode("000102030405060708090a0b0c", salt, 13);
        hex_decode("f0f1f2f3f4f5f6f7f8f9", info, 10);
        hex_decode("077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5", eprk, 32);
        hex_decode("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
                   "34007208d5b887185865",
                   eokm, 42);
        tls_hkdf_extract(TLS_HASH_SHA256, salt, 13, ikm, 22, prk);
        tls_hkdf_expand(TLS_HASH_SHA256, prk, 32, info, 10, okm, 42);

        if (!tls_ct_memeq(prk, eprk, 32) || !tls_ct_memeq(okm, eokm, 42)) {
            return st_fail(err, err_cap, "HKDF-SHA256 vector failed");
        }
    }
    /* 3. AES-128-GCM (NIST TC 4) & AES-256-GCM (NIST TC 16) */
    {
        uint8_t k32[32], iv[12], aad[20], pt[60], ct[60], dec[60], tag[16], ect[60], etag[16];
        hex_decode("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308", k32, 32);
        hex_decode("cafebabefacedbaddecaf888", iv, 12);
        hex_decode("feedfacedeadbeeffeedfacedeadbeefabaddad2", aad, 20);
        hex_decode("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                   "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39",
                   pt, 60);
        hex_decode("42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e"
                   "21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091",
                   ect, 60);
        hex_decode("5bc94fbc3221a5db94fae95ae7121a47", etag, 16);
        tls_aes_gcm_encrypt(k32, 16, iv, aad, 20, pt, 60, ct, tag);

        if (!tls_ct_memeq(ct, ect, 60) || !tls_ct_memeq(tag, etag, 16) ||
            tls_aes_gcm_decrypt(k32, 16, iv, aad, 20, ct, 60, tag, dec) != 0 ||
            !tls_ct_memeq(dec, pt, 60)) {
            return st_fail(err, err_cap, "AES-128-GCM vector failed");
        }

        tag[0] ^= 1;

        if (tls_aes_gcm_decrypt(k32, 16, iv, aad, 20, ct, 60, tag, dec) == 0) {
            return st_fail(err, err_cap, "AES-128-GCM tamper check failed");
        }

        hex_decode("522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
                   "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
                   ect, 60);
        hex_decode("76fc6ece0f4e1768cddf8853bb2d551b", etag, 16);
        tls_aes_gcm_encrypt(k32, 32, iv, aad, 20, pt, 60, ct, tag);

        if (!tls_ct_memeq(ct, ect, 60) || !tls_ct_memeq(tag, etag, 16) ||
            tls_aes_gcm_decrypt(k32, 32, iv, aad, 20, ct, 60, tag, dec) != 0 ||
            !tls_ct_memeq(dec, pt, 60)) {
            return st_fail(err, err_cap, "AES-256-GCM vector failed");
        }
    }
    /* 4. ChaCha20-Poly1305 (RFC 8439 Section 2.8.2) */
    {
        static const char pt_s[] = "Ladies and Gentlemen of the class of '99: If I could offer you "
                                   "only one tip for the future, sunscreen would be it.";
        uint8_t key[32], nonce[12], aad[12], ct[114], dec[114], tag[16], ect[114], etag[16];
        hex_decode("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f", key, 32);
        hex_decode("070000004041424344454647", nonce, 12);
        hex_decode("50515253c0c1c2c3c4c5c6c7", aad, 12);
        hex_decode("d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
                   "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
                   "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
                   "3ff4def08e4b7a9de576d26586cec64b6116",
                   ect, 114);
        hex_decode("1ae10b594f09e26a7e902ecbd0600691", etag, 16);
        tls_chacha20_poly1305_encrypt(key, nonce, aad, 12, (const uint8_t *)pt_s, 114, ct, tag);

        if (!tls_ct_memeq(ct, ect, 114) || !tls_ct_memeq(tag, etag, 16) ||
            tls_chacha20_poly1305_decrypt(key, nonce, aad, 12, ct, 114, tag, dec) != 0 ||
            !tls_ct_memeq(dec, (const uint8_t *)pt_s, 114)) {
            return st_fail(err, err_cap, "ChaCha20-Poly1305 vector failed");
        }
    }
    /* 5. X25519 (RFC 7748 Section 6.1) */
    {
        uint8_t ap[32], bp[32], aq[32], bq[32], s1[32], s2[32], es[32];
        static const uint8_t base9[32] = {9};
        hex_decode("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", ap, 32);
        hex_decode("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", bp, 32);
        hex_decode("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", es, 32);

        if (tls_x25519(aq, ap, base9) || tls_x25519(bq, bp, base9) || tls_x25519(s1, ap, bq) ||
            tls_x25519(s2, bp, aq) || !tls_ct_memeq(s1, es, 32) || !tls_ct_memeq(s2, es, 32)) {
            return st_fail(err, err_cap, "X25519 vector failed");
        }
    }
    /* 6. P-256 ECDH & ECDSA (RFC 6979 A.2.5) */
    {
        uint8_t ap[32], aq[65], bp[32], bq[65], s1[32], s2[32], pub[65], hash[32], r[32], s[32];
        tls_p256_keygen(ap, aq);
        tls_p256_keygen(bp, bq);

        if (tls_p256_ecdh(s1, ap, bq) || tls_p256_ecdh(s2, bp, aq) || !tls_ct_memeq(s1, s2, 32)) {
            return st_fail(err, err_cap, "P-256 ECDH round-trip failed");
        }

        pub[0] = 0x04;
        hex_decode("60fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb6", pub + 1, 32);
        hex_decode("7903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299", pub + 33,
                   32);
        tls_sha256("sample", 6, hash);
        hex_decode("efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716", r, 32);
        hex_decode("f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8", s, 32);

        if (tls_p256_ecdsa_verify(pub, hash, 32, r, 32, s, 32) != 0) {
            return st_fail(err, err_cap, "P-256 ECDSA RFC 6979 vector failed");
        }

        s[31] ^= 1;

        if (tls_p256_ecdsa_verify(pub, hash, 32, r, 32, s, 32) == 0) {
            return st_fail(err, err_cap, "P-256 ECDSA tamper check failed");
        }
    }
    /* 6b. P-384 ECDSA verify (SHA-384) */
    {
        uint8_t pub[97], hash[48], r[48], s[48];
        pub[0] = 0x04;
        hex_decode("ec3a4e415b4e19a4568618029f427fa5da9a8bc4ae92e02e06aae5286b300c64def8f0ea9055866"
                   "064a254515480bc13",
                   pub + 1, 48);
        hex_decode("8015d9b72d7d57244ea8ef9ac0c621896708a59367f9dfb9f54ca84b3f1c9db1288b231c3ae0d4f"
                   "e7344fd2533264720",
                   pub + 49, 48);
        tls_sha384("sample", 6, hash);
        hex_decode("5c86a47f40f6edcd68ca1e3d112522dc8ac91ce4c10b743ad3e8e2538f30be488d50037a01b940d"
                   "dc6df8d7465ae1626",
                   r, 48);
        hex_decode("b2b85e79f4ad972b46a9bfb91d5cefa600165e9c2baf033d8e89759cf4a10768b08cce0a2f56b80"
                   "e00b29b65cdf1fccb",
                   s, 48);

        if (tls_p384_ecdsa_verify(pub, hash, 48, r, 48, s, 48) != 0) {
            return st_fail(err, err_cap, "P-384 ECDSA vector failed");
        }

        s[47] ^= 1;

        if (tls_p384_ecdsa_verify(pub, hash, 48, r, 48, s, 48) == 0) {
            return st_fail(err, err_cap, "P-384 ECDSA tamper check failed");
        }
    }
    /* 7. RSA PKCS#1 v1.5 and RSASSA-PSS verify (1024-bit, e=65537, SHA-256) */
    {
        uint8_t n[128], e[3] = {0x01, 0x00, 0x01}, s1[128], s2[128], hash[32];
        hex_decode("9000000000000000000000000000000000000000000000000000000000000000"
                   "000000000000000000000000000000000000000000000000cccccccccccccfc1"
                   "8000000000000000000000000000000000000000000000000000000000000000"
                   "00000000000000000000000000000000121fa00ad77d77f9ad1956ee684dc0c1",
                   n, 128);
        hex_decode("242f7ac00f0a09a08179d4bb34eebefb2f8510bf9ea60244e16733383fb3ca40"
                   "399623863ee2a2ef20aa35942b83a8466577ec9f121e9e2a67a5f9d91ad7cb0e"
                   "29249d86439f209c2f08c1ceddd81fc1f9ef88c93613ab60f18fc379e9e5ef14"
                   "749104350afb99c5bec78a041de46f938ac7edf2099b8fe3010f995d64ea694e",
                   s1, 128);
        hex_decode("357113259d3ad87f31810a682d8e9dd6bb85223da0718ac300be2bdc4635ce5a"
                   "326e1d6cf074b3c214f584d0e8fc2de4379199e95a0486f984ce965056b96d82"
                   "375620cbc1eed3bdf33baf927350bd80a3622f292283a7bc2918e97fb9dda329"
                   "398b39b06e9d349bbd20800ed82f0bb456b1977cac8b92216285fc97dd71e14c",
                   s2, 128);
        tls_sha256("PetraOS TLS selftest", 20, hash);

        if (tls_rsa_pkcs1_verify(n, 128, e, 3, TLS_HASH_SHA256, hash, s1, 128) != 0) {
            return st_fail(err, err_cap, "RSA PKCS#1 v1.5 verify failed");
        }

        s1[127] ^= 1;

        if (tls_rsa_pkcs1_verify(n, 128, e, 3, TLS_HASH_SHA256, hash, s1, 128) == 0) {
            return st_fail(err, err_cap, "RSA PKCS#1 v1.5 tamper check failed");
        }

        if (tls_rsa_pss_verify(n, 128, e, 3, TLS_HASH_SHA256, 32, hash, s2, 128) != 0) {
            return st_fail(err, err_cap, "RSA-PSS verify failed");
        }

        s2[127] ^= 1;

        if (tls_rsa_pss_verify(n, 128, e, 3, TLS_HASH_SHA256, 32, hash, s2, 128) == 0) {
            return st_fail(err, err_cap, "RSA-PSS tamper check failed");
        }
    }
    return 0;
}
