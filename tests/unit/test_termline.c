/* test_termline.c - UTF-8 and terminal-column arithmetic for line editors
 * (src/shared/termline.c).
 *
 * Encoding refuses surrogates and values above U+10FFFF; decoding takes only
 * well-formed shortest-form sequences and reads any other byte as one
 * character U+FFFD. The last character of a line, and the start of a word
 * erase, are found by whole characters. Widths are wcwidth's: 0 for controls
 * and combining marks, 2 for East Asian wide characters. A line's columns
 * advance a tab to the next multiple of 8 from where it starts; an output
 * stream's column also follows CR, LF and BS and skips escape sequences. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "termline.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

#define U8(s) ((const uint8_t*)(s))

static void test_encode(void) {
    uint8_t b[4];
    CHECK(termline_utf8_encode('A', b) == 1 && b[0] == 'A', "ASCII");
    CHECK(termline_utf8_encode(0xF6, b) == 2 && b[0] == 0xC3 && b[1] == 0xB6, "ö");
    CHECK(termline_utf8_encode(0x20AC, b) == 3 && memcmp(b, "\xe2\x82\xac", 3) == 0, "€");
    CHECK(termline_utf8_encode(0x1F600, b) == 4 && memcmp(b, "\xf0\x9f\x98\x80", 4) == 0, "astral");
    CHECK(termline_utf8_encode(0xD800, b) == 0, "a surrogate");
    CHECK(termline_utf8_encode(0x110000, b) == 0, "above U+10FFFF");
}

static void test_decode(void) {
    uint32_t cp = 0;
    CHECK(termline_utf8_decode(U8("\xe2\x82\xac!"), 4, &cp) == 3 && cp == 0x20AC, "€");
    CHECK(termline_utf8_decode(U8("\xc3"), 1, &cp) == 1 && cp == 0xFFFD, "truncated");
    CHECK(termline_utf8_decode(U8("\xc0\xaf"), 2, &cp) == 1 && cp == 0xFFFD, "overlong");
    CHECK(termline_utf8_decode(U8("\xed\xa0\x80"), 3, &cp) == 1 && cp == 0xFFFD, "surrogate");
    CHECK(termline_utf8_decode(U8("\xb6"), 1, &cp) == 1 && cp == 0xFFFD, "lone continuation");
    CHECK(termline_utf8_decode(U8(""), 0, &cp) == 0, "empty");
}

static void test_char_and_word_start(void) {
    CHECK(termline_char_start(U8("a\xc3\xb6"), 3) == 1, "ö is two bytes");
    CHECK(termline_char_start(U8("a\xe2\x82\xac"), 4) == 1, "€ is three");
    CHECK(termline_char_start(U8("a\xb6"), 2) == 1, "a stray continuation byte is one");
    CHECK(termline_char_start(U8("\xc3"), 1) == 0, "a lone lead byte is one");
    CHECK(termline_char_start(U8(""), 0) == 0, "empty");
    CHECK(termline_word_start(U8("ls f\xc3\xb6\xc3\xb6  "), 10) == 3, "blanks and a word");
    CHECK(termline_word_start(U8("cd ../a_b"), 9) == 6, "punctuation ends a word");
    CHECK(termline_word_start(U8("   "), 3) == 0, "only blanks");
}

static void test_widths_and_columns(void) {
    CHECK(termline_char_width('a') == 1, "ASCII");
    CHECK(termline_char_width(0x4E2D) == 2, "CJK is wide");
    CHECK(termline_char_width(0x0301) == 0, "a combining mark");
    CHECK(termline_char_width(0x07) == 0, "a control");
    CHECK(termline_columns(0, U8("a\t"), 2) == 8, "a tab from 1 to 8");
    CHECK(termline_columns(9, U8("a\t"), 2) == 16, "a tab from 10 to 16");
    CHECK(termline_columns(3, U8("\xc3\xb6\xe4\xb8\xad"), 5) == 6, "ö and a wide character");
}

static void test_tracker(void) {
    termline_tracker_t t = {0};
    termline_track(&t, U8("/ wamos> "), 9);
    CHECK(t.col == 9, "plain text");
    termline_track(&t, U8("\x1b[1;31mx\x1b[0m"), 13);
    CHECK(t.col == 10, "SGR does not move");
    termline_track(&t, U8("\x1b]0;title\x07"), 10);
    CHECK(t.col == 10, "OSC does not move");
    termline_track(&t, U8("\xc3"), 1);
    termline_track(&t, U8("\xb6\t"), 2);
    CHECK(t.col == 16, "a split ö, then a tab");
    termline_track(&t, U8("\b\b"), 2);
    CHECK(t.col == 14, "backspace");
    termline_track(&t, U8("abc\r\n"), 5);
    CHECK(t.col == 0, "CR and LF");
}

/* The tracker counts a malformed sequence as the decoder splits it: every
 * byte that does not begin a well-formed sequence is one replacement
 * character, one column. An overlong E0 80 80, a surrogate ED A0 80, a
 * sequence above U+10FFFF (F4 90 80 80) and one cut short (E2 82 'A') each
 * take as many columns as termline_columns gives them. */
static void test_tracker_counts_malformed_sequences_as_decode_does(void) {
    static const struct {
        const char* bytes;
        uint32_t len;
    } cases[] = {
        {"\xe0\x80\x80", 3},
        {"\xed\xa0\x80", 3},
        {"\xf4\x90\x80\x80", 4},
        {"\xe2\x82"
         "A",
         3},
        {"\xf0\x9f\x98", 3},
        {"\xe2\x82\xac", 3},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        termline_tracker_t t = {0};
        termline_track(&t, U8(cases[i].bytes), cases[i].len);
        /* A sequence still open at the end is counted once it ends. */
        termline_track(&t, U8("."), 1);
        uint32_t want = termline_columns(0, U8(cases[i].bytes), cases[i].len) + 1u;
        if (t.col != want) {
            printf("  case %u: tracker %u, decoder %u\n", i, (unsigned)t.col, (unsigned)want);
        }
        CHECK(t.col == want, "the tracker and the decoder agree");
    }
}

/* A line cut to fit a buffer is cut at a character boundary: no sequence is
 * split, so the kept part decodes as it did in the whole line. */
static void test_a_cut_keeps_whole_characters(void) {
    const uint8_t* s = U8("/home/\xc3\xb6\xe2\x82\xac");
    CHECK(termline_fit(s, 11, 20) == 11, "a line that fits is kept whole");
    CHECK(termline_fit(s, 11, 7) == 6, "a cut inside o-umlaut keeps the bytes before it");
    CHECK(termline_fit(s, 11, 8) == 8, "a cut after o-umlaut keeps it");
    CHECK(termline_fit(s, 11, 10) == 8, "a cut inside the euro sign drops all of it");
    CHECK(termline_fit(s, 11, 0) == 0, "nothing fits");
    CHECK(termline_fit(U8("\x80\x80\x80"), 3, 2) == 2, "stray continuation bytes are characters");
}

int main(void) {
    test_encode();
    test_decode();
    test_char_and_word_start();
    test_widths_and_columns();
    test_tracker();
    test_tracker_counts_malformed_sequences_as_decode_does();
    test_a_cut_keeps_whole_characters();
    if (g_failures) {
        printf("test_termline: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_termline: ok\n");
    return 0;
}
