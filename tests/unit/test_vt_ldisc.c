/* test_vt_ldisc.c - a vt slot's input line discipline (src/services/vt/vt_ldisc.c).
 *
 * In canonical mode typed bytes edit a line and only Enter queues it, with a
 * trailing '\n', for the reader; echo shows what is typed, Backspace and
 * Ctrl+U erase with "\b \b" (a terminal's '\b' only moves), Ctrl+C discards
 * the line, echoes "^C" and queues 0x03, Ctrl+P/Ctrl+N recall the history (a
 * line equal to the newest entry is not stored twice), other control bytes
 * but Tab are ignored and a full line takes no more. The line is UTF-8:
 * Backspace, Ctrl+W, Ctrl+U and a history recall remove whole characters and
 * erase the columns they took, a tab's recomputed from the column the line
 * started at, which the slot's output (vt_ldisc_output) determines. In raw mode every byte is
 * queued as it comes. Without echo nothing is shown. The reader is woken only when the queue goes
 * from empty to non-empty, and a full queue drops the byte. Leaving canonical mode discards the
 * line being edited. Every byte committed for the readers -- a line on Enter, a raw byte -- is
 * passed to the `committed` hook, also when the slot's own queue is full, so a /dev/tty reader's
 * copy does not depend on the shell draining its queue.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vt_ldisc.h"
#include "wasmos_driver_abi.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

typedef struct {
    char echoed[512];
    uint32_t echoed_len;
    uint32_t wakes;
    uint32_t last_slot;
    char committed[512];
    uint32_t committed_len;
} sink_t;

/* The cursor column of a terminal shown the slot's output: '\b' moves back
 * one column, '\t' to the next multiple of 8, '\r' and '\n' to 0, a
 * character by its width (2 for CJK ideographs, 0 for combining marks). Kept
 * apart from termline.c, so the line discipline's arithmetic is checked
 * against an independent model. */
static uint32_t g_screen_col;
static uint32_t g_screen_cp;
static uint32_t g_screen_need;

static void screen_feed(uint8_t b) {
    if (g_screen_need != 0u && (b & 0xC0u) == 0x80u) {
        g_screen_cp = (g_screen_cp << 6) | (b & 0x3Fu);
        if (--g_screen_need == 0u) {
            if (g_screen_cp >= 0x4E00u && g_screen_cp <= 0x9FFFu) {
                g_screen_col += 2u;
            } else if (!(g_screen_cp >= 0x300u && g_screen_cp <= 0x36Fu)) {
                g_screen_col += 1u;
            }
        }
        return;
    }
    g_screen_need = 0;
    if (b == '\b') {
        g_screen_col = g_screen_col > 0u ? g_screen_col - 1u : 0u;
    } else if (b == '\t') {
        g_screen_col = (g_screen_col / 8u + 1u) * 8u;
    } else if (b == '\r' || b == '\n') {
        g_screen_col = 0;
    } else if (b >= 0x20u && b < 0x7Fu) {
        g_screen_col++;
    } else if (b >= 0xC0u) {
        g_screen_need = b >= 0xF0u ? 3u : b >= 0xE0u ? 2u : 1u;
        g_screen_cp = b & (0x3Fu >> g_screen_need);
    }
}

/* What the vt does with every byte written to a slot: show it, and report it
 * to the line discipline. */
static void slot_output(vt_tty_t* tty, const char* s) {
    uint32_t len = (uint32_t)strlen(s);
    for (uint32_t i = 0; i < len; ++i) {
        screen_feed((uint8_t)s[i]);
    }
    vt_ldisc_output(tty, (const uint8_t*)s, len);
}

static void sink_echo(void* user, vt_tty_t* tty, uint8_t ch) {
    sink_t* s = (sink_t*)user;
    if (s->echoed_len + 1u < sizeof(s->echoed)) {
        s->echoed[s->echoed_len++] = (char)ch;
        s->echoed[s->echoed_len] = '\0';
    }
    s->last_slot = tty->slot;
    screen_feed(ch);
    vt_ldisc_output(tty, &ch, 1u);
}

static void sink_readable(void* user, vt_tty_t* tty) {
    sink_t* s = (sink_t*)user;
    s->wakes++;
    s->last_slot = tty->slot;
}

static void sink_committed(void* user, vt_tty_t* tty, uint8_t ch) {
    sink_t* s = (sink_t*)user;
    if (s->committed_len + 1u < sizeof(s->committed)) {
        s->committed[s->committed_len++] = (char)ch;
        s->committed[s->committed_len] = '\0';
    }
    s->last_slot = tty->slot;
}

static vt_tty_t g_tty;
static sink_t g_sink;
static vt_ldisc_t g_ld;

