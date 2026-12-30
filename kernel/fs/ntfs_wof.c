/* ntfs_wof.c -- strictly read-only WOF (CompactOS) chunk decompressors:
 *   - MS-XCA XPRESS Huffman (XPRESS4K / XPRESS8K / XPRESS16K)
 *   - WOF / WIM LZX (32 KB window, with E8 call-translation postprocessing)
 *
 * Caller holds g_ntfs mutex; all large decode tables live in static BSS so
 * kernel stack usage stays minimal and zero pages are allocated per chunk.
 */
#include "ntfs_wof.h"

static __inline u16 r16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static __inline u32 r32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static __inline void w32(u8 *p, u32 v)
{
    p[0] = (u8)(v & 0xFFu);
    p[1] = (u8)((v >> 8) & 0xFFu);
    p[2] = (u8)((v >> 16) & 0xFFu);
    p[3] = (u8)((v >> 24) & 0xFFu);
}

int ntfs_wof_parse_reparse(const u8 *buf, u32 len, u32 *out_alg, u32 *out_chunk_sz)
{
    if (!buf || len < 24) {
        return 0;
    }

    if (r32(buf + 0) != WOF_REPARSE_TAG) {
        return 0;
    }

    if (r32(buf + 8) != WOF_CURRENT_VERSION || r32(buf + 12) != WOF_PROVIDER_FILE) {
        return 0;
    }

    if (r32(buf + 16) != FILE_PROVIDER_CURRENT_VERSION) {
        return 0;
    }

    u32 alg = r32(buf + 20);
    u32 csz = 0;
    switch (alg) {
    case WOF_ALG_XPRESS4K: csz = 4096u; break;
    case WOF_ALG_LZX: csz = WOF_MAX_CHUNK_SZ; break;
    case WOF_ALG_XPRESS8K: csz = 8192u; break;
    case WOF_ALG_XPRESS16K: csz = 16384u; break;
    default: return 0;
    }

    if (out_alg) {
        *out_alg = alg;
    }

    if (out_chunk_sz) {
        *out_chunk_sz = csz;
    }

    return 1;
}

/* ------------------------------------------- Canonical Huffman Decoder */

#define HUFF_MAX_BITS  16
#define HUFF_FAST_BITS 10
#define HUFF_FAST_SZ   (1u << HUFF_FAST_BITS)
#define HUFF_MAX_SYMS  512

typedef struct HuffDec {
    u16 fast[HUFF_FAST_SZ]; /* (len << 10) | sym, or 0 if > HUFF_FAST_BITS */
    u32 first_code[HUFF_MAX_BITS + 1];
    u16 first_sym[HUFF_MAX_BITS + 1];
    u16 count[HUFF_MAX_BITS + 1];
    u16 syms[HUFF_MAX_SYMS];
    u32 max_bits;
} HuffDec;

static int huff_build(HuffDec *h, const u8 *lens, u32 nsyms, u32 max_bits)
{
    if (nsyms > HUFF_MAX_SYMS || max_bits > HUFF_MAX_BITS) {
        return 0;
    }

    memset(h->count, 0, sizeof h->count);
    memset(h->fast, 0, sizeof h->fast);
    h->max_bits = max_bits;

    u32 used = 0;
    for (u32 i = 0; i < nsyms; i++) {
        u8 l = lens[i];
        if (l > max_bits) {
            return 0;
        }

        if (l) {
            h->count[l]++;
            used++;
        }
    }

    if (used == 0) {
        return 1;
    }

    u32 code = 0, sym_idx = 0;
    u32 left = 1;
    for (u32 b = 1; b <= max_bits; b++) {
        left <<= 1;

        if (h->count[b] > left) {
            return 0;
        }

        left -= h->count[b];
        h->first_code[b] = code;
        h->first_sym[b] = (u16)sym_idx;
        code = (code + h->count[b]) << 1;
        sym_idx += h->count[b];
    }

    u16 next[HUFF_MAX_BITS + 1];
    for (u32 b = 1; b <= max_bits; b++) {
        next[b] = h->first_sym[b];
    }
    for (u32 s = 0; s < nsyms; s++) {
        u8 l = lens[s];
        if (l) {
            h->syms[next[l]++] = (u16)s;
        }
    }

    /* Populate fast lookup table for codes of length 1..HUFF_FAST_BITS. */
    u32 fb = max_bits < HUFF_FAST_BITS ? max_bits : HUFF_FAST_BITS;
    for (u32 b = 1; b <= fb; b++) {
        u32 c = h->first_code[b];
        u32 rep = 1u << (HUFF_FAST_BITS - b);
        u32 base_s = h->first_sym[b];
        for (u32 i = 0; i < h->count[b]; i++, c++) {
            u16 entry = (u16)((b << 10) | h->syms[base_s + i]);
            u32 idx = c << (HUFF_FAST_BITS - b);
            for (u32 r = 0; r < rep; r++) {
                h->fast[idx + r] = entry;
            }
        }
    }
    return 1;
}

