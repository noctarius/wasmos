/* test_libc_string.c - unit tests for the wasmos libc memory functions
 * (mem.c, which native payloads compile too), the memcmp guards, memchr and
 * the timingsafe comparisons.
 * Compiled against the real string.c and mem.c on the host.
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
void* memchr(const void* s, int ch, size_t count);
void* memcpy(void* dest, const void* src, size_t count);
void* memmove(void* dest, const void* src, size_t count);
void* memset(void* dest, int value, size_t count);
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

/* The bytes of `buf` as a function of their index, distinct from any copy. */
static void pattern(unsigned char* buf, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; ++i) {
        buf[i] = (unsigned char)(i * 7u + seed);
    }
}

/* memcpy and memset at every alignment of source and destination and every
 * length through the 32-, 8- and 1-byte steps: exactly the bytes in range
 * change, to what a byte loop would write. */
static int test_memcpy_and_memset_at_every_alignment(void) {
    unsigned char src[160];
    unsigned char dst[160];
    unsigned char want[160];
    pattern(src, sizeof(src), 3u);
    for (size_t so = 0; so < 8u; ++so) {
        for (size_t d = 0; d < 8u; ++d) {
            for (size_t n = 0; n <= 100u; ++n) {
                pattern(dst, sizeof(dst), 101u);
                pattern(want, sizeof(want), 101u);
                for (size_t i = 0; i < n; ++i) {
                    want[d + i] = src[so + i];
                }
                if (memcpy(dst + d, src + so, n) != dst + d || memcmp(dst, want, sizeof(dst)) != 0)
                    return __LINE__;
                pattern(want, sizeof(want), 101u);
                for (size_t i = 0; i < n; ++i) {
                    want[d + i] = 0xA7u;
                }
                pattern(dst, sizeof(dst), 101u);
                if (memset(dst + d, 0xA7, n) != dst + d || memcmp(dst, want, sizeof(dst)) != 0)
                    return __LINE__;
            }
        }
    }
    return 0;
}

/* memmove over overlapping ranges in both directions, at every distance and
 * length through the 32-, 8- and 1-byte steps: the result is the source as it
 * was before the copy. */
static int test_memmove_overlapping_both_ways(void) {
    unsigned char buf[200];
    unsigned char orig[200];
    pattern(orig, sizeof(orig), 11u);
    for (size_t dist = 0; dist <= 40u; ++dist) {
        for (size_t n = 0; n <= 120u; ++n) {
            /* Destination above the source. */
            memcpy(buf, orig, sizeof(buf));
            if (memmove(buf + 20 + dist, buf + 20, n) != buf + 20 + dist)
                return __LINE__;
            for (size_t i = 0; i < n; ++i) {
                if (buf[20 + dist + i] != orig[20 + i])
                    return __LINE__;
            }
            /* Destination below the source. */
            memcpy(buf, orig, sizeof(buf));
            memmove(buf + 20, buf + 20 + dist, n);
            for (size_t i = 0; i < n; ++i) {
                if (buf[20 + i] != orig[20 + dist + i])
                    return __LINE__;
            }
        }
    }
    return 0;
}

/* memcmp skips equal words: a difference at any position of a long range,
 * inside or after a word, decides the result by that byte alone, compared
 * unsigned, whatever the bytes after it hold. */
static int test_memcmp_finds_the_first_difference_in_a_word(void) {
    unsigned char a[40];
    unsigned char b[40];
    for (size_t at = 0; at < sizeof(a); ++at) {
        pattern(a, sizeof(a), 5u);
        pattern(b, sizeof(b), 5u);
        if (memcmp(a, b, sizeof(a)) != 0)
            return __LINE__;
        a[at] = 0x01u;
        b[at] = 0x80u;
        /* A later byte that orders the other way does not count. */
        if (at + 1u < sizeof(a)) {
            a[at + 1u] = 0xFFu;
            b[at + 1u] = 0x00u;
        }
        if (memcmp(a, b, sizeof(a)) != 0x01 - 0x80 || memcmp(b, a, sizeof(a)) != 0x80 - 0x01)
            return __LINE__;
        if (memcmp(a, b, at) != 0)
            return __LINE__;
        /* Unaligned starts. */
        if (at > 0u && memcmp(a + 1, b + 1, sizeof(a) - 1u) >= 0)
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

/* memchr finds the first byte equal to (unsigned char)ch within `count`
 * bytes, NULs included, compares as unsigned char (a negative `ch` finds its
 * low byte), never looks past `count`, and answers NULL for a NULL range. */
static int test_memchr(void) {
    const unsigned char buf[8] = {'a', 0, 'b', 0xF0u, 'b', 'c', 'x', 'x'};
    if (memchr(buf, 'b', sizeof(buf)) != buf + 2)
        return __LINE__;
    if (memchr(buf, 0, sizeof(buf)) != buf + 1)
        return __LINE__;
    if (memchr(buf, 'c', 6) != buf + 5 || memchr(buf, 'c', 5) != NULL)
        return __LINE__;
    if (memchr(buf, 'x', 6) != NULL || memchr(buf, 'x', sizeof(buf)) != buf + 6)
        return __LINE__;
    if (memchr(buf, (signed char)0xF0, sizeof(buf)) != buf + 3 ||
        memchr(buf, 0x1F0, sizeof(buf)) != buf + 3)
        return __LINE__;
    if (memchr(buf, 'a', 0) != NULL || memchr(NULL, 'a', 4) != NULL)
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
        WASMOS_TEST_CASE(test_memcpy_and_memset_at_every_alignment),
        WASMOS_TEST_CASE(test_memmove_overlapping_both_ways),
        WASMOS_TEST_CASE(test_memcmp_finds_the_first_difference_in_a_word),
        WASMOS_TEST_CASE(test_memcmp_equal_contents),
        WASMOS_TEST_CASE(test_strncasecmp),
        WASMOS_TEST_CASE(test_memchr),
        WASMOS_TEST_CASE(test_timingsafe_bcmp),
        WASMOS_TEST_CASE(test_timingsafe_memcmp),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
