/* ntfs_wof.h -- strictly read-only WOF (Windows Overlay Filter / CompactOS)
 * decompression helpers for kernel/fs/ntfs.c.
 *
 * Supports all 4 FILE_PROVIDER_EXTERNAL_INFO_V1 algorithms:
 *   0 = XPRESS4K  (4 KB chunks, MS-XCA XPRESS Huffman)
 *   1 = LZX       (32 KB chunks, WOF/WIM LZX)
 *   2 = XPRESS8K  (8 KB chunks, MS-XCA XPRESS Huffman)
 *   3 = XPRESS16K (16 KB chunks, MS-XCA XPRESS Huffman)
 */
#pragma once
#include "kernel.h"

#define WOF_REPARSE_TAG   0x80000017u
#define WOF_ALG_XPRESS4K  0u
#define WOF_ALG_LZX       1u
#define WOF_ALG_XPRESS8K  2u
#define WOF_ALG_XPRESS16K 3u
#define WOF_MAX_CHUNK_SZ  32768u

/* Parse a $REPARSE_POINT (0xC0) payload. Returns 1 if it is a supported WOF
   file-provider reparse point and fills *out_alg and *out_chunk_sz; else 0. */
int ntfs_wof_parse_reparse(const u8 *buf, u32 len, u32 *out_alg, u32 *out_chunk_sz);

/* Decompress one WOF chunk (caller holds g_ntfs mutex). Returns 1 on exact
   decompression of dst_len bytes, 0 on error. */
int ntfs_wof_decompress(u32 alg, const u8 *src, u32 src_len, u8 *dst, u32 dst_len);
