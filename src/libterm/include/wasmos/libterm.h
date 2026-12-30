#ifndef WASMOS_LIBTERM_H
#define WASMOS_LIBTERM_H

/* libterm.h - a terminal emulator with no I/O and no rendering: the caller
 * feeds the bytes a program writes in and reads cells, the cursor and the
 * terminal's answers out. The engine is libtsm (libs/libtsm, the Aetf fork,
 * vendored unmodified): a VT100/VT220/xterm parser with scroll regions, the
 * alternate screen, insert and delete of characters and lines, tab stops,
 * origin mode, the DEC special graphics set, UTF-8 and wide characters,
 * 256-colour and truecolour SGR, and scrollback.
 *
 * Shared as libterm.wlp (docs/architecture/41-dynamic-libraries.md) and only
 * as that: libtsm's hash table is LGPL-2.1-or-later, so there is no static
 * libterm archive and a C module links -lterm as a -pie module (#834). The
 * vt (docs/architecture/19-virtual-terminal.md) runs one terminal per text
 * slot; a pseudo slot's master runs its own (the graphical terminal,
 * src/utils/terminal).
 *
 * Cells are the vt's 8-byte cell, layout-identical to fbtext_blit_cell_t
 * (wasmos_driver_abi.h): a code point and two indices into the 16-colour
 * palette every text renderer draws
 * (src/drivers/gpu/framebuffer/render.c, cga_palette). The terminal's ANSI
 * colours are mapped to that palette's order; a 256-colour or truecolour SGR
 * is shown as the nearest of the 16.
 *
 * Bindings: this header for C, libterm.zig for Zig (src/libc/zig). TODO(#1207):
 * no Rust, Go or AssemblyScript binding, so a module in those languages
 * declares these functions itself.
 *
 * A terminal belongs to one thread of control. Functions that return int32_t
 * return WASMOS_OK (0) or a negative code from abi/errors.yaml: WASMOS_INVAL
 * for a NULL handle or out pointer or a geometry of 0 or past
 * WASMOS_TERM_MAX_COLS x WASMOS_TERM_MAX_ROWS, WASMOS_NOMEM when memory for
 * the screen could not be had. */

#include <stdint.h>

/* The largest geometry a terminal takes. */
#define WASMOS_TERM_MAX_COLS 1024u
#define WASMOS_TERM_MAX_ROWS 1024u

/* wasmos_term_cell_t.attr bits. Inverse video is not a bit: a cell drawn
 * inverse comes out with its colours swapped. */
#define WASMOS_TERM_ATTR_BOLD 0x01u
#define WASMOS_TERM_ATTR_UNDERLINE 0x02u
#define WASMOS_TERM_ATTR_ITALIC 0x04u
#define WASMOS_TERM_ATTR_BLINK 0x08u

/* The palette indices of the default colours (SGR 39 and 49). */
#define WASMOS_TERM_DEFAULT_FG 15u
#define WASMOS_TERM_DEFAULT_BG 0u

/* Keys wasmos_term_key encodes: their XKB keysym values (xkbcommon's
 * xkbcommon-keysyms.h, which libtsm decodes). A printable key is sent as its
 * character, not through wasmos_term_key. */
#define WASMOS_TERM_KEY_HOME 0xff50u
#define WASMOS_TERM_KEY_LEFT 0xff51u
#define WASMOS_TERM_KEY_UP 0xff52u
#define WASMOS_TERM_KEY_RIGHT 0xff53u
#define WASMOS_TERM_KEY_DOWN 0xff54u
#define WASMOS_TERM_KEY_PAGE_UP 0xff55u
#define WASMOS_TERM_KEY_PAGE_DOWN 0xff56u
#define WASMOS_TERM_KEY_END 0xff57u
#define WASMOS_TERM_KEY_INSERT 0xff63u
#define WASMOS_TERM_KEY_DELETE 0xffffu
#define WASMOS_TERM_KEY_F1 0xffbeu /* F2..F12 follow in order */

/* wasmos_term_key modifier bits. */
#define WASMOS_TERM_MOD_SHIFT 0x01u
#define WASMOS_TERM_MOD_CTRL 0x04u
#define WASMOS_TERM_MOD_ALT 0x08u

/* wasmos_term_modes bits: the terminal modes a program has set that change
 * what its input should look like. */
#define WASMOS_TERM_MODE_CURSOR_KEYS 0x01u /* DECCKM: cursor keys send ESC O x */
#define WASMOS_TERM_MODE_KEYPAD 0x02u      /* DECKPAM: keypad application mode */
/* SRM reset (CSI 12 l): wasmos_term_key's bytes also go through the screen. */
#define WASMOS_TERM_MODE_LOCAL_ECHO 0x04u

