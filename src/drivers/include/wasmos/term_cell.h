#ifndef WASMOS_TERM_CELL_H
#define WASMOS_TERM_CELL_H

/* term_cell.h - the character cell every text renderer draws, one layout
 * everywhere: libterm's cell (wasmos_term_cell_t, wasmos/libterm.h), the vt's
 * drawn grids and the blit grid it lends the framebuffer driver
 * (fbtext_blit_cell_t, wasmos_driver_abi.h), and the graphical terminal's
 * canvas (libterm.zig Cell and src/utils/terminal/grid.zig Cell mirror it).
 * docs/architecture/19-virtual-terminal.md ("TTY State") and
 * docs/architecture/20-graphics-framebuffer-and-compositor.md ("Cell
 * Rendering") describe who writes and who draws it.
 *
 * Colours. `fg` and `bg` are colour words: bits 31..24 are a tag
 * (WASMOS_TERM_COLOR_TAG_MASK), the rest its value.
 *   WASMOS_TERM_COLOR_DEFAULT  the field's default colour: the default
 *                              foreground in `fg`, the default background in
 *                              `bg`. Its value bits are 0, so a zeroed cell
 *                              is a blank in the default colours.
 *   WASMOS_TERM_COLOR_PALETTE  bits 3..0 index the renderer's base-16
 *                              palette in ANSI order: black, red, green,
 *                              yellow, blue, magenta, cyan, white, then their
 *                              bright variants (SGR 30-37 and 90-97 name the
 *                              same colours).
 *   WASMOS_TERM_COLOR_RGB      bits 23..0 are the colour, 0xRRGGBB.
 * A renderer draws any other tag as the field's default colour. A renderer
 * owns the 16 palette colours and the two defaults and may restyle them (a
 * theme); a direct colour is drawn as it is.
 *
 * Drawing. A renderer resolves both colours, then applies the attributes in
 * this order:
 *   1. BOLD draws a palette colour 0..7 in `fg` as its bright variant 8..15.
 *      A default or direct colour is unchanged.
 *   2. INVERSE swaps the resolved colours: the glyph is drawn in the
 *      background colour on the foreground colour.
 *   3. DIM draws the glyph in the per-channel mean of the glyph colour and
 *      the colour behind it.
 *   4. UNDERLINE and STRIKE draw a line across the cell in the glyph colour.
 *   5. BLINK is drawn steady.
 * The glyph is chosen by code point and style (wasmos_term_cell_style): a
 * renderer keeps one face per style and draws a style it has no face for
 * with the face of that style without italic (bold italic as bold, italic as
 * regular), so a font with more faces changes neither this layout nor any
 * protocol that carries it. A code point the font has no glyph for is drawn
 * as a visible replacement (the text console: its U+FFFD box), never as
 * nothing.
 *
 * Wide characters. A character two columns wide fills two cells: the left one
 * holds the code point and WASMOS_TERM_ATTR_WIDE_LEFT, the right one code
 * point 0, the same colours and WASMOS_TERM_ATTR_WIDE_RIGHT. One that lands in
 * the last column, with no column for its right half, is a blank cell (code
 * point 0, neither bit) in its colours, so no renderer draws past the grid. */

#include <stdint.h>

#define WASMOS_TERM_COLOR_TAG_MASK 0xFF000000u
#define WASMOS_TERM_COLOR_DEFAULT 0x00000000u
#define WASMOS_TERM_COLOR_PALETTE 0x01000000u
#define WASMOS_TERM_COLOR_RGB 0x02000000u

/* Colours in the base palette, and the first bright one. */
#define WASMOS_TERM_PALETTE_SIZE 16u
#define WASMOS_TERM_PALETTE_BRIGHT 8u

/* wasmos_term_cell_t.attr bits. */
#define WASMOS_TERM_ATTR_BOLD 0x0001u
#define WASMOS_TERM_ATTR_DIM 0x0002u
#define WASMOS_TERM_ATTR_ITALIC 0x0004u
#define WASMOS_TERM_ATTR_UNDERLINE 0x0008u
#define WASMOS_TERM_ATTR_BLINK 0x0010u
#define WASMOS_TERM_ATTR_INVERSE 0x0020u
#define WASMOS_TERM_ATTR_STRIKE 0x0040u
#define WASMOS_TERM_ATTR_WIDE_LEFT 0x0080u
#define WASMOS_TERM_ATTR_WIDE_RIGHT 0x0100u

/* Glyph styles (wasmos_term_cell_style): the index of the face a renderer
 * draws a cell's glyph in. */
#define WASMOS_TERM_STYLE_REGULAR 0u
#define WASMOS_TERM_STYLE_BOLD 1u
#define WASMOS_TERM_STYLE_ITALIC 2u
#define WASMOS_TERM_STYLE_BOLD_ITALIC 3u
#define WASMOS_TERM_STYLE_COUNT 4u

typedef struct {
    uint32_t ch;   /* Unicode code point; 0 for an empty cell */
    uint32_t fg;   /* colour word, WASMOS_TERM_COLOR_* */
    uint32_t bg;   /* colour word, WASMOS_TERM_COLOR_* */
    uint16_t attr; /* WASMOS_TERM_ATTR_* */
    uint16_t pad;  /* 0 */
} wasmos_term_cell_t;

#ifndef __cplusplus
_Static_assert(sizeof(wasmos_term_cell_t) == 16u, "the cell is 16 bytes in every language");
_Static_assert(__builtin_offsetof(wasmos_term_cell_t, fg) == 4u &&
                   __builtin_offsetof(wasmos_term_cell_t, bg) == 8u &&
                   __builtin_offsetof(wasmos_term_cell_t, attr) == 12u,
               "libterm.zig and grid.zig mirror the cell field for field");
#endif

/* The style of a cell's glyph, from its BOLD and ITALIC attributes. */
static inline uint32_t wasmos_term_cell_style(uint16_t attr) {
    return ((attr & WASMOS_TERM_ATTR_BOLD) ? WASMOS_TERM_STYLE_BOLD : 0u) |
           ((attr & WASMOS_TERM_ATTR_ITALIC) ? WASMOS_TERM_STYLE_ITALIC : 0u);
}

#endif
