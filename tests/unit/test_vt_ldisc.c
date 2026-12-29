/* test_vt_ldisc.c - a vt slot's input line discipline (src/services/vt/vt_ldisc.c).
 *
 * In canonical mode typed bytes edit a line and only Enter queues it, with a
 * trailing '\n', for the reader; echo shows what is typed, Backspace and
 * Ctrl+U erase with "\b \b" (a terminal's '\b' only moves), Ctrl+C discards
 * the line, echoes "^C" and queues 0x03, Ctrl+P/Ctrl+N recall the history (a
 * line equal to the newest entry is not stored twice), other control bytes
 * are ignored and a full line takes no more. In raw mode every byte is queued as it comes. Without
 * echo nothing is shown. The reader is woken only when the queue goes from empty to non-empty, and
 * a full queue drops the byte. Leaving canonical mode discards the line being edited. Every byte
 * committed for the readers -- a line on Enter, a raw byte -- is passed to the `committed` hook,
 * also when the slot's own queue is full, so a /dev/tty reader's copy does not depend on the shell
 * draining its queue.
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

static void sink_echo(void* user, vt_tty_t* tty, uint8_t ch) {
    sink_t* s = (sink_t*)user;
    if (s->echoed_len + 1u < sizeof(s->echoed)) {
        s->echoed[s->echoed_len++] = (char)ch;
        s->echoed[s->echoed_len] = '\0';
    }
    s->last_slot = tty->slot;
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
    if (g_failures != 0) {
        printf("test_vt_ldisc: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_ldisc: ok\n");
    return 0;
}
