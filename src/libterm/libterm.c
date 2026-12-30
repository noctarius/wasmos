/* libterm.c - wasmos/libterm.h over libtsm (libs/libtsm, vendored
 * unmodified): one tsm_screen and one tsm_vte per terminal. Every libtsm
 * status is mapped to a packed code here; none crosses the library boundary.
 *
 * Nothing here keeps a large buffer on the stack: a C guest's shadow stack is
 * small (#426), so the cells a draw fills are the caller's. */

/* libterm.wlp compiles with hidden visibility (src/libterm/BUILD.py); the API
 * of wasmos/libterm.h is exported, as libtsm's own (SHL_EXPORT) is. */
#pragma GCC visibility push(default)
#include "wasmos/libterm.h"
#pragma GCC visibility pop

#include <stddef.h>
#include <stdlib.h>

#include "libtsm.h"
#include "wasmos/api.h"

/* The errno libtsm's logging helper saves and restores
 * (src/libterm/compat/errno.h); a host build uses the host's. */
int wasmos_term_errno;

struct wasmos_term {
    struct tsm_screen* screen;
    struct tsm_vte* vte;
    wasmos_term_reply_fn reply;
    void* user;
};

/* The colour word of a libtsm colour (struct tsm_screen_attr): a code 0..15
 * is an ANSI colour, which keeps its index as a palette colour; a negative
 * code is the colour r, g, b, which libtsm reports both for truecolour and
 * for a 256-colour index of 16 or more, resolved by its cube_rgb and
 * greyscale_rgb (libs/libtsm/src/tsm/tsm-vte.c) to xterm's levels; any other
 * code, TSM_COLOR_FOREGROUND or TSM_COLOR_BACKGROUND, is the default. */
