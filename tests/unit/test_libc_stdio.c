/* test_libc_stdio.c - unit tests for the wasmos libc vsnprintf format engine
 * and the sscanf scan engine. Compiled against the real stdio.c, scanf.c and
 * string.c sources on the host.
 *
 * The buffer-formatting half of stdio.c is covered through snprintf, which
 * writes into the caller's buffer: the specifier set, the length modifiers and
 * width padding are what those cases pin. Of the output side, puts is covered
 * for how many console writes one line takes, through a stub that counts
 * them.
 *
 * Sizes differ from the target: `long` and pointers are 64-bit on the host and
 * 32-bit under wasm32, so the %ld/%lu cases prove the modifier is honoured, not
 * that a given value formats identically on both. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "test_shuffle.h"

/* Link-time stand-in for the console_write host call (abi/hostcalls.yaml id 10),
 * which the real build resolves as a WASM import: it writes `len` bytes of guest
 * memory at `ptr` to the kernel log and returns 0, or a negative packed status
 * for a negative length or an unreadable range. This one counts the calls and
 * the bytes and always reports success, so no failure a console write can
 * report is reachable. `ptr` is a 32-bit guest offset and cannot carry a host
 * pointer, so the bytes themselves are not inspected. */
static int g_console_writes;
static int32_t g_console_bytes;

int32_t wasmos_console_write(int32_t ptr, int32_t len) {
    (void)ptr;
    g_console_writes++;
    g_console_bytes += len;
    return 0;
}

#include "stdio.h"

/* ---- helpers ---- */
static int streq(const char* a, const char* b) {
    return strcmp(a, b) == 0;
}

/* ---- basic specifiers ---- */
static int test_plain_string(void) {
    char buf[64];
    snprintf(buf, sizeof(buf), "hello %s", "world");
    if (!streq(buf, "hello world"))
        return __LINE__;
    return 0;
}

