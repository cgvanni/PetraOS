/* wifi_crypto.c -- Self-contained WPA2-PSK (802.11i) crypto primitives.
 *
 * Clean, readable 7-bit ASCII C, zero CRT or FPU dependencies, verified by
 * RFC/FIPS/IEEE 802.11i known-answer test vectors in wifi_crypto_selftest().
 */
#include "wifi.h"
#include "wifi_crypto.h"

void wifi_zero(void *p, usize n)
{
    volatile u8 *vp = (volatile u8 *)p;
    while (n--) {
        *vp++ = 0;
    }
}

int wifi_ct_eq(const void *a, const void *b, usize n)
{
    const u8 *x = (const u8 *)a;
    const u8 *y = (const u8 *)b;
    u8 diff = 0;
    for (usize i = 0; i < n; i++) {
        diff |= (u8)(x[i] ^ y[i]);
    }
    return diff == 0;
}

static __inline u32 be32_rd(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static __inline void be32_wr(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

static __inline u32 rol32(u32 x, u32 r) { return (x << r) | (x >> (32u - r)); }

/* ----------------------------------------------------------- SHA-1 (FIPS 180-4) */

typedef struct Sha1Ctx {
    u32 h[5];
    u64 total;
    u8 buf[64];
    u32 len;
} Sha1Ctx;

static void sha1_block(Sha1Ctx *s, const u8 b[64])
{
    u32 w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = be32_rd(b + i * 4);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    u32 a = s->h[0], b0 = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 80; i++) {
        u32 f, k;

        if (i < 20) {
            f = (b0 & c) | ((~b0) & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b0 ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b0 & c) | (b0 & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b0 ^ c ^ d;
            k = 0xCA62C1D6u;
        }

        u32 t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b0, 30);
        b0 = a;
        a = t;
    }
    s->h[0] += a;
    s->h[1] += b0;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
}

static void sha1_init(Sha1Ctx *s)
{
    s->h[0] = 0x67452301u;
    s->h[1] = 0xEFCDAB89u;
    s->h[2] = 0x98BADCFEu;
    s->h[3] = 0x10325476u;
    s->h[4] = 0xC3D2E1F0u;
    s->total = 0;
    s->len = 0;
}

static void sha1_update(Sha1Ctx *s, const u8 *p, usize n)
{
    s->total += n;
    while (n > 0) {
        if (s->len == 0 && n >= 64) {
            sha1_block(s, p);
            p += 64;
            n -= 64;
        } else {
            u32 take = 64u - s->len;
            if ((usize)take > n) {
                take = (u32)n;
            }

            memcpy(s->buf + s->len, p, take);
            s->len += take;
            p += take;
            n -= take;

            if (s->len == 64) {
                sha1_block(s, s->buf);
                s->len = 0;
            }
        }
    }
}

static void sha1_final(Sha1Ctx *s, u8 out[20])
{
    u64 bits = s->total * 8ull;
    u8 pad = 0x80u, zero = 0;
    sha1_update(s, &pad, 1);
    while (s->len != 56) {
        sha1_update(s, &zero, 1);
    }
    u8 lenb[8];
    be32_wr(lenb, (u32)(bits >> 32));
    be32_wr(lenb + 4, (u32)bits);
    sha1_update(s, lenb, 8);
    for (int i = 0; i < 5; i++) {
        be32_wr(out + i * 4, s->h[i]);
    }
    wifi_zero(s, sizeof *s);
}

void wifi_sha1(const u8 *data, usize len, u8 out[20])
{
    Sha1Ctx s;
    sha1_init(&s);
    sha1_update(&s, data, len);
    sha1_final(&s, out);
}

/* ----------------------------------------------------- HMAC-SHA1 / PBKDF2 / PRF */

void wifi_hmac_sha1(const u8 *key, usize klen, const u8 *msg, usize mlen, u8 out[20])
{
    u8 kblk[64], pad[64], inner[20];
    memset(kblk, 0, sizeof kblk);

    if (klen > 64) {
        wifi_sha1(key, klen, kblk);
    } else if (klen > 0) {
        memcpy(kblk, key, klen);
    }

    for (int i = 0; i < 64; i++) {
        pad[i] = (u8)(kblk[i] ^ 0x36u);
    }
    Sha1Ctx s;
    sha1_init(&s);
    sha1_update(&s, pad, 64);

    if (mlen) {
        sha1_update(&s, msg, mlen);
    }

    sha1_final(&s, inner);

    for (int i = 0; i < 64; i++) {
        pad[i] = (u8)(kblk[i] ^ 0x5Cu);
    }
    sha1_init(&s);
    sha1_update(&s, pad, 64);
    sha1_update(&s, inner, 20);
    sha1_final(&s, out);

    wifi_zero(kblk, sizeof kblk);
    wifi_zero(pad, sizeof pad);
    wifi_zero(inner, sizeof inner);
}

void wifi_pbkdf2_sha1(const char *pass, usize pass_len, const u8 *ssid, usize ssid_len, u32 iters,
                      u8 out[32])
{
    u8 salt[32 + 4];

    if (ssid_len > 32) {
        ssid_len = 32;
    }

    memcpy(salt, ssid, ssid_len);

    u8 dk[40];
    for (u32 blk = 1; blk <= 2; blk++) {
        be32_wr(salt + ssid_len, blk);
        u8 u[20], t[20];
        wifi_hmac_sha1((const u8 *)pass, pass_len, salt, ssid_len + 4, u);
        memcpy(t, u, 20);
        for (u32 c = 1; c < iters; c++) {
            wifi_hmac_sha1((const u8 *)pass, pass_len, u, 20, u);
            for (int j = 0; j < 20; j++) {
                t[j] ^= u[j];
            }

            /* Yield periodically under BKL so mouse/timers remain smooth during 4096 rounds. */
            if ((c & 255u) == 0) {
                sched_yield();
            }
        }
        memcpy(dk + (blk - 1) * 20, t, 20);
        wifi_zero(u, sizeof u);
        wifi_zero(t, sizeof t);
    }
    memcpy(out, dk, 32);
    wifi_zero(dk, sizeof dk);
    wifi_zero(salt, sizeof salt);
}

void wifi_prf384(const u8 pmk[32], const char *label, const u8 *data, usize dlen, u8 out[48])
{
    /* IEEE 802.11i PRF-384: 3 iterations of HMAC-SHA1(pmk, label || 0x00 || data || i) */
    usize llen = kstrlen(label);
    u8 msg[160];

    if (llen + 1 + dlen + 1 > sizeof msg) {
        memset(out, 0, 48);
        return;
    }

    memcpy(msg, label, llen);
    msg[llen] = 0;
    memcpy(msg + llen + 1, data, dlen);

    u8 mac[60];
    for (u8 i = 0; i < 3; i++) {
        msg[llen + 1 + dlen] = i;
        wifi_hmac_sha1(pmk, 32, msg, llen + 1 + dlen + 1, mac + (usize)i * 20);
    }
    memcpy(out, mac, 48);
    wifi_zero(mac, sizeof mac);
    wifi_zero(msg, sizeof msg);
}

/* ----------------------------------------------------------- AES-128 (FIPS 197) */

static const u8 s_sbox[256] = {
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

static const u8 s_isbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d};

static const u8 s_rcon[10] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};

