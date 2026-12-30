/* Host unit test for libui's GFX_EVENT_KEY decoding.
 *
 * A GFX_EVENT_KEY carries the Unicode code point the vt decoded with the
 * active keymap (arg1, 0 when the key has none) and the raw set-1 scancode
 * (arg3); libui hands key handlers both in one key code, the code point in
 * bits 0..23 and the scancode in bits 24..31 (ui_key_pack, ui_key_char,
 * ui_key_scancode; libui.h). See docs/architecture/20-graphics-framebuffer-
 * and-compositor.md, "Event Types".
 *
 * The key code must NOT reach ui_utf8_encode() directly: typing 'a'
 * (scancode 0x1E) would append U+1E000061, no character at all, and Backspace
 * and Enter would stop matching their control codes. These tests pin the
 * decode contract at the two handlers that consume characters.
 *
 * libui (src/libui/src) is compiled straight into this binary, and the host
 * calls the widgets under test never reach are weak aborting stubs
 * (libui_host_stubs.c). Their text buffer comes from the host
 * malloc/free rather than the guest allocator, which is why each case frees
 * td.text itself. Rendering, the compositor and the font service are absent: a
 * case can see what a keystroke put in the buffer, never what it looks like. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "test_shuffle.h"

#include "wasmos/libui.h"

static int g_failures;
static int g_checks;

/* Record one assertion: counts and CONTINUES, so a failing case runs to its end.
 * Nothing here returns a marker; main() reports g_failures as the exit status. */
static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* Assert a text input's contents: the bytes must equal `want`, and text_len must
 * agree with them. A NULL td->text reads as the empty string, so "" passes
 * before anything has been typed. A byte mismatch returns early, so it costs one
 * recorded check while a match costs two. */
static void expect_text(const ui_text_data_t* td, const char* want, const char* what) {
    const char* got = td->text ? td->text : "";
    g_checks++;
    if (strcmp(got, want) != 0) {
        g_failures++;
        printf("[fail] %s: want \"%s\", got \"%s\"\n", what, want, got);
        return;
    }
    /* text_len must stay consistent with the NUL-terminated content, otherwise
     * the next append writes at the wrong offset. */
    g_checks++;
    if (td->text_len != (int32_t)strlen(want)) {
        g_failures++;
        printf("[fail] %s: text_len %d, want %zu\n", what, td->text_len, strlen(want));
    }
}

/* The key code libui builds from a GFX_EVENT_KEY with this scancode and code
 * point. */
static uint32_t packed(uint32_t scancode, uint32_t ch) {
    return ui_key_pack(ch, scancode);
}

/* ---- accessors ------------------------------------------------------------- */

static void test_accessors(void) {
    const uint32_t key = packed(0x1E, 'a');
    expect(key == 0x1E000061u, "the key code of 'a' is 0x1E000061");
    expect(ui_key_char(key) == 'a', "ui_key_char extracts the character");
    expect(ui_key_scancode(key) == 0x1Eu, "ui_key_scancode extracts the scancode");

    /* Extended keys carry no character; the scancode is the whole signal. */
    const uint32_t up = packed(0x48, 0);
    expect(ui_key_char(up) == 0, "arrow-up has no character");
    expect(ui_key_scancode(up) == 0x48u, "arrow-up keeps its scancode");

    /* Every code point survives, the astral planes included. */
    const uint32_t emoji = packed(0x10, 0x1F600);
    expect(ui_key_char(emoji) == 0x1F600u && ui_key_scancode(emoji) == 0x10u,
           "U+1F600 and its scancode both survive");
    expect(ui_key_char(packed(0x10, 0x110000)) == 0, "a value above U+10FFFF is no character");
}

/* ---- text input ------------------------------------------------------------ */

/* Minimal text-input fixture: a zeroed component pointing at a zeroed
 * ui_text_data_t, which is the state a freshly created input carries. The buffer
 * is allocated lazily by the first keystroke, so td.text is NULL until then and
 * the case owns it (and must free it) from that point on. */
static void text_input_init(ui_component_t* c, ui_text_data_t* td) {
    memset(c, 0, sizeof(*c));
    memset(td, 0, sizeof(*td));
    c->type = UI_COMPONENT_TEXT_INPUT;
    c->component_data = td;
}