static int test_plain_int(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", 42);
    if (!streq(buf, "42"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%d", -1);
    if (!streq(buf, "-1"))
        return __LINE__;
    return 0;
}

static int test_plain_unsigned_hex(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%u", 255u);
    if (!streq(buf, "255"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%x", 0xdeadu);
    if (!streq(buf, "dead"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%X", 0xBEEFu);
    if (!streq(buf, "BEEF"))
        return __LINE__;
    return 0;
}

static int test_long(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%ld", 100000L);
    if (!streq(buf, "100000"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%lu", 4294967295UL);
    if (!streq(buf, "4294967295"))
        return __LINE__;
    return 0;
}

/* ---- long long and size_t specifiers ---- */
static int test_lld(void) {
    char buf[64];
    /* value that fits in long long but not int */
    long long val = 9000000000LL;
    snprintf(buf, sizeof(buf), "%lld", val);
    if (!streq(buf, "9000000000"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%lld", -1LL);
    if (!streq(buf, "-1"))
        return __LINE__;
    return 0;
}

static int test_llu(void) {
    char buf[64];
    unsigned long long val = 18000000000ULL;
    snprintf(buf, sizeof(buf), "%llu", val);
    if (!streq(buf, "18000000000"))
        return __LINE__;
    return 0;
}

static int test_llx(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%llx", 0xdeadbeefcafeULL);
    if (!streq(buf, "deadbeefcafe"))
        return __LINE__;
    return 0;
}

static int test_zu(void) {
    char buf[32];
    size_t val = 12345;
    snprintf(buf, sizeof(buf), "%zu", val);
    if (!streq(buf, "12345"))
        return __LINE__;
    return 0;
}

static int test_zd(void) {
    char buf[32];
    /* %zd — signed size_t (ssize_t) */
    size_t val = 99;
    snprintf(buf, sizeof(buf), "%zd", val);
    if (!streq(buf, "99"))
        return __LINE__;
    return 0;
}

/* ---- width / padding ---- */
static int test_width_padding(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%05d", 42);
    if (!streq(buf, "00042"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%5d", 42);
    if (!streq(buf, "   42"))
        return __LINE__;
    return 0;
}

/* ---- flags, precision, %o and %f ---- */
static int test_string_precision(void) {
    char buf[32];
    /* Doom prints 8-byte lump names, which are not NUL-terminated, with %.8s. */
    static const char lump[8] = {'S', 'T', 'C', 'F', 'N', '0', '3', '3'};
    snprintf(buf, sizeof(buf), "[%.8s]", lump);
    if (!streq(buf, "[STCFN033]"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "[%.3s]", "abcdef");
    if (!streq(buf, "[abc]"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "[%.*s]", 2, "abcdef");
    if (!streq(buf, "[ab]"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "[%5.2s]", "abc");
    if (!streq(buf, "[   ab]"))
        return __LINE__;
    return 0;
}

static int test_integer_precision(void) {
    char buf[32];
    /* The lump-name builders: STCFN%.3d, WIA%d%.2d%.2d, CWILV%2.2d. */
    snprintf(buf, sizeof(buf), "STCFN%.3d", 33);
    if (!streq(buf, "STCFN033"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "WIA%d%.2d%.2d", 0, 1, 2);
    if (!streq(buf, "WIA00102"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "CWILV%2.2d", 7);
    if (!streq(buf, "CWILV07"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "[%.0d]", 0);
    if (!streq(buf, "[]"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%.3d", -5);
    if (!streq(buf, "-005"))
        return __LINE__;
    /* A precision disables zero padding. */
    snprintf(buf, sizeof(buf), "%06.3d", 5);
    if (!streq(buf, "   005"))
        return __LINE__;
    return 0;
}

static int test_flags(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), "[%-5d]", 42);
    if (!streq(buf, "[42   ]"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "[%-6s]", "ab");
    if (!streq(buf, "[ab    ]"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%+d %+d % d", 3, -3, 4);
    if (!streq(buf, "+3 -3  4"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "[%*d]", 4, 7);
    if (!streq(buf, "[   7]"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "[%*d]", -4, 7);
    if (!streq(buf, "[7   ]"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%05d", -42);
    if (!streq(buf, "-0042"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "[%-3c]", 'x');
    if (!streq(buf, "[x  ]"))
        return __LINE__;
    return 0;
}

static int test_octal_and_short(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%o", 8u);
    if (!streq(buf, "10"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%hhd %hu", 300, 70000u);
    if (!streq(buf, "44 4464"))
        return __LINE__;
    return 0;
}

static int test_fixed(void) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%f", 1.5);
    if (!streq(buf, "1.500000"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%.2f", 3.14159);
    if (!streq(buf, "3.14"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%.2f", 2.999);
    if (!streq(buf, "3.00"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%.0f", 7.0);
    if (!streq(buf, "7"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%8.3f|%-8.1f|", -0.25, 2.0);
    if (!streq(buf, "  -0.250|2.0     |"))
        return __LINE__;
    snprintf(buf, sizeof(buf), "%f", (float)0.0f);
    if (!streq(buf, "0.000000"))
        return __LINE__;
    return 0;
}

/* ---- sscanf ---- */
/* The color forms nanosvg (libs/nanosvg) parses through sscanf: fixed-width
 * hex fields and a literal rgb() template with %u. */
static int test_sscanf_svg_colors(void) {
    unsigned r = 0, g = 0, b = 0;
    if (sscanf("#1a2b3c", "#%2x%2x%2x", &r, &g, &b) != 3 || r != 0x1a || g != 0x2b || b != 0x3c)
        return __LINE__;
    if (sscanf("#abc", "#%1x%1x%1x", &r, &g, &b) != 3 || r != 0xa || g != 0xb || b != 0xc)
        return __LINE__;
    if (sscanf("rgb(255, 128, 0)", "rgb(%u, %u, %u)", &r, &g, &b) != 3 || r != 255 || g != 128 ||
        b != 0)
        return __LINE__;
    if (sscanf("rgb(10%, 20%, 30%)", "rgb(%u, %u, %u)", &r, &g, &b) == 3)
        return __LINE__;
    return 0;
}

static int test_sscanf_integers(void) {
    int a = 0;
    int b = 0;
    unsigned int x = 0;
    if (sscanf(" 0x1F", " 0x%x", &x) != 1 || x != 0x1Fu)
        return __LINE__;
    /* m_misc.c tries " 0x%x" first; a decimal must fail that match, not EOF. */
    if (sscanf("12", " 0x%x", &x) != 0)
        return __LINE__;
    if (sscanf(" 017", " 0%o", &x) != 1 || x != 15u)
        return __LINE__;
    if (sscanf("  -42 7", "%d %d", &a, &b) != 2 || a != -42 || b != 7)
        return __LINE__;
    if (sscanf("0x10 010 9", "%i %i %i", &a, &b, &x) != 3 || a != 16 || b != 8 || x != 9u)
        return __LINE__;
    if (sscanf("", "%d", &a) != EOF)
        return __LINE__;
    if (sscanf("abc", "%d", &a) != 0)
        return __LINE__;
    if (sscanf("12345", "%3d%d", &a, &b) != 2 || a != 123 || b != 45)
        return __LINE__;
    return 0;
}

static int test_sscanf_strings(void) {
    char name[16];
    char rest[32];
    int n = 0;
    char c = 0;
    /* m_config.c's line format: a key, then the rest of the line. */
    if (sscanf("key_up   \"some value\"\nnext", "%15s %31[^\n]", name, rest) != 2)
        return __LINE__;
    if (!streq(name, "key_up") || !streq(rest, "\"some value\""))
        return __LINE__;
    if (sscanf("abcdef", "%3s%n", name, &n) != 1 || !streq(name, "abc") || n != 3)
        return __LINE__;
    if (sscanf("x=5", "%c=%d", &c, &n) != 2 || c != 'x' || n != 5)
        return __LINE__;
    if (sscanf("100%", "%d%%", &n) != 1 || n != 100)
        return __LINE__;
    if (sscanf("aaab", "%*[a]%c", &c) != 1 || c != 'b')
        return __LINE__;
    return 0;
}

/* Regression: #1080 -- puts wrote the string and its newline as two console
 * writes, so another process's line could land between a line and its '\n'. */
static int test_puts_is_one_console_write(void) {
    g_console_writes = 0;
    g_console_bytes = 0;
    if (puts("[test] one line") < 0)
        return __LINE__;
    if (g_console_writes != 1 || g_console_bytes != (int32_t)sizeof("[test] one line"))
        return __LINE__;
    return 0;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_plain_string),
        WASMOS_TEST_CASE(test_plain_int),
        WASMOS_TEST_CASE(test_plain_unsigned_hex),
        WASMOS_TEST_CASE(test_long),
        WASMOS_TEST_CASE(test_width_padding),
        WASMOS_TEST_CASE(test_lld),
        WASMOS_TEST_CASE(test_llu),
        WASMOS_TEST_CASE(test_llx),
        WASMOS_TEST_CASE(test_zu),
        WASMOS_TEST_CASE(test_zd),
        WASMOS_TEST_CASE(test_string_precision),
        WASMOS_TEST_CASE(test_integer_precision),
        WASMOS_TEST_CASE(test_flags),
        WASMOS_TEST_CASE(test_octal_and_short),
        WASMOS_TEST_CASE(test_fixed),
        WASMOS_TEST_CASE(test_sscanf_svg_colors),
        WASMOS_TEST_CASE(test_sscanf_integers),
        WASMOS_TEST_CASE(test_sscanf_strings),
        WASMOS_TEST_CASE(test_puts_is_one_console_write),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