static __inline u8 gf_xtime(u8 x) { return (u8)((x << 1) ^ ((x & 0x80u) ? 0x1Bu : 0u)); }

static __inline u8 gf_mul(u8 a, u8 b)
{
    u8 p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1u) {
            p ^= a;
        }

        a = gf_xtime(a);
        b >>= 1;
    }
    return p;
}

void wifi_aes128_init(WifiAes128 *ctx, const u8 key[16])
{
    for (int i = 0; i < 4; i++) {
        ctx->rk[i] = be32_rd(key + i * 4);
    }
    for (int i = 4; i < 44; i++) {
        u32 t = ctx->rk[i - 1];

        if ((i & 3) == 0) {
            t = ((u32)s_sbox[(t >> 16) & 0xFF] << 24) | ((u32)s_sbox[(t >> 8) & 0xFF] << 16) |
                ((u32)s_sbox[t & 0xFF] << 8) | ((u32)s_sbox[(t >> 24) & 0xFF]);
            t ^= ((u32)s_rcon[(i / 4) - 1] << 24);
        }

        ctx->rk[i] = ctx->rk[i - 4] ^ t;
    }
}

static void add_round_key(u8 s[16], const u32 rk[4])
{
    for (int c = 0; c < 4; c++) {
        u32 k = rk[c];
        s[c * 4 + 0] ^= (u8)(k >> 24);
        s[c * 4 + 1] ^= (u8)(k >> 16);
        s[c * 4 + 2] ^= (u8)(k >> 8);
        s[c * 4 + 3] ^= (u8)k;
    }
}