static void test_text_input_types_the_character(void) {
    ui_context_t ctx;
    ui_component_t c;
    ui_text_data_t td;
    memset(&ctx, 0, sizeof(ctx));
    text_input_init(&c, &td);

    /* "hi" — the exact bytes the vt/compositor produce for those two keys on
     * the built-in US layout. */
    ui_text_input_handle_key(&ctx, &c, packed(0x23, 'h'));
    ui_text_input_handle_key(&ctx, &c, packed(0x17, 'i'));
    expect_text(&td, "hi", "printable keys append their character");
    expect(ctx.dirty == 1, "typing marks the context dirty");

    /* An ASCII key contributes exactly one byte; a packed code fed to
     * ui_utf8_encode would contribute three. */
    expect(td.text_len == 2, "'h' appended 1 byte, not a 3-byte codepoint");

    free(td.text);
}

static void test_text_input_shifted_and_symbols(void) {
    ui_context_t ctx;
    ui_component_t c;
    ui_text_data_t td;
    memset(&ctx, 0, sizeof(ctx));
    text_input_init(&c, &td);

    ui_text_input_handle_key(&ctx, &c, packed(0x1E, 'A')); /* Shift+a */
    ui_text_input_handle_key(&ctx, &c, packed(0x39, ' ')); /* space */
    ui_text_input_handle_key(&ctx, &c, packed(0x02, '1'));
    expect_text(&td, "A 1", "shifted letters, space and digits round-trip");

    free(td.text);
}

static void test_text_input_backspace(void) {
    ui_context_t ctx;
    ui_component_t c;
    ui_text_data_t td;
    memset(&ctx, 0, sizeof(ctx));
    text_input_init(&c, &td);

    ui_text_input_handle_key(&ctx, &c, packed(0x1E, 'a'));
    ui_text_input_handle_key(&ctx, &c, packed(0x30, 'b'));
    expect_text(&td, "ab", "two characters typed");

    /* Backspace arrives as scancode 0x0E with character 0x08. */
    ui_text_input_handle_key(&ctx, &c, packed(0x0E, 8));
    expect_text(&td, "a", "backspace deletes the last character");

    ui_text_input_handle_key(&ctx, &c, packed(0x0E, 8));
    expect_text(&td, "", "backspace empties the buffer");

    /* Backspace on an empty buffer must not underflow. */
    ui_text_input_handle_key(&ctx, &c, packed(0x0E, 8));
    expect_text(&td, "", "backspace on empty is a no-op");
    expect(td.text_len == 0, "text_len stays non-negative");

    free(td.text);
}

static void test_text_input_ignores_non_characters(void) {
    ui_context_t ctx;
    ui_component_t c;
    ui_text_data_t td;
    memset(&ctx, 0, sizeof(ctx));
    text_input_init(&c, &td);

    ui_text_input_handle_key(&ctx, &c, packed(0x1E, 'a'));
    ctx.dirty = 0;

    /* Control characters (< 0x20) and characterless keys must not be inserted:
     * ui_text_input_handle_key appends only for ch >= 32. */
    ui_text_input_handle_key(&ctx, &c, packed(0x1C, '\n')); /* Enter */
    ui_text_input_handle_key(&ctx, &c, packed(0x0F, '\t')); /* Tab */
    ui_text_input_handle_key(&ctx, &c, packed(0x48, 0));    /* Arrow up (extended) */
    ui_text_input_handle_key(&ctx, &c, packed(0x4B, 0));    /* Arrow left */
    ui_text_input_handle_key(&ctx, &c, packed(0x3B, 0));    /* F1 */
    expect_text(&td, "a", "control and extended keys insert nothing");
    expect(ctx.dirty == 0, "ignored keys do not mark the context dirty");

    free(td.text);
}

/* Regression: #1227 -- a key's character travelled as one byte, so the euro
 * sign a German keyboard types with AltGr+E (U+20AC) reached the text input
 * as U+00AC, the not sign. */
static void test_text_input_types_characters_above_latin1(void) {
    ui_context_t ctx;
    ui_component_t c;
    ui_text_data_t td;
    memset(&ctx, 0, sizeof(ctx));
    text_input_init(&c, &td);

    ui_text_input_handle_key(&ctx, &c, packed(0x12, 0x20AC));
    expect_text(&td, "\xe2\x82\xac", "AltGr+E types the euro sign, 3 UTF-8 bytes");
    ui_text_input_handle_key(&ctx, &c, packed(0x10, 0x1F600));
    expect_text(&td, "\xe2\x82\xac\xf0\x9f\x98\x80", "an astral code point, 4 bytes");
    ui_text_input_handle_key(&ctx, &c, packed(0x0E, 8));
    expect_text(&td, "\xe2\x82\xac", "backspace removes the whole astral character");

    free(td.text);
}

