#ifndef WASMOS_LIBVECTOR_H
#define WASMOS_LIBVECTOR_H

/* libvector.h - 2D vector graphics: paths filled and stroked with colours and
 * gradients, and text, rendered into premultiplied RGBA pixels by Vello's CPU
 * renderer (vello_cpu 0.5.0, linebender/vello, Apache-2.0 OR MIT) at the scalar
 * level, so the bytes are the same on every architecture.
 *
 * Shared as libvector.wlp (docs/architecture/41-dynamic-libraries.md), built
 * from a Rust crate (src/libvector): a -pie C module links -lvector, a
 * fixed-layout main module names libvector.wlp in its manifest's [libraries]
 * needed and declares these functions as `env` imports. There is no static
 * libvector.a: the library carries its own copy of Rust's core and alloc,
 * which a statically linked Rust module would duplicate.
 * TODO(#1301): no Zig, Rust, Go or AssemblyScript binding is staged; a
 * program in those languages declares the imports itself.
 *
 * Coordinates are pixels, x right and y down, as doubles; every one must be
 * finite and at most WASMOS_VECTOR_MAX_COORD in magnitude, as must radii,
 * stroke widths, font sizes and gradient points, and the extent of what a
 * fill, stroke or text records once the transform maps it. Colours are
 * 0xRRGGBBAA with straight (not premultiplied) alpha.
 *
 * A canvas records a scene: a path is built point by point, then filled or
 * stroked with the canvas's current paint, stroke, fill rule and transform,
 * which records it and starts a new path. wasmos_vector_render rasterises
 * everything recorded since the last wasmos_vector_reset into the canvas's
 * pixels. A new canvas, and one just reset, holds an empty scene and draws in
 * opaque black, strokes 1 px wide with bevel joins and butt caps, fills by the
 * non-zero rule and has the identity transform.
 *
 * Every function that returns int32_t returns WASMOS_ERR_NONE (0) or a
 * negative packed code: a WASMOS_ERR_VECTOR_* code (abi/errors.yaml, domain
 * vector), or WASMOS_INVAL for a NULL argument, a non-finite number, a
 * negative radius, width or size, or an unknown join, cap or fill rule. A
 * failed call changes nothing. Memory the library cannot allocate within
 * those bounds traps the process, as any Rust allocation failure does. */

#include <stdint.h>

/* The largest canvas edge, in pixels: vello_cpu sizes its contexts in 16 bits. */
#define WASMOS_VECTOR_MAX_PX 65535u

/* The most bytes of pixels a canvas holds (width * height * 4): the largest
 * size a wasm32 allocation can describe. */
#define WASMOS_VECTOR_MAX_BYTES 2147483647u

/* The largest magnitude, in pixels, of any coordinate, radius, width, font
 * size or gradient point, and of anything recorded once the transform maps
 * it (WASMOS_ERR_VECTOR_RANGE beyond it): 2^24, where vello_cpu's f32 device
 * coordinates still resolve whole pixels, and the bound on how many segments
 * a shape or curve is cut into. */
#define WASMOS_VECTOR_MAX_COORD 16777216.0

/* Joins of a stroke's segments (wasmos_vector_set_stroke). */
#define WASMOS_VECTOR_JOIN_MITER 0u /* miter limit 4, beveled beyond it */
#define WASMOS_VECTOR_JOIN_ROUND 1u
#define WASMOS_VECTOR_JOIN_BEVEL 2u

/* Caps of a stroke's open ends (wasmos_vector_set_stroke). */
#define WASMOS_VECTOR_CAP_BUTT 0u
#define WASMOS_VECTOR_CAP_SQUARE 1u
#define WASMOS_VECTOR_CAP_ROUND 2u

/* Fill rules (wasmos_vector_set_fill_rule). */
#define WASMOS_VECTOR_FILL_NONZERO 0u
#define WASMOS_VECTOR_FILL_EVEN_ODD 1u

typedef struct wasmos_vector_canvas wasmos_vector_canvas_t;
typedef struct wasmos_vector_font wasmos_vector_font_t;

/* --- Canvas, scene and pixels ------------------------------------------- */

/* A `width` x `height` canvas, its pixels transparent, in *out.
 * WASMOS_ERR_VECTOR_SIZE when an edge is 0 or above WASMOS_VECTOR_MAX_PX, or
 * width * height * 4 is above WASMOS_VECTOR_MAX_BYTES. */
int32_t wasmos_vector_canvas_new(uint32_t width, uint32_t height, wasmos_vector_canvas_t** out);

/* Frees a canvas and its pixels; NULL is ignored. */
void wasmos_vector_canvas_free(wasmos_vector_canvas_t* canvas);

/* Starts a new scene: drops what was recorded and the path being built, and
 * restores the initial paint, stroke, fill rule and transform. The pixels keep
 * the last render. */
int32_t wasmos_vector_reset(wasmos_vector_canvas_t* canvas);

/* Rasterises the recorded scene into the canvas's pixels, which are cleared to
 * transparent first. The scene stays recorded. */
int32_t wasmos_vector_render(wasmos_vector_canvas_t* canvas);

/* The canvas's pixels: width * height of them, rows top to bottom with no gap,
 * each four bytes R, G, B, A with premultiplied alpha, at a 16-byte-aligned
 * address. Valid until the next wasmos_vector_render or
 * wasmos_vector_canvas_free. NULL for a NULL canvas. */
const uint8_t* wasmos_vector_pixels(const wasmos_vector_canvas_t* canvas);

