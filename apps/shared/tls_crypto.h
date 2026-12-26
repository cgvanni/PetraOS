/* tls_crypto.h - self-contained cryptographic primitives for PetraOS TLS.
 *
 * Pure C with zero third-party dependencies. Provides CSPRNG, SHA-256/384/512,
 * HMAC, HKDF (RFC 5869 / RFC 8446), TLS 1.2 PRF (RFC 5246), AES-128/256-GCM,
 * ChaCha20-Poly1305 (RFC 8439), X25519 (RFC 7748), P-256 ECDH & ECDSA, and
 * RSA PKCS#1 v1.5 & PSS signature verification up to 4096-bit moduli.
 */
#ifndef PETRA_TLS_CRYPTO_H
#define PETRA_TLS_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

/* Constant-time equality check (returns 1 if equal, 0 otherwise). */
int  tls_ct_memeq(const uint8_t *a, const uint8_t *b, size_t n);
void tls_memzero(void *p, size_t n);

/* CSPRNG: ChaCha20 DRBG seeded via BCryptGenRandom + system entropy. */
void tls_random_bytes(uint8_t *out, size_t n);

/* Hash algorithms (enum values equal digest size in bytes). */
typedef enum TlsHashAlg {
    TLS_HASH_SHA256 = 32,
    TLS_HASH_SHA384 = 48,
    TLS_HASH_SHA512 = 64
} TlsHashAlg;

typedef struct TlsSha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t  buf[64];
    size_t   n;
} TlsSha256;

typedef struct TlsSha512 {
    uint64_t h[8];
    uint64_t len_lo;
    uint64_t len_hi;
    uint8_t  buf[128];
    size_t   n;
    int      is384;
} TlsSha512;

typedef struct TlsHashCtx {
    TlsHashAlg alg;
    union {
        TlsSha256 s256;
        TlsSha512 s512;
    } u;
} TlsHashCtx;

void tls_sha256_init(TlsSha256 *s);
void tls_sha256_update(TlsSha256 *s, const void *data, size_t n);
void tls_sha256_final(TlsSha256 *s, uint8_t out[32]);
void tls_sha256(const void *data, size_t n, uint8_t out[32]);

void tls_sha384_init(TlsSha512 *s);
void tls_sha384_update(TlsSha512 *s, const void *data, size_t n);
void tls_sha384_final(TlsSha512 *s, uint8_t out[48]);
void tls_sha384(const void *data, size_t n, uint8_t out[48]);

void tls_sha512_init(TlsSha512 *s);
void tls_sha512_update(TlsSha512 *s, const void *data, size_t n);
void tls_sha512_final(TlsSha512 *s, uint8_t out[64]);
void tls_sha512(const void *data, size_t n, uint8_t out[64]);

void tls_hash_init(TlsHashCtx *ctx, TlsHashAlg alg);
void tls_hash_update(TlsHashCtx *ctx, const void *data, size_t n);
void tls_hash_final(TlsHashCtx *ctx, uint8_t *out);
void tls_hash_snapshot(const TlsHashCtx *ctx, uint8_t *out);
void tls_hash_oneshot(TlsHashAlg alg, const void *data, size_t n, uint8_t *out);

/* HMAC, HKDF (RFC 5869 + RFC 8446), and TLS 1.2 PRF (RFC 5246). */
void tls_hmac(TlsHashAlg alg, const uint8_t *key, size_t key_len,
              const uint8_t *data, size_t data_len, uint8_t *out);
void tls_hkdf_extract(TlsHashAlg alg, const uint8_t *salt, size_t salt_len,
                      const uint8_t *ikm, size_t ikm_len, uint8_t *prk);
void tls_hkdf_expand(TlsHashAlg alg, const uint8_t *prk, size_t prk_len,
                     const uint8_t *info, size_t info_len,
                     uint8_t *okm, size_t okm_len);
void tls_hkdf_expand_label(TlsHashAlg alg, const uint8_t *secret, size_t secret_len,
                           const char *label, const uint8_t *ctx, size_t ctx_len,
                           uint8_t *out, size_t out_len);
void tls_prf(TlsHashAlg alg, const uint8_t *secret, size_t secret_len,
             const char *label, const uint8_t *seed, size_t seed_len,
             uint8_t *out, size_t out_len);

/* AES-128-GCM and AES-256-GCM (key_len = 16 or 32, iv = 12 bytes, tag = 16 bytes). */
void tls_aes_gcm_encrypt(const uint8_t *key, size_t key_len, const uint8_t iv[12],
                         const uint8_t *aad, size_t aad_len,
                         const uint8_t *pt, size_t pt_len,
                         uint8_t *ct, uint8_t tag[16]);
int  tls_aes_gcm_decrypt(const uint8_t *key, size_t key_len, const uint8_t iv[12],
                         const uint8_t *aad, size_t aad_len,
                         const uint8_t *ct, size_t ct_len,
                         const uint8_t tag[16], uint8_t *pt);

/* ChaCha20-Poly1305 AEAD (RFC 8439). */
void tls_chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12],
                                   const uint8_t *aad, size_t aad_len,
                                   const uint8_t *pt, size_t pt_len,
                                   uint8_t *ct, uint8_t tag[16]);
int  tls_chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12],
                                   const uint8_t *aad, size_t aad_len,
                                   const uint8_t *ct, size_t ct_len,
                                   const uint8_t tag[16], uint8_t *pt);

/* X25519 (RFC 7748). Returns 0 on success, -1 on all-zero shared secret. */
int  tls_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t u[32]);
void tls_x25519_keygen(uint8_t priv[32], uint8_t pub[32]);

/* NIST P-256 (secp256r1) ECDH and ECDSA verification.
 * Public keys are 65-byte uncompressed SEC1 points (0x04 || x[32] || y[32]). */
void tls_p256_keygen(uint8_t priv[32], uint8_t pub[65]);
int  tls_p256_ecdh(uint8_t shared[32], const uint8_t priv[32], const uint8_t peer_pub[65]);
int  tls_p256_point_valid(const uint8_t pub[65]);
int  tls_p256_ecdsa_verify(const uint8_t pub[65], const uint8_t *hash, size_t hash_len,
                           const uint8_t *r_bytes, size_t r_len,
                           const uint8_t *s_bytes, size_t s_len);

/* NIST P-384 (secp384r1) ECDSA verification.
 * Public keys are 97-byte uncompressed SEC1 points (0x04 || x[48] || y[48]). */
int  tls_p384_point_valid(const uint8_t pub[97]);
int  tls_p384_ecdsa_verify(const uint8_t pub[97], const uint8_t *hash, size_t hash_len,
                           const uint8_t *r_bytes, size_t r_len,
                           const uint8_t *s_bytes, size_t s_len);

/* RSA signature verification (up to 4096-bit modulus). Returns 0 if valid, -1 otherwise. */
int  tls_rsa_pkcs1_verify(const uint8_t *n, size_t n_len, const uint8_t *e, size_t e_len,
                          TlsHashAlg alg, const uint8_t *hash,
                          const uint8_t *sig, size_t sig_len);
int  tls_rsa_pss_verify(const uint8_t *n, size_t n_len, const uint8_t *e, size_t e_len,
                        TlsHashAlg alg, size_t salt_len, const uint8_t *hash,
                        const uint8_t *sig, size_t sig_len);

/* Run RFC test vectors for all cryptographic primitives. Returns 0 on pass. */
int  tls_crypto_selftest(char *err, size_t err_cap);

#endif /* PETRA_TLS_CRYPTO_H */
