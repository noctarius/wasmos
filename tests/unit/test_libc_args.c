/* test_libc_args.c - command-line text <-> argument lists (wasmos/args.h).
 *
 * Text a person writes becomes the argument list a spawned process receives
 * (each argument NUL-terminated), so a quoted path with a space must come out
 * as ONE argument, and a list turned back into text must read back as the
 * same list. Compiled against the real args.c on the host. */
#include <stdint.h>
#include <string.h>

#include "test_shuffle.h"
#include "wasmos/args.h"

/* Whether `got` (len bytes) is the list `want` (want_len bytes). */
static int same_list(const char* got, int32_t len, const char* want, size_t want_len) {
    return len == (int32_t)want_len && memcmp(got, want, want_len) == 0;
}

#define LIST(lit) (lit), (sizeof(lit) - 1u)

static int test_words_are_separated_by_spaces_and_tabs(void) {
    char out[64];
    int32_t n = wasmos_args_from_text("  play\t /a.ogg  --start 500 ", out, sizeof(out));
    if (!same_list(out,
                   n,
                   LIST("play\0/a.ogg\0--start\0"
                        "500\0"))) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #537 -- text was passed on as text and split at every space in
 * the child, so `play "/user/My Music/a.ogg"` played nothing: the quotes were
 * stripped and the path arrived in two pieces. */
static int test_a_quoted_path_with_a_space_is_one_argument(void) {
    char out[64];
    int32_t n = wasmos_args_from_text("play \"/user/My Music/a.ogg\" 'it''s' x", out, sizeof(out));
    if (!same_list(out, n, LIST("play\0/user/My Music/a.ogg\0its\0x\0"))) {
        return __LINE__;
    }
    return 0;
}

static int test_escapes_and_adjacent_parts(void) {
    char out[64];
    int32_t n =
        wasmos_args_from_text("a\\ b \"q\\\"t\\\\\" 'x\\y' pre\"mid dle\"post", out, sizeof(out));
    if (!same_list(out, n, LIST("a b\0q\"t\\\0x\\y\0premid dlepost\0"))) {
        return __LINE__;
    }
    return 0;
}

static int test_empty_quotes_are_an_empty_argument(void) {
    char out[16];
    int32_t n = wasmos_args_from_text("a \"\" ''", out, sizeof(out));
    if (!same_list(out, n, LIST("a\0\0\0"))) {
        return __LINE__;
    }
    n = wasmos_args_from_text("   ", out, sizeof(out));
    if (n != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_errors(void) {
    char out[8];
    if (wasmos_args_from_text("a \"open", out, sizeof(out)) != WASMOS_ERR_ARGS_UNTERMINATED_QUOTE) {
        return __LINE__;
    }
    if (wasmos_args_from_text("'open", out, sizeof(out)) != WASMOS_ERR_ARGS_UNTERMINATED_QUOTE) {
        return __LINE__;
    }
    /* "abcd" "efg" is 9 bytes as a list. */
    if (wasmos_args_from_text("abcd efg", out, sizeof(out)) != WASMOS_ERR_ARGS_TOO_LONG) {
        return __LINE__;
    }
    if (wasmos_args_from_text("abc efg", out, sizeof(out)) != 8) {
        return __LINE__;
    }
    return 0;
}

/* The arguments of a list, each appended with wasmos_args_quote_append, as
 * svc builds a spec. */
static int32_t list_as_text(const char* list, size_t list_len, char* out, uint32_t cap) {
    int32_t len = 0;
    size_t i = 0;
    out[0] = '\0';
    while (i < list_len && len >= 0) {
        len = wasmos_args_quote_append(out, cap, (uint32_t)len, &list[i]);
        i += strlen(&list[i]) + 1u;
    }
    return len;
}

static int test_quoting_only_where_needed(void) {
    char out[64];
    int32_t n = list_as_text(LIST("svc\0/user/My Music\0say \"hi\"\0\0a\\b\0"), out, sizeof(out));
    if (n < 0 || strcmp(out, "svc \"/user/My Music\" \"say \\\"hi\\\"\" \"\" \"a\\\\b\"") != 0 ||
        n != (int32_t)strlen(out)) {
        return __LINE__;
    }
    return 0;
}

/* list -> quoted text -> list gives the same list. */
static int test_round_trip(void) {
    static const char list[] = "/user/My Music/a.ogg\0--name=it's\0\0tab\there\0x\"y\\z\0";
    char text[128];
    char back[128];
    int32_t t = list_as_text(list, sizeof(list) - 1u, text, sizeof(text));
    int32_t n;
    if (t < 0) {
        return __LINE__;
    }
    n = wasmos_args_from_text(text, back, sizeof(back));
    if (!same_list(back, n, list, sizeof(list) - 1u)) {
        return __LINE__;
    }
    return 0;
}

static int test_quote_append_bounds(void) {
    char out[8];
    int32_t n;
    memcpy(out, "abc", 4);
    /* " de" needs 3 more bytes and the NUL: 7 of 8. */
    n = wasmos_args_quote_append(out, sizeof(out), 3u, "de");
    if (n != 6 || strcmp(out, "abc de") != 0) {
        return __LINE__;
    }
    /* " \"x y\"" would need 6 more: refused, and the text is untouched. */
    if (wasmos_args_quote_append(out, sizeof(out), 6u, "x y") != WASMOS_ERR_ARGS_TOO_LONG ||
        strcmp(out, "abc de") != 0) {
        return __LINE__;
    }
    return 0;
}

static const wasmos_test_case_t k_cases[] = {
    WASMOS_TEST_CASE(test_words_are_separated_by_spaces_and_tabs),
    WASMOS_TEST_CASE(test_a_quoted_path_with_a_space_is_one_argument),
    WASMOS_TEST_CASE(test_escapes_and_adjacent_parts),
    WASMOS_TEST_CASE(test_empty_quotes_are_an_empty_argument),
    WASMOS_TEST_CASE(test_errors),
    WASMOS_TEST_CASE(test_quoting_only_where_needed),
    WASMOS_TEST_CASE(test_round_trip),
    WASMOS_TEST_CASE(test_quote_append_bounds),
};

int main(void) {
    return wasmos_test_run_all(k_cases, (int)(sizeof(k_cases) / sizeof(k_cases[0])));
}
