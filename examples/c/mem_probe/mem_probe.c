/* mem_probe - libc's memcpy, memmove and memset (string.h, C11 7.24.2.1,
 * 7.24.2.2, 7.24.6.1) checked against byte-at-a-time references, and a fixed
 * copy workload for timing them from outside.
 *
 * Built twice from this file: mem_probe takes the C library from libc.a, so
 * every call stays inside the program's module; mem_probe_pie is
 * position-independent and takes it from libc.wlp, so every call crosses into
 * the library's instance (docs/architecture/41-dynamic-libraries.md).
 *
 * Without arguments it runs the checks and prints "mem_probe: ok <checks>" or
 * the first mismatch. With "workload" it skips the checks and instead calls
 * each function a fixed number of times per size (the workload table below)
 * on two malloc'd buffers, prints the buffers' addresses, and ends with
 * "mem_probe: workload done". The probe does not time anything itself; the
 * kernel's copy trace (WASMOS_TRACE_MEM) times the workload's calls. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPAN 320u  /* largest checked length */
#define MARGIN 16u /* guard bytes either side of every checked range */
#define POOL (SPAN + 2u * MARGIN + 16u)

static unsigned g_checks;

/* An address the compiler cannot prove null, so a test can read the bytes at
 * linear-memory address 0 without that being undefined in its eyes. */
static volatile uintptr_t g_zero_addr;

/* A memset value with bits above the low byte, read at run time: memset
 * stores only (unsigned char)value. */
static volatile int g_wide_fill = 0x1C3;

static uint8_t pattern(size_t i, unsigned seed) {
    return (uint8_t)(i * 131u + seed * 7u + 1u);
}

static int fail(const char* what, size_t n, size_t a, size_t b, size_t at) {
    printf("mem_probe: FAIL %s n=%zu off=%zu/%zu byte %zu\n", what, n, a, b, at);
    return 1;
}

/* memcpy for every length up to SPAN and every source/destination offset
 * modulo 8: the destination range holds the source bytes, the guards around it
 * are untouched, and the return value is the destination. */
static int check_memcpy(void) {
    static uint8_t src[POOL], dst[POOL];
    for (size_t n = 0; n <= SPAN; ++n) {
        for (size_t so = 0; so < 8; ++so) {
            for (size_t doff = 0; doff < 8; ++doff) {
                for (size_t i = 0; i < POOL; ++i) {
                    src[i] = pattern(i, 1);
                    dst[i] = 0xA5;
                }
                uint8_t* d = dst + MARGIN + doff;
                const uint8_t* s = src + MARGIN + so;
                if (memcpy(d, s, n) != d)
                    return fail("memcpy return", n, so, doff, 0);
                for (size_t i = 0; i < POOL; ++i) {
                    const size_t lo = MARGIN + doff;
                    const uint8_t want =
                        (i >= lo && i < lo + n) ? src[MARGIN + so + (i - lo)] : 0xA5;
                    if (dst[i] != want)
                        return fail("memcpy", n, so, doff, i);
                }
                ++g_checks;
            }
        }
    }
    return 0;
}

/* memmove for every length up to SPAN with the destination up to 9 bytes
 * below and above the source in one buffer, so both copy directions and every
 * small overlap are covered; the result is compared with a copy taken through
 * a separate buffer. */
static int check_memmove(void) {
    static uint8_t buf[POOL + 32], want[POOL + 32], tmp[SPAN];
    for (size_t n = 0; n <= SPAN; ++n) {
        for (int shift = -9; shift <= 9; ++shift) {
            for (size_t i = 0; i < sizeof buf; ++i)
                buf[i] = want[i] = pattern(i, 2);
            const size_t s = MARGIN + 16u;
            const size_t d = shift < 0 ? s - (size_t)(-shift) : s + (size_t)shift;
            for (size_t i = 0; i < n; ++i)
                tmp[i] = want[s + i];
            for (size_t i = 0; i < n; ++i)
                want[d + i] = tmp[i];
            if (memmove(buf + d, buf + s, n) != buf + d)
                return fail("memmove return", n, s, d, 0);
            for (size_t i = 0; i < sizeof buf; ++i)
                if (buf[i] != want[i])
                    return fail("memmove", n, s, d, i);
            ++g_checks;
        }
    }
    return 0;
}