static void test_text_input_high_byte_character(void) {
    ui_context_t ctx;
    ui_component_t c;
    ui_text_data_t td;
    memset(&ctx, 0, sizeof(ctx));
    text_input_init(&c, &td);

    /* U+00FC is 'ü' on the DE layout, which puts it on scancode 0x1A; the
     * handler reads only the character, so the scancode paired with it here
     * is immaterial. It encodes as 2 UTF-8 bytes, and backspace must remove
     * the whole codepoint rather than one byte of it. */
    ui_text_input_handle_key(&ctx, &c, packed(0x27, 0xFC));
    expect(td.text_len == 2, "Latin-1 character encodes to 2 UTF-8 bytes");
    expect(td.text && (uint8_t)td.text[0] == 0xC3 && (uint8_t)td.text[1] == 0xBC,
           "0xFC encodes as U+00FC");

    ui_text_input_handle_key(&ctx, &c, packed(0x0E, 8));
    expect_text(&td, "", "backspace removes the whole multi-byte character");

    free(td.text);
}

static void test_text_input_growth(void) {
    ui_context_t ctx;
    ui_component_t c;
    ui_text_data_t td;
    memset(&ctx, 0, sizeof(ctx));
    text_input_init(&c, &td);

    /* 128 keystrokes push past UI_TEXT_INITIAL_CAP (32), so the doubling
     * grow-and-copy path runs with decoded 1-byte characters. */
    char want[129];
    for (int i = 0; i < 128; i++) {
        ui_text_input_handle_key(&ctx, &c, packed(0x1E, 'x'));
        want[i] = 'x';
    }
    want[128] = '\0';
    expect_text(&td, want, "buffer grows correctly across 128 keystrokes");

    free(td.text);
}

/* ---- dropdown -------------------------------------------------------------- */

/* Minimal dropdown fixture: three items with the first selected and the list
 * closed. The items themselves are absent -- only list.count bounds the
 * selection movement the cases check -- so nothing here may render the list. */
static void dropdown_init(ui_component_t* c, ui_dropdown_data_t* d) {
    memset(c, 0, sizeof(*c));
    memset(d, 0, sizeof(*d));
    c->type = UI_COMPONENT_DROPDOWN;
    c->component_data = d;
    d->list.count = 3;
    d->list.selected = 0;
}

static void test_dropdown_keys(void) {
    ui_context_t ctx;
    ui_component_t c;
    ui_dropdown_data_t d;
    memset(&ctx, 0, sizeof(ctx));
    dropdown_init(&c, &d);

    ui_dropdown_handle_key(&ctx, &c, packed(0x39, ' '));
    expect(d.dropdown_open == 1, "space opens the dropdown");

    ui_dropdown_handle_key(&ctx, &c, packed(0x24, 'j'));
    expect(d.list.selected == 1, "'j' moves the selection down");

    ui_dropdown_handle_key(&ctx, &c, packed(0x25, 'k'));
    expect(d.list.selected == 0, "'k' moves the selection back up");

    /* 'k' on the first item must clamp rather than wrap or underflow. */
    ui_dropdown_handle_key(&ctx, &c, packed(0x25, 'k'));
    expect(d.list.selected == 0, "'k' clamps at the first item");

    ui_dropdown_handle_key(&ctx, &c, packed(0x01, 27)); /* Esc */
    expect(d.dropdown_open == 0, "Esc closes the dropdown");
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_accessors),
        WASMOS_TEST_CASE(test_text_input_types_the_character),
        WASMOS_TEST_CASE(test_text_input_shifted_and_symbols),
        WASMOS_TEST_CASE(test_text_input_backspace),
        WASMOS_TEST_CASE(test_text_input_ignores_non_characters),
        WASMOS_TEST_CASE(test_text_input_high_byte_character),
        WASMOS_TEST_CASE(test_text_input_types_characters_above_latin1),
        WASMOS_TEST_CASE(test_text_input_growth),
        WASMOS_TEST_CASE(test_dropdown_keys),
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_libui_key_decode: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
