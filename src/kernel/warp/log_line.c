/* warp/log_line.c - assembling a WARP log statement in its thread's line
 * (include/warp_log.h). */

#include "klog.h"
#include "warp_log.h"

/* Writes the collected text with one klog_write and empties the line. */
static void line_write(warp_log_line_t* line) {
    line->text[line->len] = '\0';
    klog_write(line->text);
    line->len = 0;
}

static void line_put(warp_log_line_t* line, char c) {
    if (line->len == 0 && !line->continued) {
        for (const char* tag = WARP_LOG_TAG; *tag; ++tag) {
            line->text[line->len++] = *tag;
        }
    }
    line->text[line->len++] = c;
    if (c == '\n') {
        line_write(line);
        line->continued = 0;
    } else if (line->len == WARP_LOG_LINE_MAX - 1u) {
        line_write(line);
        line->continued = 1;
    }
}

void warp_log_line_append(warp_log_line_t* line, const char* s, size_t n) {
    if (!s) {
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        line_put(line, s[i]);
    }
}

void warp_log_line_append_data(warp_log_line_t* line, const char* s, size_t n) {
    if (!s) {
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        line_put(line, (c < 0x20u || c == 0x7Fu) ? '?' : (char)c);
    }
}

void warp_log_line_append_u32(warp_log_line_t* line, uint32_t value) {
    char digits[10];
    uint32_t n = 0;
    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0u);
    while (n > 0) {
        line_put(line, digits[--n]);
    }
}

void warp_log_line_end(warp_log_line_t* line) {
    line_put(line, '\n');
}

void warp_log_line_abandon(warp_log_line_t* line) {
    if (line->len > 0 || line->continued) {
        line_put(line, '\n');
    }
}
