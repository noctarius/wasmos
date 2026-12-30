#include "vt_outmux.h"

#include "termline.h"

static void vt_outmux_reset_open(vt_outmux_t* mux) {
    mux->open_len = 0;
    mux->open_cursor = 0;
    mux->open_pending = 0;
    mux->open_overflow = 0;
    mux->seq_len = 0;
    mux->seq_need = 0;
}

/* Row of linear position `p` of the open line, which starts at column 0. The
 * wrap is deferred, as the vt's terminal does it: a character in the last
 * column leaves the cursor on that row, `pending`, until the next character
 * moves to the next row. */
static uint16_t vt_outmux_row_of(const vt_outmux_t* mux, uint16_t p, uint8_t pending) {
    if (!mux->cols) {
        return 0;
    }
    uint16_t row = (uint16_t)(p / mux->cols);
    return pending && row != 0 ? (uint16_t)(row - 1u) : row;
}

/* Column of linear position `p`; a pending wrap counts as the last column,
 * which is where the terminal moves left from. */
static uint16_t vt_outmux_col_of(const vt_outmux_t* mux, uint16_t p, uint8_t pending) {
    if (!mux->cols) {
        return p;
    }
    return pending ? (uint16_t)(mux->cols - 1u) : (uint16_t)(p % mux->cols);
}

/* Whether the terminal's cursor is a pending wrap after writing up to `p`. */
static uint8_t vt_outmux_wraps_at(const vt_outmux_t* mux, uint16_t p) {
    return (uint8_t)(mux->cols && p != 0u && p % mux->cols == 0u);
}

void vt_outmux_init(vt_outmux_t* mux) {
    vt_outmux_reset_open(mux);
    mux->cols = 0;
    mux->log_len = 0;
}

/* Whether an open line of `len` positions stays on its first row at width
 * `cols` (0: no wrap). A line exactly `cols` long ends on a deferred wrap. */
static uint8_t vt_outmux_fits_row(uint16_t len, uint16_t cols) {
    return (uint8_t)(cols == 0u || len < cols);
}

/* The terminal laid an open line out at the old width and does not reflow it.
 * A line on one row at both widths is laid out the same and stays modeled; any
 * other open line is left unmodeled: the next log line goes below it. */
void vt_outmux_set_cols(vt_outmux_t* mux, uint16_t cols) {
    if (cols != mux->cols && (mux->open_len != 0 || mux->open_cursor != 0) &&
        !(vt_outmux_fits_row(mux->open_len, mux->cols) &&
          vt_outmux_fits_row(mux->open_len, cols))) {
        mux->open_overflow = 1;
        mux->open_pending = 0;
    }
    mux->cols = cols;
}

static void vt_outmux_blank(vt_outmux_cell_t* cell) {
    cell->bytes[0] = ' ';
    cell->len = 1;
    cell->width = 1;
}

static uint8_t vt_outmux_is_blank(const vt_outmux_cell_t* cell) {
    return (uint8_t)(cell->len == 1 && cell->bytes[0] == ' ');
}

/* Writes one character of `width` columns (1 or 2) at the cursor, as the
 * terminal draws it: a half of a wide character it overwrites takes the other
 * half with it, which the terminal leaves blank. */
static void vt_outmux_put(vt_outmux_t* mux, const uint8_t* bytes, uint8_t len, uint8_t width) {
    uint16_t at = mux->open_cursor;
    if (at + width > VT_OUTMUX_LINE_MAX ||
        (width == 2u && mux->cols && at % mux->cols == (uint16_t)(mux->cols - 1u))) {
        mux->open_overflow = 1;
        return;
    }
    if (at < mux->open_len && mux->open[at].width == 0u && at > 0u) {
        vt_outmux_blank(&mux->open[at - 1u]);
    }
    uint16_t past = (uint16_t)(at + width);
    if (past < mux->open_len && mux->open[past].width == 0u) {
        vt_outmux_blank(&mux->open[past]);
    }
    vt_outmux_cell_t* cell = &mux->open[at];
    for (uint8_t i = 0; i < len; ++i) {
        cell->bytes[i] = bytes[i];
    }
    cell->len = len;
    cell->width = width;
    if (width == 2u) {
        mux->open[at + 1u].len = 0;
        mux->open[at + 1u].width = 0;
    }
    mux->open_cursor = past;
    if (mux->open_cursor > mux->open_len) {
        mux->open_len = mux->open_cursor;
    }
    mux->open_pending = vt_outmux_wraps_at(mux, mux->open_cursor);
}