void wifi_aes128_enc(const WifiAes128 *ctx, const u8 in[16], u8 out[16])
{
    u8 s[16], t[16];
    memcpy(s, in, 16);
    add_round_key(s, &ctx->rk[0]);
    for (int r = 1; r <= 10; r++) {
        for (int i = 0; i < 16; i++) {
            s[i] = s_sbox[s[i]];
        }
        /* ShiftRows */
        t[0] = s[0];
        t[4] = s[4];
        t[8] = s[8];
        t[12] = s[12];
        t[1] = s[5];
        t[5] = s[9];
        t[9] = s[13];
        t[13] = s[1];
        t[2] = s[10];
        t[6] = s[14];
        t[10] = s[2];
        t[14] = s[6];
        t[3] = s[15];
        t[7] = s[3];
        t[11] = s[7];
        t[15] = s[11];

        if (r < 10) {
            for (int c = 0; c < 4; c++) {
                u8 a0 = t[c * 4 + 0], a1 = t[c * 4 + 1], a2 = t[c * 4 + 2], a3 = t[c * 4 + 3];
                u8 xr = (u8)(a0 ^ a1 ^ a2 ^ a3);
                s[c * 4 + 0] = (u8)(a0 ^ xr ^ gf_xtime((u8)(a0 ^ a1)));
                s[c * 4 + 1] = (u8)(a1 ^ xr ^ gf_xtime((u8)(a1 ^ a2)));
                s[c * 4 + 2] = (u8)(a2 ^ xr ^ gf_xtime((u8)(a2 ^ a3)));
                s[c * 4 + 3] = (u8)(a3 ^ xr ^ gf_xtime((u8)(a3 ^ a0)));
            }
        } else {
            memcpy(s, t, 16);
        }

        add_round_key(s, &ctx->rk[r * 4]);
    }
    memcpy(out, s, 16);
}

void wifi_aes128_dec(const WifiAes128 *ctx, const u8 in[16], u8 out[16])
{
    u8 s[16], t[16];
    memcpy(s, in, 16);
    add_round_key(s, &ctx->rk[40]);
    for (int r = 9; r >= 0; r--) {
        /* InvShiftRows */
        t[0] = s[0];
        t[4] = s[4];
        t[8] = s[8];
        t[12] = s[12];
        t[1] = s[13];
        t[5] = s[1];
        t[9] = s[5];
        t[13] = s[9];
        t[2] = s[10];
        t[6] = s[14];
        t[10] = s[2];
        t[14] = s[6];
        t[3] = s[7];
        t[7] = s[11];
        t[11] = s[15];
        t[15] = s[3];
        for (int i = 0; i < 16; i++) {
            s[i] = s_isbox[t[i]];
        }
        add_round_key(s, &ctx->rk[r * 4]);

        if (r > 0) {
            for (int c = 0; c < 4; c++) {
                u8 a0 = s[c * 4 + 0], a1 = s[c * 4 + 1], a2 = s[c * 4 + 2], a3 = s[c * 4 + 3];
                t[c * 4 + 0] =
                    (u8)(gf_mul(a0, 0x0e) ^ gf_mul(a1, 0x0b) ^ gf_mul(a2, 0x0d) ^ gf_mul(a3, 0x09));
                t[c * 4 + 1] =
                    (u8)(gf_mul(a0, 0x09) ^ gf_mul(a1, 0x0e) ^ gf_mul(a2, 0x0b) ^ gf_mul(a3, 0x0d));
                t[c * 4 + 2] =
                    (u8)(gf_mul(a0, 0x0d) ^ gf_mul(a1, 0x09) ^ gf_mul(a2, 0x0e) ^ gf_mul(a3, 0x0b));
                t[c * 4 + 3] =
                    (u8)(gf_mul(a0, 0x0b) ^ gf_mul(a1, 0x0d) ^ gf_mul(a2, 0x09) ^ gf_mul(a3, 0x0e));
            }
            memcpy(s, t, 16);
        }
    }
    memcpy(out, s, 16);
}

