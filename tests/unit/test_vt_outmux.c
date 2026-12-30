/* test_vt_outmux.c — how the vt merges a slot's writer output with the kernel
 * log (src/services/vt/vt_outmux.c).
 *
 * Regression: 2026-11-15-split-echo -- the shell echoes a command one keystroke
 * at a time while services log whole lines, and both reached COM1 through the
 * kernel log in arrival order. A late service line landed inside an echo
 * ("/ wamos> fs_leave_open /[net-stack] tls: no CA trust store\nleakfds/held
 * 8"), so the typed command never appeared contiguously and a QEMU test timed
 * out against a healthy guest (CI run 43608707742). The same split garbles the
 * line a user is typing on screen.
 *
 * Only vt_outmux.c is linked: it touches no IPC, no framebuffer and no global
 * state, which is why it is a separate translation unit.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vt_outmux.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

typedef struct {
    char buf[2048];
    uint32_t len;
} sink_t;

static void sink_byte(void* user, uint8_t byte) {
    sink_t* s = (sink_t*)user;
    if (s->len + 1u < sizeof(s->buf)) {
        s->buf[s->len++] = (char)byte;
        s->buf[s->len] = '\0';
    }
}

static void writer(vt_outmux_t* mux, sink_t* s, const char* text) {
    vt_outmux_write(mux, (const uint8_t*)text, (uint32_t)strlen(text), sink_byte, s);
}

static void klog(vt_outmux_t* mux, sink_t* s, const char* text) {
    vt_outmux_log(mux, (const uint8_t*)text, (uint32_t)strlen(text), sink_byte, s);
}

/* Each keystroke is its own write, as the shell's echo is. */
static void type(vt_outmux_t* mux, sink_t* s, const char* keys) {
    for (const char* k = keys; *k; ++k) {
        vt_outmux_write(mux, (const uint8_t*)k, 1u, sink_byte, s);
    }
}

static void test_a_log_line_does_not_split_a_typed_command(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    writer(&mux, &s, "/ wamos> ");
    type(&mux, &s, "fs_leave_open /");
    klog(&mux, &s, "[net-stack] tls: no CA trust store\n");
    type(&mux, &s, "leakfds/held 8\n");

    CHECK(strstr(s.buf, "/ wamos> fs_leave_open /leakfds/held 8\n") != NULL,
          "the prompt and the whole command appear contiguously after the log line");
    CHECK(strstr(s.buf, "[net-stack] tls: no CA trust store\n") != NULL,
          "the log line is emitted whole");
    const char* log_at = strstr(s.buf, "[net-stack]");
    const char* cmd_at = strstr(s.buf, "/ wamos> fs_leave_open /leakfds/held 8");
    CHECK(log_at && cmd_at && log_at < cmd_at, "the repainted line follows the log line");
}

static void test_a_log_line_on_an_idle_prompt_repaints_the_prompt(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    writer(&mux, &s, "/ wamos> ");
    klog(&mux, &s, "[pm] spawned calculator\n");
    CHECK(strcmp(s.buf, "/ wamos> \r\x1b[K[pm] spawned calculator\n/ wamos> ") == 0,
          "the prompt line is erased, the log line printed, the prompt repainted");
}

static void test_a_log_line_at_column_zero_is_emitted_verbatim(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    writer(&mux, &s, "fs-leave-open: left open\n");
    klog(&mux, &s, "[vt] keymap loaded\n");
    CHECK(strcmp(s.buf, "fs-leave-open: left open\n[vt] keymap loaded\n") == 0,
          "no erase and no repaint when no writer line is open");
}

static void test_an_unterminated_log_tail_waits_for_its_newline(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    klog(&mux, &s, "[ata] io regions ");
    CHECK(s.len == 0, "a partial log line is held");
    writer(&mux, &s, "/ wamos> ");
    klog(&mux, &s, "0/1\n");
    CHECK(strcmp(s.buf, "/ wamos> \r\x1b[K[ata] io regions 0/1\n/ wamos> ") == 0,
          "the log line is assembled across writes and emitted once complete");
}

