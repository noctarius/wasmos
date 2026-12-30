/* test_cli_line.c - the shell's line editor (src/services/cli/cli_line.c).
 *
 * The shell edits its command line itself on a raw slot. The line is UTF-8:
 * Backspace, Ctrl+W, Ctrl+U and a history recall remove whole characters and
 * erase, as "\b \b" per column, exactly the columns the removed text took on
 * the screen -- a tab's recomputed from the column the line started at (the
 * prompt's width), a wide character two, a combining mark none. Up/Down walk
 * the history, Enter completes the line, Ctrl+C discards it, other control
 * bytes but Tab are ignored. The screen is an independent model of a
 * terminal's cursor column, fed the prompt and everything echoed. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cli_line.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

/* The cursor column of a terminal: '\b' moves back one column, '\t' to the
 * next multiple of 8, '\r' and '\n' to 0, a character by its width (2 for
 * CJK ideographs, 0 for combining marks), other controls not at all. */
static uint32_t g_col;
static uint32_t g_cp;
static uint32_t g_need;
static char g_echoed[1024];
static uint32_t g_echoed_len;

static void screen_feed(uint8_t b) {
    if (g_need != 0u && (b & 0xC0u) == 0x80u) {
        g_cp = (g_cp << 6) | (b & 0x3Fu);
        if (--g_need == 0u) {
            if (g_cp >= 0x4E00u && g_cp <= 0x9FFFu) {
                g_col += 2u;
            } else if (!(g_cp >= 0x300u && g_cp <= 0x36Fu)) {
                g_col += 1u;
            }
        }
        return;
    }
    g_need = 0;
    if (b == '\b') {
        g_col = g_col > 0u ? g_col - 1u : 0u;
    } else if (b == '\t') {
        g_col = (g_col / 8u + 1u) * 8u;
    } else if (b == '\r' || b == '\n') {
        g_col = 0;
    } else if (b >= 0x20u && b < 0x7Fu) {
        g_col++;
    } else if (b >= 0xC0u) {
        g_need = b >= 0xF0u ? 3u : b >= 0xE0u ? 2u : 1u;
        g_cp = b & (0x3Fu >> g_need);
    }
}

static void screen_write(void* user, const char* bytes, uint32_t len) {
    (void)user;
    for (uint32_t i = 0; i < len; ++i) {
        screen_feed((uint8_t)bytes[i]);
        if (g_echoed_len + 1u < sizeof(g_echoed)) {
            g_echoed[g_echoed_len++] = bytes[i];
            g_echoed[g_echoed_len] = '\0';
        }
    }
}

#define PROMPT "/ wamos> "
#define PROMPT_COLS 9u

static cli_line_t g_ed;
static cli_line_result_t g_last;

static void prompt(void) {
    screen_write(0, PROMPT, PROMPT_COLS);
    g_echoed_len = 0;
    g_echoed[0] = '\0';
    cli_line_begin(&g_ed, PROMPT_COLS);
}

static void setup(void) {
    g_col = 0;
    g_need = 0;
    cli_line_init(&g_ed, screen_write, 0);
    prompt();
}

static void type(const char* s) {
    for (; *s; ++s) {
        g_last = cli_line_input(&g_ed, (uint8_t)*s);
    }
}

static int line_is(const char* want) {
    return g_ed.len == (int32_t)strlen(want) && memcmp(g_ed.text, want, strlen(want)) == 0;
}

static void test_a_line_is_echoed_and_completed_on_enter(void) {
    setup();
    type("ls");
    CHECK(strcmp(g_echoed, "ls") == 0 && g_last == CLI_LINE_EDITING, "typed bytes echo");
    type("\r");
    CHECK(g_last == CLI_LINE_ENTER, "Enter completes the line");
    CHECK(strcmp(g_ed.text, "ls") == 0, "NUL-terminated line");
    CHECK(strcmp(g_echoed, "ls\n") == 0, "Enter echoes a newline");
}

/* Regression: #1229 -- a tab moved the cursor up to eight columns, but
 * Backspace echoed one "\b \b": the line dropped the tab while the cursor
 * stayed inside its gap, and the next character was drawn there. */
