/* test_libterm.c - libterm.wlp's API over libtsm (src/libterm/libterm.c,
 * wasmos/libterm.h).
 *
 * A terminal opens blank at its geometry and refuses a geometry of 0 or past
 * WASMOS_TERM_MAX_COLS x WASMOS_TERM_MAX_ROWS. Text lands in cells at the
 * cursor; line feed only moves down; the wrap at the last column is deferred
 * until the next character. SGR colours come out as indices of the
 * renderers' CGA-order palette: the eight ANSI colours, their bright forms
 * (SGR 90-97, or bold on a base colour), the defaults 15 on 0, and a
 * 256-colour or truecolour SGR as the nearest of the 16. Inverse video swaps
 * the colours; bold, underline, italic and blink are attr bits. The cursor is
 * reported apart from the cells, hidden when the program hides it.
 *
 * Lines scrolled off the top are kept up to the scrollback limit; a draw of
 * view N shows the N newest of them above the screen and the cursor N rows
 * lower, and a view past the scrollback stops at its oldest line. A screen
 * that loses rows keeps them down to the cursor's row, dropping the rows below
 * it, and scrolls its top lines into the scrollback only as far as the
 * cursor's row needs. A hard reset empties screen and scrollback.
 *
 * Queries a program writes (DSR cursor position, primary DA) are answered
 * through the reply callback, and so are keys: cursor keys follow DECCKM,
 * modifiers give the xterm modified forms. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/libterm.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define COLS 10u
#define ROWS 4u

typedef struct {
    char bytes[64];
    uint32_t len;
} replies_t;

static void on_reply(void* user, const uint8_t* bytes, uint32_t len) {
    replies_t* r = (replies_t*)user;
    for (uint32_t i = 0; i < len && r->len + 1u < sizeof(r->bytes); ++i) {
        r->bytes[r->len++] = (char)bytes[i];
    }
    r->bytes[r->len] = '\0';
}

static wasmos_term_cell_t g_cells[COLS * ROWS];
static wasmos_term_cursor_t g_cursor;

static void feed(wasmos_term_t* t, const char* s) {
    wasmos_term_input(t, (const uint8_t*)s, (uint32_t)strlen(s));
}

static uint32_t draw(wasmos_term_t* t, uint32_t view) {
    memset(g_cells, 0xAA, sizeof(g_cells));
    return wasmos_term_draw(t, view, g_cells, &g_cursor);
}

static const wasmos_term_cell_t* at(uint32_t row, uint32_t col) {
    return &g_cells[row * COLS + col];
}

static wasmos_term_t* open_term(uint32_t scrollback, replies_t* replies) {
    wasmos_term_t* t = NULL;
    CHECK(wasmos_term_open(&t, COLS, ROWS, scrollback, replies ? on_reply : NULL, replies) ==
                  WASMOS_OK &&
              t != NULL,
          "open");
    return t;
}

static void test_a_terminal_opens_blank_at_its_geometry(void) {
    wasmos_term_t* t = NULL;
    CHECK(wasmos_term_open(&t, 0, 4, 0, NULL, NULL) == WASMOS_INVAL && t == NULL, "0 columns");
    CHECK(wasmos_term_open(&t, 4, 0, 0, NULL, NULL) == WASMOS_INVAL, "0 rows");
    CHECK(wasmos_term_open(&t, WASMOS_TERM_MAX_COLS + 1u, 4, 0, NULL, NULL) == WASMOS_INVAL,
          "too wide");
    CHECK(wasmos_term_open(NULL, 4, 4, 0, NULL, NULL) == WASMOS_INVAL, "no out pointer");
    t = open_term(0, NULL);
    if (!t) {
        return;
    }
    CHECK(draw(t, 0) == 0u, "view 0");
    int blank = 1;
    for (uint32_t i = 0; i < COLS * ROWS; ++i) {
        if (g_cells[i].ch != 0u || g_cells[i].fg != WASMOS_TERM_DEFAULT_FG ||
            g_cells[i].bg != WASMOS_TERM_DEFAULT_BG || g_cells[i].attr != 0u ||
            g_cells[i].pad != 0u) {
            blank = 0;
        }
    }
    CHECK(blank, "every cell drawn, blank, white on black");
    CHECK(g_cursor.col == 0u && g_cursor.row == 0u && g_cursor.visible == 1u, "cursor home");
    wasmos_term_close(t);
    wasmos_term_close(NULL);
}

static void test_text_line_feed_and_the_deferred_wrap(void) {
    wasmos_term_t* t = open_term(0, NULL);
    if (!t) {
        return;
    }
    feed(t, "ab\ncd");
    draw(t, 0);
    CHECK(at(0, 0)->ch == 'a' && at(0, 1)->ch == 'b', "text at the cursor");
    CHECK(at(1, 2)->ch == 'c' && at(1, 3)->ch == 'd', "line feed only moves down");
    feed(t, "\r\n0123456789");
    draw(t, 0);
    CHECK(g_cursor.row == 2u && g_cursor.col == 9u, "a full row leaves the cursor on it");
    feed(t, "\b");
    draw(t, 0);
    CHECK(g_cursor.row == 2u && g_cursor.col == 8u,
          "backspace from a deferred wrap lands before the last column");
    wasmos_term_close(t);
    t = open_term(0, NULL);
    if (!t) {
        return;
    }
    feed(t, "0123456789X");
    draw(t, 0);
    CHECK(at(1, 0)->ch == 'X' && g_cursor.row == 1u && g_cursor.col == 1u,
          "the next character wraps");
    feed(t, "\x1b[3;5H\xc3\xa9");
    draw(t, 0);
    CHECK(at(2, 4)->ch == 0xE9u, "UTF-8 decodes to its code point");
    wasmos_term_close(t);
}

static void test_colours_map_to_the_cga_palette(void) {
    wasmos_term_t* t = open_term(0, NULL);
    if (!t) {
        return;
    }
    /* Red (ANSI 1) is palette 4, blue (ANSI 4) palette 1, yellow (3) 6,
     * cyan (6) 3; bright forms 8 above. */
    feed(t, "\x1b[31;44mR\x1b[34;41mB\x1b[33;46mY\x1b[91;104mr\x1b[1;32mg\x1b[0mn");
    draw(t, 0);
    CHECK(at(0, 0)->fg == 4u && at(0, 0)->bg == 1u, "red on blue");
    CHECK(at(0, 1)->fg == 1u && at(0, 1)->bg == 4u, "blue on red");
    CHECK(at(0, 2)->fg == 6u && at(0, 2)->bg == 3u, "yellow on cyan");
    CHECK(at(0, 3)->fg == 12u && at(0, 3)->bg == 9u, "bright red on bright blue");
    CHECK(at(0, 4)->fg == 10u && (at(0, 4)->attr & WASMOS_TERM_ATTR_BOLD),
          "bold brightens a base colour");
    CHECK(at(0, 5)->fg == WASMOS_TERM_DEFAULT_FG && at(0, 5)->bg == WASMOS_TERM_DEFAULT_BG &&
              at(0, 5)->attr == 0u,
          "SGR 0 restores the defaults");
    /* 256-colour cube 196 is pure red, nearer red (AA0000, 12) than light red
     * (FF5555); truecolour dark green is nearest green (2). */
    feed(t, "\x1b[38;5;196mx\x1b[38;2;0;160;0my\x1b[48;5;21mz");
    draw(t, 0);
    CHECK(at(0, 6)->fg == 4u, "256-colour red is red");
    CHECK(at(0, 7)->fg == 2u, "truecolour green is green");
    CHECK(at(0, 8)->bg == 1u, "256-colour blue background is blue");
    wasmos_term_close(t);

    CHECK(wasmos_term_palette_index(1, 0, 0, 0) == 4u, "ANSI red");
    CHECK(wasmos_term_palette_index(16, 0, 0, 0) == WASMOS_TERM_DEFAULT_FG, "default foreground");
    CHECK(wasmos_term_palette_index(17, 0, 0, 0) == WASMOS_TERM_DEFAULT_BG, "default background");
    CHECK(wasmos_term_palette_index(-1, 0xAA, 0x55, 0x00) == 6u, "an exact RGB is its index");
    CHECK(wasmos_term_palette_index(-1, 0xF0, 0xF0, 0xF0) == 15u, "near white is white");
}