/* ----------------------------------------------------- RFC 3394 AES Key Wrap */

int wifi_aes_wrap(const u8 kek[16], const u8 *plain, usize nbytes, u8 *cipher)
{
    if (nbytes < 16 || (nbytes & 7u) != 0) {
        return 0;
    }

    usize n = nbytes / 8;
    u8 a[8] = {0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6};
    memcpy(cipher + 8, plain, nbytes);

    WifiAes128 aes;
    wifi_aes128_init(&aes, kek);
    for (usize j = 0; j <= 5; j++) {
        for (usize i = 1; i <= n; i++) {
            u8 b[16];
            memcpy(b, a, 8);
            memcpy(b + 8, cipher + i * 8, 8);
            wifi_aes128_enc(&aes, b, b);
            u64 t = (u64)n * (u64)j + (u64)i;
            memcpy(a, b, 8);
            for (int k = 0; k < 8; k++) {
                a[7 - k] ^= (u8)(t >> (k * 8));
            }
            memcpy(cipher + i * 8, b + 8, 8);
        }
    }
    memcpy(cipher, a, 8);
    wifi_zero(&aes, sizeof aes);
    return 1;
}

int wifi_aes_unwrap(const u8 kek[16], const u8 *cipher, usize nbytes, u8 *plain)
{
    if (nbytes < 24 || (nbytes & 7u) != 0) {
        return 0;
    }

    usize n = (nbytes / 8) - 1;
    u8 a[8];
    memcpy(a, cipher, 8);
    memcpy(plain, cipher + 8, n * 8);

    WifiAes128 aes;
    wifi_aes128_init(&aes, kek);
    for (int j = 5; j >= 0; j--) {
        for (usize i = n; i >= 1; i--) {
            u64 t = (u64)n * (u64)j + (u64)i;
            u8 b[16];
            memcpy(b, a, 8);
            for (int k = 0; k < 8; k++) {
                b[7 - k] ^= (u8)(t >> (k * 8));
            }
            memcpy(b + 8, plain + (i - 1) * 8, 8);
            wifi_aes128_dec(&aes, b, b);
            memcpy(a, b, 8);
            memcpy(plain + (i - 1) * 8, b + 8, 8);
        }
    }
    wifi_zero(&aes, sizeof aes);

    static const u8 k_iv[8] = {0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6};

    if (!wifi_ct_eq(a, k_iv, 8)) {
        wifi_zero(plain, n * 8);
        return 0;
    }

    return 1;
}

/* ------------------------------------------- IEEE 802.11i AES-CCMP-128 (RFC 3610) */