typedef struct wasmos_term wasmos_term_t;

typedef struct {
    uint32_t ch;  /* Unicode code point; 0 for an empty cell or a space, which
                   * libtsm does not tell apart */
    uint8_t fg;   /* palette index 0..15 */
    uint8_t bg;   /* palette index 0..15 */
    uint8_t attr; /* WASMOS_TERM_ATTR_* */
    uint8_t pad;
} wasmos_term_cell_t;

typedef struct {
    uint16_t col;
    uint16_t row;
    uint8_t visible; /* the program has not hidden it, and it is inside the view */
} wasmos_term_cursor_t;

/* Bytes the terminal sends back to the program: answers to the queries a
 * program writes (device attributes, cursor position report) and the
 * encodings of wasmos_term_key. Called from inside wasmos_term_input or
 * wasmos_term_key. */
typedef void (*wasmos_term_reply_fn)(void* user, const uint8_t* bytes, uint32_t len);

/* A terminal of `cols` x `rows` cells, blank, that keeps at most `scrollback`
 * lines that scroll off its top (0 keeps none). `reply` may be NULL, which
 * drops the terminal's answers. */
int32_t wasmos_term_open(wasmos_term_t** out, uint16_t cols, uint16_t rows, uint32_t scrollback,
                         wasmos_term_reply_fn reply, void* user);

/* Free the terminal; NULL is ignored. */
void wasmos_term_close(wasmos_term_t* term);

/* Feed `len` bytes a program wrote, UTF-8, controls and escape sequences.
 * Line feed only moves down: a caller that wants Unix output post-processing
 * (ONLCR) turns "\n" into "\r\n" before feeding it. */
void wasmos_term_input(wasmos_term_t* term, const uint8_t* bytes, uint32_t len);

/* Change the geometry. A screen that loses rows keeps them from the top down
 * to the cursor's row and drops the rows below it; when the cursor's row
 * would still fall off, the screen scrolls up just enough to keep it, the
 * top lines going into the scrollback and the cursor moving up with its line.
 * On the alternate screen it scrolls up by every row lost. A screen that
 * gains rows gains blank ones at the bottom. Columns are cut or blank-padded
 * on the right, and the cursor is clamped into them. Scroll margins and tab
 * stops return to their defaults. Returns WASMOS_OK; WASMOS_INVAL for a NULL
 * term or a geometry wasmos_term_open refuses; or WASMOS_NOMEM when the
 * larger screen cannot be allocated, which leaves the terminal at its old
 * geometry with its cursor where it was -- the rows below the cursor blank
 * when the resize also cut rows. */
int32_t wasmos_term_resize(wasmos_term_t* term, uint16_t cols, uint16_t rows);

/* Hard reset: modes, colours and tab stops to their defaults, the screen and
 * the scrollback empty, the cursor home. */
void wasmos_term_reset(wasmos_term_t* term);

/* Lines held in the scrollback. */
uint32_t wasmos_term_scrollback(const wasmos_term_t* term);

/* Draw the screen `view` lines back from the live screen into `cells`, cols x
 * rows of them with a row stride of cols: the top rows are scrollback lines,
 * oldest first, cut or blank-padded to the width, and the live screen's top
 * rows follow. `view` is capped at the lines the scrollback holds; the view
 * applied is returned. `cursor` (may be NULL) receives the cursor moved down
 * with the screen, not visible once it falls below the view. The cursor is
 * not drawn into the cells. */
uint32_t wasmos_term_draw(wasmos_term_t* term, uint32_t view, wasmos_term_cell_t* cells,
                          wasmos_term_cursor_t* cursor);

/* Encode a key (WASMOS_TERM_KEY_*) with modifiers (WASMOS_TERM_MOD_*) as the
 * terminal's modes ask for it and send the bytes to the reply callback.
 * WASMOS_OK when the key has an encoding, WASMOS_INVAL when it has none. */
int32_t wasmos_term_key(wasmos_term_t* term, uint32_t key, uint32_t mods);

/* The WASMOS_TERM_MODE_* bits the program has set. */
uint32_t wasmos_term_modes(const wasmos_term_t* term);

/* The palette index of a libtsm colour: `code` 0..15 an ANSI colour (black,
 * red, green, yellow, blue, magenta, cyan, white, then the bright ones), 16
 * the default foreground, 17 the default background, a negative code the
 * colour r, g, b, shown as the nearest of the 16. */
uint8_t wasmos_term_palette_index(int32_t code, uint8_t r, uint8_t g, uint8_t b);

#endif
