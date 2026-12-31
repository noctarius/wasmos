/* test_vt_keymap.c - the vt's keyboard layout (src/services/vt/vt_keymap.c)
 * and the layout files it reads (scripts/system/keymaps/).
 *
 * A layout maps set-1 scancodes 0x00..0x7F to Unicode code points in four
 * layers (plain, Shift, AltGr, Shift+AltGr); a .kmap file's characters are
 * code points, the euro sign 0x20ac. The files are generated from
 * xkeyboard-config by scripts/gen_keymaps.py: the German one is
 * "de(nodeadkeys)" over "pc", its dead-key positions typing their spacing
 * characters, the US one "us" over "pc". The checks here are the keys as a
 * German or US keyboard is labelled, independent of the generator.
 * KEYMAP_DIR is scripts/system/keymaps, set by tests/unit/BUILD.py.
 *
 * Which layout: names, the boot configuration's `layout` line, the
 * VT_IPC_SET_KEYMAP_REQ descriptor and the path a name selects; and every
 * generated layout is one the vt reads whole (VT_KEYMAP_MAX) and applies. */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vt_keymap.h"
#include "vt_keymap_load.h"
#include "wasmos_status.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

static int parse(vt_keymap_t* km, const char* text) {
    return vt_keymap_parse(km, text, (uint32_t)strlen(text));
}

/* Regression: #1227 -- a layout's characters were stored as bytes, so a file
 * naming U+20AC kept 0xAC (the not sign) and every character above U+00FF was
 * unrepresentable; the vt handed programs Latin-1 bytes. */
static void test_a_row_holds_code_points_above_latin1(void) {
    vt_keymap_t km;
    vt_keymap_init(&km);
    CHECK(parse(&km, "0x12 0x65 0x45 0x20ac\n") == 1, "the row is applied");
    CHECK(vt_keymap_decode(&km, 0x12, 0, 1) == 0x20ACu, "AltGr+E types U+20AC, not 0xAC");
    CHECK(vt_keymap_decode(&km, 0x12, 0, 0) == 'e', "plain layer");
    CHECK(vt_keymap_decode(&km, 0x12, 1, 0) == 'E', "Shift layer");
    CHECK(parse(&km, "0x10 0x71 0x51 0x1f600\n") == 1, "an astral code point is a character");
    CHECK(vt_keymap_decode(&km, 0x10, 0, 1) == 0x1F600u, "kept whole");
}

/* Regression: #1228 -- the vt's layers had 58 entries, so the ISO key 0x56
 * (`<` `>` `|` on a German keyboard) could not be mapped and typed nothing. */
static void test_the_iso_key_is_in_range(void) {
    vt_keymap_t km;
    vt_keymap_init(&km);
    CHECK(parse(&km, "0x56 0x3c 0x3e 0x7c\n") == 1, "a row for 0x56 is applied");
    CHECK(vt_keymap_decode(&km, 0x56, 0, 0) == '<', "0x56 plain");
    CHECK(vt_keymap_decode(&km, 0x56, 1, 0) == '>', "0x56 Shift");
    CHECK(vt_keymap_decode(&km, 0x56, 0, 1) == '|', "0x56 AltGr");
    CHECK(parse(&km, "0x7f 0x31 0x21 0x00\n") == 1, "0x7F is the last scancode");
    CHECK(parse(&km, "0x80 0x31 0x21 0x00\n") == 0, "0x80 is out of range");
    CHECK(vt_keymap_decode(&km, 0x80, 0, 0) == 0, "and decodes to nothing");
}

/* The fifth value of a row is the Shift+AltGr character; where an AltGr
 * layer is empty the key types as without AltGr. */
static void test_shift_altgr_is_the_fourth_level(void) {
    vt_keymap_t km;
    vt_keymap_init(&km);
    CHECK(parse(&km, "0x10 0x71 0x51 0x40 0x3a9\n0x32 0x6d 0x4d 0xb5\n") == 2, "rows of 5 and 4");
    CHECK(vt_keymap_decode(&km, 0x10, 1, 1) == 0x3A9u, "Shift+AltGr+Q types Ω");
    CHECK(vt_keymap_decode(&km, 0x10, 0, 1) == '@', "AltGr+Q types @");
    CHECK(vt_keymap_decode(&km, 0x32, 1, 1) == 'M', "no fourth level: Shift+AltGr+M is M");
    CHECK(vt_keymap_decode(&km, 0x02, 1, 1) == '!', "no AltGr layers: Shift+AltGr+1 is !");
    CHECK(parse(&km, "0x10 0x71 0x51 0x40 0xd800\n") == 0, "a surrogate fifth value");
}

