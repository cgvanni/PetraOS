/* csprng.c -- Kernel cryptographically secure PRNG (ChaCha20 with fast key erasure).
 *
 * Construction:
 *   - RFC 8439 ChaCha20 (20 rounds) core, self-tested against RFC 8439 §2.3.2 at init.
 *   - Seeded from hardware RDSEED and/or RDRAND when available (512 bits of hardware
 *     entropy at init, plus continuous hardware stirring on every request), mixed with
 *     high-resolution TSC, system time, and boot memory/ACPI state.
 *   - DJB fast-key-erasure: every request generates block 0 to immediately overwrite the
 *     resident 256-bit state key before returning output, guaranteeing forward secrecy
 *     (backtracking resistance). Temporary key/block buffers are wiped before return.
 *
 * Backs both Win32 CSPRNG APIs (ProcessPrng, BCryptGenRandom, CryptGenRandom,
 * SystemFunction036, CoCreateGuid) and kernel callers (net_rand, TCP ISN, Dev Mode
 * HMAC challenge nonces, WPA2-PSK SNonce, and DPAPI encryption via
 * csprng_chacha20_xor, csprng_sha256, and csprng_hmac_sha256).
 */
#include "kernel.h"

static u32 s_key[8];
static u64 s_seq;
static int s_seeded;
static int s_has_rdseed;
static int s_has_rdrand;

/* ------------------------------------------------------------ ChaCha20 core */

static __inline u32 rotl32(u32 v, int n) { return (v << n) | (v >> (32 - n)); }

static __inline u32 rotr32(u32 v, u32 n) { return (v >> n) | (v << (32u - n)); }

static __inline u32 rd_le32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static __inline void wr_le32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