static void test_an_overlong_open_line_is_not_repainted(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    char longline[VT_OUTMUX_LINE_MAX + 16u];
    memset(longline, 'x', sizeof(longline) - 1u);
    longline[sizeof(longline) - 1u] = '\0';
    vt_outmux_init(&mux);
    writer(&mux, &s, longline);
    klog(&mux, &s, "[x] y\n");
    writer(&mux, &s, "z");
    const char* tail = s.buf + strlen(longline);
    CHECK(strcmp(tail, "\n[x] y\nz") == 0,
          "an open line too long to replay is left in place and the log starts below it");
}

static void test_a_log_line_that_fills_the_buffer_is_flushed(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    char longlog[VT_OUTMUX_LINE_MAX + 1u];
    memset(longlog, 'l', VT_OUTMUX_LINE_MAX);
    longlog[VT_OUTMUX_LINE_MAX] = '\0';
    vt_outmux_init(&mux);
    klog(&mux, &s, longlog);
    CHECK(s.len == VT_OUTMUX_LINE_MAX + 1u && s.buf[s.len - 1u] == '\n',
          "a log line that fills the buffer is emitted with a newline of its own");
}

/* Regression: 2026-11-16-outmux-edit-history -- the open line recorded every
 * byte the shell wrote, including the "\b \b" it sends for each backspace, so
 * about forty corrections filled the 256-byte buffer even under a short
 * command. The next log line then took the overflow path: the prompt and the
 * input were not repainted, and typing continued below the log line with no
 * prompt in front of it. */
static void test_corrections_do_not_exhaust_the_open_line(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    writer(&mux, &s, "/ wamos> ");
    type(&mux, &s, "abc");
    for (int i = 0; i < 100; ++i) {
        type(&mux, &s, "x");
        writer(&mux, &s, "\b \b");
    }
    s.len = 0;
    s.buf[0] = '\0';
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\r\x1b[K[x] y\n/ wamos> abc") == 0,
          "the line as it stands is repainted, not its editing history");
}

/* Regression: 2026-11-16-outmux-wrapped-line -- the erase before a log line
 * was "\r" + CSI K, which clears only the cursor's row. A prompt and command
 * longer than the terminal width wrap onto a second row; a log line arriving
 * then left the first row standing, and the repaint printed the prompt and
 * command a second time below it. */
static void test_a_wrapped_open_line_is_erased_whole(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 20);
    writer(&mux, &s, "/ wamos> ");
    type(&mux, &s, "0123456789abcdefghijklmno");
    s.len = 0;
    s.buf[0] = '\0';
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\r\x1b[1A\x1b[J[x] y\n/ wamos> 0123456789abcdefghijklmno") == 0,
          "the erase starts at the open line's first row and clears to the end");
}

/* A cursor left inside the line by a carriage return is restored after the
 * repaint, so the writer's next byte lands where it would have. */
static void test_the_cursor_is_restored_after_the_repaint(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    writer(&mux, &s, "progress 10%\rprog");
    s.len = 0;
    s.buf[0] = '\0';
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\r\x1b[K[x] y\nprogress 10%\x1b[8D") == 0,
          "the whole line is repainted and the cursor moved back to column 4");
}

/* An escape sequence in the open line cannot be replayed by column; the line
 * is left standing and the log starts below it, as for an overlong line. */
static void test_an_open_line_with_an_escape_is_not_repainted(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    writer(&mux, &s, "\x1b[1mbold");
    s.len = 0;
    s.buf[0] = '\0';
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\n[x] y\n") == 0, "no erase and no repaint");
}

/* The vt's terminal defers the wrap: a line that fills the last column of its
 * row leaves the cursor on that row. Erasing it is a one-row erase, not a move
 * up into the line above. */
static void test_a_line_filling_its_row_is_still_on_that_row(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 20);
    writer(&mux, &s, "/ wamos> ");
    type(&mux, &s, "0123456789a");
    s.len = 0;
    s.buf[0] = '\0';
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\r\x1b[K[x] y\n/ wamos> 0123456789a") == 0,
          "a row-filling line is erased on its own row and repainted");
}

/* A backspace from a deferred wrap lands on the column before the last, as the
 * terminal moves it, and the repaint puts the cursor back there. */
static void test_a_backspace_from_a_deferred_wrap(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 20);
    writer(&mux, &s, "/ wamos> 0123456789a\b");
    s.len = 0;
    s.buf[0] = '\0';
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\r\x1b[K[x] y\n/ wamos> 0123456789a\x1b[1D") == 0,
          "the cursor returns to column 18");
}