static void test_a_row_with_a_non_scalar_value_is_skipped(void) {
    vt_keymap_t km;
    vt_keymap_init(&km);
    CHECK(parse(&km, "0x1e 0x110000 0x41 0x00\n") == 0, "above U+10FFFF");
    CHECK(parse(&km, "0x1e 0x61 0xd800 0x00\n") == 0, "a surrogate");
    CHECK(parse(&km, "0x1e 0x61 0x41\n") == 0, "a short row");
    CHECK(parse(&km, "# 0x1e 0x62 0x42 0x00\nname x\n\n") == 0, "comments and names");
    CHECK(vt_keymap_decode(&km, 0x1e, 0, 0) == 'a', "the built-in row stays");
}

static void test_the_built_in_layout_is_us(void) {
    vt_keymap_t km;
    vt_keymap_init(&km);
    CHECK(vt_keymap_decode(&km, 0x1e, 0, 0) == 'a', "A");
    CHECK(vt_keymap_decode(&km, 0x1e, 1, 0) == 'A', "Shift+A");
    CHECK(vt_keymap_decode(&km, 0x1e, 0, 1) == 'a', "AltGr with an empty layer is plain");
    CHECK(vt_keymap_decode(&km, 0x03, 1, 0) == '@', "Shift+2");
    CHECK(vt_keymap_decode(&km, 0x0f, 0, 0) == '\t', "Tab");
    CHECK(vt_keymap_decode(&km, 0x56, 0, 0) == '<', "the ISO key");
    CHECK(vt_keymap_decode(&km, 0x3b, 0, 0) == 0, "F1 types nothing");
}

/* Ctrl+letter is the letter's control character, following the layout's
 * plain layer, so Ctrl+W (word erase) and Ctrl+Z reach a program in every
 * layout and Ctrl+U/C/P/N keep their bytes. */
static void test_ctrl_types_the_control_character_of_the_letter(void) {
    vt_keymap_t km;
    vt_keymap_init(&km);
    CHECK(vt_keymap_control(&km, 0x2e) == 0x03, "Ctrl+C");
    CHECK(vt_keymap_control(&km, 0x16) == 0x15, "Ctrl+U");
    CHECK(vt_keymap_control(&km, 0x19) == 0x10, "Ctrl+P");
    CHECK(vt_keymap_control(&km, 0x31) == 0x0e, "Ctrl+N");
    CHECK(vt_keymap_control(&km, 0x11) == 0x17, "Ctrl+W");
    CHECK(vt_keymap_control(&km, 0x1a) == 0x1b, "Ctrl+[ is ESC");
    CHECK(vt_keymap_control(&km, 0x02) == 0, "Ctrl+1 types nothing");
    CHECK(parse(&km, "0x15 0x7a 0x5a 0x00\n0x2c 0x79 0x59 0x00\n") == 2, "QWERTZ y/z");
    CHECK(vt_keymap_control(&km, 0x15) == 0x1a, "Ctrl+Z on the key labelled Z");
}

static char* read_layout(const char* name, uint32_t* out_len) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.kmap", KEYMAP_DIR, name);
    FILE* f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    static char buf[VT_KEYMAP_MAX + 1u];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    *out_len = (uint32_t)n;
    return buf;
}

typedef struct {
    uint32_t scancode;
    uint32_t plain;
    uint32_t shift;
    uint32_t altgr;
    uint32_t shift_altgr;
    const char* key;
} layout_key_t;

