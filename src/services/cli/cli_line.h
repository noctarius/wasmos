/* cli_line.h - the shell's line editor.
 *
 * The shell keeps its slot raw without echo (VT_INPUT_MODE_RAW) and edits the
 * command line itself: every byte it reads goes to cli_line_input, which
 * edits the line, echoes through the editor's `write` hook and says when the
 * line is complete. Line editing is UTF-8, a character at a time:
 *
 *   - Backspace/DEL erases the last character, Ctrl+W the last word (and the
 *     blanks after it), Ctrl+U the line; each erase is echoed as "\b \b" per
 *     column the erased text took on the screen -- one for most characters,
 *     two for a wide one, none for a combining mark, and for a tab the
 *     columns to its tab stop, recomputed from the column the line started at
 *     (termline.h), as Linux n_tty does;
 *   - Up and Down (ESC [ A, ESC [ B) walk the history (CLI_HISTORY_MAX lines;
 *     a line equal to the newest is not stored twice), Down past the newest
 *     restores the line being typed;
 *   - Enter completes the line, Ctrl+C discards it (echoing "^C");
 *   - other control bytes but Tab, and other escape sequences, are ignored;
 *   - a line that fills the buffer is discarded.
 *
 * The line starts at the column cli_line_begin is given: the prompt's width,
 * the prompt being written at the start of a row, as readline assumes.
 *
 * No I/O or host calls of its own, so the host unit suite drives it directly
 * (tests/unit/test_cli_line.c). */
#ifndef WASMOS_CLI_LINE_H
#define WASMOS_CLI_LINE_H

#include <stdint.h>

#include "cli_types.h"

/* Bytes of a line, its terminating NUL included. */
#define CLI_LINE_MAX 128

/* What a byte did to the line (cli_line_input). */
typedef enum {
    CLI_LINE_EDITING = 0, /* the line is still being edited */
    CLI_LINE_ENTER,       /* Enter: the line is complete, NUL-terminated */
    CLI_LINE_CANCELLED,   /* Ctrl+C discarded the line */
    CLI_LINE_FULL,        /* the line filled the buffer and was discarded */
} cli_line_result_t;

typedef struct {
    char text[CLI_LINE_MAX];
    int32_t len;
    /* Column the line starts at (cli_line_begin). */
    uint32_t start_col;
    /* 1 after ESC, 2 after ESC [. */
    uint8_t esc_state;
    char history[CLI_HISTORY_MAX][CLI_LINE_MAX];
    uint8_t history_len[CLI_HISTORY_MAX];
    uint8_t history_count;
    uint8_t history_head; /* the slot the next stored line takes */
    int8_t history_nav;   /* -1: the live line; else entries back from the newest */
    /* The live line, kept while the history is walked. */
    char scratch[CLI_LINE_MAX];
    int32_t scratch_len;
    uint8_t have_scratch;
    /* Shows `len` bytes on the shell's terminal. */
    void (*write)(void* user, const char* bytes, uint32_t len);
    void* user;
} cli_line_t;

/* An editor with an empty line and history, echoing through `write`. */
void cli_line_init(cli_line_t* e, void (*write)(void* user, const char* bytes, uint32_t len),
                   void* user);

/* Start a new line at column `start_col` (after a prompt that wide): the line
 * is emptied and the history walk ends. */
void cli_line_begin(cli_line_t* e, uint32_t start_col);

/* Feed one byte the shell read. */
cli_line_result_t cli_line_input(cli_line_t* e, uint8_t ch);

#endif
