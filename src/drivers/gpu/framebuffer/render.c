#include "fbtext_internal.h"
#include "font_8x16.h"
#include <stdint.h>

static inline void copy8(void* d, const void* s) {
    uint64_t v;
    __builtin_memcpy(&v, s, sizeof(v));
    __builtin_memcpy(d, &v, sizeof(v));
}

static void* nd_memset(void* dst, int c, unsigned long n) {
    unsigned char* p = (unsigned char*)dst;
    while (n--) {
        *p++ = (unsigned char)c;
    }
    return dst;
}

static void* nd_memcpy(void* dst, const void* src, unsigned long n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    while (n >= 32) {
        copy8(d, s);
        copy8(d + 8, s + 8);
        copy8(d + 16, s + 16);
        copy8(d + 24, s + 24);
        d += 32;
        s += 32;
        n -= 32;
    }
    while (n >= 8) {
        copy8(d, s);
        d += 8;
        s += 8;
        n -= 8;
    }
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

static void* nd_memmove(void* dst, const void* src, unsigned long n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    if (d <= s) {
        return nd_memcpy(dst, src, n);
    }
    d += n;
    s += n;
    while (n--) {
        *--d = *--s;
    }
    return dst;
}

/*
 * Framebuffer text rendering — cell grid, font blitting, scroll.
 *
 * All pixel writes go directly to the mapped framebuffer.  No kernel calls
 * are made from this file; it only operates on the fbtext_state_t passed in.
 */

/* The VGA text colours as the base-16 palette in ANSI order (black, red,
 * green, yellow, blue, magenta, cyan, white, then the bright ones),
 * 0x00RRGGBB. */
static const uint32_t vga_palette[WASMOS_TERM_PALETTE_SIZE] = {
    0x00000000, /* 0  black          */
    0x00AA0000, /* 1  red            */
    0x0000AA00, /* 2  green          */
    0x00AA5500, /* 3  brown (yellow) */
    0x000000AA, /* 4  blue           */
    0x00AA00AA, /* 5  magenta        */
    0x0000AAAA, /* 6  cyan           */
    0x00AAAAAA, /* 7  light grey     */
    0x00555555, /* 8  dark grey      */
    0x00FF5555, /* 9  light red      */
    0x0055FF55, /* 10 light green    */
    0x00FFFF55, /* 11 yellow         */
    0x005555FF, /* 12 light blue     */
    0x00FF55FF, /* 13 light magenta  */
    0x0055FFFF, /* 14 light cyan     */
    0x00FFFFFF, /* 15 white          */
};

/* A bitmap face: FONT_H rows of FONT_W pixels per glyph (one byte per row,
 * bit 7 the leftmost pixel) for the code points first..first+count-1. */
typedef struct {
    uint32_t first;
    uint32_t count;
    const uint8_t (*glyphs)[FONT_H];
} fbtext_face_t;

static const fbtext_face_t g_face_regular = {0x20u, 95u, font_8x16};

/* The face of each glyph style, indexed by WASMOS_TERM_STYLE_*; 0 where there
 * is none, which fbtext_glyph answers from the regular face. */
static const fbtext_face_t* const g_faces[WASMOS_TERM_STYLE_COUNT] = {
    [WASMOS_TERM_STYLE_REGULAR] = &g_face_regular,
};

static const uint8_t* face_glyph(const fbtext_face_t* face, uint32_t ch) {
    if (!face || ch < face->first || ch - face->first >= face->count) {
        return 0;
    }
    return face->glyphs[ch - face->first];
}

const uint8_t* fbtext_glyph(uint32_t ch, uint32_t style) {
    const uint8_t* glyph =
        style < WASMOS_TERM_STYLE_COUNT ? face_glyph(g_faces[style], ch) : (const uint8_t*)0;
    if (!glyph) {
        glyph = face_glyph(&g_face_regular, ch);
    }
    return glyph ? glyph : face_glyph(&g_face_regular, ' ');
}

void fbtext_render_init(fbtext_state_t* s, uint32_t* fb, uint32_t stride, uint32_t width,
                        uint32_t height) {
    s->fb = fb;
    s->fb_stride = stride;
    s->cols = (uint16_t)(width / CELL_W);
    s->rows = (uint16_t)(height / CELL_H);
    if (s->cols > FBTEXT_MAX_COLS) {
        s->cols = FBTEXT_MAX_COLS;
    }
    if (s->rows > FBTEXT_MAX_ROWS) {
        s->rows = FBTEXT_MAX_ROWS;
    }
    s->cursor.col = 0;
    s->cursor.row = 0;
    s->cur_fg = WASMOS_TERM_COLOR_DEFAULT;
    s->cur_bg = WASMOS_TERM_COLOR_DEFAULT;
    for (uint32_t i = 0; i < WASMOS_TERM_PALETTE_SIZE; i++) {
        s->palette[i] = vga_palette[i];
    }
    s->default_fg = FBTEXT_DEFAULT_FG_RGB;
    s->default_bg = FBTEXT_DEFAULT_BG_RGB;
    nd_memset(s->cells, 0, sizeof(s->cells));
}

/* The 0x00RRGGBB a colour word draws in, `def` for the default; `bright`
 * draws palette colours 0..7 as 8..15 (bold). */
static uint32_t resolve_color(const fbtext_state_t* s, uint32_t word, uint32_t def, int bright) {
    switch (word & WASMOS_TERM_COLOR_TAG_MASK) {
    case WASMOS_TERM_COLOR_PALETTE: {
        uint32_t index = word & (WASMOS_TERM_PALETTE_SIZE - 1u);
        if (bright && index < WASMOS_TERM_PALETTE_BRIGHT) {
            index += WASMOS_TERM_PALETTE_BRIGHT;
        }
        return s->palette[index];
    }
    case WASMOS_TERM_COLOR_RGB:
        return word & 0x00FFFFFFu;
    default:
        return def;
    }
}

/* The per-channel mean of two 0x00RRGGBB colours. */
static uint32_t mix_half(uint32_t a, uint32_t b) {
    return ((a & 0x00FEFEFEu) >> 1) + ((b & 0x00FEFEFEu) >> 1) + (a & b & 0x00010101u);
}

/* Blit a single cell to the framebuffer. */
void fbtext_render_cell(fbtext_state_t* s, uint16_t col, uint16_t row) {
    if (s->suppress_render) {
        return;
    }
    if (col >= s->cols || row >= s->rows) {
        return;
    }
    const fbtext_cell_t* cell = &s->cells[row * s->cols + col];
    uint16_t attr = cell->attr;
    /* wasmos/term_cell.h, "Drawing": bold brightens, inverse swaps, dim
     * fades the glyph towards what is behind it. */
    uint32_t ink = resolve_color(s, cell->fg, s->default_fg, (attr & WASMOS_TERM_ATTR_BOLD) != 0);
    uint32_t paper = resolve_color(s, cell->bg, s->default_bg, 0);
    if (attr & WASMOS_TERM_ATTR_INVERSE) {
        uint32_t t = ink;
        ink = paper;
        paper = t;
    }
    if (attr & WASMOS_TERM_ATTR_DIM) {
        ink = mix_half(ink, paper);
    }

    const uint8_t* glyph = fbtext_glyph(cell->ch, wasmos_term_cell_style(attr));

    uint32_t x0 = (uint32_t)col * CELL_W;
    uint32_t y0 = (uint32_t)row * CELL_H;

    uint32_t pixels[FONT_W];
    for (int y = 0; y < FONT_H; y++) {
        uint8_t bits = glyph[y];
        if (((attr & WASMOS_TERM_ATTR_UNDERLINE) && y == FBTEXT_UNDERLINE_ROW) ||
            ((attr & WASMOS_TERM_ATTR_STRIKE) && y == FBTEXT_STRIKE_ROW)) {
            bits = 0xFFu;
        }
        for (int x = 0; x < FONT_W; x++) {
            pixels[x] = (bits & (0x80u >> x)) ? ink : paper;
        }
        uint32_t* line = s->fb + (y0 + (uint32_t)y) * s->fb_stride + x0;
        __builtin_memcpy(line, pixels, FONT_W * sizeof(uint32_t));
    }
}

/* Repaint the entire grid. */
void fbtext_render_all(fbtext_state_t* s) {
    for (uint16_t r = 0; r < s->rows; r++) {
        for (uint16_t c = 0; c < s->cols; c++) {
            fbtext_render_cell(s, c, r);
        }
    }
}

/* A cell blanked by a clear or a scroll: a space in the default colours. */
static const fbtext_cell_t g_blank = {
    ' ', WASMOS_TERM_COLOR_DEFAULT, WASMOS_TERM_COLOR_DEFAULT, 0, 0};

/* Clear all cells and repaint. */
void fbtext_clear(fbtext_state_t* s) {
    for (int i = 0; i < s->rows * s->cols; i++) {
        s->cells[i] = g_blank;
    }
    s->cursor.col = 0;
    s->cursor.row = 0;
    fbtext_render_all(s);
}

/* Scroll up by n rows: shift cell buffer, clear bottom n rows.
 *
 * The framebuffer pixels are shifted with a forward copy — safe because the
 * destination precedes the source — so only the vacated bottom rows have to be
 * re-rendered, rather than repainting the entire grid. */
void fbtext_scroll_up(fbtext_state_t* s, uint16_t n) {
    if (n == 0) {
        return;
    }
    if (n >= s->rows) {
        fbtext_clear(s);
        return;
    }
    /* Shift cell buffer up. */
    nd_memmove(&s->cells[0],
               &s->cells[(int)n * s->cols],
               sizeof(fbtext_cell_t) * (unsigned long)(s->rows - n) * s->cols);
    /* Clear the vacated bottom rows in the cell buffer. */
    for (int i = (s->rows - n) * s->cols; i < s->rows * s->cols; i++) {
        s->cells[i] = g_blank;
    }
    /* Pixel-level: shift framebuffer rows up by n*CELL_H scan lines. */
    unsigned long move_lines = (unsigned long)(s->rows - n) * CELL_H;
    unsigned long clear_lines = (unsigned long)n * CELL_H;
    nd_memcpy(s->fb,
              s->fb + (unsigned long)n * CELL_H * s->fb_stride,
              move_lines * s->fb_stride * sizeof(uint32_t));
    /* Re-render only the vacated bottom n rows. */
    for (uint16_t r = (uint16_t)(s->rows - n); r < s->rows; r++) {
        for (uint16_t c = 0; c < s->cols; c++) {
            fbtext_render_cell(s, c, r);
        }
    }
    (void)clear_lines;
}

/* Store `ch` at the cursor in the current colours, no attributes, and draw
 * it; the cursor stays. */
static void put_cell(fbtext_state_t* s, uint32_t ch) {
    fbtext_cell_t* cell = &s->cells[s->cursor.row * s->cols + s->cursor.col];
    cell->ch = ch;
    cell->fg = s->cur_fg;
    cell->bg = s->cur_bg;
    cell->attr = 0;
    cell->pad = 0;
    fbtext_render_cell(s, s->cursor.col, s->cursor.row);
}

/*
 * Write one character at the current cursor position, handling control codes.
 * Advances the cursor and scrolls as needed.
 */
void fbtext_put_char(fbtext_state_t* s, uint32_t ch) {
    switch (ch) {
    case '\r':
        s->cursor.col = 0;
        return;
    case '\n':
        s->cursor.col = 0;
        s->cursor.row++;
        if (s->cursor.row >= s->rows) {
            fbtext_scroll_up(s, 1);
            s->cursor.row = s->rows - 1;
        }
        return;
    case '\b':
        if (s->cursor.col > 0) {
            s->cursor.col--;
            put_cell(s, ' ');
        }
        return;
    case '\t': {
        /* Advance to next 8-column tab stop. */
        uint16_t next = (uint16_t)((s->cursor.col + 8) & ~7u);
        if (next >= s->cols) {
            next = s->cols - 1;
        }
        while (s->cursor.col < next) {
            put_cell(s, ' ');
            s->cursor.col++;
        }
        return;
    }
    default:
        break;
    }

    /* Printable (or replacement) character. */
    if (ch < 0x20 || ch > 0x7E) {
        ch = '?';
    }
    put_cell(s, ch);

    s->cursor.col++;
    if (s->cursor.col >= s->cols) {
        s->cursor.col = 0;
        s->cursor.row++;
        if (s->cursor.row >= s->rows) {
            fbtext_scroll_up(s, 1);
            s->cursor.row = s->rows - 1;
        }
    }
}