static void check_layout(const char* name, const layout_key_t* keys, size_t count) {
    uint32_t len = 0;
    char* text = read_layout(name, &len);
    CHECK(text != NULL, name);
    if (!text) {
        return;
    }
    vt_keymap_t km;
    vt_keymap_t scratch;
    vt_keymap_init(&km);
    CHECK(vt_keymap_replace(&km, &scratch, text, len) > 0, "the file has rows");
    for (size_t i = 0; i < count; ++i) {
        const layout_key_t* k = &keys[i];
        uint32_t pl = vt_keymap_decode(&km, k->scancode, 0, 0);
        uint32_t sh = vt_keymap_decode(&km, k->scancode, 1, 0);
        uint32_t ag = km.altgr[k->scancode];
        uint32_t sa = km.shift_altgr[k->scancode];
        if (pl != k->plain || sh != k->shift || ag != k->altgr || sa != k->shift_altgr) {
            printf("  FAIL %s 0x%02x %s: got U+%04X U+%04X U+%04X U+%04X, "
                   "want U+%04X U+%04X U+%04X U+%04X\n",
                   name,
                   (unsigned)k->scancode,
                   k->key,
                   (unsigned)pl,
                   (unsigned)sh,
                   (unsigned)ag,
                   (unsigned)sa,
                   (unsigned)k->plain,
                   (unsigned)k->shift,
                   (unsigned)k->altgr,
                   (unsigned)k->shift_altgr);
            g_failures++;
        }
    }
}

/* Regression: #1228 -- de-nodeadkeys.kmap had `#` `'` on 0x29 and `<` `>`
 * `|` on 0x2B, its AltGr layer shifted one key left (`{ [ ] }` on 6..9),
 * AltGr+P/Z/S typing ö/ü/ß, and no €, µ, ² or ³. Every key of the main block
 * is checked against a German keyboard as XKB's de(nodeadkeys) lays it out:
 * 0x29 `^` `°`, 0x2B `#` `'`, 0x56 `<` `>` `|`, 0x0C `ß` `?` `\`, AltGr+Q `@`,
 * AltGr+E `€`, AltGr+7..0 `{ [ ] }`, AltGr++ `~`, AltGr+M `µ`. */
static void test_the_german_layout_is_de_nodeadkeys(void) {
    static const layout_key_t de[] = {
        {0x29, '^', 0xB0, 0xAC, 0xAC, "^ ° ¬"},    {0x02, '1', '!', 0xB9, 0xA1, "1 ! ¹"},
        {0x03, '2', '"', 0xB2, 0x215B, "2 \" ²"},  {0x04, '3', 0xA7, 0xB3, 0xA3, "3 § ³"},
        {0x05, '4', '$', 0xBC, 0xA4, "4 $ ¼"},     {0x06, '5', '%', 0xBD, 0x215C, "5 % ½"},
        {0x07, '6', '&', 0xAC, 0x215D, "6 & ¬"},   {0x08, '7', '/', '{', 0x215E, "7 / {"},
        {0x09, '8', '(', '[', 0x2122, "8 ( ["},    {0x0a, '9', ')', ']', 0xB1, "9 ) ]"},
        {0x0b, '0', '=', '}', 0xB0, "0 = }"},      {0x0c, 0xDF, '?', '\\', 0xBF, "ß ? \\"},
        {0x0d, 0xB4, '`', 0xB8, 0xB8, "´ ` ¸"},    {0x10, 'q', 'Q', '@', 0x3A9, "q Q @"},
        {0x11, 'w', 'W', 0x17F, 0xA7, "w W ſ"},    {0x12, 'e', 'E', 0x20AC, 0x20AC, "e E €"},
        {0x13, 'r', 'R', 0xB6, 0xAE, "r R ¶"},     {0x14, 't', 'T', 0x167, 0x166, "t T ŧ"},
        {0x15, 'z', 'Z', 0x2190, 0xA5, "z Z ←"},   {0x16, 'u', 'U', 0x2193, 0x2191, "u U ↓"},
        {0x17, 'i', 'I', 0x2192, 0x131, "i I →"},  {0x18, 'o', 'O', 0xF8, 0xD8, "o O ø"},
        {0x19, 'p', 'P', 0xFE, 0xDE, "p P þ"},     {0x1a, 0xFC, 0xDC, 0xA8, 0xA8, "ü Ü ¨"},
        {0x1b, '+', '*', '~', 0xAF, "+ * ~"},      {0x1e, 'a', 'A', 0xE6, 0xC6, "a A æ"},
        {0x1f, 's', 'S', 0x17F, 0x1E9E, "s S ſ"},  {0x20, 'd', 'D', 0xF0, 0xD0, "d D ð"},
        {0x21, 'f', 'F', 0x111, 0xAA, "f F đ"},    {0x22, 'g', 'G', 0x14B, 0x14A, "g G ŋ"},
        {0x23, 'h', 'H', 0x127, 0x126, "h H ħ"},   {0x24, 'j', 'J', 0x292, 0x1B7, "j J ʒ"},
        {0x25, 'k', 'K', 0x138, 0x26, "k K ĸ"},    {0x26, 'l', 'L', 0x142, 0x141, "l L ł"},
        {0x27, 0xF6, 0xD6, 0x2DD, 0x2DD, "ö Ö ˝"}, {0x28, 0xE4, 0xC4, '^', 0x5E, "ä Ä ^"},
        {0x2b, '#', '\'', 0x2019, 0x60, "# ' ’"},  {0x56, '<', '>', '|', 0x2020, "< > |"},
        {0x2c, 'y', 'Y', 0xBB, 0x203A, "y Y »"},   {0x2d, 'x', 'X', 0xAB, 0x2039, "x X «"},
        {0x2e, 'c', 'C', 0xA2, 0xA9, "c C ¢"},     {0x2f, 'v', 'V', 0x201E, 0x201A, "v V „"},
        {0x30, 'b', 'B', 0x201C, 0x2018, "b B “"}, {0x31, 'n', 'N', 0x201D, 0x2019, "n N ”"},
        {0x32, 'm', 'M', 0xB5, 0xBA, "m M µ º"},   {0x33, ',', ';', 0xB7, 0xD7, ", ; ·"},
        {0x34, '.', ':', 0x2026, 0xF7, ". : …"},   {0x35, '-', '_', 0x2013, 0x2014, "- _ –"},
        {0x39, ' ', ' ', 0, 0, "space"},           {0x0e, '\b', '\b', 0, 0, "Backspace"},
        {0x0f, '\t', '\t', 0, 0, "Tab"},           {0x1c, '\n', '\n', 0, 0, "Enter"},
    };
    check_layout("de-nodeadkeys", de, sizeof(de) / sizeof(de[0]));
}