static void test_backspace_after_a_tab_erases_the_tabs_width(void) {
    setup();
    type("a\t");
    CHECK(g_col == 16u, "the tab advanced to column 16");
    type("\b");
    CHECK(g_col == PROMPT_COLS + 1u, "Backspace returns to the column the tab began at");
    CHECK(line_is("a"), "and the line drops the tab");
    type("b\t\t\b\b");
    CHECK(g_col == PROMPT_COLS + 2u, "two tabs erase back to where they began");
    CHECK(line_is("ab"), "the line keeps what is left");
}

/* Regression: #1230 -- Backspace removed one byte, leaving the lead byte of a
 * two-byte "ö" in the line the shell ran, and erased one column per byte. */
static void test_backspace_erases_a_whole_utf8_character(void) {
    setup();
    type("a\xc3\xb6\xe2\x82\xac");
    CHECK(g_col == PROMPT_COLS + 3u, "a, ö and € take a column each");
    type("\b");
    CHECK(g_col == PROMPT_COLS + 2u && line_is("a\xc3\xb6"), "€ goes whole, over one column");
    type("\x7f");
    CHECK(g_col == PROMPT_COLS + 1u && line_is("a"), "so does ö");
    type("\xe4\xb8\xad");
    CHECK(g_col == PROMPT_COLS + 3u, "U+4E2D takes two columns");
    type("\b");
    CHECK(g_col == PROMPT_COLS + 1u && line_is("a"), "and is erased over both");
}

/* Regression: #1230 -- Ctrl+W and Ctrl+U were not editing keys at all: their
 * control bytes went into the line the shell ran. */
static void test_ctrl_w_and_ctrl_u_erase_whole_characters(void) {
    setup();
    type("ls f\xc3\xb6\xc3\xb6 b\xc3\xa4r  \x17");
    CHECK(g_col == PROMPT_COLS + 7u && line_is("ls f\xc3\xb6\xc3\xb6 "),
          "Ctrl+W erases \"bär  \" over its five columns");
    type("\t\xc3\xbc\x15");
    CHECK(g_col == PROMPT_COLS && line_is(""), "Ctrl+U erases the line, a tab included");
}

/* Regression: #1230 -- a recalled line replaced the one being typed by
 * erasing a column per byte, so replacing two-byte characters overshot. */
static void test_history_recall_erases_utf8_lines_over_their_columns(void) {
    setup();
    type("\xc3\xb6\xc3\xb6\r");
    prompt();
    type("x\x1b[A");
    CHECK(g_col == PROMPT_COLS + 2u && line_is("\xc3\xb6\xc3\xb6"), "Up recalls \"öö\"");
    type("\x1b[B");
    CHECK(g_col == PROMPT_COLS + 1u && line_is("x"), "Down restores the line being typed");
    type("\x1b[A\x1b[A\x15");
    CHECK(g_col == PROMPT_COLS && line_is(""), "a line equal to the newest is stored once");
}

static void test_ctrl_c_and_other_controls(void) {
    setup();
    type("ab\x01\x04");
    CHECK(line_is("ab") && strcmp(g_echoed, "ab") == 0, "other control bytes are ignored");
    type("\x03");
    CHECK(g_last == CLI_LINE_CANCELLED && line_is(""), "Ctrl+C discards the line");
    CHECK(strcmp(g_echoed, "ab^C\n") == 0, "and echoes ^C");
}

static void test_a_full_line_is_discarded(void) {
    setup();
    for (int i = 0; i < CLI_LINE_MAX - 2; ++i) {
        type("x");
    }
    CHECK(g_last == CLI_LINE_EDITING, "room for one more byte");
    type("y");
    CHECK(g_last == CLI_LINE_FULL && line_is(""), "the byte that fills it discards the line");
}

int main(void) {
    test_a_line_is_echoed_and_completed_on_enter();
    test_backspace_after_a_tab_erases_the_tabs_width();
    test_backspace_erases_a_whole_utf8_character();
    test_ctrl_w_and_ctrl_u_erase_whole_characters();
    test_history_recall_erases_utf8_lines_over_their_columns();
    test_ctrl_c_and_other_controls();
    test_a_full_line_is_discarded();
    if (g_failures) {
        printf("test_cli_line: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_cli_line: ok\n");
    return 0;
}
