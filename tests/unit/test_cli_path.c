/* test_cli_path.c — how the shell joins a `cd` argument onto its LOGICAL
 * working directory (src/services/cli/cli_path.c).
 *
 * The shell keeps the path the user walked, links unresolved, and `..` removes
 * the last component of THAT path rather than climbing out of where a link
 * led (docs/architecture/18-filesystem-stack.md, "Symbolic Links"). The join is
 * therefore purely lexical, and these cases pin it.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "cli_path.h"

static int g_failures;

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __func__, __LINE__, (what));                              \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

/* Join and compare, reporting the produced path on a mismatch. */
static void expect_join(const char* cwd, const char* path, const char* want) {
    char out[64];

    if (cli_path_join(cwd, path, out, sizeof(out)) != 0) {
        printf("  FAIL join(%s, %s): refused, wanted %s\n", cwd, path, want);
        g_failures++;
        return;
    }
    if (strcmp(out, want) != 0) {
        printf("  FAIL join(%s, %s) = %s, wanted %s\n", cwd, path, out, want);
        g_failures++;
    }
}

static void test_relative_path_extends_the_cwd(void) {
    expect_join("/", "a", "/a");
    expect_join("/a", "b/c", "/a/b/c");
    expect_join("/a/", "b", "/a/b");
}

static void test_absolute_path_replaces_the_cwd(void) {
    expect_join("/a/b", "/x/y", "/x/y");
    expect_join("/a", "/", "/");
}

/* `..` drops the last component of the path as typed: from /a/l, where l is a
 * link to /x/y, `..` is /a and not /x. */
static void test_dotdot_is_lexical(void) {
    expect_join("/a/l", "..", "/a");
    expect_join("/a/l", "../m", "/a/m");
    expect_join("/a/l/sub", "../..", "/a");
}

static void test_dotdot_stops_at_the_root(void) {
    expect_join("/", "..", "/");
    expect_join("/a", "../../..", "/");
    expect_join("/a", "/../b", "/b");
}

static void test_dots_and_repeated_slashes_collapse(void) {
    expect_join("/a", ".", "/a");
    expect_join("/a", "./b/./c", "/a/b/c");
    expect_join("/a", "b//c/", "/a/b/c");
    expect_join("//a//", "b", "/a/b");
}

static void test_a_result_that_does_not_fit_is_refused(void) {
    char out[8];

    CHECK(cli_path_join("/", "abcdef", out, sizeof(out)) == 0, "seven bytes plus NUL fit");
    CHECK(strcmp(out, "/abcdef") == 0, out);
    CHECK(cli_path_join("/", "abcdefg", out, sizeof(out)) != 0, "eight bytes plus NUL do not");
    CHECK(out[0] == '\0', "a refused join leaves no partial path behind");
    /* A long component later removed by `..` is still within bounds. */
    CHECK(cli_path_join("/", "abcdefghij/..", out, sizeof(out)) != 0,
          "an intermediate that does not fit is refused, not truncated");
}

static void test_degenerate_inputs(void) {
    char out[8];

    CHECK(cli_path_join(NULL, "a", out, sizeof(out)) != 0, "no cwd");
    CHECK(cli_path_join("/", NULL, out, sizeof(out)) != 0, "no path");
    CHECK(cli_path_join("/", "a", NULL, 8) != 0, "no output");
    CHECK(cli_path_join("/", "a", out, 1) != 0, "no room for even the root");
    CHECK(cli_path_join("rel", "a", out, sizeof(out)) != 0, "a cwd that is not absolute");
}

static const wasmos_test_void_case_t k_cases[] = {
    WASMOS_TEST_CASE(test_relative_path_extends_the_cwd),
    WASMOS_TEST_CASE(test_absolute_path_replaces_the_cwd),
    WASMOS_TEST_CASE(test_dotdot_is_lexical),
    WASMOS_TEST_CASE(test_dotdot_stops_at_the_root),
    WASMOS_TEST_CASE(test_dots_and_repeated_slashes_collapse),
    WASMOS_TEST_CASE(test_a_result_that_does_not_fit_is_refused),
    WASMOS_TEST_CASE(test_degenerate_inputs),
};

int main(void) {
    uint64_t seed = wasmos_test_run_all_void(k_cases, sizeof(k_cases) / sizeof(k_cases[0]));

    if (g_failures) {
        wasmos_test_report_seed(seed);
        printf("test_cli_path: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_cli_path: ok\n");
    return 0;
}