static void test_the_us_layout_is_us_basic(void) {
    static const layout_key_t us[] = {
        {0x29, '`', '~', 0, 0, "` ~"},
        {0x02, '1', '!', 0, 0, "1 !"},
        {0x03, '2', '@', 0, 0, "2 @"},
        {0x07, '6', '^', 0, 0, "6 ^"},
        {0x0c, '-', '_', 0, 0, "- _"},
        {0x0d, '=', '+', 0, 0, "= +"},
        {0x1a, '[', '{', 0, 0, "[ {"},
        {0x1b, ']', '}', 0, 0, "] }"},
        {0x27, ';', ':', 0, 0, "; :"},
        {0x28, '\'', '"', 0, 0, "' \""},
        {0x2b, '\\', '|', 0, 0, "\\ |"},
        {0x2c, 'z', 'Z', 0, 0, "z Z"},
        {0x15, 'y', 'Y', 0, 0, "y Y"},
        {0x33, ',', '<', 0, 0, ", <"},
        {0x34, '.', '>', 0, 0, ". >"},
        {0x35, '/', '?', 0, 0, "/ ?"},
        {0x56, '<', '>', '|', 0xA6, "< > | ¦ (pc)"},
        {0x39, ' ', ' ', 0, 0, "space"},
    };
    check_layout("us", us, sizeof(us) / sizeof(us[0]));
}

/* A layout file replaces the layout in use whole: a key the file has no row
 * for -- an empty key, a dead key the generator maps to nothing -- types
 * nothing, not the built-in US character; a file without rows changes
 * nothing. */
static void test_a_layout_file_replaces_the_layout_whole(void) {
    vt_keymap_t km;
    vt_keymap_t scratch;
    vt_keymap_init(&km);
    const char* file = "name tiny\n0x1e 0x71 0x51 0x40\n";
    CHECK(vt_keymap_replace(&km, &scratch, file, (uint32_t)strlen(file)) == 1, "one row");
    CHECK(vt_keymap_decode(&km, 0x1E, 0, 0) == 'q', "the listed key types the file's character");
    CHECK(vt_keymap_decode(&km, 0x10, 0, 0) == 0, "an unlisted key types nothing, not US q");
    CHECK(vt_keymap_decode(&km, 0x0D, 1, 0) == 0, "an unlisted key types nothing with Shift");
    const char* empty = "# nothing\nname empty\n";
    CHECK(vt_keymap_replace(&km, &scratch, empty, (uint32_t)strlen(empty)) == 0, "no row");
    CHECK(vt_keymap_decode(&km, 0x1E, 0, 0) == 'q', "a file without rows leaves the layout");
}