/* A carriage return on a wrapped line returns to the start of the cursor's
 * row, not of the line, so what follows overwrites that row. */
static void test_a_carriage_return_returns_to_its_row(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 10);
    writer(&mux, &s, "0123456789abcde\rAB");
    s.len = 0;
    s.buf[0] = '\0';
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\r\x1b[1A\x1b[J[x] y\n0123456789ABcde\x1b[3D") == 0,
          "the second row was overwritten and the cursor is back on column 2");
}

/* A line that wraps at one of two widths is not modeled across a change
 * between them: after the slot is re-laid out, a log line leaves the open line
 * standing and goes below it, whether the line ended on a deferred wrap at the
 * old width, wrapped there, or wraps only at the new one, and moves the cursor
 * nowhere above it. */
static void test_an_open_line_across_a_width_change_is_left_standing(void) {
    static const struct {
        const char* line;
        uint16_t from;
        uint16_t to;
    } cases[] = {
        {"0123456789", 10, 20},
        {"0123456789abc", 10, 20},
        {"0123456789abc", 20, 10},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        vt_outmux_t mux;
        sink_t s = {0};
        vt_outmux_init(&mux);
        vt_outmux_set_cols(&mux, cases[i].from);
        writer(&mux, &s, cases[i].line);
        vt_outmux_set_cols(&mux, cases[i].to);
        s.len = 0;
        s.buf[0] = '\0';
        klog(&mux, &s, "[x] y\n");
        CHECK(strcmp(s.buf, "\n[x] y\n") == 0, "the log line goes below the open line");
        s.len = 0;
        s.buf[0] = '\0';
        writer(&mux, &s, "\r");
        klog(&mux, &s, "[x] z\n");
        CHECK(strcmp(s.buf, "\r[x] z\n") == 0, "a fresh line is modeled again");
    }
}

/* A line on one row at both widths is laid out the same before and after the
 * change, so it stays modeled: a log line erases it, prints itself and repaints
 * it. That holds for a width set from unknown (0, no wrap), for a wider and for
 * a narrower width the line still fits.
 *
 * Regression: #1214 -- a restarted vt regrids its text slots from 80 to the
 * framebuffer's 160 columns while the restarted shell's prompt "/ wamos> " is
 * open; the vt's next log line went below the prompt without an erase, split
 * the command being typed, and test_vt_restart_shell_input timed out. */
static void test_a_one_row_open_line_survives_a_width_change(void) {
    static const struct {
        uint16_t from;
        uint16_t to;
    } cases[] = {{80, 160}, {0, 80}, {80, 20}};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        vt_outmux_t mux;
        sink_t s = {0};
        vt_outmux_init(&mux);
        vt_outmux_set_cols(&mux, cases[i].from);
        writer(&mux, &s, "/ wamos> ");
        vt_outmux_set_cols(&mux, cases[i].to);
        type(&mux, &s, "ec");
        s.len = 0;
        s.buf[0] = '\0';
        klog(&mux, &s, "[vt] keymap loaded\n");
        CHECK(strcmp(s.buf, "\r\x1b[K[vt] keymap loaded\n/ wamos> ec") == 0,
              "the prompt and the typed text are repainted below the log line");
    }
}

/* Setting the width a slot already has keeps the open line modeled. */
static void test_the_same_width_keeps_the_open_line(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 20);
    writer(&mux, &s, "/ wamos> ls");
    vt_outmux_set_cols(&mux, 20);
    s.len = 0;
    s.buf[0] = '\0';
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\r\x1b[K[x] y\n/ wamos> ls") == 0, "the prompt is repainted");
}

static void reset_sink(sink_t* s) {
    s->len = 0;
    s->buf[0] = '\0';
}

/* Regression: #1236 -- the open line was counted one column per byte, so 46
 * euro signs (138 bytes, 46 columns) at 80 columns counted as a wrapped line,
 * and a log line erased from the row above (CSI 1 A, CSI J), wiping it. */
static void test_utf8_output_is_counted_in_columns(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 80);
    char euros[46 * 3 + 1];
    for (int i = 0; i < 46; ++i) {
        memcpy(&euros[i * 3], "\xE2\x82\xAC", 3);
    }
    euros[46 * 3] = '\0';
    writer(&mux, &s, euros);
    reset_sink(&s);
    klog(&mux, &s, "[x] y\n");
    char want[16 + sizeof(euros)];
    snprintf(want, sizeof(want), "\r\x1b[K[x] y\n%s", euros);
    CHECK(strcmp(s.buf, want) == 0, "a one-row line of euro signs is erased on its own row");
}

