/* wifi_crypto.h -- Self-contained WPA2-PSK (802.11i) cryptographic primitives.
 *
 * Implements:
 *   - SHA-1 (FIPS 180-4) & HMAC-SHA1 (RFC 2104)
 *   - PBKDF2-HMAC-SHA1 (RFC 2898, 4096 rounds for WPA2 PMK derivation)
 *   - IEEE 802.11i PRF-384 (PTK = KCK[16] || KEK[16] || TK[16])
 *   - AES-128 block cipher (FIPS 197)
 *   - AES Key Wrap / Unwrap (RFC 3394, for EAPOL M3 GTK decryption)
 *   - AES-CCMP-128 encrypt/decrypt (RFC 3610 / IEEE 802.11i)
 */
#pragma once
#include "kernel.h"

void wifi_zero(void *p, usize n);
int  wifi_ct_eq(const void *a, const void *b, usize n);

/* SHA-1 / HMAC-SHA1 / PBKDF2 / PRF-384 */
void wifi_sha1(const u8 *data, usize len, u8 out[20]);
void wifi_hmac_sha1(const u8 *key, usize klen, const u8 *msg, usize mlen, u8 out[20]);
void wifi_pbkdf2_sha1(const char *pass, usize pass_len,
                      const u8 *ssid, usize ssid_len,
                      u32 iters, u8 out[32]);
void wifi_prf384(const u8 pmk[32], const char *label,
                 const u8 *data, usize dlen, u8 out[48]);

/* AES-128 & RFC 3394 AES Key Wrap / Unwrap */
typedef struct WifiAes128 {
    u32 rk[44];
} WifiAes128;

void wifi_aes128_init(WifiAes128 *ctx, const u8 key[16]);
void wifi_aes128_enc(const WifiAes128 *ctx, const u8 in[16], u8 out[16]);
void wifi_aes128_dec(const WifiAes128 *ctx, const u8 in[16], u8 out[16]);

int  wifi_aes_wrap(const u8 kek[16], const u8 *plain, usize nbytes, u8 *cipher);
int  wifi_aes_unwrap(const u8 kek[16], const u8 *cipher, usize nbytes, u8 *plain);

/* IEEE 802.11i AES-CCMP-128 (48-bit PN, 8-byte CCMP header, 8-byte MIC).
 *   hdr:     full 802.11 MAC header (24, 26, 30, or 32 bytes; Protected bit set)
 *   hdr_len: length of MAC header
 *   plain / cipher: payload after MAC header (cipher includes 8B CCMP hdr + 8B MIC)
 * Returns output payload length (>0) on success, 0 on failure/bad MIC. */
u32  wifi_ccmp_encrypt(const u8 tk[16], u64 pn, u8 key_id,
                       const u8 *hdr, u32 hdr_len,
                       const u8 *plain, u32 plain_len,
                       u8 *out_ccmp, u32 out_cap);

u32  wifi_ccmp_decrypt(const u8 tk[16],
                       const u8 *hdr, u32 hdr_len,
                       const u8 *in_ccmp, u32 in_len,
                       u8 *out_plain, u32 out_cap,
                       u64 *out_pn, u8 *out_key_id);

/* Run RFC/FIPS/802.11i known-answer self-tests. Returns 1 on pass, 0 on fail. */
int  wifi_crypto_selftest(void);
