/* cli_line.c - the shell's line editor (cli_line.h). */
#include "cli_line.h"

#include "termline.h"

static void cli_line_write(cli_line_t* e, const char* bytes, uint32_t len) {
    if (e->write && len != 0u) {
        e->write(e->user, bytes, len);
    }
}

void cli_line_init(cli_line_t* e, void (*write)(void* user, const char* bytes, uint32_t len),
                   void* user) {
    for (uint32_t i = 0; i < sizeof(*e); ++i) {
        ((uint8_t*)e)[i] = 0;
    }
    e->history_nav = -1;
    e->write = write;
    e->user = user;
}

static void cli_line_history_reset_nav(cli_line_t* e) {
    e->history_nav = -1;
    e->have_scratch = 0;
    e->scratch_len = 0;
}

void cli_line_begin(cli_line_t* e, uint32_t start_col) {
    e->len = 0;
    e->text[0] = '\0';
    e->start_col = start_col;
    e->esc_state = 0;
    cli_line_history_reset_nav(e);
}

/* Cut the line back to its first `keep` bytes and erase what was cut over the
 * columns it took on the screen. */
static void cli_line_truncate(cli_line_t* e, int32_t keep) {
    if (keep < 0 || keep >= e->len) {
        return;
    }
    const uint8_t* text = (const uint8_t*)e->text;
    uint32_t from = termline_columns(e->start_col, text, (uint32_t)keep);
    uint32_t to = termline_columns(e->start_col, text, (uint32_t)e->len);
    e->len = keep;
    for (uint32_t i = from; i < to; ++i) {
        cli_line_write(e, "\b \b", 3u);
    }
}

static void cli_line_replace(cli_line_t* e, const char* line, int32_t len) {
    if (len > CLI_LINE_MAX - 1) {
        len = CLI_LINE_MAX - 1;
    }
    cli_line_truncate(e, 0);
    for (int32_t i = 0; i < len; ++i) {
        e->text[i] = line[i];
    }
    e->len = len;
    cli_line_write(e, line, (uint32_t)len);
}

static int cli_line_equal(const char* a, const char* b, int32_t len) {
    for (int32_t i = 0; i < len; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static void cli_line_history_store(cli_line_t* e) {
    if (e->len <= 0) {
        return;
    }
    uint8_t newest = (uint8_t)((e->history_head + CLI_HISTORY_MAX - 1u) % CLI_HISTORY_MAX);
    if (e->history_count > 0 && e->history_len[newest] == (uint8_t)e->len &&
        cli_line_equal(e->history[newest], e->text, e->len)) {
        return;
    }
    uint8_t slot = e->history_head;
    for (int32_t i = 0; i < e->len; ++i) {
        e->history[slot][i] = e->text[i];
    }
    e->history[slot][e->len] = '\0';
    e->history_len[slot] = (uint8_t)e->len;
    e->history_head = (uint8_t)((e->history_head + 1u) % CLI_HISTORY_MAX);
    if (e->history_count < CLI_HISTORY_MAX) {
        e->history_count++;
    }
}

static void cli_line_history_nav(cli_line_t* e, int older) {
    if (e->history_count == 0) {
        return;
    }
    if (older) {
        if (e->history_nav < 0) {
            e->scratch_len = e->len;
            for (int32_t i = 0; i < e->len; ++i) {
                e->scratch[i] = e->text[i];
            }
            e->have_scratch = 1;
            e->history_nav = 0;
        } else if (e->history_nav + 1 < (int8_t)e->history_count) {
            e->history_nav++;
        }
    } else {
        if (e->history_nav < 0) {
            return;
        }
        if (e->history_nav == 0) {
            if (e->have_scratch) {
                cli_line_replace(e, e->scratch, e->scratch_len);
            } else {
                cli_line_replace(e, "", 0);
            }
            cli_line_history_reset_nav(e);
            return;
        }
        e->history_nav--;
    }
    uint8_t slot = (uint8_t)((e->history_head + CLI_HISTORY_MAX - 1u - (uint8_t)e->history_nav) %
                             CLI_HISTORY_MAX);
    cli_line_replace(e, e->history[slot], e->history_len[slot]);
}

cli_line_result_t cli_line_input(cli_line_t* e, uint8_t ch) {
    if (e->esc_state == 1) {
        e->esc_state = (ch == '[') ? 2 : 0;
        return CLI_LINE_EDITING;
    }
    if (e->esc_state == 2) {
        if (ch == 'A') {
            cli_line_history_nav(e, 1);
        } else if (ch == 'B') {
            cli_line_history_nav(e, 0);
        }
        e->esc_state = 0;
        return CLI_LINE_EDITING;
    }
    switch (ch) {
    case 0x1B:
        e->esc_state = 1;
        return CLI_LINE_EDITING;
    case '\r':
    case '\n':
        e->text[e->len] = '\0';
        cli_line_write(e, "\n", 1u);
        cli_line_history_store(e);
        cli_line_history_reset_nav(e);
        return CLI_LINE_ENTER;
    case 0x03: /* Ctrl+C */
        e->len = 0;
        e->text[0] = '\0';
        cli_line_write(e, "^C\n", 3u);
        cli_line_history_reset_nav(e);
        return CLI_LINE_CANCELLED;
    case '\b':
    case 0x7F:
        cli_line_truncate(e,
                          (int32_t)termline_char_start((const uint8_t*)e->text, (uint32_t)e->len));
        cli_line_history_reset_nav(e);
        return CLI_LINE_EDITING;
    case 0x17: /* Ctrl+W */
        cli_line_truncate(e,
                          (int32_t)termline_word_start((const uint8_t*)e->text, (uint32_t)e->len));
        cli_line_history_reset_nav(e);
        return CLI_LINE_EDITING;
    case 0x15: /* Ctrl+U */
        cli_line_truncate(e, 0);
        cli_line_history_reset_nav(e);
        return CLI_LINE_EDITING;
    default:
        break;
    }
    if (ch < 0x20u && ch != '\t') {
        return CLI_LINE_EDITING;
    }
    e->text[e->len++] = (char)ch;
    cli_line_history_reset_nav(e);
    cli_line_write(e, (const char*)&ch, 1u);
    if (e->len >= CLI_LINE_MAX - 1) {
        /* A line that fills the buffer is discarded. */
        cli_line_write(e, "\n", 1u);
        e->len = 0;
        e->text[0] = '\0';
        return CLI_LINE_FULL;
    }
    return CLI_LINE_EDITING;
}
