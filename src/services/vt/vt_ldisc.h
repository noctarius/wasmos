/* vt_ldisc.h - a vt slot's input line discipline.
 *
 * Every byte of input for a slot -- decoded keyboard keys, serial RX for the
 * serial-bound slot, a pseudo slot's VT_PTY_INPUT -- enters through
 * vt_ldisc_input, so canonical mode, echo and history behave the same whatever
 * the source. The state lives in the slot's vt_tty_t (input_*): a 256-byte
 * input queue the slot's reader drains with VT_IPC_READ_REQ, the canonical
 * line being edited, and an 8-entry history.
 *
 * Canonical mode edits a line (Backspace/DEL erases a character, Ctrl+W a
 * word, Ctrl+U the line, Ctrl+P/Ctrl+N walk the history, Ctrl+C discards the
 * line and queues 0x03) and queues it with a trailing '\n' on Enter; other
 * control bytes but Tab are ignored and a full line takes no more, nor the
 * first bytes of a character it has no room for. Raw mode queues every byte.
 * Echo, in either mode, writes what the user sees back to the slot. A full
 * queue drops the byte.
 *
 * The line is UTF-8 and is edited a character at a time. An erased character
 * is echoed as "\b \b" per column it took (ECHOE): one, two for a wide
 * character, none for a combining mark, and for a tab the columns to its tab
 * stop, recomputed from the column the line started at, as Linux n_tty does
 * (termline.h). That start column is where the slot's output stood when the
 * line's first character was echoed, which is why every byte written to the
 * slot, echo included, has to reach vt_ldisc_output.
 *
 * docs/architecture/19-virtual-terminal.md, "Line Discipline". */
#ifndef WASMOS_VT_LDISC_H
#define WASMOS_VT_LDISC_H

#include <stdint.h>

#include "vt_types.h"

/* What the discipline needs from its vt. Both hooks receive the tty, whose
 * `slot` names it. */
typedef struct {
    /* Show one echoed byte on the slot (it goes through the slot's output, so
     * '\b' moves the cursor back without erasing and '\n' starts a line). */
    void (*echo)(void* user, vt_tty_t* tty, uint8_t ch);
    /* The input queue went from empty to non-empty: the slot's reader is to be
     * woken (VT_IPC_INPUT_NOTIFY). Edge-triggered, because the reader drains
     * the queue fully before it waits again. */
    void (*readable)(void* user, vt_tty_t* tty);
    /* One byte was committed for the slot's readers -- a line on Enter, a byte
     * in raw mode, a raw key sequence -- whether or not the slot's own queue
     * had room for it. vt gives each open /dev/tty descriptor bound to the
     * slot its own copy (vt_ttydev.h). May be NULL. */
    void (*committed)(void* user, vt_tty_t* tty, uint8_t ch);
    void* user;
} vt_ldisc_t;

/* Report `len` bytes written to the slot -- a program's output or the
 * discipline's own echo -- so the discipline knows the column its next line
 * starts at. */
void vt_ldisc_output(vt_tty_t* tty, const uint8_t* bytes, uint32_t len);

/* Feed one input byte through the discipline. */
void vt_ldisc_input(const vt_ldisc_t* ld, vt_tty_t* tty, uint8_t ch);

/* Commit one byte for the slot's readers, bypassing line editing (raw key
 * sequences): it is queued for the slot's reader and passed to `committed`.
 * Returns 0, or -1 when the slot's queue is full and the byte was dropped
 * there. */
int vt_ldisc_push(const vt_ldisc_t* ld, vt_tty_t* tty, uint8_t ch);

/* Take the oldest queued byte. Returns 0, or -1 when the queue is empty. */
int vt_ldisc_pop(vt_tty_t* tty, uint8_t* out_ch);

/* Set canonical mode and echo from VT_INPUT_MODE_* bits. Leaving canonical
 * mode discards the line being edited. */
void vt_ldisc_set_mode(vt_tty_t* tty, uint8_t mode);

#endif