/* A complete UTF-8 sequence in mux->seq: a character of width 1 or 2 is
 * written; a malformed sequence or a character of width 0 is not modeled. */
static void vt_outmux_put_seq(vt_outmux_t* mux) {
    uint32_t cp = 0;
    uint32_t n = termline_utf8_decode(mux->seq, mux->seq_len, &cp);
    uint32_t width = n == mux->seq_len ? termline_char_width(cp) : 0u;
    if (width == 0u) {
        mux->open_overflow = 1;
        return;
    }
    vt_outmux_put(mux, mux->seq, mux->seq_len, (uint8_t)width);
}

/* Continuation bytes a UTF-8 lead byte announces; 0 for a byte that cannot
 * begin a sequence. */
static uint8_t vt_outmux_seq_need(uint8_t lead) {
    if (lead >= 0xC2u && lead <= 0xDFu) {
        return 1;
    }
    if (lead >= 0xE0u && lead <= 0xEFu) {
        return 2;
    }
    if (lead >= 0xF0u && lead <= 0xF4u) {
        return 3;
    }
    return 0;
}

/* Applies one writer byte to the open line the way the vt's terminal renders
 * it: "\r" returns to the start of the cursor's row, "\b" moves one column
 * left within the row without erasing (from a pending wrap, to the column
 * before the last), a character overwrites the columns it takes. */
static void vt_outmux_track(vt_outmux_t* mux, uint8_t b) {
    if (mux->seq_need != 0u) {
        if ((b & 0xC0u) == 0x80u) {
            mux->seq[mux->seq_len++] = b;
            if (--mux->seq_need == 0u && !mux->open_overflow) {
                mux->open_pending = 0;
                vt_outmux_put_seq(mux);
            }
            return;
        }
        /* A sequence cut short is malformed; the byte that cut it is read on
         * its own. */
        mux->seq_need = 0;
        mux->open_overflow = 1;
    }
    if (b == '\n') {
        vt_outmux_reset_open(mux);
        return;
    }
    if (mux->open_overflow) {
        return;
    }
    uint8_t pending = mux->open_pending;
    if (b == '\r') {
        mux->open_pending = 0;
        mux->open_cursor =
            (uint16_t)(vt_outmux_row_of(mux, mux->open_cursor, pending) * (uint32_t)mux->cols);
    } else if (b == '\b') {
        mux->open_pending = 0;
        uint16_t col = vt_outmux_col_of(mux, mux->open_cursor, pending);
        if (col > 0) {
            mux->open_cursor = (uint16_t)(mux->open_cursor - (pending ? 2u : 1u));
        }
    } else if (b < 0x20u || b == 0x7Fu) {
        mux->open_overflow = 1;
    } else if (b < 0x80u) {
        mux->open_pending = 0;
        vt_outmux_put(mux, &b, 1u, 1u);
    } else {
        /* The pending wrap stays until the character is complete. */
        mux->seq_need = vt_outmux_seq_need(b);
        mux->seq[0] = b;
        mux->seq_len = 1;
        if (mux->seq_need == 0u) {
            mux->open_overflow = 1;
        }
    }
}

void vt_outmux_write(vt_outmux_t* mux, const uint8_t* bytes, uint32_t len, vt_outmux_sink_fn sink,
                     void* user) {
    for (uint32_t i = 0; i < len; ++i) {
        sink(user, bytes[i]);
        vt_outmux_track(mux, bytes[i]);
    }
}

/* Emits ESC [ n <final>, with no parameter digits for n == 0 (the default). */
static void vt_outmux_csi(vt_outmux_sink_fn sink, void* user, uint16_t n, uint8_t final) {
    char digits[5];
    int count = 0;
    while (n != 0) {
        digits[count++] = (char)('0' + n % 10u);
        n = (uint16_t)(n / 10u);
    }
    sink(user, 0x1B);
    sink(user, '[');
    while (count > 0) {
        sink(user, (uint8_t)digits[--count]);
    }
    sink(user, final);
}