static void test_inverse_and_attributes(void) {
    wasmos_term_t* t = open_term(0, NULL);
    if (!t) {
        return;
    }
    feed(t, "\x1b[7mi\x1b[27;4mu\x1b[24;3mt\x1b[23;5mb\x1b[0;31;7mx");
    draw(t, 0);
    CHECK(at(0, 0)->fg == WASMOS_TERM_DEFAULT_BG && at(0, 0)->bg == WASMOS_TERM_DEFAULT_FG,
          "inverse swaps the colours");
    CHECK(at(0, 0)->attr == 0u, "inverse is no attr bit");
    CHECK(at(0, 1)->attr == WASMOS_TERM_ATTR_UNDERLINE, "underline");
    CHECK(at(0, 2)->attr == WASMOS_TERM_ATTR_ITALIC, "italic");
    CHECK(at(0, 3)->attr == WASMOS_TERM_ATTR_BLINK, "blink");
    CHECK(at(0, 4)->fg == WASMOS_TERM_DEFAULT_BG && at(0, 4)->bg == 4u,
          "inverse red: red background");
    wasmos_term_close(t);
}

static void test_the_cursor_is_reported_not_drawn(void) {
    wasmos_term_t* t = open_term(0, NULL);
    if (!t) {
        return;
    }
    feed(t, "\x1b[2;3H");
    draw(t, 0);
    CHECK(g_cursor.row == 1u && g_cursor.col == 2u && g_cursor.visible == 1u, "where it is");
    CHECK(at(1, 2)->fg == WASMOS_TERM_DEFAULT_FG && at(1, 2)->bg == WASMOS_TERM_DEFAULT_BG,
          "its cell is not inverted");
    feed(t, "\x1b[?25l");
    draw(t, 0);
    CHECK(g_cursor.visible == 0u, "a program hides it");
    feed(t, "\x1b[?25h");
    draw(t, 0);
    CHECK(g_cursor.visible == 1u, "and shows it again");
    wasmos_term_close(t);
}

