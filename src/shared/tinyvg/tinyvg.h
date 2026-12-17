#ifndef WASMOS_TINYVG_H
#define WASMOS_TINYVG_H

/* tinyvg.h - TinyVG (https://tinyvg.tech, specification revision 1.0) read
 * into and written from nanosvg's in-memory image (libs/nanosvg), so that
 * nanosvg's rasterizer draws both formats and nanosvg's SVG parser feeds the
 * SVG -> TinyVG conversion.
 *
 * Decoding (tvg_decode) follows the specification and, where it leaves room,
 * the reference parser and renderer of the TinyVG SDK (github.com/TinyVG/sdk,
 * src/lib/parsing.zig and rendering.zig): it accepts what the reference
 * accepts (padding bits in tags and flags are ignored; a width or height of 0
 * is the largest the coordinate range holds), and it draws
 * the way the reference draws:
 *   - fills use the even-odd rule; a fill path closes every segment;
 *   - every line is drawn with round caps and round joins, at least 0.7 units
 *     wide (the reference's 0.35 minimum half width);
 *   - a path instruction that sets a new line width tapers the stroke from the
 *     previous width to the new one along that instruction;
 *   - arcs take the reference's centre construction (a radius too small for
 *     the chord grows to fit) and its ellipse mapping;
 *   - gradients interpolate in linear light (gamma 2.2) between their two
 *     colors, approximated by nanosvg gradient stops; the alpha interpolates
 *     linearly; outside the gradient's range the end colors hold.
 * Translucent colors composite the way nanosvg composites them, in sRGB. The
 * reference renderer composites in linear light (gamma 2.2), which the
 * specification does not require (its Alpha Blending pseudocode computes the
 * linear values and leaves them unused), so a translucent shape over another
 * draws up to about 30 levels lighter there.
 * tests/unit/test_tinyvg.c checks the result against renders the reference
 * renderer made of the TinyVG example files.
 *
 * Encoding (tvg_encode) writes only what TinyVG draws the same as nanosvg
 * draws the source image; anything else is refused with the reason, and the
 * caller keeps the source. Two differences are accepted:
 *   - TinyVG gradients interpolate in linear light where SVG interpolates in
 *     sRGB (the specification's Color Interpolation requires it);
 *   - a translucent shape over another draws lighter in a renderer that
 *     composites in linear light, as the reference renderer does; this
 *     decoder composites in sRGB as SVG does.
 *
 * Both directions are pure computation over caller memory: no I/O, no global
 * state. Allocation is malloc/free (an NSVGimage built here is released with
 * nsvgDelete). */

#include <stddef.h>
#include <stdint.h>

#include "nanosvg.h"

/* A decode or encode outcome. Internal to the caller's process: a library
 * that reports it across a boundary maps it to a packed code first (libui:
 * WASMOS_ERR_UI_TVG_INVALID). */
typedef enum tvg_status {
    TVG_OK = 0,
    TVG_ERR_TRUNCATED,   /* the data ends inside a structure */
    TVG_ERR_MAGIC,       /* not 0x72 0x56 */
    TVG_ERR_VERSION,     /* a version other than 1 */
    TVG_ERR_ENCODING,    /* custom color encoding or reserved coordinate range */
    TVG_ERR_VARUINT,     /* a VarUInt longer than 5 bytes or above 2^32-1 */
    TVG_ERR_COLOR_INDEX, /* a style names a color past the color table */
    TVG_ERR_STYLE,       /* style kind 3 (reserved) */
    TVG_ERR_COMMAND,     /* an unknown command index */
    TVG_ERR_RECTANGLE,   /* a rectangle without a positive width and height */
    TVG_ERR_NO_END,      /* no end-of-document command */
    TVG_ERR_EMPTY,       /* the document draws nothing */
    TVG_ERR_NOMEM,
    /* tvg_encode only: the image uses something TinyVG cannot draw the way
     * nanosvg draws it (the detail string names it). */
    TVG_ERR_UNSUPPORTED,
    TVG_ERR_RANGE, /* tvg_encode: a coordinate too large for 32-bit units */
} tvg_status_t;

/* A constant, human-readable name for `status`. */
const char* tvg_status_str(tvg_status_t status);

/* Decode the TinyVG document at `data` (`len` bytes) into a new nanosvg image
 * of the document's width and height in units. Bytes after the end command are
 * ignored, as the specification says.
 *
 * Returns TVG_OK with *out set, or an error with *out NULL; TVG_ERR_EMPTY for
 * a well-formed document without a command. */
tvg_status_t tvg_decode(const void* data, size_t len, NSVGimage** out);

/* Encode `image` (as nsvgParse returns it, in pixels) as a TinyVG document:
 * RGBA8888 colors, the coordinate range and fraction bits that hold every
 * coordinate at the finest precision (at most 1/2048 of a unit).
 *
 * Returns TVG_OK with *out (malloc'd, the caller frees it) and *out_len set,
 * or an error with *out NULL. On TVG_ERR_UNSUPPORTED, *detail (when not NULL)
 * points at a constant string naming the construct. */
tvg_status_t tvg_encode(const NSVGimage* image, uint8_t** out, size_t* out_len,
                        const char** detail);

#endif /* WASMOS_TINYVG_H */
