/* termline.c - UTF-8 and terminal-column arithmetic for line editors
 * (termline.h). */
#include "termline.h"

#include <stddef.h>

/* wcwidth of libs/libtsm/external/wcwidth (termline_wcwidth.c). */
int termline_wcwidth(wchar_t cp);

enum {
    TRACK_TEXT = 0,
    TRACK_ESC,        /* after ESC */
    TRACK_CSI,        /* ESC [ ... up to a final byte 0x40..0x7E */
    TRACK_STRING,     /* OSC, DCS, SOS, PM, APC: up to BEL or ESC '\' */
    TRACK_STRING_ESC, /* ESC inside a string */
    TRACK_ESC_INTER,  /* ESC, intermediate bytes, up to a final byte */
};

static uint32_t is_continuation(uint8_t b) {
    return (b & 0xC0u) == 0x80u;
}

uint32_t termline_utf8_encode(uint32_t cp, uint8_t out[4]) {
    if (cp > TERMLINE_MAX_CODE_POINT || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        return 0;
    }
    if (cp < 0x80u) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800u) {
        out[0] = (uint8_t)(0xC0u | (cp >> 6));
        out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (uint8_t)(0xE0u | (cp >> 12));
        out[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    out[0] = (uint8_t)(0xF0u | (cp >> 18));
    out[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 4;
}

/* Continuation bytes a lead byte announces, and the range its first
 * continuation byte must lie in for the sequence to be shortest-form, not a
 * surrogate and not above U+10FFFF (Unicode 15, table 3-7). 0 for a byte that
 * cannot begin a sequence of more than one byte. */
static uint32_t lead_needs(uint8_t b, uint8_t* lo, uint8_t* hi) {
    *lo = 0x80u;
    *hi = 0xBFu;
    if (b >= 0xC2u && b <= 0xDFu) {
        return 1;
    }
    if (b >= 0xE0u && b <= 0xEFu) {
        if (b == 0xE0u) {
            *lo = 0xA0u;
        } else if (b == 0xEDu) {
            *hi = 0x9Fu;
        }
        return 2;
    }
    if (b >= 0xF0u && b <= 0xF4u) {
        if (b == 0xF0u) {
            *lo = 0x90u;
        } else if (b == 0xF4u) {
            *hi = 0x8Fu;
        }
        return 3;
    }
    return 0;
}

uint32_t termline_utf8_decode(const uint8_t* s, uint32_t len, uint32_t* out_cp) {
    if (len == 0) {
        return 0;
    }
    uint8_t b = s[0];
    if (b < 0x80u) {
        *out_cp = b;
        return 1;
    }
    uint8_t lo = 0;
    uint8_t hi = 0;
    uint32_t need = lead_needs(b, &lo, &hi);
    if (need == 0 || len < need + 1u || s[1] < lo || s[1] > hi) {
        *out_cp = 0xFFFDu;
        return 1;
    }
    uint32_t cp = b & (0x3Fu >> need);
    for (uint32_t i = 1; i <= need; ++i) {
        if (!is_continuation(s[i])) {
            *out_cp = 0xFFFDu;
            return 1;
        }
        cp = (cp << 6) | (s[i] & 0x3Fu);
    }
    *out_cp = cp;
    return need + 1u;
}

uint32_t termline_fit(const uint8_t* s, uint32_t len, uint32_t max) {
    if (len <= max) {
        return len;
    }
    uint32_t pos = 0;
    while (pos < len) {
        uint32_t cp = 0;
        uint32_t n = termline_utf8_decode(s + pos, len - pos, &cp);
        if (pos + n > max) {
            break;
        }
        pos += n;
    }
    return pos;
}

uint32_t termline_char_start(const uint8_t* s, uint32_t len) {
    if (len == 0) {
        return 0;
    }
    for (uint32_t k = 1; k <= 4u && k <= len; ++k) {
        uint32_t start = len - k;
        if (is_continuation(s[start])) {
            continue;
        }
        uint32_t cp = 0;
        if (termline_utf8_decode(s + start, k, &cp) == k) {
            return start;
        }
        break;
    }
    return len - 1u;
}

static uint32_t is_word_char(uint32_t cp) {
    return cp >= 0x80u || cp == '_' || (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') ||
           (cp >= 'A' && cp <= 'Z');
}

uint32_t termline_word_start(const uint8_t* s, uint32_t len) {
    uint32_t end = len;
    uint32_t seen_word = 0;
    while (end > 0) {
        uint32_t start = termline_char_start(s, end);
        uint32_t cp = 0;
        (void)termline_utf8_decode(s + start, end - start, &cp);
        if (is_word_char(cp)) {
            seen_word = 1;
        } else if (seen_word) {
            break;
        }
        end = start;
    }
    return end;
}

uint32_t termline_char_width(uint32_t cp) {
    if (cp < 0x20u || (cp >= 0x7Fu && cp < 0xA0u) || cp > TERMLINE_MAX_CODE_POINT) {
        return 0;
    }
    int w = termline_wcwidth((wchar_t)cp);
    return w > 0 ? (uint32_t)w : 0u;
}

static uint32_t next_tab_stop(uint32_t col) {
    return (col / TERMLINE_TAB_WIDTH + 1u) * TERMLINE_TAB_WIDTH;
}

uint32_t termline_columns(uint32_t col, const uint8_t* s, uint32_t len) {
    uint32_t at = 0;
    while (at < len) {
        uint32_t cp = 0;
        at += termline_utf8_decode(s + at, len - at, &cp);
        if (cp == '\t') {
            col = next_tab_stop(col);
        } else {
            col += termline_char_width(cp);
        }
    }
    return col;
}

/* A C0 control byte in text: the moves it makes. */
static void track_control(termline_tracker_t* t, uint8_t b) {
    switch (b) {
    case '\r':
    case '\n':
        t->col = 0;
        break;
    case '\b':
        if (t->col > 0) {
            t->col--;
        }
        break;
    case '\t':
        t->col = next_tab_stop(t->col);
        break;
    case 0x1B:
        t->state = TRACK_ESC;
        break;
    default:
        break;
    }
}

void termline_track(termline_tracker_t* t, const uint8_t* bytes, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i) {
        uint8_t b = bytes[i];
        if (t->need != 0u) {
            if (is_continuation(b) && (t->len != 1u || (b >= t->lo && b <= t->hi))) {
                t->cp = (t->cp << 6) | (b & 0x3Fu);
                t->len++;
                if (--t->need == 0u) {
                    t->col += termline_char_width(t->cp);
                    t->len = 0;
                }
                continue;
            }
            /* A malformed sequence is split as termline_utf8_decode splits
             * it: each byte read so far is one replacement character, and
             * this byte starts afresh. */
            t->col += t->len;
            t->need = 0;
            t->len = 0;
        }
        switch (t->state) {
        case TRACK_ESC:
            if (b == '[') {
                t->state = TRACK_CSI;
            } else if (b == ']' || b == 'P' || b == 'X' || b == '^' || b == '_') {
                t->state = TRACK_STRING;
            } else if (b >= 0x20u && b <= 0x2Fu) {
                t->state = TRACK_ESC_INTER;
            } else {
                t->state = TRACK_TEXT;
            }
            continue;
        case TRACK_CSI:
            if (b >= 0x40u && b <= 0x7Eu) {
                t->state = TRACK_TEXT;
            } else if (b < 0x20u) {
                track_control(t, b);
            }
            continue;
        case TRACK_STRING:
            if (b == 0x07u) {
                t->state = TRACK_TEXT;
            } else if (b == 0x1Bu) {
                t->state = TRACK_STRING_ESC;
            }
            continue;
        case TRACK_STRING_ESC:
            t->state = TRACK_TEXT;
            continue;
        case TRACK_ESC_INTER:
            if (b >= 0x30u && b <= 0x7Eu) {
                t->state = TRACK_TEXT;
            }
            continue;
        default:
            break;
        }
        if (b < 0x20u) {
            track_control(t, b);
        } else if (b < 0x7Fu) {
            t->col++;
        } else if (b >= 0x80u) {
            uint32_t need = lead_needs(b, &t->lo, &t->hi);
            if (need == 0) {
                t->col++;
            } else {
                t->need = (uint8_t)need;
                t->len = 1;
                t->cp = b & (0x3Fu >> need);
            }
        }
    }
}