static void test_scrollback_views(void) {
    wasmos_term_t* t = open_term(3, NULL);
    if (!t) {
        return;
    }
    feed(t, "a\r\nb\r\nc\r\nd\r\ne\r\nf\r\ng");
    CHECK(wasmos_term_scrollback(t) == 3u, "three lines kept");
    CHECK(draw(t, 0) == 0u && at(0, 0)->ch == 'd' && at(3, 0)->ch == 'g', "view 0 is the screen");
    CHECK(g_cursor.row == 3u && g_cursor.visible == 1u, "cursor on the last row");
    CHECK(draw(t, 2) == 2u, "view 2");
    CHECK(at(0, 0)->ch == 'b' && at(1, 0)->ch == 'c' && at(2, 0)->ch == 'd' && at(3, 0)->ch == 'e',
          "two scrollback lines above the screen's top");
    CHECK(g_cursor.visible == 0u, "the cursor fell below the view");
    CHECK(draw(t, 50) == 3u && at(0, 0)->ch == 'a', "a view stops at the oldest line");
    feed(t, "\r\nh");
    CHECK(wasmos_term_scrollback(t) == 3u, "the limit holds");
    CHECK(draw(t, 3) == 3u && at(0, 0)->ch == 'b', "the oldest dropped out");
    CHECK(draw(t, 0) == 0u && at(3, 0)->ch == 'h', "a draw leaves the live screen in place");
    wasmos_term_reset(t);
    CHECK(wasmos_term_scrollback(t) == 0u, "a reset empties the scrollback");
    draw(t, 0);
    CHECK(at(3, 0)->ch == 0u && g_cursor.row == 0u, "and the screen");
    wasmos_term_close(t);
}

static void test_resize(void) {
    wasmos_term_t* t = open_term(10, NULL);
    if (!t) {
        return;
    }
    feed(t, "0123456789\r\nb\r\nc\r\nd");
    CHECK(wasmos_term_resize(t, 0, 2) == WASMOS_INVAL, "a geometry of 0 is refused");
    CHECK(wasmos_term_resize(t, COLS, 2) == WASMOS_OK, "two rows fewer");
    CHECK(wasmos_term_scrollback(t) == 2u, "the top two lines scrolled into the scrollback");
    wasmos_term_cell_t small[COLS * 2u];
    wasmos_term_cursor_t cursor;
    (void)wasmos_term_draw(t, 0, small, &cursor);
    CHECK(small[0].ch == 'c' && small[COLS].ch == 'd', "the rows with the cursor stay");
    CHECK(cursor.row == 1u && cursor.col == 1u, "the cursor moved up with its line");
    CHECK(wasmos_term_resize(t, 4, 2) == WASMOS_OK, "narrower");
    wasmos_term_cell_t narrow[4u * 2u];
    (void)wasmos_term_draw(t, 2, narrow, &cursor);
    CHECK(narrow[0].ch == '0' && narrow[3].ch == '3', "a scrollback line is cut to the width");
    wasmos_term_close(t);

    t = open_term(10, NULL);
    if (!t) {
        return;
    }
    feed(t, "top\r\nnext\r\n");
    CHECK(wasmos_term_resize(t, COLS, 2) == WASMOS_OK, "two rows fewer, cursor on row 2");
    CHECK(wasmos_term_scrollback(t) == 1u, "only the row the cursor needs scrolls off");
    (void)wasmos_term_draw(t, 0, small, &cursor);
    CHECK(small[0].ch == 'n' && small[COLS].ch == 0u && cursor.row == 1u && cursor.col == 0u,
          "the cursor's row is the last");
    wasmos_term_close(t);

    t = open_term(10, NULL);
    if (!t) {
        return;
    }
    feed(t, "top\x1b[4;1Hbottom\x1b[1;2H");
    CHECK(wasmos_term_resize(t, COLS, 2) == WASMOS_OK, "two rows fewer, cursor on row 0");
    CHECK(wasmos_term_scrollback(t) == 0u, "nothing scrolls off");
    (void)wasmos_term_draw(t, 0, small, &cursor);
    CHECK(small[0].ch == 't' && cursor.row == 0u && cursor.col == 1u,
          "the top rows stay, the cursor where it was");
    CHECK(wasmos_term_resize(t, COLS, ROWS) == WASMOS_OK, "back to four rows");
    draw(t, 0);
    CHECK(at(3, 0)->ch == 0u, "the dropped rows come back blank");
    wasmos_term_close(t);
}