void secure_zero(void *ptr, usize len)
{
    volatile u8 *p = (volatile u8 *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

#define QR(x, a, b, c, d)               \
    do {                                \
        x[a] += x[b];                   \
        x[d] = rotl32(x[d] ^ x[a], 16); \
        x[c] += x[d];                   \
        x[b] = rotl32(x[b] ^ x[c], 12); \
        x[a] += x[b];                   \
        x[d] = rotl32(x[d] ^ x[a], 8);  \
        x[c] += x[d];                   \
        x[b] = rotl32(x[b] ^ x[c], 7);  \
    } while (0)

static void chacha20_block(const u32 key[8], u32 ctr, const u32 nonce[3], u8 out[64])
{
    u32 st[16], x[16];
    st[0] = 0x61707865u; /* "expa" */
    st[1] = 0x3320646Eu; /* "nd 3" */
    st[2] = 0x79622D32u; /* "2-by" */
    st[3] = 0x6B206574u; /* "te k" */
    for (int i = 0; i < 8; i++) {
        st[4 + i] = key[i];
    }
    st[12] = ctr;
    st[13] = nonce[0];
    st[14] = nonce[1];
    st[15] = nonce[2];
    memcpy(x, st, sizeof x);

    for (int i = 0; i < 10; i++) {
        QR(x, 0, 4, 8, 12);
        QR(x, 1, 5, 9, 13);
        QR(x, 2, 6, 10, 14);
        QR(x, 3, 7, 11, 15);
        QR(x, 0, 5, 10, 15);
        QR(x, 1, 6, 11, 12);
        QR(x, 2, 7, 8, 13);
        QR(x, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; i++) {
        wr_le32(out + i * 4, x[i] + st[i]);
    }

    secure_zero(st, sizeof st);
    secure_zero(x, sizeof x);
}

#undef QR

/* ------------------------------------------------------------ SHA-256 / HMAC */

typedef struct Sha256Ctx {
    u32 h[8];
    u64 total;
    u8 buf[64];
    u32 len;
} Sha256Ctx;

static const u32 k_sha256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u,
};

static void sha256_block(Sha256Ctx *s, const u8 b[64])
{
    u32 w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((u32)b[i * 4] << 24) | ((u32)b[i * 4 + 1] << 16) | ((u32)b[i * 4 + 2] << 8) |
               (u32)b[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        u32 s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = s->h[0], bb = s->h[1], c = s->h[2], d = s->h[3];
    u32 e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        u32 S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        u32 ch = (e & f) ^ (~e & g);
        u32 t1 = h + S1 + ch + k_sha256[i] + w[i];
        u32 S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        u32 maj = (a & bb) ^ (a & c) ^ (bb & c);
        u32 t2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = bb;
        bb = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += bb;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
    secure_zero(w, sizeof w);
}

static void sha256_init(Sha256Ctx *s)
{
    s->h[0] = 0x6a09e667u;
    s->h[1] = 0xbb67ae85u;
    s->h[2] = 0x3c6ef372u;
    s->h[3] = 0xa54ff53au;
    s->h[4] = 0x510e527fu;
    s->h[5] = 0x9b05688cu;
    s->h[6] = 0x1f83d9abu;
    s->h[7] = 0x5be0cd19u;
    s->total = 0;
    s->len = 0;
}

static void sha256_update(Sha256Ctx *s, const void *data, usize n)
{
    if (!n || !data) {
        return;
    }

    const u8 *p = (const u8 *)data;
    s->total += n;
    while (n > 0) {
        if (s->len == 0 && n >= 64) {
            sha256_block(s, p);
            p += 64;
            n -= 64;
        } else {
            usize take = 64 - s->len;
            if (take > n) {
                take = n;
            }

            memcpy(s->buf + s->len, p, take);
            s->len += (u32)take;
            p += take;
            n -= take;

            if (s->len == 64) {
                sha256_block(s, s->buf);
                s->len = 0;
            }
        }
    }
}

static void sha256_final(Sha256Ctx *s, u8 out[32])
{
    u64 bits = s->total * 8ull;
    u8 pad = 0x80u;
    sha256_update(s, &pad, 1);
    u8 z = 0;
    while (s->len != 56) {
        sha256_update(s, &z, 1);
    }
    u8 lenb[8];
    for (int i = 0; i < 8; i++) {
        lenb[i] = (u8)(bits >> (56 - i * 8));
    }
    sha256_update(s, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4 + 0] = (u8)(s->h[i] >> 24);
        out[i * 4 + 1] = (u8)(s->h[i] >> 16);
        out[i * 4 + 2] = (u8)(s->h[i] >> 8);
        out[i * 4 + 3] = (u8)s->h[i];
    }
}

void csprng_chacha20_xor(const u8 key[32], const u8 nonce[12], u32 ctr, const u8 *in, u8 *out,
                         usize len)
{
    if (!key || !nonce || !in || !out || !len) {
        return;
    }

    u32 kw[8], nw[3];
    u8 blk[64];
    for (int i = 0; i < 8; i++) {
        kw[i] = rd_le32(key + i * 4);
    }
    for (int i = 0; i < 3; i++) {
        nw[i] = rd_le32(nonce + i * 4);
    }
    while (len > 0) {
        chacha20_block(kw, ctr++, nw, blk);
        usize take = len < 64 ? len : 64;
        for (usize i = 0; i < take; i++) {
            out[i] = (u8)(in[i] ^ blk[i]);
        }
        in += take;
        out += take;
        len -= take;
    }
    secure_zero(kw, sizeof kw);
    secure_zero(nw, sizeof nw);
    secure_zero(blk, sizeof blk);
}

void csprng_sha256(const void *data, usize len, u8 out[32])
{
    Sha256Ctx s;
    sha256_init(&s);

    if (len > 0 && data) {
        sha256_update(&s, data, len);
    }

    sha256_final(&s, out);
    secure_zero(&s, sizeof s);
}

void csprng_hmac_sha256(const u8 *key, usize klen, const u8 *msg, usize mlen, u8 out[32])
{
    u8 kblk[64], ipad[64], opad[64], inner[32];
    Sha256Ctx s;
    memset(kblk, 0, sizeof kblk);

    if (klen > 64 && key) {
        sha256_init(&s);
        sha256_update(&s, key, klen);
        sha256_final(&s, kblk);
    } else if (klen > 0 && key) {
        memcpy(kblk, key, klen);
    }

    for (int i = 0; i < 64; i++) {
        ipad[i] = (u8)(kblk[i] ^ 0x36u);
        opad[i] = (u8)(kblk[i] ^ 0x5cu);
    }
    sha256_init(&s);
    sha256_update(&s, ipad, 64);

    if (mlen > 0 && msg) {
        sha256_update(&s, msg, mlen);
    }

    sha256_final(&s, inner);

    sha256_init(&s);
    sha256_update(&s, opad, 64);
    sha256_update(&s, inner, 32);
    sha256_final(&s, out);

    secure_zero(&s, sizeof s);
    secure_zero(kblk, sizeof kblk);
    secure_zero(ipad, sizeof ipad);
    secure_zero(opad, sizeof opad);
    secure_zero(inner, sizeof inner);
}

/* ------------------------------------------------------------ Hardware entropy */

static void detect_hw_rng(void)
{
    int c[4] = {0};
    __cpuid(c, 0);

    int max_leaf = c[0];
    if (max_leaf >= 1) {
        __cpuid(c, 1);
        s_has_rdrand = (c[2] >> 30) & 1;
    }

    if (max_leaf >= 7) {
        __cpuidex(c, 7, 0);
        s_has_rdseed = (c[1] >> 18) & 1;
    }
}

/* Prefer RDSEED (true hardware entropy) with fallback to RDRAND (HW DRBG). */
static int hw_rand64(u64 *out)
{
    unsigned long long v = 0;

    if (s_has_rdseed) {
        for (int i = 0; i < 16; i++) {
            if (_rdseed64_step(&v)) {
                *out = (u64)v;
                return 1;
            }

            _mm_pause();
        }
    }

    if (s_has_rdrand) {
        for (int i = 0; i < 16; i++) {
            if (_rdrand64_step(&v)) {
                *out = (u64)v;
                return 1;
            }

            _mm_pause();
        }
    }

    return 0;
}

/* Fold up to 32 bytes of arbitrary entropy into s_key using a ChaCha20 block. */
static void stir_block32(const u8 in[32])
{
    u32 nonce[3];
    u8 blk[64];
    u64 tsc = __rdtsc();
    for (int i = 0; i < 8; i++) {
        s_key[i] ^= rd_le32(in + i * 4);
    }
    s_seq++;
    nonce[0] = (u32)s_seq;
    nonce[1] = (u32)(s_seq >> 32);
    nonce[2] = (u32)(tsc ^ (tsc >> 32));
    chacha20_block(s_key, 0, nonce, blk);
    for (int i = 0; i < 8; i++) {
        s_key[i] = rd_le32(blk + i * 4);
    }
    secure_zero(blk, sizeof blk);
}

void csprng_stir(const void *data, usize len)
{
    const u8 *p = (const u8 *)data;
    u8 buf[32];
    while (len > 0) {
        usize take = len < 32 ? len : 32;
        memset(buf, 0, sizeof buf);
        memcpy(buf, p, take);
        stir_block32(buf);
        p += take;
        len -= take;
    }
    secure_zero(buf, sizeof buf);
}

static void csprng_seed_now(void)
{
    if (s_seeded) {
        return;
    }

    detect_hw_rng();

    /* Initial non-zero domain separator. */
    static const u32 k_init[8] = {
        0x50657472u, 0x614F532Du, 0x43535052u, 0x4E472D31u,
        0x9E3779B9u, 0x7F4A7C15u, 0xBF58476Du, 0x94D049BBu,
    };
    memcpy(s_key, k_init, sizeof s_key);
    s_seq = 1;

    /* Collect 512 bits of hardware entropy when RDSEED/RDRAND is available. */
    int hw_ok = 0;
    u64 hw[8];
    memset(hw, 0, sizeof hw);
    for (int i = 0; i < 8; i++) {
        u64 v = 0;
        if (hw_rand64(&v)) {
            hw[i] = v ^ __rdtsc();
            hw_ok++;
        } else {
            hw[i] = __rdtsc() ^ (time_us() << 17) ^ ((u64)i * 0x9E3779B97F4A7C15ull);
        }
    }
    csprng_stir(hw, sizeof hw);
    secure_zero(hw, sizeof hw);

    /* Mix boot environment details (addresses, memory map, ACPI RSDP, framebuffer). */
    u64 env[8] = {
        g_boot.fb_base,          g_boot.kernel_base, g_boot.kernel_size, g_boot.acpi_rsdp,
        (u64)(usize)g_boot.mmap, g_boot.mmap_size,   time_us(),          __rdtsc(),
    };
    csprng_stir(env, sizeof env);

    if (g_boot.mmap && g_boot.mmap_size > 0) {
        usize sample = g_boot.mmap_size < 4096 ? (usize)g_boot.mmap_size : 4096;
        csprng_stir(g_boot.mmap, sample);
    }

    /* Fallback timing-jitter pass if the CPU has neither RDSEED nor RDRAND. */
    if (hw_ok == 0) {
        u64 j[4];
        for (int round = 0; round < 32; round++) {
            for (int i = 0; i < 4; i++) {
                u64 t0 = __rdtsc();
                _mm_pause();
                j[i] = t0 ^ (__rdtsc() << 7) ^ time_us() ^ g_ticks;
            }
            csprng_stir(j, sizeof j);
        }
        secure_zero(j, sizeof j);
    }

    s_seeded = 1;
}

/* ------------------------------------------------------------ Public API */

int csprng_selftest(void)
{
    /* RFC 8439 Section 2.3.2 ChaCha20 block test vector. */
    static const u32 tv_key[8] = {
        0x03020100u, 0x07060504u, 0x0B0A0908u, 0x0F0E0D0Cu,
        0x13121110u, 0x17161514u, 0x1B1A1918u, 0x1F1E1D1Cu,
    };
    static const u32 tv_nonce[3] = {0x09000000u, 0x4A000000u, 0x00000000u};
    static const u8 exp_head[8] = {0x10, 0xF1, 0xE7, 0xE4, 0xD1, 0x3B, 0x59, 0x15};
    static const u8 exp_tail[8] = {0xCB, 0xD0, 0x83, 0xE8, 0xA2, 0x50, 0x3C, 0x4E};
    u8 out[64];
    chacha20_block(tv_key, 1u, tv_nonce, out);
    int ok = (memcmp(out, exp_head, 8) == 0 && memcmp(out + 56, exp_tail, 8) == 0);
    secure_zero(out, sizeof out);

    /* FIPS 180-4 SHA-256("abc") and RFC 4231 Test Case 2 HMAC-SHA256 self-test. */
    static const u8 exp_sha[32] = {
        0xBA, 0x78, 0x16, 0xBF, 0x8F, 0x01, 0xCF, 0xEA, 0x41, 0x41, 0x40,
        0xDE, 0x5D, 0xAE, 0x22, 0x23, 0xB0, 0x03, 0x61, 0xA3, 0x96, 0x17,
        0x7A, 0x9C, 0xB4, 0x10, 0xFF, 0x61, 0xF2, 0x00, 0x15, 0xAD,
    };
    static const u8 exp_hmac[32] = {
        0x5B, 0xDC, 0xC1, 0x46, 0xBF, 0x60, 0x75, 0x4E, 0x6A, 0x04, 0x24,
        0x26, 0x08, 0x95, 0x75, 0xC7, 0x5A, 0x00, 0x3F, 0x08, 0x9D, 0x27,
        0x39, 0x83, 0x9D, 0xEC, 0x58, 0xB9, 0x64, 0xEC, 0x38, 0x43,
    };
    u8 d[32];
    csprng_sha256("abc", 3, d);
    ok = ok && (memcmp(d, exp_sha, 32) == 0);
    csprng_hmac_sha256((const u8 *)"Jefe", 4, (const u8 *)"what do ya want for nothing?", 28, d);
    ok = ok && (memcmp(d, exp_hmac, 32) == 0);
    secure_zero(d, sizeof d);
    return ok;
}

void csprng_init(void)
{
    csprng_seed_now();

    if (!csprng_selftest()) {
        panic("csprng: ChaCha20 self-test failed");
    }

    kprintf("csprng: ChaCha20 initialized (entropy: %s)\n", s_has_rdseed ? "RDSEED+RDRAND"
                                                            : s_has_rdrand
                                                                ? "RDRAND"
                                                                : "timing jitter fallback");
}

void csprng_bytes(void *dst, usize len)
{
    if (!dst || !len) {
        return;
    }

    if (!s_seeded) {
        csprng_seed_now();
    }

    u8 *out = (u8 *)dst;
    while (len > 0) {
        /* Cap each key epoch at 16 MB so the 32-bit block counter never wraps. */
        usize chunk = len < (16u << 20) ? len : (16u << 20);

        u64 hw = 0;
        u64 tsc = __rdtsc();

        if (hw_rand64(&hw)) {
            s_key[0] ^= (u32)hw;
            s_key[1] ^= (u32)(hw >> 32);
        }

        s_key[2] ^= (u32)tsc;
        s_key[3] ^= (u32)(tsc >> 32);

        u32 req_key[8];
        memcpy(req_key, s_key, sizeof req_key);

        s_seq++;
        u32 nonce[3] = {
            (u32)s_seq,
            (u32)(s_seq >> 32),
            (u32)(time_us() ^ tsc),
        };

        /* Block 0: bytes 0..31 immediately replace s_key (fast key erasure);
           bytes 32..63 supply the first up to 32 bytes of output. */
        u8 blk[64];
        chacha20_block(req_key, 0u, nonce, blk);
        for (int i = 0; i < 8; i++) {
            s_key[i] = rd_le32(blk + i * 4);
        }

        usize first = chunk < 32 ? chunk : 32;
        memcpy(out, blk + 32, first);
        out += first;
        chunk -= first;
        len -= first;

        u32 ctr = 1u;
        while (chunk > 0) {
            chacha20_block(req_key, ctr++, nonce, blk);
            usize take = chunk < 64 ? chunk : 64;
            memcpy(out, blk, take);
            out += take;
            chunk -= take;
            len -= take;
        }

        secure_zero(req_key, sizeof req_key);
        secure_zero(blk, sizeof blk);
    }
}

u32 csprng_u32(void)
{
    u32 v = 0;
    csprng_bytes(&v, sizeof v);
    return v;
}

u64 csprng_u64(void)
{
    u64 v = 0;
    csprng_bytes(&v, sizeof v);
    return v;
}
