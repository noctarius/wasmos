/* termline.h - UTF-8 and terminal-column arithmetic for line editors.
 *
 * A line editor that echoes what is typed (the vt's canonical line
 * discipline, the shell's own editor) has to erase a character over the
 * columns it took on the screen: a tab up to the next tab stop, a wide
 * character two, a combining mark none. Those widths depend on the column the
 * character started at, so an editor keeps the column its line started at and
 * recomputes the line from there, as Linux n_tty does (n_tty.c eraser()). The
 * functions here are that arithmetic; they hold no state of their own beyond
 * the caller's termline_tracker_t and do no I/O.
 *
 * Text is UTF-8. A byte that does not begin a well-formed sequence counts as
 * one character of its own, so a malformed line is still erased one byte at a
 * time instead of running off the front.
 *
 * Widths are wcwidth's (libs/libtsm/external/wcwidth, the table libtsm and so
 * libterm lay cells out with), so an erase spans exactly the cells the
 * terminal drew. Tab stops are every 8 columns, the terminal's default.
 * Columns count from the start of the row and are not wrapped at the
 * terminal's width: the backspace the editor echoes does not move back across
 * a row either (TODO(#1199)).
 *
 * docs/architecture/19-virtual-terminal.md, "Line Discipline". */
#ifndef WASMOS_TERMLINE_H
#define WASMOS_TERMLINE_H

#include <stdint.h>

/* Tab stops are this many columns apart. */
#define TERMLINE_TAB_WIDTH 8u

/* The largest Unicode code point. */
#define TERMLINE_MAX_CODE_POINT 0x10FFFFu

/* Encode `cp` as UTF-8 into `out`; returns the byte count (1..4), or 0 without
 * writing for a surrogate (U+D800..U+DFFF) or a value above U+10FFFF. */
uint32_t termline_utf8_encode(uint32_t cp, uint8_t out[4]);

/* Decode the character at the front of s[0..len): stores its code point in
 * *out_cp and returns its length in bytes. A byte that does not begin a
 * complete, well-formed, shortest-form sequence is a character of one byte,
 * decoded as U+FFFD. Returns 0 for len == 0. */
uint32_t termline_utf8_decode(const uint8_t* s, uint32_t len, uint32_t* out_cp);

/* Offset at which the last character of s[0..len) starts (len minus its
 * length); 0 for an empty line. */
uint32_t termline_char_start(const uint8_t* s, uint32_t len);

/* The longest prefix of s[0..len), at most `max` bytes, that ends on a
 * character boundary: a cut that would split a well-formed UTF-8 sequence
 * drops that whole sequence. Returns len when len <= max. */
uint32_t termline_fit(const uint8_t* s, uint32_t len, uint32_t max);

/* Offset at which a word erase (Ctrl+W) of s[0..len) starts: the trailing run
 * of non-word characters is erased together with the word before it, a word
 * being letters, digits, '_' and every character outside ASCII (n_tty's
 * WERASE with ALTWERASE off). */
uint32_t termline_word_start(const uint8_t* s, uint32_t len);

/* Columns the code point takes when drawn: 0 for a combining mark or a
 * control character, 2 for a wide (East Asian) character, else 1. */
uint32_t termline_char_width(uint32_t cp);

/* The column the cursor reaches when s[0..len), as a line editor holds it,
 * is echoed from column `col`: a tab advances to the next tab stop, any other
 * control character does not move, every other character advances by its
 * width. */
uint32_t termline_columns(uint32_t col, const uint8_t* s, uint32_t len);

/* The column of a stream of terminal output, followed byte by byte: '\r' and
 * '\n' return to column 0 ('\n' is output as CR LF), '\b' moves back one
 * column but not past 0, '\t' advances to the next tab stop, a character
 * advances by its width, and escape sequences (CSI, OSC, DCS, a two-byte ESC
 * sequence) do not move it. A malformed UTF-8 sequence counts as
 * termline_utf8_decode splits it, one column per replacement character.
 * Cursor-positioning sequences are not followed: the column is what a line of
 * text written so far reached, as n_tty counts it. */
typedef struct {
    uint32_t col;
    uint32_t cp;   /* code point of the UTF-8 sequence being read */
    uint8_t need;  /* continuation bytes the sequence still needs */
    uint8_t len;   /* bytes of the sequence read so far */
    uint8_t lo;    /* range the sequence's first continuation byte must */
    uint8_t hi;    /*   lie in (termline_utf8_decode's) */
    uint8_t state; /* where in an escape sequence the stream is */
} termline_tracker_t;

/* Follow `len` output bytes. */
void termline_track(termline_tracker_t* t, const uint8_t* bytes, uint32_t len);

#endif