static u32 ccmp_build_aad_nonce(const u8 *hdr, u32 hdr_len, u64 pn, u8 aad[32], u8 nonce[13])
{
    /* Validate minimum 24-byte 802.11 header and parse FC / QoS / Addr4. */
    if (hdr_len < 24) {
        return 0;
    }

    u8 fc0 = hdr[0], fc1 = hdr[1];
    int has_a4 = ((fc1 & (FC1_TODS | FC1_FROMDS)) == (FC1_TODS | FC1_FROMDS));
    int is_data = ((fc0 & FC0_TYPE_MASK) == FC0_TYPE_DATA);
    int has_qos = (is_data && (fc0 & FC0_SUB_QOS_DATA));
    int is_mgmt = ((fc0 & FC0_TYPE_MASK) == FC0_TYPE_MGMT);

    u32 need = 24u + (has_a4 ? ETH_ALEN : 0u) + (has_qos ? IEEE80211_QOS_CTL_LEN : 0u);
    if (hdr_len < need) {
        return 0;
    }

    /* Nonce (13 bytes): Priority (1B) || A2 (6B) || PN5..PN0 (6B) */
    u8 prio = 0;

    if (has_qos) {
        u32 qos_off = has_a4 ? 30u : 24u;
        prio = (u8)(hdr[qos_off] & IEEE80211_QOS_CTL_TID_MASK);
    } else if (is_mgmt) {
        prio = 0x10u; /* Management frame bit per 802.11w */
    }

    nonce[0] = prio;
    memcpy(nonce + 1, hdr + WIFI_HDR_A2_OFF, 6); /* A2 */
    nonce[7] = (u8)(pn >> 40);
    nonce[8] = (u8)(pn >> 32);
    nonce[9] = (u8)(pn >> 24);
    nonce[10] = (u8)(pn >> 16);
    nonce[11] = (u8)(pn >> 8);
    nonce[12] = (u8)(pn);

    /* AAD per IEEE 802.11-2016 12.5.3.3.3 */
    u32 n = 0;
    aad[n++] = (u8)(fc0 & (is_data ? 0x8Fu : 0xFFu)); /* mask subtype bits 4..6 for Data */
    aad[n++] =
        (u8)((fc1 & 0xC7u) | FC1_PROTECTED);    /* mask Retry/PwrMgt/MoreData, force Protected=1 */
    memcpy(aad + n, hdr + WIFI_HDR_A1_OFF, 18); /* A1, A2, A3 */
    n += 18;
    aad[n++] =
        (u8)(hdr[WIFI_HDR_SEQ_OFF] & IEEE80211_SCTL_FRAG); /* SeqCtrl: fragment number only */
    aad[n++] = 0;

    if (has_a4) {
        memcpy(aad + n, hdr + WIFI_HDR_A4_OFF, 6);
        n += 6;
    }

    if (has_qos) {
        u32 qos_off = has_a4 ? 30u : 24u;
        aad[n++] = (u8)(hdr[qos_off] & IEEE80211_QOS_CTL_TID_MASK);
        aad[n++] = 0;
    }

    return n;
}

static void ccmp_cbc_mac(const WifiAes128 *aes, const u8 nonce[13], const u8 *aad, u32 aad_len,
                         const u8 *plain, u32 plain_len, u8 mic[8])
{
    u8 x[16], blk[16];
    /* B_0: Flags = 0x59 (Adata=1, M'=3 (8B MIC), L'=1 (2B len)) || Nonce[13] || len[2] */
    blk[0] = 0x59u;
    memcpy(blk + 1, nonce, 13);
    blk[14] = (u8)(plain_len >> 8);
    blk[15] = (u8)(plain_len);
    wifi_aes128_enc(aes, blk, x);

    /* AAD blocks: 2-byte big-endian aad_len + aad padded with zeros to 16B */
    u8 aad_buf[48];
    memset(aad_buf, 0, sizeof aad_buf);
    aad_buf[0] = (u8)(aad_len >> 8);
    aad_buf[1] = (u8)(aad_len);
    memcpy(aad_buf + 2, aad, aad_len);
    u32 aad_tot = ((2u + aad_len) + 15u) & ~15u;
    for (u32 off = 0; off < aad_tot; off += 16) {
        for (int i = 0; i < 16; i++) {
            x[i] ^= aad_buf[off + i];
        }
        wifi_aes128_enc(aes, x, x);
    }

    /* Plaintext blocks */
    for (u32 off = 0; off < plain_len; off += 16) {
        u32 take = plain_len - off;
        if (take > 16) {
            take = 16;
        }

        for (u32 i = 0; i < take; i++) {
            x[i] ^= plain[off + i];
        }
        wifi_aes128_enc(aes, x, x);
    }
    memcpy(mic, x, 8);
}

