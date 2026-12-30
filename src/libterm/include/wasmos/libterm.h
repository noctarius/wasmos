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
 * Cells are wasmos_term_cell_t (wasmos/term_cell.h), the one cell every
 * text renderer draws, the same as fbtext_blit_cell_t (wasmos_driver_abi.h).
 * A colour comes out tagged: the 16 ANSI colours (SGR 30-37, 90-97 and their
 * backgrounds, and 38;5 / 48;5 with an index below 16) as palette colours in
 * ANSI order, SGR 39 and 49 as the default colours, and the colours of the
 * 256-colour cube and grey ramp (38;5 / 48;5 with 16..255) and truecolour
 * (38;2 / 48;2) as direct RGB, so a renderer knows only its 16 palette colours
 * and its two defaults. The cube's six levels are 0, 95, 135, 175, 215 and 255
 * (index 16 + 36r + 6g + b), the grey ramp's 24 steps 8 + 10n (index 232 + n),
 * xterm's values. Bold, italic, underline, blink and inverse come out as
 * attributes for the renderer to draw (wasmos/term_cell.h, "Drawing"), and a
 * character two columns wide as a WIDE_LEFT / WIDE_RIGHT pair.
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

#include "wasmos/term_cell.h"

/* The largest geometry a terminal takes. */
#define WASMOS_TERM_MAX_COLS 1024u
#define WASMOS_TERM_MAX_ROWS 1024u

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
 * applied is returned. A blank cell's code point is 0, as is a space's:
 * libtsm does not tell them apart unless the space is underlined, which comes
 * out as ' '. `cursor` (may be NULL) receives the cursor moved down with the
 * screen, not visible once it falls below the view. The cursor is not drawn
 * into the cells. */
uint32_t wasmos_term_draw(wasmos_term_t* term, uint32_t view, wasmos_term_cell_t* cells,
                          wasmos_term_cursor_t* cursor);

/* Encode a key (WASMOS_TERM_KEY_*) with modifiers (WASMOS_TERM_MOD_*) as the
 * terminal's modes ask for it and send the bytes to the reply callback.
 * WASMOS_OK when the key has an encoding, WASMOS_INVAL when it has none. */
int32_t wasmos_term_key(wasmos_term_t* term, uint32_t key, uint32_t mods);

/* The WASMOS_TERM_MODE_* bits the program has set. */
uint32_t wasmos_term_modes(const wasmos_term_t* term);

#endif