/* memset for every length up to SPAN, every destination offset modulo 8 and
 * a value whose high bits must be dropped (the value is converted to unsigned
 * char, C11 7.24.6.1). */
static int check_memset(void) {
    static uint8_t dst[POOL];
    for (size_t n = 0; n <= SPAN; ++n) {
        for (size_t off = 0; off < 8; ++off) {
            for (size_t i = 0; i < POOL; ++i)
                dst[i] = 0xA5;
            uint8_t* d = dst + MARGIN + off;
            if (memset(d, g_wide_fill, n) != d)
                return fail("memset return", n, off, 0, 0);
            for (size_t i = 0; i < POOL; ++i) {
                const size_t lo = MARGIN + off;
                const uint8_t want = (i >= lo && i < lo + n) ? 0xC3 : 0xA5;
                if (dst[i] != want)
                    return fail("memset", n, off, 0, i);
            }
            ++g_checks;
        }
    }
    return 0;
}

/* A null pointer with a nonzero length: libc's functions return without
 * touching memory (string.h). Address 0 is ordinary linear memory, so a copy
 * that ignored the null would write there without trapping; the bytes at 0 are
 * compared before and after. */
static int check_null(void) {
    static const uint8_t src[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    static uint8_t dst[16];
    volatile const uint8_t* zero = (volatile const uint8_t*)g_zero_addr;
    uint8_t before[16];
    for (size_t i = 0; i < 16; ++i)
        before[i] = zero[i];
    void* null = (void*)g_zero_addr;
    if (memcpy(null, src, 16) != null || memmove(null, src, 16) != null ||
        memset(null, 0x5A, 16) != null)
        return fail("null return", 16, 0, 0, 0);
    if (memcpy(dst, (const void*)g_zero_addr, 16) != dst ||
        memmove(dst, (const void*)g_zero_addr, 16) != dst)
        return fail("null source return", 16, 0, 0, 0);
    for (size_t i = 0; i < 16; ++i)
        if (zero[i] != before[i])
            return fail("null wrote address 0", 16, 0, 0, i);
    ++g_checks;
    return 0;
}

/* The workload: each of memcpy, memmove and memset is called `calls` times
 * on `size` bytes. A size is a power of two, so each row lands in its own
 * log2 size bucket of the copy trace. The table is volatile, so the compiler
 * cannot see a constant length and expand a call inline instead of calling
 * libc. */
static const volatile struct {
    size_t size;
    unsigned calls;
} k_workload[] = {
    {4, 8192},
    {16, 8192},
    {64, 8192},
    {256, 8192},
    {4096, 8192},
    {65536, 2048},
    {1048576, 256},
};

/* Runs the workload on buffers one byte larger than the largest size, so the
 * overlapping memmove (destination one byte above the source, copied from the
 * end) stays inside. The volatile fill value keeps the compiler from proving
 * a memset redundant. */
static int run_workload(void) {
    const size_t cap = 1048576u + 64u;
    uint8_t* src = malloc(cap);
    uint8_t* dst = malloc(cap);
    if (!src || !dst) {
        printf("mem_probe: FAIL workload buffers\n");
        free(dst);
        free(src);
        return 1;
    }
    for (size_t i = 0; i < cap; ++i)
        src[i] = dst[i] = pattern(i, 3);
    printf("mem_probe: workload src=0x%lx dst=0x%lx\n",
           (unsigned long)(uintptr_t)src,
           (unsigned long)(uintptr_t)dst);
    for (size_t k = 0; k < sizeof k_workload / sizeof k_workload[0]; ++k) {
        const size_t n = k_workload[k].size;
        const unsigned calls = k_workload[k].calls;
        for (unsigned i = 0; i < calls; ++i)
            memcpy(dst, src, n);
        for (unsigned i = 0; i < calls; ++i)
            memmove(dst + 1, dst, n);
        for (unsigned i = 0; i < calls; ++i)
            memset(dst, g_wide_fill, n);
    }
    free(dst);
    free(src);
    printf("mem_probe: workload done\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "workload") == 0)
        return run_workload();
    if (check_memcpy() || check_memmove() || check_memset() || check_null())
        return 1;
    printf("mem_probe: ok %u\n", g_checks);
    return 0;
}
