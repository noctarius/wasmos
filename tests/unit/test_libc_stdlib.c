/* test_libc_stdlib.c - unit tests for wasmos libc strtol, strtoll, qsort and
 * abs/labs/llabs
 *
 * src/libc/src/stdlib.c and string.c are compiled in for real. What cannot be
 * real on the host is the allocator underneath them: the compile line defines
 * __builtin_wasm_memory_size away to 0 and __builtin_wasm_memory_grow to -1, and
 * tests/unit/stubs_wasm_stdlib.c supplies the __heap_base the linker normally
 * provides, so the heap can never grow and every malloc() returns NULL. Only
 * the allocator-independent entry points are meaningfully covered here.
 *
 * The expected saturation values are spelled as expressions over `long` rather
 * than as literals, so they hold at any width; the input strings around the
 * boundary are the 64-bit ones, matching the host rather than wasm32's 32-bit
 * `long`. */
#include <stdint.h>
#include <stddef.h>

#include "test_shuffle.h"

#include "stdlib.h"

static int test_basic(void) {
    if (strtol("0", NULL, 10) != 0)
        return __LINE__;
    if (strtol("1", NULL, 10) != 1)
        return __LINE__;
    if (strtol("-1", NULL, 10) != -1)
        return __LINE__;
    if (strtol("42", NULL, 10) != 42)
        return __LINE__;
    if (strtol("-42", NULL, 10) != -42)
        return __LINE__;
    return 0;
}

static int test_bases(void) {
    if (strtol("ff", NULL, 16) != 255)
        return __LINE__;
    if (strtol("0xff", NULL, 16) != 255)
        return __LINE__;
    if (strtol("0xFF", NULL, 0) != 255)
        return __LINE__;
    if (strtol("010", NULL, 0) != 8)
        return __LINE__;
    if (strtol("10", NULL, 2) != 2)
        return __LINE__;
    return 0;
}

static int test_endptr(void) {
    char* end;
    long v = strtol("123abc", &end, 10);
    if (v != 123)
        return __LINE__;
    if (*end != 'a')
        return __LINE__;
    return 0;
}

static int test_whitespace_sign(void) {
    if (strtol("  +7", NULL, 10) != 7)
        return __LINE__;
    if (strtol("  -7", NULL, 10) != -7)
        return __LINE__;
    return 0;
}

/* Overflow must saturate at LONG_MAX/LONG_MIN, not wrap. */
static int test_overflow_positive(void) {
    long v = strtol("99999999999999999999", NULL, 10);
    /* must return LONG_MAX (0x7FFF...F), not a wrapped garbage value */
    if (v != (long)((unsigned long)(-1L) >> 1))
        return __LINE__;
    return 0;
}

static int test_overflow_negative(void) {
    long v = strtol("-99999999999999999999", NULL, 10);
    /* must return LONG_MIN (0x8000...0) */
    if (v != (long)(~((unsigned long)(-1L) >> 1)))
        return __LINE__;
    return 0;
}

static int test_overflow_just_above_max(void) {
    /* LONG_MAX on 64-bit is 9223372036854775807 */
    long v = strtol("9223372036854775808", NULL, 10);
    if (v != (long)((unsigned long)(-1L) >> 1))
        return __LINE__;
    return 0;
}

static int test_max_exact(void) {
    /* exactly LONG_MAX should parse correctly */
    long v = strtol("9223372036854775807", NULL, 10);
    if (v != (long)((unsigned long)(-1L) >> 1))
        return __LINE__;
    return 0;
}

/* malloc(SIZE_MAX) must return NULL, not a wrapped tiny block.
 * FIXME: on the host every malloc() returns NULL anyway -- stubs_wasm_stdlib.c
 * pins the heap base and the compile line turns memory_grow into a constant
 * failure -- so this case cannot tell overflow handling from a dead heap. */
static int test_malloc_overflow(void) {
    void* p = malloc((size_t)(-1));
    if (p != NULL)
        return __LINE__;
    /* Also check one below the overflow boundary */
    p = malloc((size_t)(-1) - sizeof(void*));
    if (p != NULL)
        return __LINE__;
    return 0;
}

/* strtod: sign, fraction, exponent, and where parsing stopped. Values that are
 * exact in binary are compared exactly; the others within a relative bound,
 * since the parser scales a 19-digit mantissa rather than rounding correctly. */
static int near(double got, double want) {
    double diff = got - want;
    if (diff < 0)
        diff = -diff;
    return diff <= (want < 0 ? -want : want) * 1e-12;
}

