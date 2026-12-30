#ifndef WASMOS_VT_OUTMUX_H
#define WASMOS_VT_OUTMUX_H

#include <stdint.h>

/* Output merge for one text slot (docs/architecture/19-virtual-terminal.md,
 * "Output routing").
 *
 * A slot carries two sources: its writers (the shell, the apps it runs, the
 * shell's own echo of typed keys) and, on the system-console slot, the kernel
 * log.  Writers produce partial lines -- a prompt waits for input, an echo
 * arrives one keystroke at a time -- while the log produces whole lines at
 * arbitrary moments.  The merge emits each log line whole and never inside a
 * writer's open line: a log line that arrives while a writer line is open
 * erases that line, prints the log line, and repaints the open line with the
 * cursor where the writer left it, so the writer's text stays contiguous on
 * screen and on serial.
 *
 * The open line is kept as the vt's terminal renders it -- one cell per
 * column, plus the cursor column -- not as the bytes that produced it.  A cell
 * holds one whole UTF-8 character; a wide character (termline_char_width 2)
 * takes two cells, the second marking its right half.  "\r" returns to the
 * start of the cursor's row and "\b" moves one column left without erasing,
 * so a shell's "\b \b" correction leaves a blank that the repaint drops, and
 * the line stays as short as it looks; a character written over either half
 * of a wide one blanks its other half.  The line starts at column 0 (it
 * follows a '\n') and wraps at the terminal width, deferred as the terminal
 * defers it (a character in the last column leaves the cursor on that row
 * until the next one), which is what lets the erase start on the line's first
 * row (CSI A, then CSI J) rather than on the cursor's row only.  Every row and
 * column count is in columns, never bytes.
 *
 * A line that cannot be modeled by column is not repainted: one holding an
 * escape sequence or another control byte, a malformed UTF-8 sequence, a
 * character of width 0 (a combining mark), a wide character that the
 * terminal would wrap early from the last column, or one longer than the
 * buffer.  A log line arriving then starts on a fresh line and the writer
 * continues below it.
 *
 * No IPC, no globals: the caller supplies the state and a byte sink. */

#define VT_OUTMUX_LINE_MAX 256u

typedef void (*vt_outmux_sink_fn)(void* user, uint8_t byte);

/* One column of the open line: a whole UTF-8 character of `width` columns
 * (1, or 2 for a wide character's left half), or the right half of a wide
 * character (width 0, len 0). */
typedef struct {
    uint8_t bytes[4];
    uint8_t len;
    uint8_t width;
} vt_outmux_cell_t;

typedef struct {
    /* The open line as rendered: one cell per column since the last '\n'. */
    vt_outmux_cell_t open[VT_OUTMUX_LINE_MAX];
    uint16_t open_len;    /* columns written */
    uint16_t open_cursor; /* column the writer's next byte lands in */
    /* The cursor is a deferred wrap: the last character filled the last
     * column of its row, and the cursor is still on that row. */
    uint8_t open_pending;
    /* The open line cannot be modeled by column (see above), so a log line
     * arriving now starts on a fresh line and the writer continues below it. */
    uint8_t open_overflow;
    /* The UTF-8 character being received: its bytes so far and the
     * continuation bytes it still needs (0 between characters). */
    uint8_t seq[4];
    uint8_t seq_len;
    uint8_t seq_need;
    /* Terminal width the open line wraps at; 0 when unknown (no wrap). */
    uint16_t cols;
    /* Log bytes not yet terminated by '\n'.  A log line is emitted only when
     * complete, or when it fills this buffer. */
    uint8_t log[VT_OUTMUX_LINE_MAX];
    uint16_t log_len;
} vt_outmux_t;

void vt_outmux_init(vt_outmux_t* mux);

/* Terminal width in columns, for an open line that wraps; 0 means unknown. The
 * terminal does not reflow an open line, so a different width leaves it
 * unmodeled -- the next log line is emitted below it -- unless the line is on
 * one row at both widths, where its layout is unchanged. */
void vt_outmux_set_cols(vt_outmux_t* mux, uint16_t cols);

/* Writer output: passed to the sink in order, and tracked as the open line
 * until a '\n'. */
void vt_outmux_write(vt_outmux_t* mux, const uint8_t* bytes, uint32_t len, vt_outmux_sink_fn sink,
                     void* user);

/* Kernel-log output: buffered to line granularity and emitted as described
 * above.  An unterminated tail stays buffered until its '\n' arrives. */
void vt_outmux_log(vt_outmux_t* mux, const uint8_t* bytes, uint32_t len, vt_outmux_sink_fn sink,
                   void* user);

#endif