static void ccmp_ctr_xor(const WifiAes128 *aes, const u8 nonce[13], const u8 *in, u8 *out, u32 len,
                         u8 mic_inout[8])
{
    u8 ctr[16], s[16];
    /* A_0 for MIC masking: Flags = 0x01 (L'=1) || Nonce[13] || counter=0 */
    ctr[0] = 0x01u;
    memcpy(ctr + 1, nonce, 13);
    ctr[14] = 0;
    ctr[15] = 0;
    wifi_aes128_enc(aes, ctr, s);
    for (int i = 0; i < 8; i++) {
        mic_inout[i] ^= s[i];
    }

    /* A_1..A_m for payload */
    u16 idx = 1;
    for (u32 off = 0; off < len; off += 16, idx++) {
        ctr[14] = (u8)(idx >> 8);
        ctr[15] = (u8)(idx);
        wifi_aes128_enc(aes, ctr, s);

        u32 take = len - off;
        if (take > 16) {
            take = 16;
        }

        for (u32 i = 0; i < take; i++) {
            out[off + i] = (u8)(in[off + i] ^ s[i]);
        }
    }
}

u32 wifi_ccmp_encrypt(const u8 tk[16], u64 pn, u8 key_id, const u8 *hdr, u32 hdr_len,
                      const u8 *plain, u32 plain_len, u8 *out_ccmp, u32 out_cap)
{
    if (plain_len > 65500u ||
        plain_len + (IEEE80211_CCMP_HDR_LEN + IEEE80211_CCMP_MIC_LEN) > out_cap) {
        return 0;
    }

    u8 aad[32], nonce[13];

    u32 aad_len = ccmp_build_aad_nonce(hdr, hdr_len, pn, aad, nonce);
    if (!aad_len) {
        return 0;
    }

    /* 8-byte CCMP header: PN0, PN1, 0, ExtIV(0x20)|(KeyID<<6), PN2, PN3, PN4, PN5 */
    out_ccmp[0] = (u8)(pn);
    out_ccmp[1] = (u8)(pn >> 8);
    out_ccmp[2] = 0;
    out_ccmp[3] = (u8)(0x20u | ((key_id & 3u) << 6));
    out_ccmp[4] = (u8)(pn >> 16);
    out_ccmp[5] = (u8)(pn >> 24);
    out_ccmp[6] = (u8)(pn >> 32);
    out_ccmp[7] = (u8)(pn >> 40);

    WifiAes128 aes;
    wifi_aes128_init(&aes, tk);
    u8 mic[8];
    ccmp_cbc_mac(&aes, nonce, aad, aad_len, plain, plain_len, mic);
    ccmp_ctr_xor(&aes, nonce, plain, out_ccmp + IEEE80211_CCMP_HDR_LEN, plain_len, mic);
    memcpy(out_ccmp + IEEE80211_CCMP_HDR_LEN + plain_len, mic, IEEE80211_CCMP_MIC_LEN);
    wifi_zero(&aes, sizeof aes);
    return plain_len + IEEE80211_CCMP_HDR_LEN + IEEE80211_CCMP_MIC_LEN;
}