static int test_strtod(void) {
    char* end = NULL;
    if (strtod("1.5", NULL) != 1.5)
        return __LINE__;
    if (strtod("  -0.25xyz", &end) != -0.25 || *end != 'x')
        return __LINE__;
    if (!near(strtod("3.14159", NULL), 3.14159))
        return __LINE__;
    if (strtod("2e3", NULL) != 2000.0 || strtod("2.5E-1", NULL) != 0.25)
        return __LINE__;
    /* An exponent marker without digits is not part of the number. */
    if (strtod("7e", &end) != 7.0 || *end != 'e')
        return __LINE__;
    if (strtod(".5", NULL) != 0.5 || strtod("+4.", NULL) != 4.0)
        return __LINE__;
    if (strtod("abc", &end) != 0.0 || *end != 'a')
        return __LINE__;
    if (atof("1.0") != 1.0)
        return __LINE__;
    return 0;
}

/* strtoll shares strtol's grammar and saturates at the 64-bit limits. */
static int test_strtoll(void) {
    char* end = NULL;
    if (strtoll("9223372036854775807", NULL, 10) != 9223372036854775807LL)
        return __LINE__;
    if (strtoll("-9223372036854775808", NULL, 10) != (-9223372036854775807LL - 1))
        return __LINE__;
    if (strtoll("9223372036854775808", NULL, 10) != 9223372036854775807LL)
        return __LINE__;
    if (strtoll("-99999999999999999999", NULL, 10) != (-9223372036854775807LL - 1))
        return __LINE__;
    if (strtoll("  0x7fffffffff", &end, 0) != 0x7fffffffffLL || *end != '\0')
        return __LINE__;
    if (strtoll("12.5", &end, 10) != 12 || *end != '.')
        return __LINE__;
    const char* none = "x";
    if (strtoll(none, &end, 10) != 0 || end != none)
        return __LINE__;
    return 0;
}

/* abs, labs and llabs answer the magnitude at their own width: llabs keeps
 * the bits above 32 that a narrower type would drop. */
static int test_abs(void) {
    if (abs(-7) != 7 || abs(7) != 7 || abs(0) != 0)
        return __LINE__;
    if (labs(-70000L) != 70000L || labs(70000L) != 70000L)
        return __LINE__;
    if (llabs(-0x123456789LL) != 0x123456789LL || llabs(0x123456789LL) != 0x123456789LL)
        return __LINE__;
    if (llabs(-9223372036854775807LL) != 9223372036854775807LL || llabs(0LL) != 0LL)
        return __LINE__;
    return 0;
}

static int cmp_int(const void* a, const void* b) {
    int x = *(const int*)a;
    int y = *(const int*)b;
    return (x > y) - (x < y);
}

/* Sorted for every length up to 64, from ascending, descending and repeated
 * inputs, and the multiset is preserved. */
static int test_qsort(void) {
    int v[64];
    for (int n = 0; n <= 64; ++n) {
        for (int pattern = 0; pattern < 3; ++pattern) {
            long sum = 0;
            for (int i = 0; i < n; ++i) {
                v[i] = pattern == 0 ? i : (pattern == 1 ? n - i : (i * 7) % 5);
                sum += v[i];
            }
            qsort(v, (size_t)n, sizeof(v[0]), cmp_int);
            long after = 0;
            for (int i = 0; i < n; ++i) {
                after += v[i];
                if (i > 0 && v[i - 1] > v[i])
                    return __LINE__;
            }
            if (after != sum)
                return __LINE__;
        }
    }
    /* Elements wider than a word move whole. */
    struct wide {
        int key;
        char pad[13];
    } w[5] = {{3, "c"}, {1, "a"}, {4, "d"}, {0, "z"}, {2, "b"}};
    qsort(w, 5, sizeof(w[0]), cmp_int);
    if (w[0].key != 0 || w[0].pad[0] != 'z' || w[4].key != 4 || w[4].pad[0] != 'd')
        return __LINE__;
    return 0;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_basic),
        WASMOS_TEST_CASE(test_bases),
        WASMOS_TEST_CASE(test_endptr),
        WASMOS_TEST_CASE(test_whitespace_sign),
        WASMOS_TEST_CASE(test_overflow_positive),
        WASMOS_TEST_CASE(test_overflow_negative),
        WASMOS_TEST_CASE(test_overflow_just_above_max),
        WASMOS_TEST_CASE(test_max_exact),
        WASMOS_TEST_CASE(test_malloc_overflow),
        WASMOS_TEST_CASE(test_strtod),
        WASMOS_TEST_CASE(test_strtoll),
        WASMOS_TEST_CASE(test_abs),
        WASMOS_TEST_CASE(test_qsort),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