static uint32_t term_color(int8_t code, uint8_t r, uint8_t g, uint8_t b) {
    if (code >= 0 && code < (int8_t)WASMOS_TERM_PALETTE_SIZE) {
        return WASMOS_TERM_COLOR_PALETTE | (uint32_t)code;
    }
    if (code < 0) {
        return WASMOS_TERM_COLOR_RGB | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
    return WASMOS_TERM_COLOR_DEFAULT;
}

static void term_write_cb(struct tsm_vte* vte, const char* u8, size_t len, void* data) {
    (void)vte;
    wasmos_term_t* term = (wasmos_term_t*)data;
    if (term->reply && len > 0u) {
        term->reply(term->user, (const uint8_t*)u8, (uint32_t)len);
    }
}

static int term_geometry_ok(uint16_t cols, uint16_t rows) {
    return cols != 0u && rows != 0u && cols <= WASMOS_TERM_MAX_COLS && rows <= WASMOS_TERM_MAX_ROWS;
}

int32_t wasmos_term_open(wasmos_term_t** out, uint16_t cols, uint16_t rows, uint32_t scrollback,
                         wasmos_term_reply_fn reply, void* user) {
    if (!out) {
        return WASMOS_INVAL;
    }
    *out = NULL;
    if (!term_geometry_ok(cols, rows)) {
        return WASMOS_INVAL;
    }
    wasmos_term_t* term = (wasmos_term_t*)calloc(1u, sizeof(*term));
    if (!term) {
        return WASMOS_NOMEM;
    }
    term->reply = reply;
    term->user = user;
    if (tsm_screen_new(&term->screen, NULL, NULL) != 0) {
        free(term);
        return WASMOS_NOMEM;
    }
    if (tsm_screen_resize(term->screen, cols, rows) != 0 ||
        tsm_vte_new(&term->vte, term->screen, term_write_cb, term, NULL, NULL) != 0) {
        tsm_screen_unref(term->screen);
        free(term);
        return WASMOS_NOMEM;
    }
    tsm_screen_set_max_sb(term->screen, scrollback);
    *out = term;
    return WASMOS_OK;
}

void wasmos_term_close(wasmos_term_t* term) {
    if (!term) {
        return;
    }
    tsm_vte_unref(term->vte);
    tsm_screen_unref(term->screen);
    free(term);
}

void wasmos_term_input(wasmos_term_t* term, const uint8_t* bytes, uint32_t len) {
    if (!term || !bytes || len == 0u) {
        return;
    }
    tsm_vte_input(term->vte, (const char*)bytes, (size_t)len);
}

int32_t wasmos_term_resize(wasmos_term_t* term, uint16_t cols, uint16_t rows) {
    if (!term || !term_geometry_ok(cols, rows)) {
        return WASMOS_INVAL;
    }
    struct tsm_screen* screen = term->screen;
    unsigned int old_cols = tsm_screen_get_width(screen);
    unsigned int old_rows = tsm_screen_get_height(screen);
    unsigned int cursor_y = tsm_screen_get_cursor_y(screen);
    /* A shrinking screen keeps its rows from the top down to the cursor's and
     * drops the rows below it; only rows the cursor would leave the screen
     * without scroll off the top. tsm_screen_resize scrolls the main screen
     * up by every row lost, which would push the blank rows under a cursor
     * near the top into the scrollback and the text above it off the screen.
     * So the rows below the cursor are cut first, by a resize while the
     * alternate screen is selected: it scrolls the alternate screen (redrawn
     * by whichever program next selects it) and truncates the main one at
     * the bottom. A program on the alternate screen keeps libtsm's own
     * behaviour. Cutting moves the cursor up with the alternate screen, so
     * it is put back on its row, losing a deferred wrap.
     *
     * tsm_screen_resize allocates only to grow (more lines than it holds,
     * wider lines) and does so before it changes the screen, so a failure
     * leaves the screen as it was; the cut, which shrinks the height at the
     * same width and scrolls only the alternate screen, allocates nothing.
     * When the resize after a cut fails, the old height is put back, which
     * reuses the lines the cut kept and so allocates nothing either. */
    unsigned int cut = 0;
    unsigned int cursor_x = tsm_screen_get_cursor_x(screen);
    if (rows < old_rows && !(tsm_screen_get_flags(screen) & TSM_SCREEN_ALTERNATE)) {
        unsigned int keep = cursor_y + 1u > rows ? cursor_y + 1u : rows;
        if (keep < old_rows) {
            tsm_screen_set_flags(screen, TSM_SCREEN_ALTERNATE);
            int rc = tsm_screen_resize(screen, old_cols, keep);
            tsm_screen_reset_flags(screen, TSM_SCREEN_ALTERNATE);
            if (rc != 0) {
                return WASMOS_NOMEM;
            }
            tsm_screen_move_to(screen, cursor_x, cursor_y);
            cut = 1;
        }
    }
    if (tsm_screen_resize(screen, cols, rows) == 0) {
        return WASMOS_OK;
    }
    if (cut && tsm_screen_resize(screen, old_cols, old_rows) == 0) {
        tsm_screen_move_to(screen, cursor_x, cursor_y);
    }
    return WASMOS_NOMEM;
}

void wasmos_term_reset(wasmos_term_t* term) {
    if (!term) {
        return;
    }
    tsm_vte_hard_reset(term->vte);
}

uint32_t wasmos_term_scrollback(const wasmos_term_t* term) {
    return term ? (uint32_t)tsm_screen_sb_get_line_count(term->screen) : 0u;
}

/* What a draw fills: the caller's cells, at the screen's width. `wide_next`
 * is the index of the cell right of the last two-column character drawn, its
 * right half; UINT32_MAX when there is none. */
typedef struct {
    wasmos_term_cell_t* cells;
    uint32_t cols;
    uint32_t rows;
    uint32_t wide_next;
} term_draw_t;

static int term_draw_cb(struct tsm_screen* screen, uint64_t id, const uint32_t* ch, size_t len,
                        unsigned int width, unsigned int posx, unsigned int posy,
                        const struct tsm_screen_attr* attr, tsm_age_t age, void* data) {
    (void)screen;
    (void)id;
    (void)age;
    term_draw_t* draw = (term_draw_t*)data;
    if (posx >= draw->cols || posy >= draw->rows) {
        return 0;
    }
    uint32_t index = posy * draw->cols + posx;
    wasmos_term_cell_t* cell = &draw->cells[index];
    /* libtsm marks the cell right of a two-column character width 0 and
     * leaves its code point and attributes as they were before the character
     * was written; it takes the character's colours, and a width-0 cell is
     * never a glyph of its own. */
    if (width == 0u) {
        if (index == draw->wide_next && posx > 0u) {
            *cell = cell[-1];
            cell->ch = 0u;
            cell->attr = (uint16_t)((cell->attr & ~WASMOS_TERM_ATTR_WIDE_LEFT) |
                                    WASMOS_TERM_ATTR_WIDE_RIGHT);
            return 0;
        }
        len = 0u;
    }
    /* libtsm writes a two-column character at the cursor even in the last
     * column (screen_write), where its right half has no column; it is drawn
     * as a blank in its colours (wasmos/term_cell.h, "Wide characters"), so
     * no renderer draws past the grid. */
    if (width >= 2u && posx + 1u >= draw->cols) {
        width = 1u;
        len = 0u;
    }
    /* A combined symbol shows its base character: the renderers draw one
     * code point per cell. libtsm reports a blank as len 0. */
    cell->ch = len > 0u ? ch[0] : 0u;
    cell->fg = term_color(attr->fccode, attr->fr, attr->fg, attr->fb);
    cell->bg = term_color(attr->bccode, attr->br, attr->bg, attr->bb);
    /* TODO(#1218): libtsm parses neither SGR 2 nor SGR 9, so no cell comes
     * out DIM or STRIKE and dim or struck-through text shows plain. */
    cell->attr = (uint16_t)((attr->bold ? WASMOS_TERM_ATTR_BOLD : 0u) |
                            (attr->italic ? WASMOS_TERM_ATTR_ITALIC : 0u) |
                            (attr->underline ? WASMOS_TERM_ATTR_UNDERLINE : 0u) |
                            (attr->blink ? WASMOS_TERM_ATTR_BLINK : 0u) |
                            (attr->inverse ? WASMOS_TERM_ATTR_INVERSE : 0u) |
                            (width >= 2u ? WASMOS_TERM_ATTR_WIDE_LEFT : 0u));
    cell->pad = 0;
    draw->wide_next = width >= 2u ? index + 1u : UINT32_MAX;
    return 0;
}

uint32_t wasmos_term_draw(wasmos_term_t* term, uint32_t view, wasmos_term_cell_t* cells,
                          wasmos_term_cursor_t* cursor) {
    if (!term || !cells) {
        return 0u;
    }
    struct tsm_screen* screen = term->screen;
    term_draw_t draw = {
        cells, tsm_screen_get_width(screen), tsm_screen_get_height(screen), UINT32_MAX};
    uint32_t held = tsm_screen_sb_get_line_count(screen);
    if (view > held) {
        view = held;
    }
    tsm_screen_sb_reset(screen);
    if (view > 0u) {
        tsm_screen_sb_up(screen, view);
    }
    /* libtsm draws the cursor as an inverted cell unless it is hidden; the
     * cursor is reported apart from the cells instead, so it is hidden for
     * the draw and restored after. */
    unsigned int flags = tsm_screen_get_flags(screen);
    if (!(flags & TSM_SCREEN_HIDE_CURSOR)) {
        tsm_screen_set_flags(screen, TSM_SCREEN_HIDE_CURSOR);
    }
    (void)tsm_screen_draw(screen, term_draw_cb, &draw);
    if (!(flags & TSM_SCREEN_HIDE_CURSOR)) {
        tsm_screen_reset_flags(screen, TSM_SCREEN_HIDE_CURSOR);
    }
    tsm_screen_sb_reset(screen);
    if (cursor) {
        /* A cursor past the last column is a wrap still pending; it shows on
         * the last column. */
        uint32_t col = tsm_screen_get_cursor_x(screen);
        uint32_t row = tsm_screen_get_cursor_y(screen) + view;
        if (col >= draw.cols) {
            col = draw.cols - 1u;
        }
        cursor->visible = (!(flags & TSM_SCREEN_HIDE_CURSOR) && row < draw.rows) ? 1u : 0u;
        cursor->col = (uint16_t)col;
        cursor->row = (uint16_t)(row < draw.rows ? row : draw.rows - 1u);
    }
    return view;
}

int32_t wasmos_term_key(wasmos_term_t* term, uint32_t key, uint32_t mods) {
    if (!term) {
        return WASMOS_INVAL;
    }
    unsigned int tsm_mods = ((mods & WASMOS_TERM_MOD_SHIFT) ? TSM_SHIFT_MASK : 0u) |
                            ((mods & WASMOS_TERM_MOD_CTRL) ? TSM_CONTROL_MASK : 0u) |
                            ((mods & WASMOS_TERM_MOD_ALT) ? TSM_ALT_MASK : 0u);
    /* No ASCII keysym and no character: the key itself is what is encoded. */
    return tsm_vte_handle_keyboard(term->vte, key, 0u, tsm_mods, TSM_VTE_INVALID) ? WASMOS_OK
                                                                                  : WASMOS_INVAL;
}

uint32_t wasmos_term_modes(const wasmos_term_t* term) {
    if (!term) {
        return 0u;
    }
    unsigned int flags = tsm_vte_get_flags(term->vte);
    return ((flags & TSM_VTE_FLAG_CURSOR_KEY_MODE) ? WASMOS_TERM_MODE_CURSOR_KEYS : 0u) |
           ((flags & TSM_VTE_FLAG_KEYPAD_APPLICATION_MODE) ? WASMOS_TERM_MODE_KEYPAD : 0u) |
           ((flags & TSM_VTE_FLAG_SEND_RECEIVE_MODE) ? 0u : WASMOS_TERM_MODE_LOCAL_ECHO);
}