static void setup(uint8_t mode) {
    memset(&g_tty, 0, sizeof(g_tty));
    memset(&g_sink, 0, sizeof(g_sink));
    g_screen_col = 0;
    g_screen_need = 0;
    g_tty.slot = 9u;
    g_tty.input_history_nav = -1;
    vt_ldisc_set_mode(&g_tty, mode);
    g_ld.echo = sink_echo;
    g_ld.readable = sink_readable;
    g_ld.committed = sink_committed;
    g_ld.user = &g_sink;
}

static void type(const char* s) {
    for (; *s; ++s) {
        vt_ldisc_input(&g_ld, &g_tty, (uint8_t)*s);
    }
}

/* Drain the queue into a string. */
static const char* drain(void) {
    static char out[512];
    uint32_t n = 0;
    uint8_t ch = 0;
    while (n + 1u < sizeof(out) && vt_ldisc_pop(&g_tty, &ch) == 0) {
        out[n++] = (char)ch;
    }
    out[n] = '\0';
    return out;
}

#define COOKED (VT_INPUT_MODE_CANONICAL | VT_INPUT_MODE_ECHO)

static void test_a_line_is_echoed_and_queued_on_enter(void) {
    setup(COOKED);
    type("ls");
    CHECK(strcmp(g_sink.echoed, "ls") == 0, "typed bytes echo");
    CHECK(g_sink.wakes == 0u, "nothing readable before Enter");
    type("\r");
    CHECK(strcmp(g_sink.echoed, "ls\n") == 0, "Enter echoes a newline");
    CHECK(g_sink.wakes == 1u, "one wake for the line");
    CHECK(g_sink.last_slot == 9u, "the hooks name the slot");
    CHECK(strcmp(drain(), "ls\n") == 0, "the line is queued with its newline");
}

static void test_the_reader_is_woken_only_on_empty_to_non_empty(void) {
    setup(COOKED);
    type("a\rb\r");
    CHECK(g_sink.wakes == 1u, "a second line into a non-empty queue wakes nobody");
    CHECK(strcmp(drain(), "a\nb\n") == 0, "both lines");
    type("c\n");
    CHECK(g_sink.wakes == 2u, "a line into a drained queue wakes again");
}

static void test_backspace_and_ctrl_u_edit_the_line(void) {
    setup(COOKED);
    type("abc\b");
    type("\x7f");
    CHECK(strcmp(g_sink.echoed, "abc\b \b\b \b") == 0, "Backspace and DEL echo \\b \\b");
    type("\x15");
    CHECK(strcmp(g_sink.echoed, "abc\b \b\b \b\b \b") == 0, "Ctrl+U erases what is left");
    type("\b");
    CHECK(strcmp(g_sink.echoed, "abc\b \b\b \b\b \b") == 0,
          "Backspace on an empty line shows nothing");
    type("x\r");
    CHECK(strcmp(drain(), "x\n") == 0, "only the edited line is queued");
}

static void test_ctrl_c_discards_the_line_and_queues_etx(void) {
    setup(COOKED);
    type("abc\x03");
    CHECK(strcmp(g_sink.echoed, "abc^C\n") == 0, "echoes ^C");
    CHECK(strcmp(drain(), "\x03") == 0, "queues 0x03 alone");
    type("\r");
    CHECK(strcmp(drain(), "\n") == 0, "the discarded line is gone");
}

static void test_history_recalls_earlier_lines(void) {
    setup(COOKED);
    type("one\rtwo\rtwo\r");
    (void)drain();
    g_sink.echoed_len = 0;
    g_sink.echoed[0] = '\0';
    type("\x10");
    CHECK(strcmp(g_sink.echoed, "two") == 0, "Ctrl+P recalls the newest");
    type("\x10");
    CHECK(strcmp(g_sink.echoed, "two\b \b\b \b\b \bone") == 0,
          "a repeated line is stored once, so the next is the older one");
    type("\x0e\r");
    CHECK(strcmp(drain(), "two\n") == 0, "Ctrl+N steps back and Enter queues it");
}

static void test_control_bytes_are_ignored_and_a_full_line_takes_no_more(void) {
    setup(COOKED);
    type("a\x01\x1b");
    CHECK(strcmp(g_sink.echoed, "a") == 0, "control bytes neither echo nor edit");
    setup(VT_INPUT_MODE_CANONICAL);
    for (int i = 0; i < 200; ++i) {
        type("x");
    }
    type("\r");
    const char* line = drain();
    CHECK(strlen(line) == sizeof(g_tty.input_line), "a full line plus its newline");
}

