/* browser_img.h - WebP (libwebp) and SVG (LunaSVG) decoders for PetraOS browser. */
#ifndef PETRA_BROWSER_IMG_H
#define PETRA_BROWSER_IMG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Registers bundled fonts with LunaSVG (idempotent). */
void bimg_init(void);

int  bimg_is_webp_bytes(const unsigned char *data, size_t len);
int  bimg_is_svg_bytes(const unsigned char *data, size_t len);

/* Decodes WebP or SVG bytes into VirtualAlloc'd 0xAARRGGBB top-down pixels
 * (compatible with bdoc_free_pixels()). req_w / req_h are optional target
 * dimensions for SVG (pass 0 to use intrinsic SVG size). Returns 1 on success. */
int  bimg_decode_extra(const unsigned char *data, size_t len,
                       int req_w, int req_h,
                       int *out_w, int *out_h, int *out_alpha,
                       unsigned int **out_px);

#ifdef __cplusplus
}
#endif
#endif /* PETRA_BROWSER_IMG_H */