/* ------------------------------------------- 16-bit LE MSB-first Bit Reader */

typedef struct BitReader {
    const u8 *src;
    u32 pos;
    u32 len;
    u32 bits; /* valid bits are left-aligned at bit 31 */
    int nbits;
} BitReader;

static __inline void br_refill(BitReader *br)
{
    while (br->nbits < 16) {
        u16 w = 0;

        if (br->pos + 2 <= br->len) {
            w = r16(br->src + br->pos);
            br->pos += 2;
        } else if (br->pos < br->len) {
            w = br->src[br->pos++];
        } else {
            /* Pad with zero words past end of stream (MS-XCA/LZX trailing bits). */
            br->nbits += 16;
            break;
        }

        br->bits |= (u32)w << (16 - br->nbits);
        br->nbits += 16;
    }
}

static __inline void br_init(BitReader *br, const u8 *src, u32 len, u32 start_pos)
{
    br->src = src;
    br->pos = start_pos;
    br->len = len;
    br->bits = 0;
    br->nbits = 0;
    /* Load initial two 16-bit words (32 bits total, matching MS-XCA / LZX). */
    for (int k = 0; k < 2; k++) {
        u16 w = 0;

        if (br->pos + 2 <= br->len) {
            w = r16(br->src + br->pos);
            br->pos += 2;
        } else if (br->pos < br->len) {
            w = br->src[br->pos++];
        }

        br->bits |= (u32)w << (16 - br->nbits);
        br->nbits += 16;
    }
}

static __inline u32 br_peek(const BitReader *br, u32 n) { return n ? (br->bits >> (32u - n)) : 0u; }

static __inline void br_drop(BitReader *br, u32 n)
{
    if (!n) {
        return;
    }

    br->bits <<= n;
    br->nbits -= (int)n;

    if (br->nbits < 16) {
        br_refill(br);
    }
}

static __inline u32 br_read(BitReader *br, u32 n)
{
    if (!n) {
        return 0;
    }

    if (n <= 16) {
        u32 v = br->bits >> (32u - n);
        br_drop(br, n);
        return v;
    }

    u32 hi = br_read(br, 16);
    u32 lo = br_read(br, n - 16);
    return (hi << (n - 16)) | lo;
}

static __inline int huff_decode(const HuffDec *h, BitReader *br)
{
    u32 top = br->bits >> (32u - HUFF_FAST_BITS);

    u16 fe = h->fast[top];
    if (fe) {
        br_drop(br, fe >> 10);
        return (int)(fe & 0x3FFu);
    }

    for (u32 b = HUFF_FAST_BITS + 1; b <= h->max_bits; b++) {
        u32 c = br->bits >> (32u - b);
        if (c >= h->first_code[b] && c - h->first_code[b] < h->count[b]) {
            br_drop(br, b);
            return (int)h->syms[h->first_sym[b] + (c - h->first_code[b])];
        }
    }
    return -1;
}

/* ------------------------------------------- MS-XCA XPRESS Huffman */

static HuffDec s_xpress_huff;

static int wof_decompress_xpress_huff(const u8 *src, u32 src_len, u8 *dst, u32 dst_len)
{
    if (src_len < 256) {
        return 0;
    }

    u8 lens[512];
    for (u32 i = 0; i < 256; i++) {
        lens[2 * i + 0] = src[i] & 0xFu;
        lens[2 * i + 1] = src[i] >> 4;
    }

    if (!huff_build(&s_xpress_huff, lens, 512, 15)) {
        return 0;
    }

    BitReader br;
    br_init(&br, src, src_len, 256);

    u32 out = 0;
    while (out < dst_len) {
        int sym = huff_decode(&s_xpress_huff, &br);
        if (sym < 0) {
            return 0;
        }

        if (sym < 256) {
            dst[out++] = (u8)sym;
            continue;
        }

        u32 s = (u32)(sym - 256);
        u32 mlen = s & 0xFu;

        u32 obits = s >> 4;
        if (obits > 15) {
            return 0;
        }

        /* Extra length bytes come directly from the byte cursor (after prefetched u16s). */
        if (mlen == 15) {
            if (br.pos >= br.len) {
                return 0;
            }

            u8 b = br.src[br.pos++];
            if (b != 255) {
                mlen = (u32)b + 15u;
            } else {
                if (br.pos + 2 > br.len) {
                    return 0;
                }

                u16 v16 = r16(br.src + br.pos);
                br.pos += 2;

                if (v16 != 0) {
                    mlen = v16;
                } else {
                    if (br.pos + 4 > br.len) {
                        return 0;
                    }

                    mlen = r32(br.src + br.pos);
                    br.pos += 4;
                }
            }
        }

        mlen += 3;

        u32 extra = obits ? br_read(&br, obits) : 0u;

        u32 off = (1u << obits) + extra;
        if (off == 0 || off > out || mlen > dst_len - out) {
            return 0;
        }

        for (u32 i = 0; i < mlen; i++) {
            dst[out + i] = dst[out - off + i];
        }
        out += mlen;
    }
    return out == dst_len ? 1 : 0;
}