u32 wifi_ccmp_decrypt(const u8 tk[16], const u8 *hdr, u32 hdr_len, const u8 *in_ccmp, u32 in_len,
                      u8 *out_plain, u32 out_cap, u64 *out_pn, u8 *out_key_id)
{
    if (in_len < IEEE80211_CCMP_HDR_LEN + IEEE80211_CCMP_MIC_LEN) {
        return 0;
    }

    u32 plain_len = in_len - (IEEE80211_CCMP_HDR_LEN + IEEE80211_CCMP_MIC_LEN);
    if (plain_len > out_cap) {
        return 0;
    }

    if (!(in_ccmp[3] & 0x20u)) {
        return 0; /* ExtIV must be set for CCMP */
    }

    u64 pn = ((u64)in_ccmp[0]) | ((u64)in_ccmp[1] << 8) | ((u64)in_ccmp[4] << 16) |
             ((u64)in_ccmp[5] << 24) | ((u64)in_ccmp[6] << 32) | ((u64)in_ccmp[7] << 40);
    u8 kid = (u8)((in_ccmp[3] >> 6) & 3u);

    u8 aad[32], nonce[13];

    u32 aad_len = ccmp_build_aad_nonce(hdr, hdr_len, pn, aad, nonce);
    if (!aad_len) {
        return 0;
    }

    WifiAes128 aes;
    wifi_aes128_init(&aes, tk);
    u8 recv_mic[8], calc_mic[8];
    memcpy(recv_mic, in_ccmp + IEEE80211_CCMP_HDR_LEN + plain_len, IEEE80211_CCMP_MIC_LEN);
    ccmp_ctr_xor(&aes, nonce, in_ccmp + IEEE80211_CCMP_HDR_LEN, out_plain, plain_len, recv_mic);
    ccmp_cbc_mac(&aes, nonce, aad, aad_len, out_plain, plain_len, calc_mic);
    wifi_zero(&aes, sizeof aes);

    if (!wifi_ct_eq(recv_mic, calc_mic, 8)) {
        wifi_zero(out_plain, plain_len);
        return 0;
    }

    if (out_pn) {
        *out_pn = pn;
    }

    if (out_key_id) {
        *out_key_id = kid;
    }

    return plain_len;
}

/* ------------------------------------------- Known-Answer Self-Test Vectors */

