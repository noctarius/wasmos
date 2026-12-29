/* vt_ldisc.c - a vt slot's input line discipline (vt_ldisc.h). */
#include "vt_ldisc.h"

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

/* Show the erase of the character before the cursor: "\b \b" (ECHOE), since
 * a terminal's backspace only moves the cursor.
 * TODO(#1199): from a pending wrap (a character in the row's last column) the
 * terminal's "\b" lands on the column before the last, so the erased character
 * stays visible and the next one is drawn a column to its left. */
static void vt_ldisc_echo_erase(const vt_ldisc_t* ld, vt_tty_t* tty) {
    vt_ldisc_echo(ld, tty, '\b');
    vt_ldisc_echo(ld, tty, ' ');
    vt_ldisc_echo(ld, tty, '\b');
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
    while (tty->input_line_len > 0) {
        tty->input_line_len--;
        tty->input_line_cursor = tty->input_line_len;
        if (tty->input_echo) {
            vt_ldisc_echo_erase(ld, tty);
        }
    }
    for (uint16_t i = 0; i < len; ++i) {
        tty->input_line[i] = line[i];
        tty->input_line_len++;
        tty->input_line_cursor = tty->input_line_len;
        if (tty->input_echo) {
            vt_ldisc_echo(ld, tty, line[i]);
        }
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
    if (ch == 0x03) { /* Ctrl+C */
        tty->input_line_len = 0;
        tty->input_line_cursor = 0;
        tty->input_history_nav = -1;
        if (tty->input_echo) {
            vt_ldisc_echo(ld, tty, '^');
            vt_ldisc_echo(ld, tty, 'C');
            vt_ldisc_echo(ld, tty, '\n');
        }
        (void)vt_ldisc_push(ld, tty, ch);
        return;
    }
    if (ch == 0x15) { /* Ctrl+U */
        vt_ldisc_replace_line(ld, tty, 0, 0);
        tty->input_history_nav = -1;
        return;
    }
    if (ch == 0x10) { /* Ctrl+P: previous history entry */
        vt_ldisc_history_nav(ld, tty, 1);
        return;
    }
    if (ch == 0x0E) { /* Ctrl+N: next history entry */
        vt_ldisc_history_nav(ld, tty, 0);
        return;
    }
    if (ch == '\r' || ch == '\n') {
        if (tty->input_echo) {
            vt_ldisc_echo(ld, tty, '\n');
        }
        vt_ldisc_history_store(tty);
        vt_ldisc_commit_line(ld, tty);
        return;
    }
    if (ch == '\b' || ch == 0x7F) {
        if (tty->input_line_len > 0) {
            tty->input_line_len--;
            tty->input_line_cursor = tty->input_line_len;
            if (tty->input_echo) {
                vt_ldisc_echo_erase(ld, tty);
            }
        }
        tty->input_history_nav = -1;
        return;
    }
    if (ch < 0x20) {
        return;
    }
    if (tty->input_line_len + 1u >= (uint16_t)sizeof(tty->input_line)) {
        return;
    }
    tty->input_line[tty->input_line_len++] = ch;
    tty->input_line_cursor = tty->input_line_len;
    tty->input_history_nav = -1;
    if (tty->input_echo) {
        vt_ldisc_echo(ld, tty, ch);
    }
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
    }
}