/* A fifth value that is a malformed or overflowing token skips the row, like
 * any other value that is not a scalar value; a missing fifth value is no
 * Shift+AltGr character. */
static void test_a_bad_fifth_value_skips_the_row(void) {
    vt_keymap_t km;
    vt_keymap_init(&km);
    CHECK(parse(&km, "0x10 0x61 0x41 0x40 0x1000000000\n") == 0, "an overflowing value");
    CHECK(vt_keymap_decode(&km, 0x10, 0, 0) == 'q', "the row was not applied");
    CHECK(parse(&km, "0x10 0x61 0x41 0x40 0xzz\n") == 0, "a token without digits");
    CHECK(vt_keymap_decode(&km, 0x10, 0, 0) == 'q', "the row was not applied");
    CHECK(parse(&km, "0x10 0x61 0x41 0x40   # four values\n") == 1, "four values and a comment");
    CHECK(km.shift_altgr[0x10] == 0, "no Shift+AltGr character");
}

/* A layout name: 1..VT_KEYMAP_NAME_MAX of A-Z a-z 0-9 '_' '-', the first a
 * letter or a digit -- so no name is a path, a dotfile or an option. */
static void test_a_layout_name_is_checked(void) {
    char longest[VT_KEYMAP_NAME_MAX + 2u];
    memset(longest, 'a', sizeof(longest));
    CHECK(vt_keymap_name_valid("us", 2), "us");
    CHECK(vt_keymap_name_valid("de-nodeadkeys", 13), "de-nodeadkeys");
    CHECK(vt_keymap_name_valid("gb-extd_2", 9), "digits and underscores");
    CHECK(vt_keymap_name_valid("3l", 2), "a leading digit");
    CHECK(vt_keymap_name_valid(longest, VT_KEYMAP_NAME_MAX), "VT_KEYMAP_NAME_MAX characters");
    CHECK(!vt_keymap_name_valid(longest, VT_KEYMAP_NAME_MAX + 1u), "one more is too long");
    CHECK(!vt_keymap_name_valid("", 0), "empty");
    CHECK(!vt_keymap_name_valid(NULL, 2), "NULL");
    CHECK(!vt_keymap_name_valid("-x", 2), "a leading '-'");
    CHECK(!vt_keymap_name_valid("_x", 2), "a leading '_'");
    CHECK(!vt_keymap_name_valid("../x", 4), "a path");
    CHECK(!vt_keymap_name_valid("a/b", 3), "a slash");
    CHECK(!vt_keymap_name_valid(".x", 2), "a dot");
    CHECK(!vt_keymap_name_valid("de nodeadkeys", 13), "a blank");
    CHECK(!vt_keymap_name_valid("us\0x", 4), "a NUL inside the length");
    CHECK(!vt_keymap_name_valid("\xc3\xa4", 2), "a non-ASCII byte");
}

static int32_t config(const char* text, char* out) {
    return vt_keymap_config_parse(text, (uint32_t)strlen(text), out, VT_KEYMAP_NAME_MAX + 1u);
}

/* The boot configuration: comments and blank lines, then `layout <name>`. */
static void test_the_boot_configuration_names_a_layout(void) {
    char name[VT_KEYMAP_NAME_MAX + 1u];
    CHECK(config("layout de-nodeadkeys\n", name) == 13 && strcmp(name, "de-nodeadkeys") == 0,
          "a layout line");
    CHECK(config("# keyboard\n\n   # indented comment\n\tlayout\t fr  \r\n", name) == 2 &&
              strcmp(name, "fr") == 0,
          "after comments and blank lines, blanks around, CRLF");
    CHECK(config("layout us", name) == 2 && strcmp(name, "us") == 0, "no final newline");
    CHECK(config("layout us\nlayout fr\n", name) == 2 && strcmp(name, "us") == 0,
          "the first layout line counts");
    CHECK(config("", name) == 0, "an empty file names none");
    CHECK(config("# comments only\n\n  \n", name) == 0, "comments only name none");
    CHECK(config("layout\n", name) == WASMOS_ERR_VT_KEYMAP_BAD_CONFIG, "no name");
    CHECK(config("layout  \n", name) == WASMOS_ERR_VT_KEYMAP_BAD_CONFIG, "a blank name");
    CHECK(config("layoutus\n", name) == WASMOS_ERR_VT_KEYMAP_BAD_CONFIG, "no blank after it");
    CHECK(config("layout us fr\n", name) == WASMOS_ERR_VT_KEYMAP_BAD_CONFIG, "two names");
    CHECK(config("Layout us\n", name) == WASMOS_ERR_VT_KEYMAP_BAD_CONFIG, "the keyword's case");
    CHECK(config("variant x\nlayout us\n", name) == WASMOS_ERR_VT_KEYMAP_BAD_CONFIG,
          "another setting first");
    CHECK(config("layout ../../etc/x\n", name) == WASMOS_ERR_VT_KEYMAP_BAD_NAME, "a path");
    CHECK(vt_keymap_config_parse("layout us\n", 10u, name, 2u) == WASMOS_ERR_VT_KEYMAP_BAD_NAME,
          "a name the output does not hold");
}