static void test_raw_mode_queues_every_byte(void) {
    setup(VT_INPUT_MODE_ECHO);
    type("a\x01");
    CHECK(g_sink.wakes == 1u, "the first byte wakes the reader");
    CHECK(strcmp(drain(), "a\x01") == 0, "bytes queue as typed");
    CHECK(g_sink.echoed_len == 2u, "and echo");
    setup(VT_INPUT_MODE_RAW);
    type("b");
    CHECK(g_sink.echoed_len == 0u, "no echo without ECHO");
    CHECK(strcmp(drain(), "b") == 0, "still queued");
}

static void test_a_full_queue_drops_the_byte(void) {
    setup(VT_INPUT_MODE_RAW);
    uint32_t pushed = 0;
    for (int i = 0; i < 300; ++i) {
        if (vt_ldisc_push(&g_ld, &g_tty, (uint8_t)'q') == 0) {
            pushed++;
        }
    }
    CHECK(pushed == sizeof(g_tty.input_q) - 1u, "the ring keeps one slot free");
    CHECK(strlen(drain()) == pushed, "nothing past capacity is queued");
}

static void test_leaving_canonical_mode_discards_the_line(void) {
    setup(COOKED);
    type("half");
    vt_ldisc_set_mode(&g_tty, VT_INPUT_MODE_RAW);
    CHECK(g_tty.input_line_len == 0u, "the line is discarded");
    CHECK(g_tty.input_canonical == 0u && g_tty.input_echo == 0u, "modes follow the bits");
    CHECK(strcmp(drain(), "") == 0, "and never queued");
}

static void test_committed_bytes_reach_the_hook_as_they_reach_the_queue(void) {
    setup(COOKED);
    type("ab\b");
    CHECK(g_sink.committed_len == 0u, "an edited line is not committed before Enter");
    type("c\r");
    CHECK(strcmp(g_sink.committed, "ac\n") == 0, "Enter commits the edited line");
    CHECK(strcmp(drain(), "ac\n") == 0, "the same bytes the queue holds");
    type("x\x03");
    CHECK(strcmp(g_sink.committed, "ac\n\x03") == 0, "Ctrl+C commits ETX only");
    setup(VT_INPUT_MODE_RAW);
    type("q");
    CHECK(strcmp(g_sink.committed, "q") == 0, "raw mode commits each byte");
}

static void test_a_full_queue_still_commits_the_byte(void) {
    setup(VT_INPUT_MODE_RAW);
    for (int i = 0; i < 300; ++i) {
        (void)vt_ldisc_push(&g_ld, &g_tty, (uint8_t)'q');
    }
    CHECK(g_sink.committed_len == 300u, "every byte reaches the hook");
}

#define PROMPT "/ wamos> "
#define PROMPT_COLS 9u

/* Regression: #1229 -- a tab took up to eight columns, but Backspace erased
 * one ("\b \b"), so the cursor stayed inside the tab's gap; the canonical
 * line did not even take a tab. The erase backs up over the tab's width,
 * recomputed from the column the line started at (after the prompt). */
static void test_backspace_after_a_tab_erases_the_tabs_width(void) {
    setup(COOKED);
    slot_output(&g_tty, PROMPT);
    type("a\t");
    CHECK(g_screen_col == 16u, "the tab advanced to column 16");
    type("\b");
    CHECK(g_screen_col == PROMPT_COLS + 1u, "Backspace returns to the column the tab began at");
    type("b\t\t\b\b");
    CHECK(g_screen_col == PROMPT_COLS + 2u, "two tabs erase back to where they began");
    type("\r");
    CHECK(strcmp(drain(), "ab\n") == 0, "the line holds what is left");
    slot_output(&g_tty, PROMPT);
    type("\t");
    CHECK(strcmp(drain(), "") == 0, "a tab edits the line, it is not queued alone");
    type("\r");
    CHECK(strcmp(drain(), "\t\n") == 0, "a canonical line takes a tab");
}

/* Regression: #1230 -- Backspace removed one byte, so erasing "ö" (two bytes)
 * left its lead byte in the line, and the screen lost one column per byte. */
static void test_backspace_erases_a_whole_utf8_character(void) {
    setup(COOKED);
    slot_output(&g_tty, PROMPT);
    type("a\xc3\xb6");
    CHECK(g_screen_col == PROMPT_COLS + 2u, "a and ö take a column each");
    type("\b");
    CHECK(g_screen_col == PROMPT_COLS + 1u, "ö is erased over one column");
    type("\xe2\x82\xac\b\r");
    CHECK(strcmp(drain(), "a\n") == 0, "no byte of ö or € is left in the line");
}

/* Regression: #1230 -- a wide character takes two columns, so erasing it with
 * one "\b \b" left the cursor in its right half. */
