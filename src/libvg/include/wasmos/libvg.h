#ifndef WASMOS_LIBVG_H
#define WASMOS_LIBVG_H

/* libvg.h - SVG and TinyVG images, parsed into an opaque handle and
 * rasterized into RGBA, so that a caller in any language draws vector images
 * without nanosvg's linked shape lists crossing to it.
 *
 * SVG is parsed by nanosvg (libs/nanosvg); TinyVG is decoded by
 * src/shared/tinyvg into the same nanosvg image, so both formats rasterize
 * alike. nanosvg draws paths, basic shapes, solid fills and strokes, and linear
 * and radial gradients; it does not resolve CSS, <use>, <text>, clip paths,
 * masks or filters, which do not draw, nor `currentColor`, which draws grey.
 * TinyVG draws everything the format holds (tinyvg.h).
 *
 * Shared as libvg.wlp (docs/architecture/41-dynamic-libraries.md): a -pie C
 * module links -lvg, a fixed-layout main module in another language names
 * libvg.wlp in its manifest's [libraries] needed and declares these functions
 * as `env` imports (the bindings in the SDK's share/wasmos). A statically linked
 * C module links -lvg from libvg.a, which carries nanosvg and the TinyVG
 * decoder itself.
 *
 * Every function returns WASMOS_ERR_NONE (0) or a negative packed code: the
 * WASMOS_ERR_VG_* codes (abi/errors.yaml, domain vg), WASMOS_INVAL for a NULL
 * argument or an empty document, WASMOS_NOMEM. One rasterizer serves every
 * image, so the functions are for one thread of control at a time. */

#include <stdint.h>

/* The largest raster edge, in pixels: a 4096 x 4096 RGBA raster is 64 MiB,
 * and a larger edge's size would overflow a 32-bit size_t long before that
 * matters. */
#define WASMOS_VG_MAX_PX 4096u

typedef struct wasmos_vg wasmos_vg_t;

/* Parses the SVG document `svg` (`len` bytes, not NUL-terminated) at 96 DPI.
 * WASMOS_ERR_VG_SVG_INVALID when nanosvg cannot parse it or the image has no
 * shapes or no size. */
int32_t wasmos_vg_parse_svg(const void* svg, uint32_t len, wasmos_vg_t** out);

/* Decodes the TinyVG document `tvg` (`len` bytes).
 * WASMOS_ERR_VG_TVG_INVALID when the decoder refuses it or it draws nothing. */
int32_t wasmos_vg_parse_tvg(const void* tvg, uint32_t len, wasmos_vg_t** out);

/* Frees an image; NULL is ignored. */
void wasmos_vg_free(wasmos_vg_t* image);

/* The image's size in its own units (pixels at 96 DPI for SVG), both above 0. */
int32_t wasmos_vg_size(const wasmos_vg_t* image, float* width, float* height);

/* Rasterizes the image into the `width` x `height` RGBA pixels at `rgba`, rows
 * `stride` bytes apart: the pixels are cleared to transparent, then the image is
 * scaled to fit and centred. Bytes are R, G, B, A, not premultiplied. The color
 * of a pixel left transparent is unspecified: nanosvg gives it its neighbors'
 * color, so a scaled raster has no dark fringe; only its alpha is 0. The bytes
 * between a row's last pixel and `stride` are not written.
 * WASMOS_ERR_VG_SIZE when an edge is 0 or above WASMOS_VG_MAX_PX, or `stride`
 * is below width * 4. */
int32_t wasmos_vg_rasterize(const wasmos_vg_t* image, uint32_t width, uint32_t height,
                            uint8_t* rgba, uint32_t stride);

#endif /* WASMOS_LIBVG_H */
