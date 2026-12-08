/* vt_history.h - the lines that scrolled off a pseudo slot's screen.
 *
 * A pseudo slot's master can view its session's earlier output: VT_PTY_FETCH
 * takes a view offset, and the rows above the live screen come from here
 * (doc 19, "Pseudo Slots", Scrollback). Each line keeps the width it had when
 * it scrolled off, since a slot's geometry changes with its master's window.
 *
 * The history holds at most `capacity` lines; pushing one more drops the
 * oldest. Lines are kept in a ring of line records allocated on the first
 * push; each line's cells are allocated for its width, and a line that drops
 * out lends its cells to the next one of the same width. No locking: the vt
 * is single-threaded. */
#ifndef WASMOS_VT_HISTORY_H
#define WASMOS_VT_HISTORY_H

#include <stdint.h>

#include "vt_types.h"

typedef struct {
    uint16_t cols;
    vt_cell_t* cells;
} vt_history_line_t;

typedef struct vt_history {
    vt_history_line_t* lines; /* `capacity` records once the first line is pushed */
    uint32_t capacity;
    uint32_t count;  /* lines held, at most `capacity` */
    uint32_t oldest; /* index in `lines` of the oldest line */
} vt_history_t;

/* An empty history that holds at most `capacity` lines (0 holds none). */
void vt_history_init(vt_history_t* history, uint32_t capacity);

/* Free every line; the history is empty and keeps its capacity. */
void vt_history_clear(vt_history_t* history);

/* Append a copy of the `cols` cells at `row` as the newest line, dropping the
 * oldest when full. WASMOS_OK, or WASMOS_NOMEM when the memory for it could
 * not be had; the history is then unchanged, apart from an oldest line it
 * already dropped to make room. */
int vt_history_push(vt_history_t* history, const vt_cell_t* row, uint16_t cols);

/* The line `back` lines above the live screen: 1 is the newest. NULL when the
 * history holds fewer than `back` lines, or for 0. */
const vt_history_line_t* vt_history_line(const vt_history_t* history, uint32_t back);

#endif