/* --- The path being built ------------------------------------------------ */

/* Starts a subpath at (x, y). */
int32_t wasmos_vector_move_to(wasmos_vector_canvas_t* canvas, double x, double y);

/* A straight segment, a cubic Bezier segment through the control points
 * (x1, y1) and (x2, y2), and a segment back to the subpath's start, each from
 * the current point. WASMOS_ERR_VECTOR_NO_POINT when the path is empty: it
 * starts with wasmos_vector_move_to, a circle or a rounded rectangle. After a
 * close, the current point is the closed subpath's start. */
int32_t wasmos_vector_line_to(wasmos_vector_canvas_t* canvas, double x, double y);
int32_t wasmos_vector_cubic_to(wasmos_vector_canvas_t* canvas, double x1, double y1, double x2,
                               double y2, double x, double y);
int32_t wasmos_vector_close(wasmos_vector_canvas_t* canvas);

/* A closed circle of radius `r` about (cx, cy), and a closed rectangle from
 * (x0, y0) to (x1, y1) with corners of radius `r` (at most half its shorter
 * side), each a subpath of its own, appended to the path. */
int32_t wasmos_vector_circle(wasmos_vector_canvas_t* canvas, double cx, double cy, double r);
int32_t wasmos_vector_rounded_rect(wasmos_vector_canvas_t* canvas, double x0, double y0, double x1,
                                   double y1, double r);

/* --- Drawing state -------------------------------------------------------- */

/* Maps everything filled and stroked from here on -- paths, text and the
 * gradients they are painted with -- by the affine matrix [a c e; b d f; 0 0 1]:
 * x' = a x + c y + e, y' = b x + d y + f. Replaces the transform; it does not
 * compose with it. */
int32_t wasmos_vector_set_transform(wasmos_vector_canvas_t* canvas, double a, double b, double c,
                                    double d, double e, double f);

/* Paints with one colour. */
int32_t wasmos_vector_set_color(wasmos_vector_canvas_t* canvas, uint32_t rgba);

/* Paints with a linear gradient from (x0, y0) to (x1, y1), padded beyond both
 * ends, through `count` stops: offsets[i] from 0 to 1, each at least the one
 * before it, coloured colors[i]. The arrays are read during the call only.
 * WASMOS_ERR_VECTOR_GRADIENT for fewer than two stops or an offset out of
 * order or outside 0..1. */
int32_t wasmos_vector_set_linear_gradient(wasmos_vector_canvas_t* canvas, double x0, double y0,
                                          double x1, double y1, const float* offsets,
                                          const uint32_t* colors, uint32_t count);

/* Strokes `width` pixels wide with a WASMOS_VECTOR_JOIN_* join and a
 * WASMOS_VECTOR_CAP_* cap at both ends. */
int32_t wasmos_vector_set_stroke(wasmos_vector_canvas_t* canvas, double width, uint32_t join,
                                 uint32_t cap);

/* Fills by a WASMOS_VECTOR_FILL_* rule. */
int32_t wasmos_vector_set_fill_rule(wasmos_vector_canvas_t* canvas, uint32_t rule);

/* --- Recording the path --------------------------------------------------- */

/* Fill the path's subpaths (open ones closed) by the fill rule, or stroke it,
 * with the paint, then start a new, empty path. An empty path records
 * nothing. WASMOS_ERR_VECTOR_RANGE, keeping the path, when its bounding box
 * mapped by the transform (for a stroke, grown by twice the width times the
 * transform's stretch, which holds miter joins) reaches beyond
 * WASMOS_VECTOR_MAX_COORD. */
int32_t wasmos_vector_fill(wasmos_vector_canvas_t* canvas);
int32_t wasmos_vector_stroke(wasmos_vector_canvas_t* canvas);

/* --- Fonts and text ------------------------------------------------------- */

/* A font from the `len` bytes of an OpenType or TrueType file, which are
 * copied, in *out. WASMOS_ERR_VECTOR_FONT_INVALID when they do not read as a
 * font. A font may be freed while a canvas's scene holds text drawn in it. */
int32_t wasmos_vector_font_new(const void* bytes, uint32_t len, wasmos_vector_font_t** out);

/* Frees a font; NULL is ignored. */
void wasmos_vector_font_free(wasmos_vector_font_t* font);

/* Text is `len` bytes of UTF-8 (not NUL-terminated) laid out left to right at
 * `size` pixels per em, one glyph per character at the font's default
 * instance: no shaping, kerning or right-to-left runs; a character the font
 * does not map draws its .notdef glyph, and a glyph without an outline (a
 * bitmap-only glyph) draws nothing. WASMOS_ERR_VECTOR_TEXT_INVALID when
 * the bytes are not UTF-8. */

/* The advance width of the text, in pixels, in *advance. */
int32_t wasmos_vector_measure_text(const wasmos_vector_font_t* font, const char* text, uint32_t len,
                                   float size, float* advance);

/* Fills the text with the paint under the transform, unhinted, the first
 * glyph's origin at (x, y) on the baseline. Its advance width goes to *advance
 * unless `advance` is NULL. WASMOS_ERR_VECTOR_RANGE when the run's box (its
 * advance across, an em above and below the baseline) mapped by the transform
 * reaches beyond WASMOS_VECTOR_MAX_COORD. */
int32_t wasmos_vector_fill_text(wasmos_vector_canvas_t* canvas, const wasmos_vector_font_t* font,
                                const char* text, uint32_t len, float size, float x, float y,
                                float* advance);

#endif /* WASMOS_LIBVECTOR_H */