/* A fake transfer buffer for vt_keymap_request_take: `lent` says whether the
 * requester lent it READ; `reads` counts the reads made of it. */
typedef struct {
    uint8_t bytes[sizeof(vt_keymap_request_t) + 96u];
    uint32_t len;
    int lent;
    int reads;
} fake_buffer_t;

#define FAKE_BUFFER 42

static int32_t fake_read(void* user, int32_t buffer, void* dst, uint32_t len, uint32_t offset) {
    fake_buffer_t* b = user;
    b->reads++;
    if (buffer != FAKE_BUFFER || !b->lent) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    if (offset > b->len || len > b->len - offset) {
        return WASMOS_ERR_XFER_BUFFER_RANGE;
    }
    memcpy(dst, b->bytes + offset, len);
    return 0;
}

/* Lay a descriptor out at `offset` of `b`; returns its size. */
static int32_t lay_out(fake_buffer_t* b, uint32_t offset, uint32_t version, uint32_t name_len,
                       const char* name) {
    vt_keymap_request_t req = {version, name_len};
    memset(b, 0, sizeof(*b));
    memcpy(b->bytes + offset, &req, sizeof(req));
    memcpy(b->bytes + offset + sizeof(req), name, strlen(name));
    b->len = (uint32_t)(offset + sizeof(req) + strlen(name));
    b->lent = 1;
    return (int32_t)(sizeof(req) + strlen(name));
}

static int32_t take(fake_buffer_t* b, int authorized, int32_t offset, int32_t size, char* out) {
    return vt_keymap_request_take(
        authorized, FAKE_BUFFER, offset, size, fake_read, b, out, VT_KEYMAP_NAME_MAX + 1u);
}

/* VT_IPC_SET_KEYMAP_REQ: the sender's capability first, then the buffer and
 * the descriptor's framing (BAD_REQUEST), and only then the name (BAD_NAME). */