static void test_queries_are_answered(void) {
    replies_t r = {{0}, 0};
    wasmos_term_t* t = open_term(0, &r);
    if (!t) {
        return;
    }
    feed(t, "\x1b[3;5H\x1b[6n");
    CHECK(strcmp(r.bytes, "\x1b[3;5R") == 0, "DSR reports the cursor position");
    r.len = 0;
    r.bytes[0] = '\0';
    feed(t, "\x1b[c");
    CHECK(r.len > 3u && r.bytes[0] == '\x1b' && r.bytes[1] == '[' && r.bytes[2] == '?',
          "primary DA answers");
    wasmos_term_close(t);
}

static void test_keys_follow_the_modes(void) {
    replies_t r = {{0}, 0};
    wasmos_term_t* t = open_term(0, &r);
    if (!t) {
        return;
    }
    CHECK(wasmos_term_key(t, WASMOS_TERM_KEY_UP, 0) == WASMOS_OK, "Up");
    CHECK(strcmp(r.bytes, "\x1b[A") == 0, "normal cursor keys send CSI A");
    CHECK(wasmos_term_modes(t) == 0u, "no modes set");
    feed(t, "\x1b[?1h");
    CHECK(wasmos_term_modes(t) & WASMOS_TERM_MODE_CURSOR_KEYS, "DECCKM set");
    feed(t, "\x1b[12l");
    CHECK(wasmos_term_modes(t) & WASMOS_TERM_MODE_LOCAL_ECHO, "SRM reset: local echo");
    feed(t, "\x1b[12h");
    CHECK(!(wasmos_term_modes(t) & WASMOS_TERM_MODE_LOCAL_ECHO), "SRM set: no local echo");
    r.len = 0;
    (void)wasmos_term_key(t, WASMOS_TERM_KEY_UP, 0);
    r.bytes[r.len] = '\0';
    CHECK(strcmp(r.bytes, "\x1bOA") == 0, "application cursor keys send SS3 A");
    r.len = 0;
    (void)wasmos_term_key(t, WASMOS_TERM_KEY_LEFT, WASMOS_TERM_MOD_CTRL);
    r.bytes[r.len] = '\0';
    CHECK(strcmp(r.bytes, "\x1b[1;5D") == 0, "Ctrl+Left is the xterm modified form");
    r.len = 0;
    (void)wasmos_term_key(t, WASMOS_TERM_KEY_PAGE_DOWN, 0);
    r.bytes[r.len] = '\0';
    CHECK(strcmp(r.bytes, "\x1b[6~") == 0, "Page Down");
    r.len = 0;
    (void)wasmos_term_key(t, WASMOS_TERM_KEY_DELETE, 0);
    r.bytes[r.len] = '\0';
    CHECK(strcmp(r.bytes, "\x1b[3~") == 0, "Delete");
    CHECK(wasmos_term_key(t, 0x12345678u, 0) == WASMOS_INVAL, "a key with no encoding");
    CHECK(wasmos_term_key(NULL, WASMOS_TERM_KEY_UP, 0) == WASMOS_INVAL, "no terminal");
    wasmos_term_close(t);
}

int main(void) {
    test_a_terminal_opens_blank_at_its_geometry();
    test_text_line_feed_and_the_deferred_wrap();
    test_colours_map_to_the_cga_palette();
    test_inverse_and_attributes();
    test_the_cursor_is_reported_not_drawn();
    test_scrollback_views();
    test_resize();
    test_queries_are_answered();
    test_keys_follow_the_modes();
    if (g_failures != 0) {
        printf("test_libterm: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_libterm: ok\n");
    return 0;
}