static void test_backspace_erases_a_wide_character_over_two_columns(void) {
    setup(COOKED);
    slot_output(&g_tty, PROMPT);
    type("a\xe4\xb8\xad");
    CHECK(g_screen_col == PROMPT_COLS + 3u, "U+4E2D takes two columns");
    type("\b");
    CHECK(g_screen_col == PROMPT_COLS + 1u, "and is erased over both");
    type("\xcc\x81\b\r");
    CHECK(strcmp(drain(), "a\n") == 0, "a combining mark is a character of no width");
}

/* Regression: #1230 -- Ctrl+W was ignored. It erases the word before the
 * cursor and the blanks after it, whole UTF-8 characters, over their columns. */
static void test_ctrl_w_erases_a_word_of_utf8_characters(void) {
    setup(COOKED);
    slot_output(&g_tty, PROMPT);
    type("ls f\xc3\xb6\xc3\xb6 b\xc3\xa4r  ");
    type("\x17");
    CHECK(g_screen_col == PROMPT_COLS + 7u, "\"bär  \" is erased, back to after \"föö \"");
    type("\x17");
    CHECK(g_screen_col == PROMPT_COLS + 3u, "then \"föö \"");
    type("\r");
    CHECK(strcmp(drain(), "ls \n") == 0, "the line keeps the first word and its blank");
}

/* Regression: #1230 -- Ctrl+U erased one column per byte, so a line of
 * two-byte characters moved the cursor back past where the line began. */
static void test_ctrl_u_erases_the_line_over_its_columns(void) {
    setup(COOKED);
    slot_output(&g_tty, PROMPT);
    type("\xc3\xb6\xc3\xa4\t\xc3\xbc");
    CHECK(g_screen_col == 17u, "ö ä, a tab to 16, ü");
    type("\x15");
    CHECK(g_screen_col == PROMPT_COLS, "Ctrl+U returns to where the line began");
    type("x\r");
    CHECK(strcmp(drain(), "x\n") == 0, "nothing of the killed line is left");
}

/* Regression: #1230 -- recalling a history entry erased the line one column
 * per byte, so replacing a line of two-byte characters overshot it. */
static void test_history_recall_erases_utf8_lines_over_their_columns(void) {
    setup(COOKED);
    slot_output(&g_tty, PROMPT);
    type("\xc3\xb6\xc3\xb6\r");
    (void)drain();
    slot_output(&g_tty, PROMPT);
    type("x\x10");
    CHECK(g_screen_col == PROMPT_COLS + 2u, "the recalled \"öö\" replaces \"x\"");
    type("\x0e");
    CHECK(g_screen_col == PROMPT_COLS, "stepping back to the live line erases \"öö\"");
    type("\x10\r");
    CHECK(strcmp(drain(), "\xc3\xb6\xc3\xb6\n") == 0, "the entry is stored as typed");
}

/* A line that cannot take a whole character does not take its first bytes:
 * the line committed never ends in a broken sequence. */
static void test_a_full_line_takes_no_partial_character(void) {
    setup(VT_INPUT_MODE_CANONICAL);
    for (uint32_t i = 0; i + 2u < sizeof(g_tty.input_line); ++i) {
        type("x");
    }
    type("\xe2\x82\xac\r");
    const char* line = drain();
    size_t n = strlen(line);
    CHECK(n == sizeof(g_tty.input_line) - 1u, "the x's and the newline");
    CHECK(n >= 2u && line[n - 2u] == 'x', "no byte of the refused character");
}

int main(void) {
    test_a_line_is_echoed_and_queued_on_enter();
    test_the_reader_is_woken_only_on_empty_to_non_empty();
    test_backspace_and_ctrl_u_edit_the_line();
    test_ctrl_c_discards_the_line_and_queues_etx();
    test_history_recalls_earlier_lines();
    test_control_bytes_are_ignored_and_a_full_line_takes_no_more();
    test_raw_mode_queues_every_byte();
    test_a_full_queue_drops_the_byte();
    test_leaving_canonical_mode_discards_the_line();
    test_committed_bytes_reach_the_hook_as_they_reach_the_queue();
    test_a_full_queue_still_commits_the_byte();
    test_backspace_after_a_tab_erases_the_tabs_width();
    test_backspace_erases_a_whole_utf8_character();
    test_backspace_erases_a_wide_character_over_two_columns();
    test_ctrl_w_erases_a_word_of_utf8_characters();
    test_ctrl_u_erases_the_line_over_its_columns();
    test_history_recall_erases_utf8_lines_over_their_columns();
    test_a_full_line_takes_no_partial_character();
    if (g_failures != 0) {
        printf("test_vt_ldisc: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_ldisc: ok\n");
    return 0;
}