static void test_a_request_is_checked_in_order(void) {
    static fake_buffer_t b;
    char name[VT_KEYMAP_NAME_MAX + 1u];
    char longest[VT_KEYMAP_NAME_MAX + 2u];
    memset(longest, 'a', sizeof(longest));
    longest[VT_KEYMAP_NAME_MAX + 1u] = '\0';

    int32_t n = lay_out(&b, 0, VT_KEYMAP_REQUEST_VERSION, 13, "de-nodeadkeys");
    CHECK(take(&b, 1, 0, n, name) == 13 && strcmp(name, "de-nodeadkeys") == 0,
          "the name, NUL-terminated");
    n = lay_out(&b, 16, VT_KEYMAP_REQUEST_VERSION, 2, "us");
    CHECK(take(&b, 1, 16, n, name) == 2 && strcmp(name, "us") == 0, "at an offset");

    n = lay_out(&b, 0, VT_KEYMAP_REQUEST_VERSION, 2, "us");
    b.reads = 0;
    CHECK(take(&b, 0, 0, n, name) == WASMOS_ERR_VT_KEYMAP_NOT_AUTHORIZED,
          "a sender without keymap.set");
    CHECK(b.reads == 0, "and its buffer is not read");
    b.lent = 0;
    CHECK(take(&b, 0, 0, n, name) == WASMOS_ERR_VT_KEYMAP_NOT_AUTHORIZED,
          "the capability before the buffer");
    CHECK(take(&b, 1, 0, n, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST, "a buffer not lent READ");
    CHECK(take(&b, 1, 0, 200, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST,
          "a buffer not lent, with a size past any name: BAD_REQUEST, not BAD_NAME");

    n = lay_out(&b, 0, VT_KEYMAP_REQUEST_VERSION, 2, "us");
    CHECK(take(&b, 1, -1, n, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST, "a negative offset");
    CHECK(take(&b, 1, 0, 4, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST,
          "a size short of the header");
    CHECK(take(&b, 1, 0x7FFFFFF0, 0x20, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST,
          "an offset and size past INT32_MAX");
    CHECK(take(&b, 1, 0, n - 1, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST,
          "a size short of name_len");
    CHECK(take(&b, 1, 0, n + 1, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST, "a size past name_len");
    CHECK(take(&b, 1, 0, 200, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST,
          "a size past any name whose name_len disagrees");
    n = lay_out(&b, 0, VT_KEYMAP_REQUEST_VERSION + 1u, 2, "us");
    CHECK(take(&b, 1, 0, n, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST, "another version");
    n = lay_out(&b, 0, VT_KEYMAP_REQUEST_VERSION, 0xFFFFFFFFu, "us");
    CHECK(take(&b, 1, 0, n, name) == WASMOS_ERR_VT_KEYMAP_BAD_REQUEST, "a name_len past the size");

    n = lay_out(&b, 0, VT_KEYMAP_REQUEST_VERSION, 0, "");
    CHECK(take(&b, 1, 0, n, name) == WASMOS_ERR_VT_KEYMAP_BAD_NAME, "an empty name");
    n = lay_out(&b, 0, VT_KEYMAP_REQUEST_VERSION, VT_KEYMAP_NAME_MAX + 1u, longest);
    b.reads = 0;
    CHECK(take(&b, 1, 0, n, name) == WASMOS_ERR_VT_KEYMAP_BAD_NAME, "a name too long");
    CHECK(b.reads == 1, "whose bytes are not read");
    n = lay_out(&b, 0, VT_KEYMAP_REQUEST_VERSION, 5, "../us");
    CHECK(take(&b, 1, 0, n, name) == WASMOS_ERR_VT_KEYMAP_BAD_NAME, "a path");
}

/* A layout file names itself on its `name` line, spelled as the file is; the
 * vt compares names ignoring case, as FAT looks them up. */
static void test_a_layout_file_names_itself(void) {
    char name[VT_KEYMAP_NAME_MAX + 1u];
    const char* file = "# de-T3.kmap\nname de-T3\n0x1e 0x61 0x41 0x0\n";
    CHECK(vt_keymap_file_name(file, (uint32_t)strlen(file), name, sizeof(name)) == 5 &&
              strcmp(name, "de-T3") == 0,
          "the name line's value, spelled as written");
    const char* none = "# no name\n0x1e 0x61 0x41 0x0\n";
    CHECK(vt_keymap_file_name(none, (uint32_t)strlen(none), name, sizeof(name)) == 0,
          "a file without a name line");
    const char* bad = "name ../x\n";
    CHECK(vt_keymap_file_name(bad, (uint32_t)strlen(bad), name, sizeof(name)) == 0,
          "a name line that is no layout name");
    const char* other = "names x\nname us\n";
    CHECK(vt_keymap_file_name(other, (uint32_t)strlen(other), name, sizeof(name)) == 2 &&
              strcmp(name, "us") == 0,
          "only a line whose first word is name");
    CHECK(vt_keymap_name_equal_nocase("de-T3", "de-t3"), "case is ignored");
    CHECK(vt_keymap_name_equal_nocase("DE-T3", "de-T3"), "either way");
    CHECK(!vt_keymap_name_equal_nocase("de-T3", "de-T"), "a prefix is another name");
    CHECK(!vt_keymap_name_equal_nocase("de", "fr"), "other letters");

    /* Every generated file names itself as its file is named. */
    char path[512];
    snprintf(path, sizeof(path), "%s/de-T3.kmap", KEYMAP_DIR);
    FILE* f = fopen(path, "rb");
    CHECK(f != NULL, path);
    if (f) {
        static char buf[VT_KEYMAP_MAX + 1u];
        size_t n = fread(buf, 1, sizeof(buf), f);
        fclose(f);
        CHECK(vt_keymap_file_name(buf, (uint32_t)n, name, sizeof(name)) > 0 &&
                  strcmp(name, "de-T3") == 0,
              "de-T3.kmap names itself de-T3");
    }
}

/* A name selects VT_KEYMAP_DIR/<name>.kmap and nothing else. */
static void test_a_name_selects_its_file(void) {
    char path[VT_KEYMAP_PATH_MAX];
    char longest[VT_KEYMAP_NAME_MAX + 1u];
    memset(longest, 'a', VT_KEYMAP_NAME_MAX);
    longest[VT_KEYMAP_NAME_MAX] = '\0';
    CHECK(vt_keymap_path("de-nodeadkeys", path, sizeof(path)) ==
                  (int32_t)strlen("/wasmos/system/keymaps/de-nodeadkeys.kmap") &&
              strcmp(path, "/wasmos/system/keymaps/de-nodeadkeys.kmap") == 0,
          "the layout's file");
    CHECK(vt_keymap_path(longest, path, sizeof(path)) > 0, "the longest name fits");
    CHECK(vt_keymap_path("us", path, 10u) == WASMOS_ERR_VT_KEYMAP_BAD_NAME, "a short buffer");
    CHECK(vt_keymap_path("../us", path, sizeof(path)) == WASMOS_ERR_VT_KEYMAP_BAD_NAME, "a path");
    CHECK(vt_keymap_path("", path, sizeof(path)) == WASMOS_ERR_VT_KEYMAP_BAD_NAME, "empty");
}

/* Every generated layout is read whole -- no longer than VT_KEYMAP_MAX, the
 * most the vt reads -- has a valid name, names itself as its file is named,
 * and applies rows. */
static void test_every_generated_layout_loads(void) {
    DIR* dir = opendir(KEYMAP_DIR);
    CHECK(dir != NULL, KEYMAP_DIR);
    if (!dir) {
        return;
    }
    int maps = 0;
    struct dirent* e;
    while ((e = readdir(dir)) != NULL) {
        size_t n = strlen(e->d_name);
        if (n <= 5u || strcmp(e->d_name + n - 5u, ".kmap") != 0) {
            continue;
        }
        char name[256];
        snprintf(name, sizeof(name), "%.*s", (int)(n - 5u), e->d_name);
        CHECK(vt_keymap_name_valid(name, (uint32_t)strlen(name)), e->d_name);
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", KEYMAP_DIR, e->d_name);
        FILE* f = fopen(path, "rb");
        CHECK(f != NULL, path);
        if (!f) {
            continue;
        }
        static char buf[VT_KEYMAP_MAX + 2u];
        size_t len = fread(buf, 1, sizeof(buf), f);
        fclose(f);
        vt_keymap_t km;
        vt_keymap_t scratch;
        vt_keymap_init(&km);
        char self_name[VT_KEYMAP_NAME_MAX + 1u];
        if (len > VT_KEYMAP_MAX ||
            vt_keymap_file_name(buf, (uint32_t)len, self_name, sizeof(self_name)) <= 0 ||
            strcmp(self_name, name) != 0) {
            printf("  FAIL %s: does not name itself %s\n", e->d_name, name);
            g_failures++;
        }
        if (len > VT_KEYMAP_MAX || vt_keymap_replace(&km, &scratch, buf, (uint32_t)len) <= 0) {
            printf("  FAIL %s: %zu bytes, not a layout the vt applies\n", e->d_name, len);
            g_failures++;
        }
        maps++;
    }
    closedir(dir);
    CHECK(maps > 500, "every xkeyboard-config layout is generated");
}

int main(void) {
    test_a_row_holds_code_points_above_latin1();
    test_the_iso_key_is_in_range();
    test_shift_altgr_is_the_fourth_level();
    test_a_row_with_a_non_scalar_value_is_skipped();
    test_the_built_in_layout_is_us();
    test_ctrl_types_the_control_character_of_the_letter();
    test_the_german_layout_is_de_nodeadkeys();
    test_the_us_layout_is_us_basic();
    test_a_layout_file_replaces_the_layout_whole();
    test_a_bad_fifth_value_skips_the_row();
    test_a_layout_name_is_checked();
    test_the_boot_configuration_names_a_layout();
    test_a_request_is_checked_in_order();
    test_a_name_selects_its_file();
    test_a_layout_file_names_itself();
    test_every_generated_layout_loads();
    if (g_failures) {
        printf("test_vt_keymap: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_vt_keymap: ok\n");
    return 0;
}
