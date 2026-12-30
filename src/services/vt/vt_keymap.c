/* vt_keymap.c - the vt's keyboard layout (vt_keymap.h). */
#include "vt_keymap.h"

/* The built-in US layout, set-1 scancodes 0x00..0x39 (unlisted keys type
 * nothing). The ISO key 0x56 types '<' and '>', as X11's "pc" base does. */
static const uint8_t g_us_plain[0x3A] = {
    0,    0x1B, '1', '2', '3', '4', '5', '6', '7', '8', '9',  '0', '-', '=',  '\b',
    '\t', 'q',  'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p',  '[', ']', '\n', 0,
    'a',  's',  'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0,   '\\', 'z',
    'x',  'c',  'v', 'b', 'n', 'm', ',', '.', '/', 0,   '*',  0,   ' '};

static const uint8_t g_us_shift[0x3A] = {
    0,    0x1B, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+',  '\b',
    '\t', 'Q',  'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', 0,
    'A',  'S',  'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0,   '|',  'Z',
    'X',  'C',  'V', 'B', 'N', 'M', '<', '>', '?', 0,   '*', 0,   ' '};

void vt_keymap_init(vt_keymap_t* km) {
    for (uint32_t i = 0; i < VT_KEYMAP_KEYS; ++i) {
        km->plain[i] = i < sizeof(g_us_plain) ? g_us_plain[i] : 0u;
        km->shift[i] = i < sizeof(g_us_shift) ? g_us_shift[i] : 0u;
        km->altgr[i] = 0;
        km->shift_altgr[i] = 0;
    }
    km->plain[0x56] = '<';
    km->shift[0x56] = '>';
}

uint32_t vt_keymap_decode(const vt_keymap_t* km, uint32_t scancode, int shift, int altgr) {
    if (scancode >= VT_KEYMAP_KEYS) {
        return 0;
    }
    if (altgr && shift && km->shift_altgr[scancode] != 0) {
        return km->shift_altgr[scancode];
    }
    if (altgr && !shift && km->altgr[scancode] != 0) {
        return km->altgr[scancode];
    }
    return shift ? km->shift[scancode] : km->plain[scancode];
}

uint32_t vt_keymap_control(const vt_keymap_t* km, uint32_t scancode) {
    if (scancode >= VT_KEYMAP_KEYS) {
        return 0;
    }
    uint32_t ch = km->plain[scancode];
    if (ch >= 'a' && ch <= 'z') {
        return ch & 0x1Fu;
    }
    if (ch >= '@' && ch <= '_') {
        return ch & 0x1Fu;
    }
    return 0;
}

/* A Unicode scalar value: at most U+10FFFF and not a surrogate. */
static int is_scalar(uint32_t cp) {
    return cp <= 0x10FFFFu && !(cp >= 0xD800u && cp <= 0xDFFFu);
}

/* Parse one "0x..." token starting at *p, after spaces and tabs. */
static int parse_hex(const char** p, const char* end, uint32_t* out) {
    const char* q = *p;
    while (q < end && (*q == ' ' || *q == '\t')) {
        q++;
    }
    if (q + 2 > end || q[0] != '0' || (q[1] != 'x' && q[1] != 'X')) {
        return -1;
    }
    q += 2;
    uint32_t v = 0;
    int digits = 0;
    while (q < end) {
        char c = *q;
        int d;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            break;
        }
        if (v > 0x0FFFFFFFu) {
            return -1;
        }
        v = v * 16u + (uint32_t)d;
        digits++;
        q++;
    }
    if (digits == 0) {
        return -1;
    }
    *p = q;
    *out = v;
    return 0;
}

/* Whether the next token after spaces and tabs begins with "0x". */
static int starts_hex(const char* p, const char* end) {
    while (p < end && (*p == ' ' || *p == '\t')) {
        p++;
    }
    return p + 2 <= end && p[0] == '0' && (p[1] == 'x' || p[1] == 'X');
}

int vt_keymap_parse(vt_keymap_t* km, const char* data, uint32_t len) {
    const char* p = data;
    const char* end = data + len;
    int rows = 0;
    while (p < end) {
        uint32_t sc = 0;
        uint32_t pl = 0;
        uint32_t sh = 0;
        uint32_t ag = 0;
        uint32_t sa = 0;
        if (parse_hex(&p, end, &sc) == 0 && parse_hex(&p, end, &pl) == 0 &&
            parse_hex(&p, end, &sh) == 0 && parse_hex(&p, end, &ag) == 0) {
            /* The fifth value is optional: the row may end, or a comment
             * follow, after four. A token that begins like one ("0x") and is
             * not one -- no digits, or too large -- skips the row. */
            int bad = 0;
            if (starts_hex(p, end) && parse_hex(&p, end, &sa) != 0) {
                bad = 1;
            }
            if (!bad && sc < VT_KEYMAP_KEYS && is_scalar(pl) && is_scalar(sh) && is_scalar(ag) &&
                is_scalar(sa)) {
                km->plain[sc] = pl;
                km->shift[sc] = sh;
                km->altgr[sc] = ag;
                km->shift_altgr[sc] = sa;
                rows++;
            }
        }
        while (p < end && *p != '\n') {
            p++;
        }
        if (p < end) {
            p++;
        }
    }
    return rows;
}

int vt_keymap_replace(vt_keymap_t* km, vt_keymap_t* scratch, const char* data, uint32_t len) {
    for (uint32_t i = 0; i < VT_KEYMAP_KEYS; ++i) {
        scratch->plain[i] = 0;
        scratch->shift[i] = 0;
        scratch->altgr[i] = 0;
        scratch->shift_altgr[i] = 0;
    }
    int rows = vt_keymap_parse(scratch, data, len);
    if (rows > 0) {
        *km = *scratch;
    }
    return rows;
}