int wifi_crypto_selftest(void)
{
    /* 1. SHA-1("abc") = a9993e36 4706816a ba3e2571 7850c26c 9cd0d89d */
    static const u8 k_sha1_abc[20] = {0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
                                      0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};
    u8 h[20];
    wifi_sha1((const u8 *)"abc", 3, h);

    if (!wifi_ct_eq(h, k_sha1_abc, 20)) {
        kprintf("wifi_crypto: SHA-1 FAIL\n");
        return 0;
    }

    /* 2. HMAC-SHA1 (RFC 2202 case 2: key="Jefe", data="what do ya want for nothing?") */
    static const u8 k_hmac_jefe[20] = {0xef, 0xfc, 0xdf, 0x6a, 0xe5, 0xeb, 0x2f, 0xa2, 0xd2, 0x74,
                                       0x16, 0xd5, 0xf1, 0x84, 0xdf, 0x9c, 0x25, 0x9a, 0x7c, 0x79};
    wifi_hmac_sha1((const u8 *)"Jefe", 4, (const u8 *)"what do ya want for nothing?", 28, h);

    if (!wifi_ct_eq(h, k_hmac_jefe, 20)) {
        kprintf("wifi_crypto: HMAC-SHA1 FAIL\n");
        return 0;
    }

    /* 3. PBKDF2-HMAC-SHA1 (IEEE 802.11i vector: pass="password", ssid="IEEE", 4096 iters) */
    static const u8 k_pmk_ieee[32] = {0xf4, 0x2c, 0x6f, 0xc5, 0x2d, 0xf0, 0xeb, 0xef,
                                      0x9e, 0xbb, 0x4b, 0x90, 0xb3, 0x8a, 0x5f, 0x90,
                                      0x2e, 0x83, 0xfe, 0x1b, 0x13, 0x5a, 0x70, 0xe2,
                                      0x3a, 0xed, 0x76, 0x2e, 0x97, 0x10, 0xa1, 0x2e};
    u8 pmk[32];
    wifi_pbkdf2_sha1("password", 8, (const u8 *)"IEEE", 4, 4096, pmk);

    if (!wifi_ct_eq(pmk, k_pmk_ieee, 32)) {
        kprintf("wifi_crypto: PBKDF2-SHA1 FAIL\n");
        return 0;
    }

    /* 4. AES-128 (FIPS 197 Appendix B) */
    static const u8 k_aes_key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                                     0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
    static const u8 k_aes_pt[16] = {0x32, 0x43, 0xf6, 0xa8, 0x88, 0x5a, 0x30, 0x8d,
                                    0x31, 0x31, 0x98, 0xa2, 0xe0, 0x37, 0x07, 0x34};
    static const u8 k_aes_ct[16] = {0x39, 0x25, 0x84, 0x1d, 0x02, 0xdc, 0x09, 0xfb,
                                    0xdc, 0x11, 0x85, 0x97, 0x19, 0x6a, 0x0b, 0x32};
    WifiAes128 aes;
    u8 ct[16], pt[16];
    wifi_aes128_init(&aes, k_aes_key);
    wifi_aes128_enc(&aes, k_aes_pt, ct);
    wifi_aes128_dec(&aes, ct, pt);

    if (!wifi_ct_eq(ct, k_aes_ct, 16) || !wifi_ct_eq(pt, k_aes_pt, 16)) {
        kprintf("wifi_crypto: AES-128 FAIL\n");
        return 0;
    }

    /* 5. RFC 3394 AES Key Wrap/Unwrap (128-bit KEK, 128-bit key data) */
    static const u8 k_kw_kek[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                    0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    static const u8 k_kw_pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                   0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    static const u8 k_kw_ct[24] = {0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47,
                                   0xae, 0xf3, 0x4b, 0xd8, 0xfb, 0x5a, 0x7b, 0x82,
                                   0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5};
    u8 wrapped[24], unwrapped[16];

    if (!wifi_aes_wrap(k_kw_kek, k_kw_pt, 16, wrapped) || !wifi_ct_eq(wrapped, k_kw_ct, 24) ||
        !wifi_aes_unwrap(k_kw_kek, wrapped, 24, unwrapped) || !wifi_ct_eq(unwrapped, k_kw_pt, 16)) {
        kprintf("wifi_crypto: AES-KeyWrap FAIL\n");
        return 0;
    }

    /* 6. AES-CCMP-128 round-trip + tamper rejection */
    u8 hdr[24];
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 0x08;
    hdr[1] = 0x41; /* Data, ToDS, Protected */
    hdr[4] = 0xAA;
    hdr[10] = 0xBB;
    hdr[16] = 0xCC;
    static const u8 k_msg[] = "PetraOS WPA2 AES-CCMP verification payload!";
    u8 cbuf[128], pbuf[128];
    u32 clen = wifi_ccmp_encrypt(k_aes_key, 0x000012345678ull, 0, hdr, sizeof hdr, k_msg,
                                 (u32)sizeof k_msg, cbuf, sizeof cbuf);
    u64 got_pn = 0;
    u8 got_kid = 99;

    u32 plen = wifi_ccmp_decrypt(k_aes_key, hdr, sizeof hdr, cbuf, clen, pbuf, sizeof pbuf, &got_pn,
                                 &got_kid);
    if (clen != sizeof(k_msg) + 16u || plen != sizeof(k_msg) || got_pn != 0x000012345678ull ||
        got_kid != 0 || !wifi_ct_eq(pbuf, k_msg, sizeof k_msg)) {
        kprintf("wifi_crypto: AES-CCMP round-trip FAIL\n");
        return 0;
    }

    cbuf[10] ^= 0x01u;

    if (wifi_ccmp_decrypt(k_aes_key, hdr, sizeof hdr, cbuf, clen, pbuf, sizeof pbuf, NULL, NULL) !=
        0) {
        kprintf("wifi_crypto: AES-CCMP tamper check FAIL\n");
        return 0;
    }

    return 1;
}