/* ------------------------------------------- WOF / WIM LZX (32 KB window) */

#define LZX_NUM_POS_SLOTS 30u
#define LZX_MAIN_SYMS     (256u + LZX_NUM_POS_SLOTS * 8u) /* 496 */
#define LZX_LEN_SYMS      249u
#define LZX_ALIGN_SYMS    8u
#define LZX_PRE_SYMS      20u

static const u8 k_lzx_extra_bits[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                        6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static const u32 k_lzx_pos_base[30] = {
    0,   1,   2,   3,   4,   6,    8,    12,   16,   24,   32,   48,   64,    96,    128,
    192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576};

static struct {
    HuffDec pre;
    HuffDec main_t;
    HuffDec len_t;
    HuffDec align_t;
    u8 main_lens[LZX_MAIN_SYMS];
    u8 len_lens[LZX_LEN_SYMS];
} s_lzx;

static int lzx_read_lens(BitReader *br, u8 *lens, u32 first, u32 last)
{
    u8 pre_lens[LZX_PRE_SYMS];
    for (u32 i = 0; i < LZX_PRE_SYMS; i++) {
        pre_lens[i] = (u8)br_read(br, 4);
    }

    if (!huff_build(&s_lzx.pre, pre_lens, LZX_PRE_SYMS, 15)) {
        return 0;
    }

    u32 i = first;
    while (i < last) {
        int sym = huff_decode(&s_lzx.pre, br);
        if (sym < 0) {
            return 0;
        }

        if (sym == 17) {
            u32 run = br_read(br, 4) + 4u;
            if (run > last - i) {
                run = last - i;
            }

            for (u32 k = 0; k < run; k++) {
                lens[i++] = 0;
            }
        } else if (sym == 18) {
            u32 run = br_read(br, 5) + 20u;
            if (run > last - i) {
                run = last - i;
            }

            for (u32 k = 0; k < run; k++) {
                lens[i++] = 0;
            }
        } else if (sym == 19) {
            u32 run = br_read(br, 1) + 4u;

            int val = huff_decode(&s_lzx.pre, br);
            if (val < 0 || val > 16) {
                return 0;
            }

            u8 nl = (u8)(((int)lens[i] - val + 17) % 17);

            if (run > last - i) {
                run = last - i;
            }

            for (u32 k = 0; k < run; k++) {
                lens[i++] = nl;
            }
        } else if (sym <= 16) {
            lens[i] = (u8)(((int)lens[i] - sym + 17) % 17);
            i++;
        } else {
            return 0;
        }
    }
    return 1;
}

/* WIM / WOF LZX E8 call-translation postprocessing (translation size 12,000,000). */
static void lzx_postprocess(u8 *out, u32 out_len)
{
    const i32 filesize = 12000000;

    if (out_len <= 10u) {
        return;
    }

    u32 limit = out_len - 10u;
    for (u32 pos = 0; pos < limit;) {
        if (out[pos] == 0xE8u) {
            i32 abs_off = (i32)r32(out + pos + 1);
            if (abs_off >= -(i32)pos && abs_off < filesize) {
                i32 rel_off = (abs_off >= 0) ? (abs_off - (i32)pos) : (abs_off + filesize);
                w32(out + pos + 1, (u32)rel_off);
            }

            pos += 5u;
        } else {
            pos++;
        }
    }
}

static int wof_decompress_lzx(const u8 *src, u32 src_len, u8 *dst, u32 dst_len)
{
    if (dst_len > WOF_MAX_CHUNK_SZ) {
        return 0;
    }

    memset(s_lzx.main_lens, 0, sizeof s_lzx.main_lens);
    memset(s_lzx.len_lens, 0, sizeof s_lzx.len_lens);

    BitReader br;
    br_init(&br, src, src_len, 0);

    u32 r0 = 1, r1 = 1, r2 = 1;
    u32 out = 0;

    while (out < dst_len) {
        u32 btype = br_read(&br, 3);
        u32 is_def = br_read(&br, 1);

        u32 bsize = is_def ? WOF_MAX_CHUNK_SZ : br_read(&br, 16);
        if (bsize == 0) {
            return 0;
        }

        if (bsize > dst_len - out) {
            bsize = dst_len - out;
        }

        if (btype == 3u) {
            /* Uncompressed block: align to next 16-bit word boundary (consuming 1..16 bits). */
            u32 drop = (u32)(br.nbits & 15);
            if (drop == 0) {
                drop = 16;
            }

            /* Rewind any unread full 16-bit words from the bit buffer back to byte cursor. */
            br.nbits -= (int)drop;

            u32 unread_bytes = (u32)(br.nbits / 8);
            if (unread_bytes > br.pos) {
                return 0;
            }

            br.pos -= unread_bytes;

            if (br.pos + 12u + bsize > br.len) {
                return 0;
            }

            r0 = r32(br.src + br.pos + 0);
            r1 = r32(br.src + br.pos + 4);
            r2 = r32(br.src + br.pos + 8);
            br.pos += 12u;
            memcpy(dst + out, br.src + br.pos, bsize);
            br.pos += bsize;

            if (bsize & 1u) {
                if (br.pos < br.len) {
                    br.pos++;
                }
            }

            out += bsize;

            if (out < dst_len) {
                br_init(&br, src, src_len, br.pos);
            }

            continue;
        }

        if (btype != 1u && btype != 2u) {
            return 0;
        }

        if (btype == 2u) {
            u8 alens[LZX_ALIGN_SYMS];
            for (u32 i = 0; i < LZX_ALIGN_SYMS; i++) {
                alens[i] = (u8)br_read(&br, 3);
            }

            if (!huff_build(&s_lzx.align_t, alens, LZX_ALIGN_SYMS, 7)) {
                return 0;
            }
        }

        if (!lzx_read_lens(&br, s_lzx.main_lens, 0, 256)) {
            return 0;
        }

        if (!lzx_read_lens(&br, s_lzx.main_lens, 256, LZX_MAIN_SYMS)) {
            return 0;
        }

        if (!huff_build(&s_lzx.main_t, s_lzx.main_lens, LZX_MAIN_SYMS, 16)) {
            return 0;
        }

        if (!lzx_read_lens(&br, s_lzx.len_lens, 0, LZX_LEN_SYMS)) {
            return 0;
        }

        if (!huff_build(&s_lzx.len_t, s_lzx.len_lens, LZX_LEN_SYMS, 16)) {
            return 0;
        }

        u32 block_end = out + bsize;
        while (out < block_end) {
            int sym = huff_decode(&s_lzx.main_t, &br);
            if (sym < 0) {
                return 0;
            }

            if (sym < 256) {
                dst[out++] = (u8)sym;
                continue;
            }

            u32 ms = (u32)(sym - 256);
            u32 pslot = ms >> 3;
            u32 lhdr = ms & 7u;

            if (pslot >= LZX_NUM_POS_SLOTS) {
                return 0;
            }

            u32 mlen = lhdr + 2u;

            if (lhdr == 7u) {
                int lsym = huff_decode(&s_lzx.len_t, &br);
                if (lsym < 0) {
                    return 0;
                }

                mlen = (u32)lsym + 9u;
            }

            u32 off = 0;

            if (pslot == 0u) {
                off = r0;
            } else if (pslot == 1u) {
                off = r1;
                r1 = r0;
                r0 = off;
            } else if (pslot == 2u) {
                off = r2;
                r2 = r0;
                r0 = off;
            } else {
                u32 eb = k_lzx_extra_bits[pslot];
                u32 formatted = k_lzx_pos_base[pslot];

                if (btype == 2u && eb >= 3u) {
                    u32 verb = eb > 3u ? br_read(&br, eb - 3u) : 0u;

                    int al = huff_decode(&s_lzx.align_t, &br);
                    if (al < 0) {
                        return 0;
                    }

                    formatted += (verb << 3) + (u32)al;
                } else if (eb > 0u) {
                    formatted += br_read(&br, eb);
                }

                if (formatted < 2u) {
                    return 0;
                }

                off = formatted - 2u;
                r2 = r1;
                r1 = r0;
                r0 = off;
            }

            if (off == 0 || off > out || mlen > block_end - out) {
                return 0;
            }

            for (u32 i = 0; i < mlen; i++) {
                dst[out + i] = dst[out - off + i];
            }
            out += mlen;
        }
    }

    if (out != dst_len) {
        return 0;
    }

    lzx_postprocess(dst, dst_len);
    return 1;
}

int ntfs_wof_decompress(u32 alg, const u8 *src, u32 src_len, u8 *dst, u32 dst_len)
{
    if (!src || !dst || !dst_len) {
        return 0;
    }

    if (src_len == dst_len) {
        memcpy(dst, src, dst_len);
        return 1;
    }

    if (alg == WOF_ALG_LZX) {
        return wof_decompress_lzx(src, src_len, dst, dst_len);
    }

    if (alg == WOF_ALG_XPRESS4K || alg == WOF_ALG_XPRESS8K || alg == WOF_ALG_XPRESS16K) {
        return wof_decompress_xpress_huff(src, src_len, dst, dst_len);
    }

    return 0;
}
