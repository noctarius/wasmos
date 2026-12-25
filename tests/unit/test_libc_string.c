/* test_libc_string.c - unit tests for the wasmos libc memcmp guards and the
 * timingsafe comparisons.
 * Compiled against the real string.c on the host.
 *
 * memcmp is the entry point in string.c that did NOT guard its arguments: every
 * other one rejects a NULL, while memcmp tested only `lhs == rhs || count == 0`
 * and then dereferenced. NULL/NULL and a zero count were therefore already
 * safe by accident, and a single NULL with a non-zero count was a fault.
 *
 * The ordering cases are here because a guard that returns the wrong sign is
 * the easy way to fix the crash and break the contract: memcmp's sign is what
 * callers sort and bsearch on.
 */
#include <stddef.h>
#include <stdint.h>

#include "test_shuffle.h"

int memcmp(const void* lhs, const void* rhs, size_t count);
int strncasecmp(const char* lhs, const char* rhs, size_t count);
int timingsafe_bcmp(const void* lhs, const void* rhs, size_t count);
int timingsafe_memcmp(const void* lhs, const void* rhs, size_t count);

/* timingsafe_bcmp: 0 for equal ranges and for a zero count (NULL included),
 * exactly 1 when they differ at the first or the last byte. */
static int test_timingsafe_bcmp(void) {
    const unsigned char a[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    unsigned char b[16];
    for (int i = 0; i < 16; ++i) {
        b[i] = a[i];
    }
    if (timingsafe_bcmp(a, b, sizeof(a)) != 0)
        return __LINE__;
    if (timingsafe_bcmp(NULL, NULL, 0) != 0 || timingsafe_bcmp(a, NULL, 0) != 0)
        return __LINE__;
    b[0] ^= 0x80u;
    if (timingsafe_bcmp(a, b, sizeof(a)) != 1)
        return __LINE__;
    b[0] = a[0];
    b[15] ^= 0x01u;
    if (timingsafe_bcmp(a, b, sizeof(a)) != 1)
        return __LINE__;
    return 0;
}

/* timingsafe_memcmp: -1, 0 or 1 by the FIRST differing byte as unsigned
 * chars, even when a later byte orders the other way. */
static int test_timingsafe_memcmp(void) {
    const unsigned char lo[4] = {0x10, 0x20, 0xff, 0xff};
    const unsigned char hi[4] = {0x10, 0x21, 0x00, 0x00};
    const unsigned char top[4] = {0xff, 0x00, 0x00, 0x00};
    const unsigned char last[4] = {0x10, 0x20, 0xff, 0xfe};
    if (timingsafe_memcmp(lo, lo, 4) != 0 || timingsafe_memcmp(NULL, NULL, 0) != 0)
        return __LINE__;
    if (timingsafe_memcmp(lo, hi, 4) != -1 || timingsafe_memcmp(hi, lo, 4) != 1)
        return __LINE__;
    /* The first byte, compared unsigned: 0xff orders above 0x10. */
    if (timingsafe_memcmp(top, lo, 4) != 1 || timingsafe_memcmp(lo, top, 4) != -1)
        return __LINE__;
    /* Differing at the last byte only. */
    if (timingsafe_memcmp(lo, last, 4) != 1 || timingsafe_memcmp(last, lo, 4) != -1)
        return __LINE__;
    return 0;
}

/* A NULL operand with a non-zero count must be answered, not dereferenced. The
 * non-NULL side is defined to compare greater, so the result is a usable
 * ordering rather than an arbitrary constant. */
static int test_memcmp_null_operand(void) {
    const char data[] = "abc";
    if (memcmp(NULL, data, sizeof(data)) >= 0) {
        return __LINE__;
    }
    if (memcmp(data, NULL, sizeof(data)) <= 0) {
        return __LINE__;
    }
    return 0;
}

/* The two arms that were already safe, pinned so a rewrite of the guard cannot
 * quietly change them: identical pointers and a zero count are both equal,
 * NULL included, and neither may read through the pointer. */
static int test_memcmp_equal_and_empty(void) {
    const char data[] = "abc";
    if (memcmp(NULL, NULL, 16) != 0) {
        return __LINE__;
    }
    if (memcmp(data, data, sizeof(data)) != 0) {
        return __LINE__;
    }
    if (memcmp(NULL, data, 0) != 0) {
        return __LINE__;
    }
    if (memcmp(data, NULL, 0) != 0) {
        return __LINE__;
    }
    return 0;
}

/* Ordinary comparison still works, and the sign follows the first differing
 * byte compared as unsigned char -- 0x80 is greater than 0x01, not less, which
 * a signed char implementation gets backwards. */
static int test_memcmp_ordering(void) {
    const unsigned char low[] = {0x01, 0x02, 0x03};
    const unsigned char high[] = {0x01, 0x80, 0x03};
    if (memcmp(low, high, sizeof(low)) >= 0) {
        return __LINE__;
    }
    if (memcmp(high, low, sizeof(low)) <= 0) {
        return __LINE__;
    }
    if (memcmp(low, high, 1) != 0) {
        return __LINE__;
    }
    return 0;
}

/* Distinct buffers holding the same bytes are equal: the equality answer must
 * come from the contents, not from the pointer shortcut. */
static int test_memcmp_equal_contents(void) {
    const char a[] = "hello";
    const char b[] = "hello";
    if (memcmp(a, b, sizeof(a)) != 0) {
        return __LINE__;
    }
    return 0;
}

/* strncasecmp folds ASCII case and stops after `count` bytes or at a NUL. */
static int test_strncasecmp(void) {
    if (strncasecmp("DOOM.WAD", "doom.wad", 8) != 0)
        return __LINE__;
    if (strncasecmp("doom1", "DOOM2", 4) != 0)
        return __LINE__;
    if (strncasecmp("doom1", "DOOM2", 5) >= 0)
        return __LINE__;
    if (strncasecmp("abc", "ab", 3) <= 0)
        return __LINE__;
    if (strncasecmp("x", "y", 0) != 0)
        return __LINE__;
    return 0;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_memcmp_null_operand),
        WASMOS_TEST_CASE(test_memcmp_equal_and_empty),
        WASMOS_TEST_CASE(test_memcmp_ordering),
        WASMOS_TEST_CASE(test_memcmp_equal_contents),
        WASMOS_TEST_CASE(test_strncasecmp),
        WASMOS_TEST_CASE(test_timingsafe_bcmp),
        WASMOS_TEST_CASE(test_timingsafe_memcmp),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
