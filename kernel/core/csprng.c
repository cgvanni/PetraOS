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
 * HMAC challenge nonces, and WPA2-PSK SNonce).
 */
#include "kernel.h"

static u32 s_key[8];
static u64 s_seq;
static int s_seeded;
static int s_has_rdseed;
static int s_has_rdrand;

/* ------------------------------------------------------------ ChaCha20 core */

static __inline u32 rotl32(u32 v, int n)
{
    return (v << n) | (v >> (32 - n));
}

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

static void secure_zero(void *ptr, usize len)
{
    volatile u8 *p = (volatile u8 *)ptr;
    while (len--) *p++ = 0;
}

#define QR(x, a, b, c, d) do {                        \
    x[a] += x[b]; x[d] = rotl32(x[d] ^ x[a], 16);     \
    x[c] += x[d]; x[b] = rotl32(x[b] ^ x[c], 12);     \
    x[a] += x[b]; x[d] = rotl32(x[d] ^ x[a],  8);     \
    x[c] += x[d]; x[b] = rotl32(x[b] ^ x[c],  7);     \
} while (0)

static void chacha20_block(const u32 key[8], u32 ctr, const u32 nonce[3], u8 out[64])
{
    u32 st[16], x[16];
    st[0]  = 0x61707865u; /* "expa" */
    st[1]  = 0x3320646Eu; /* "nd 3" */
    st[2]  = 0x79622D32u; /* "2-by" */
    st[3]  = 0x6B206574u; /* "te k" */
    for (int i = 0; i < 8; i++) st[4 + i] = key[i];
    st[12] = ctr;
    st[13] = nonce[0];
    st[14] = nonce[1];
    st[15] = nonce[2];
    memcpy(x, st, sizeof x);

    for (int i = 0; i < 10; i++) {
        QR(x, 0, 4,  8, 12); QR(x, 1, 5,  9, 13);
        QR(x, 2, 6, 10, 14); QR(x, 3, 7, 11, 15);
        QR(x, 0, 5, 10, 15); QR(x, 1, 6, 11, 12);
        QR(x, 2, 7,  8, 13); QR(x, 3, 4,  9, 14);
    }
    for (int i = 0; i < 16; i++)
        wr_le32(out + i * 4, x[i] + st[i]);

    secure_zero(st, sizeof st);
    secure_zero(x, sizeof x);
}

#undef QR

/* ------------------------------------------------------------ Hardware entropy */

static void detect_hw_rng(void)
{
    int c[4] = { 0 };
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
            if (_rdseed64_step(&v)) { *out = (u64)v; return 1; }
            _mm_pause();
        }
    }
    if (s_has_rdrand) {
        for (int i = 0; i < 16; i++) {
            if (_rdrand64_step(&v)) { *out = (u64)v; return 1; }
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
    for (int i = 0; i < 8; i++)
        s_key[i] ^= rd_le32(in + i * 4);
    s_seq++;
    nonce[0] = (u32)s_seq;
    nonce[1] = (u32)(s_seq >> 32);
    nonce[2] = (u32)(tsc ^ (tsc >> 32));
    chacha20_block(s_key, 0, nonce, blk);
    for (int i = 0; i < 8; i++)
        s_key[i] = rd_le32(blk + i * 4);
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
    if (s_seeded) return;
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
        g_boot.fb_base,
        g_boot.kernel_base,
        g_boot.kernel_size,
        g_boot.acpi_rsdp,
        (u64)(usize)g_boot.mmap,
        g_boot.mmap_size,
        time_us(),
        __rdtsc(),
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
    static const u32 tv_nonce[3] = { 0x09000000u, 0x4A000000u, 0x00000000u };
    static const u8 exp_head[8] = { 0x10, 0xF1, 0xE7, 0xE4, 0xD1, 0x3B, 0x59, 0x15 };
    static const u8 exp_tail[8] = { 0xCB, 0xD0, 0x83, 0xE8, 0xA2, 0x50, 0x3C, 0x4E };
    u8 out[64];
    chacha20_block(tv_key, 1u, tv_nonce, out);
    int ok = (memcmp(out, exp_head, 8) == 0 && memcmp(out + 56, exp_tail, 8) == 0);
    secure_zero(out, sizeof out);
    return ok;
}

void csprng_init(void)
{
    csprng_seed_now();
    if (!csprng_selftest())
        panic("csprng: ChaCha20 self-test failed");
    kprintf("csprng: ChaCha20 initialized (entropy: %s)\n",
            s_has_rdseed ? "RDSEED+RDRAND" : s_has_rdrand ? "RDRAND" : "timing jitter fallback");
}

void csprng_bytes(void *dst, usize len)
{
    if (!dst || !len) return;
    if (!s_seeded) csprng_seed_now();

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
        for (int i = 0; i < 8; i++)
            s_key[i] = rd_le32(blk + i * 4);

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
