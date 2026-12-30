/* vt_ldisc.c - a vt slot's input line discipline (vt_ldisc.h). */
#include "vt_ldisc.h"

#include "termline.h"
#include "wasmos_driver_abi.h"

#define VT_LDISC_HISTORY 8u

static uint16_t vt_ldisc_q_next(uint16_t v) {
    return (uint16_t)((v + 1u) % (uint16_t)sizeof(((vt_tty_t*)0)->input_q));
}

static int vt_ldisc_bytes_equal(const uint8_t* a, const uint8_t* b, uint16_t len) {
    for (uint16_t i = 0; i < len; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static void vt_ldisc_echo(const vt_ldisc_t* ld, vt_tty_t* tty, uint8_t ch) {
    if (ld->echo) {
        ld->echo(ld->user, tty, ch);
    }
}

void vt_ldisc_output(vt_tty_t* tty, const uint8_t* bytes, uint32_t len) {
    if (tty) {
        termline_track(&tty->output, bytes, len);
    }
}

/* Show the erase of the `cols` columns before the cursor: "\b \b" for each
 * (ECHOE), since a terminal's backspace only moves the cursor.
 * TODO(#1199): from a pending wrap (a character in the row's last column) the
 * terminal's "\b" lands on the column before the last, so the erased character
 * stays visible and the next one is drawn a column to its left. */
static void vt_ldisc_echo_erase(const vt_ldisc_t* ld, vt_tty_t* tty, uint32_t cols) {
    if (!tty->input_echo) {
        return;
    }
    for (uint32_t i = 0; i < cols; ++i) {
        vt_ldisc_echo(ld, tty, '\b');
        vt_ldisc_echo(ld, tty, ' ');
        vt_ldisc_echo(ld, tty, '\b');
    }
}

/* Cut the line back to its first `keep` bytes and erase what was cut over the
 * columns it took, recomputed from the column the line started at (a tab's
 * width depends on where it began). */
static void vt_ldisc_truncate(const vt_ldisc_t* ld, vt_tty_t* tty, uint16_t keep) {
    if (keep >= tty->input_line_len) {
        return;
    }
    uint32_t from = termline_columns(tty->input_line_col, tty->input_line, keep);
    uint32_t to = termline_columns(tty->input_line_col, tty->input_line, tty->input_line_len);
    tty->input_line_len = keep;
    tty->input_line_cursor = keep;
    vt_ldisc_echo_erase(ld, tty, to > from ? to - from : 0u);
}

/* Append one byte to the line and echo it. The first byte of a line records
 * the column the line starts at. */
static void vt_ldisc_append(const vt_ldisc_t* ld, vt_tty_t* tty, uint8_t ch) {
    if (tty->input_line_len == 0) {
        tty->input_line_col = (uint16_t)tty->output.col;
    }
    tty->input_line[tty->input_line_len++] = ch;
    tty->input_line_cursor = tty->input_line_len;
    if (tty->input_echo) {
        vt_ldisc_echo(ld, tty, ch);
    }
}

int vt_ldisc_push(const vt_ldisc_t* ld, vt_tty_t* tty, uint8_t ch) {
    if (!tty) {
        return -1;
    }
    if (ld->committed) {
        ld->committed(ld->user, tty, ch);
    }
    uint16_t next = vt_ldisc_q_next(tty->input_q_tail);
    if (next == tty->input_q_head) {
        return -1;
    }
    int was_empty = (tty->input_q_head == tty->input_q_tail);
    tty->input_q[tty->input_q_tail] = ch;
    tty->input_q_tail = next;
    if (was_empty && ld->readable) {
        ld->readable(ld->user, tty);
    }
    return 0;
}

int vt_ldisc_pop(vt_tty_t* tty, uint8_t* out_ch) {
    if (!tty || !out_ch) {
        return -1;
    }
    if (tty->input_q_head == tty->input_q_tail) {
        return -1;
    }
    *out_ch = tty->input_q[tty->input_q_head];
    tty->input_q_head = vt_ldisc_q_next(tty->input_q_head);
    return 0;
}

static void vt_ldisc_commit_line(const vt_ldisc_t* ld, vt_tty_t* tty) {
    for (uint16_t i = 0; i < tty->input_line_len; ++i) {
        (void)vt_ldisc_push(ld, tty, tty->input_line[i]);
    }
    (void)vt_ldisc_push(ld, tty, '\n');
    tty->input_line_len = 0;
    tty->input_line_cursor = 0;
    tty->input_history_nav = -1;
    tty->input_utf8_skip = 0;
}

static void vt_ldisc_history_store(vt_tty_t* tty) {
    if (tty->input_line_len == 0) {
        return;
    }
    if (tty->input_history_count > 0) {
        uint8_t newest =
            (uint8_t)((tty->input_history_head + VT_LDISC_HISTORY - 1u) % VT_LDISC_HISTORY);
        uint8_t newest_len = tty->input_history_len[newest];
        if (newest_len == (uint8_t)tty->input_line_len &&
            vt_ldisc_bytes_equal(
                tty->input_history[newest], tty->input_line, tty->input_line_len)) {
            return;
        }
    }
    uint8_t slot = tty->input_history_head;
    tty->input_history_len[slot] = (uint8_t)tty->input_line_len;
    for (uint16_t i = 0; i < tty->input_line_len; ++i) {
        tty->input_history[slot][i] = tty->input_line[i];
    }
    tty->input_history_head = (uint8_t)((tty->input_history_head + 1u) % VT_LDISC_HISTORY);
    if (tty->input_history_count < VT_LDISC_HISTORY) {
        tty->input_history_count++;
    }
}

static void vt_ldisc_replace_line(const vt_ldisc_t* ld, vt_tty_t* tty, const uint8_t* line,
                                  uint16_t len) {
    vt_ldisc_truncate(ld, tty, 0);
    for (uint16_t i = 0; i < len; ++i) {
        vt_ldisc_append(ld, tty, line[i]);
    }
}

static void vt_ldisc_history_nav(const vt_ldisc_t* ld, vt_tty_t* tty, uint8_t older) {
    if (tty->input_history_count == 0) {
        return;
    }
    int16_t nav = (int16_t)tty->input_history_nav;
    if (older) {
        if (nav + 1 >= (int16_t)tty->input_history_count) {
            return;
        }
        nav++;
    } else {
        if (nav < 0) {
            return;
        }
        nav--;
    }
    if (nav < 0) {
        tty->input_history_nav = -1;
        vt_ldisc_replace_line(ld, tty, 0, 0);
        return;
    }
    tty->input_history_nav = (int8_t)nav;
    uint8_t newest =
        (uint8_t)((tty->input_history_head + VT_LDISC_HISTORY - 1u) % VT_LDISC_HISTORY);
    uint8_t slot = (uint8_t)((newest + VT_LDISC_HISTORY - (uint8_t)nav) % VT_LDISC_HISTORY);
    vt_ldisc_replace_line(ld, tty, tty->input_history[slot], tty->input_history_len[slot]);
}

/* Continuation bytes a UTF-8 lead byte announces; 0 for any other byte. */
static uint8_t vt_ldisc_utf8_needs(uint8_t ch) {
    if (ch >= 0xC2u && ch <= 0xDFu) {
        return 1;
    }
    if (ch >= 0xE0u && ch <= 0xEFu) {
        return 2;
    }
    if (ch >= 0xF0u && ch <= 0xF4u) {
        return 3;
    }
    return 0;
}

/* A text byte for the canonical line. A character the line has no room for
 * is refused whole: a lead byte is taken only with room for the continuation
 * bytes it announces, and those of a refused lead byte are dropped. */
static void vt_ldisc_text(const vt_ldisc_t* ld, vt_tty_t* tty, uint8_t ch) {
    const uint16_t room = (uint16_t)(sizeof(tty->input_line) - 1u);
    if ((ch & 0xC0u) == 0x80u) {
        if (tty->input_utf8_skip != 0u) {
            tty->input_utf8_skip--;
            return;
        }
    } else {
        tty->input_utf8_skip = 0;
        uint8_t needs = vt_ldisc_utf8_needs(ch);
        if (tty->input_line_len + 1u + needs > room) {
            tty->input_utf8_skip = needs;
            return;
        }
    }
    if (tty->input_line_len >= room) {
        return;
    }
    tty->input_history_nav = -1;
    vt_ldisc_append(ld, tty, ch);
}

void vt_ldisc_input(const vt_ldisc_t* ld, vt_tty_t* tty, uint8_t ch) {
    if (!tty) {
        return;
    }
    if (!tty->input_canonical) {
        (void)vt_ldisc_push(ld, tty, ch);
        if (tty->input_echo) {
            vt_ldisc_echo(ld, tty, ch);
        }
        return;
    }
    switch (ch) {
    case 0x03: /* Ctrl+C */
        tty->input_line_len = 0;
        tty->input_line_cursor = 0;
        tty->input_history_nav = -1;
        tty->input_utf8_skip = 0;
        if (tty->input_echo) {
            vt_ldisc_echo(ld, tty, '^');
            vt_ldisc_echo(ld, tty, 'C');
            vt_ldisc_echo(ld, tty, '\n');
        }
        (void)vt_ldisc_push(ld, tty, ch);
        return;
    case 0x15: /* Ctrl+U: kill the line */
        vt_ldisc_truncate(ld, tty, 0);
        tty->input_history_nav = -1;
        return;
    case 0x17: /* Ctrl+W: erase the word before the cursor */
        vt_ldisc_truncate(
            ld, tty, (uint16_t)termline_word_start(tty->input_line, tty->input_line_len));
        tty->input_history_nav = -1;
        return;
    case 0x10: /* Ctrl+P: previous history entry */
        vt_ldisc_history_nav(ld, tty, 1);
        return;
    case 0x0E: /* Ctrl+N: next history entry */
        vt_ldisc_history_nav(ld, tty, 0);
        return;
    case '\r':
    case '\n':
        if (tty->input_echo) {
            vt_ldisc_echo(ld, tty, '\n');
        }
        vt_ldisc_history_store(tty);
        vt_ldisc_commit_line(ld, tty);
        return;
    case '\b':
    case 0x7F: /* erase the character before the cursor */
        vt_ldisc_truncate(
            ld, tty, (uint16_t)termline_char_start(tty->input_line, tty->input_line_len));
        tty->input_history_nav = -1;
        return;
    default:
        break;
    }
    if (ch < 0x20u && ch != '\t') {
        return;
    }
    vt_ldisc_text(ld, tty, ch);
}

void vt_ldisc_set_mode(vt_tty_t* tty, uint8_t mode) {
    if (!tty) {
        return;
    }
    tty->input_canonical = (mode & VT_INPUT_MODE_CANONICAL) ? 1 : 0;
    tty->input_echo = (mode & VT_INPUT_MODE_ECHO) ? 1 : 0;
    if (!tty->input_canonical) {
        tty->input_line_len = 0;
        tty->input_line_cursor = 0;
        tty->input_history_nav = -1;
        tty->input_utf8_skip = 0;
    }
}
