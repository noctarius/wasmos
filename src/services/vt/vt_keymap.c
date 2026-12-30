/* vt_keymap.c - the vt's keyboard layout (vt_keymap.h). */
#include "vt_keymap.h"

#include "wasmos_status.h"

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

int vt_keymap_name_valid(const char* name, uint32_t len) {
    if (!name || len == 0u || len > VT_KEYMAP_NAME_MAX) {
        return 0;
    }
    for (uint32_t i = 0; i < len; ++i) {
        char c = name[i];
        int alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && (i == 0u || (c != '_' && c != '-'))) {
            return 0;
        }
    }
    return 1;
}

static int32_t vt_keymap_copy_name(const char* name, uint32_t len, char* out, uint32_t cap) {
    if (!vt_keymap_name_valid(name, len) || len >= cap) {
        return WASMOS_ERR_VT_KEYMAP_BAD_NAME;
    }
    for (uint32_t i = 0; i < len; ++i) {
        out[i] = name[i];
    }
    out[len] = '\0';
    return (int32_t)len;
}

static int is_blank(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

int32_t vt_keymap_config_parse(const char* data, uint32_t len, char* out, uint32_t cap) {
    static const char keyword[] = "layout";
    const char* p = data;
    const char* end = data + len;
    while (p < end) {
        const char* eol = p;
        while (eol < end && *eol != '\n') {
            eol++;
        }
        const char* q = p;
        p = eol < end ? eol + 1 : eol;
        while (q < eol && is_blank(*q)) {
            q++;
        }
        if (q == eol || *q == '#') {
            continue;
        }
        /* The first setting: "layout", blanks, the name, trailing blanks. */
        for (uint32_t i = 0; i + 1u < sizeof(keyword); ++i, ++q) {
            if (q >= eol || *q != keyword[i]) {
                return WASMOS_ERR_VT_KEYMAP_BAD_CONFIG;
            }
        }
        if (q >= eol || !is_blank(*q)) {
            return WASMOS_ERR_VT_KEYMAP_BAD_CONFIG;
        }
        while (q < eol && is_blank(*q)) {
            q++;
        }
        const char* name = q;
        while (q < eol && !is_blank(*q)) {
            q++;
        }
        const char* name_end = q;
        while (q < eol && is_blank(*q)) {
            q++;
        }
        if (q != eol || name == name_end) {
            return WASMOS_ERR_VT_KEYMAP_BAD_CONFIG;
        }
        return vt_keymap_copy_name(name, (uint32_t)(name_end - name), out, cap);
    }
    return 0;
}

int32_t vt_keymap_request_take(int authorized, int32_t buffer, int32_t offset, int32_t size,
                               vt_keymap_read_fn read, void* user, char* out, uint32_t cap) {
    vt_keymap_request_t req;
    char name[VT_KEYMAP_NAME_MAX];
    if (!authorized) {
        return WASMOS_ERR_VT_KEYMAP_NOT_AUTHORIZED;
    }
    if (!read || offset < 0 || size < (int32_t)sizeof(req) ||
        (int64_t)offset + (int64_t)size > INT32_MAX ||
        read(user, buffer, &req, (uint32_t)sizeof(req), (uint32_t)offset) != 0 ||
        req.version != VT_KEYMAP_REQUEST_VERSION ||
        req.name_len != (uint32_t)size - (uint32_t)sizeof(req)) {
        return WASMOS_ERR_VT_KEYMAP_BAD_REQUEST;
    }
    if (req.name_len == 0u || req.name_len > VT_KEYMAP_NAME_MAX) {
        return WASMOS_ERR_VT_KEYMAP_BAD_NAME;
    }
    if (read(user, buffer, name, req.name_len, (uint32_t)offset + (uint32_t)sizeof(req)) != 0) {
        return WASMOS_ERR_VT_KEYMAP_BAD_REQUEST;
    }
    return vt_keymap_copy_name(name, req.name_len, out, cap);
}

int32_t vt_keymap_file_name(const char* data, uint32_t len, char* out, uint32_t cap) {
    static const char keyword[] = "name";
    const char* p = data;
    const char* end = data + len;
    while (p < end) {
        const char* eol = p;
        while (eol < end && *eol != '\n') {
            eol++;
        }
        const char* q = p;
        p = eol < end ? eol + 1 : eol;
        uint32_t i = 0;
        while (i + 1u < sizeof(keyword) && q < eol && *q == keyword[i]) {
            ++q;
            ++i;
        }
        if (i + 1u < sizeof(keyword) || q >= eol || !is_blank(*q)) {
            continue;
        }
        while (q < eol && is_blank(*q)) {
            q++;
        }
        const char* name = q;
        while (q < eol && !is_blank(*q)) {
            q++;
        }
        const int32_t n = vt_keymap_copy_name(name, (uint32_t)(q - name), out, cap);
        return n > 0 ? n : 0;
    }
    return 0;
}

static char ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

int vt_keymap_name_equal_nocase(const char* a, const char* b) {
    uint32_t i = 0;
    while (a[i] != '\0' && ascii_lower(a[i]) == ascii_lower(b[i])) {
        ++i;
    }
    return ascii_lower(a[i]) == ascii_lower(b[i]);
}

int32_t vt_keymap_path(const char* name, char* out, uint32_t cap) {
    static const char dir[] = VT_KEYMAP_DIR "/";
    static const char ext[] = ".kmap";
    uint32_t len = 0;
    while (name && len <= VT_KEYMAP_NAME_MAX && name[len] != '\0') {
        len++;
    }
    if (!vt_keymap_name_valid(name, len) || sizeof(dir) - 1u + len + sizeof(ext) > (uint64_t)cap) {
        return WASMOS_ERR_VT_KEYMAP_BAD_NAME;
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i + 1u < sizeof(dir); ++i) {
        out[n++] = dir[i];
    }
    for (uint32_t i = 0; i < len; ++i) {
        out[n++] = name[i];
    }
    for (uint32_t i = 0; i < sizeof(ext); ++i) {
        out[n++] = ext[i];
    }
    return (int32_t)(n - 1u);
}
