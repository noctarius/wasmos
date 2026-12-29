#include "vt_outmux.h"

static void vt_outmux_reset_open(vt_outmux_t* mux) {
    mux->open_len = 0;
    mux->open_cursor = 0;
    mux->open_pending = 0;
    mux->open_overflow = 0;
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

/* Applies one writer byte to the open line the way the vt's terminal renders
 * it: "\r" returns to the start of the cursor's row, "\b" moves one column
 * left within the row without erasing (from a pending wrap, to the column
 * before the last), a character overwrites its column. */
static void vt_outmux_track(vt_outmux_t* mux, uint8_t b) {
    if (b == '\n') {
        vt_outmux_reset_open(mux);
        return;
    }
    if (mux->open_overflow) {
        return;
    }
    uint8_t pending = mux->open_pending;
    mux->open_pending = 0;
    if (b == '\r') {
        mux->open_cursor =
            (uint16_t)(vt_outmux_row_of(mux, mux->open_cursor, pending) * (uint32_t)mux->cols);
    } else if (b == '\b') {
        uint16_t col = vt_outmux_col_of(mux, mux->open_cursor, pending);
        if (col > 0) {
            mux->open_cursor = (uint16_t)(mux->open_cursor - (pending ? 2u : 1u));
        }
    } else if (b < 0x20u || b == 0x7Fu || mux->open_cursor >= VT_OUTMUX_LINE_MAX) {
        mux->open_overflow = 1;
    } else {
        mux->open[mux->open_cursor++] = b;
        if (mux->open_cursor > mux->open_len) {
            mux->open_len = mux->open_cursor;
        }
        mux->open_pending = vt_outmux_wraps_at(mux, mux->open_cursor);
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
    while (end > mux->open_cursor && mux->open[end - 1u] == ' ') {
        end--;
    }
    for (uint16_t i = 0; i < end; ++i) {
        sink(user, mux->open[i]);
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