/* Moves the cursor back to the start of the open line and clears from there:
 * CSI K for a line on one row, CSI A to its first row and CSI J for a wrapped
 * one. */
static void vt_outmux_erase_open(vt_outmux_t* mux, vt_outmux_sink_fn sink, void* user) {
    uint16_t up = vt_outmux_row_of(mux, mux->open_cursor, mux->open_pending);
    uint16_t last = mux->open_len ? vt_outmux_row_of(mux, (uint16_t)(mux->open_len - 1u), 0) : 0;
    if (last < up) {
        last = up;
    }
    sink(user, '\r');
    if (up == 0 && last == 0) {
        vt_outmux_csi(sink, user, 0, 'K');
        return;
    }
    if (up != 0) {
        vt_outmux_csi(sink, user, up, 'A');
    }
    vt_outmux_csi(sink, user, 0, 'J');
}

/* Prints the open line and puts the cursor back on the writer's column.  Blanks
 * past the cursor are not printed: the erase already cleared them. */
static void vt_outmux_repaint_open(vt_outmux_t* mux, vt_outmux_sink_fn sink, void* user) {
    uint16_t end = mux->open_len;
    while (end > mux->open_cursor && vt_outmux_is_blank(&mux->open[end - 1u])) {
        end--;
    }
    /* A wide character the cursor is inside of is printed whole. */
    if (end < mux->open_len && mux->open[end].width == 0u) {
        end++;
    }
    for (uint16_t i = 0; i < end; ++i) {
        const vt_outmux_cell_t* cell = &mux->open[i];
        for (uint8_t k = 0; k < cell->len; ++k) {
            sink(user, cell->bytes[k]);
        }
    }
    uint8_t end_pending = vt_outmux_wraps_at(mux, end);
    if (end == mux->open_cursor) {
        mux->open_pending = end_pending;
        return;
    }
    uint16_t cursor_row = vt_outmux_row_of(mux, mux->open_cursor, mux->open_pending);
    uint16_t cursor_col = vt_outmux_col_of(mux, mux->open_cursor, mux->open_pending);
    uint16_t up = (uint16_t)(vt_outmux_row_of(mux, end, end_pending) - cursor_row);
    if (up == 0) {
        uint16_t left = (uint16_t)(vt_outmux_col_of(mux, end, end_pending) - cursor_col);
        if (left != 0) {
            vt_outmux_csi(sink, user, left, 'D');
        }
        return;
    }
    sink(user, '\r');
    vt_outmux_csi(sink, user, up, 'A');
    if (cursor_col != 0) {
        vt_outmux_csi(sink, user, cursor_col, 'C');
    }
}

/* Emits the buffered log line, terminated, around whatever writer line is open. */
static void vt_outmux_flush_log_line(vt_outmux_t* mux, vt_outmux_sink_fn sink, void* user) {
    uint8_t repaint = 0;
    if (mux->open_overflow) {
        /* Not modeled by column: leave it standing and continue below the log. */
        sink(user, '\n');
        vt_outmux_reset_open(mux);
    } else if (mux->open_len != 0 || mux->open_cursor != 0) {
        vt_outmux_erase_open(mux, sink, user);
        repaint = 1;
    }
    for (uint16_t i = 0; i < mux->log_len; ++i) {
        sink(user, mux->log[i]);
    }
    sink(user, '\n');
    mux->log_len = 0;
    if (repaint) {
        vt_outmux_repaint_open(mux, sink, user);
    }
}

void vt_outmux_log(vt_outmux_t* mux, const uint8_t* bytes, uint32_t len, vt_outmux_sink_fn sink,
                   void* user) {
    for (uint32_t i = 0; i < len; ++i) {
        uint8_t b = bytes[i];
        if (b == '\n') {
            vt_outmux_flush_log_line(mux, sink, user);
            continue;
        }
        mux->log[mux->log_len++] = b;
        if (mux->log_len == VT_OUTMUX_LINE_MAX) {
            vt_outmux_flush_log_line(mux, sink, user);
        }
    }
}