/* The shell erases a two-byte character with one "\b \b": the column it
 * took is blank afterwards, and no byte of the character is repainted. */
static void test_an_erased_utf8_character_is_not_repainted(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 80);
    writer(&mux, &s, "> ");
    writer(&mux, &s, "\xC3\xB6");
    writer(&mux, &s, "\b \b");
    reset_sink(&s);
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\r\x1b[K[x] y\n> ") == 0, "only the prompt is repainted");
    type(&mux, &s, "x");
    reset_sink(&s);
    klog(&mux, &s, "[x] z\n");
    CHECK(strcmp(s.buf, "\r\x1b[K[x] z\n> x") == 0, "the character typed after it replaces it");
}

/* A character whose bytes arrive in separate writes is one column. */
static void test_a_character_split_across_writes_is_one_column(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 80);
    writer(&mux, &s, "> \xE2");
    writer(&mux, &s, "\x82");
    writer(&mux,
           &s,
           "\xAC"
           "a\b");
    reset_sink(&s);
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf,
                 "\r\x1b[K[x] y\n> \xE2\x82\xAC"
                 "a\x1b[1D") == 0,
          "the euro sign is repainted whole and the cursor goes back one column");
}

/* A wide character takes two columns: the cursor arithmetic counts both, and
 * the shell's two-column erase removes it. */
static void test_a_wide_character_takes_two_columns(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 80);
    writer(&mux,
           &s,
           "> \xE4\xB8\xAD"
           "a\b\b\b");
    reset_sink(&s);
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf,
                 "\r\x1b[K[x] y\n> \xE4\xB8\xAD"
                 "a\x1b[3D") == 0,
          "the cursor returns three columns, to the wide character's first");

    vt_outmux_init(&mux);
    vt_outmux_set_cols(&mux, 80);
    writer(&mux, &s, "> \xE4\xB8\xAD");
    writer(&mux, &s, "\b\b  \b\b");
    reset_sink(&s);
    klog(&mux, &s, "[x] z\n");
    CHECK(strcmp(s.buf, "\r\x1b[K[x] z\n> ") == 0, "the erased wide character is not repainted");
}

/* A malformed sequence is not modeled: the next log line goes below it. */
static void test_a_malformed_sequence_is_not_repainted(void) {
    vt_outmux_t mux;
    sink_t s = {0};
    vt_outmux_init(&mux);
    writer(&mux, &s, "> \xC3x");
    reset_sink(&s);
    klog(&mux, &s, "[x] y\n");
    CHECK(strcmp(s.buf, "\n[x] y\n") == 0, "the log line starts on a fresh line");
}

int main(void) {
    test_a_log_line_does_not_split_a_typed_command();
    test_a_log_line_on_an_idle_prompt_repaints_the_prompt();
    test_a_log_line_at_column_zero_is_emitted_verbatim();
    test_an_unterminated_log_tail_waits_for_its_newline();
    test_an_overlong_open_line_is_not_repainted();
    test_a_log_line_that_fills_the_buffer_is_flushed();
    test_corrections_do_not_exhaust_the_open_line();
    test_a_wrapped_open_line_is_erased_whole();
    test_the_cursor_is_restored_after_the_repaint();
    test_an_open_line_with_an_escape_is_not_repainted();
    test_a_line_filling_its_row_is_still_on_that_row();
    test_a_backspace_from_a_deferred_wrap();
    test_a_carriage_return_returns_to_its_row();
    test_an_open_line_across_a_width_change_is_left_standing();
    test_a_one_row_open_line_survives_a_width_change();
    test_the_same_width_keeps_the_open_line();
    test_utf8_output_is_counted_in_columns();
    test_an_erased_utf8_character_is_not_repainted();
    test_a_character_split_across_writes_is_one_column();
    test_a_wide_character_takes_two_columns();
    test_a_malformed_sequence_is_not_repainted();
    if (g_failures != 0) {
        printf("test_vt_outmux: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_outmux: ok\n");
    return 0;
}
