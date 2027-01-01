/* test_arch_string_aarch64.c - the kernel's aarch64 memset, memcpy and memmove
 * loops (src/kernel/include/arch/aarch64/arch_string.h), run on an arm64 host.
 *
 * Each routine is checked against a byte-by-byte reference over every length
 * from 0 to LEN_MAX -- both sides of the 16-byte loop, the remainder loop alone
 * and their seam -- at every start misalignment within a 16-byte block, with
 * guard bytes on both sides that must come through untouched. memmove is also
 * checked for every overlap distance in both directions. Registered only on an
 * arm64 host (tests/unit/BUILD.py), since the routines are aarch64 assembly.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "arch/aarch64/arch_string.h"

/* Lengths 0..LEN_MAX cover no 16-byte iteration, one, several, and each
 * remainder 0..15 after them. */
#define LEN_MAX 100u
/* Untouched bytes kept on each side of the range under test. */
#define GUARD 32u
#define BUF_BYTES (GUARD + 16u + LEN_MAX + 16u + GUARD)

static int g_failures;
static int g_checks;

static void check(int cond, const char* what, uint32_t len, uint32_t a, uint32_t b) {
    g_checks++;
    if (!cond) {
        g_failures++;
        if (g_failures <= 20) {
            printf("  [FAIL] %s (len %u, %u, %u)\n", what, len, a, b);
        }
    }
}

/* Fills buf with a position-dependent pattern that no routine here writes. */
static void pattern(uint8_t* buf, uint32_t bytes, uint32_t salt) {
    for (uint32_t i = 0; i < bytes; ++i) {
        buf[i] = (uint8_t)(i * 7u + salt * 13u + 1u);
    }
}

static void memset_matches_reference(void) {
    static const int values[] = {0, 0xAB, 0x1FF, -1};
    uint8_t got[BUF_BYTES];
    uint8_t want[BUF_BYTES];
    for (uint32_t v = 0; v < sizeof(values) / sizeof(values[0]); ++v) {
        for (uint32_t align = 0; align < 16u; ++align) {
            for (uint32_t len = 0; len <= LEN_MAX; ++len) {
                pattern(got, BUF_BYTES, len);
                pattern(want, BUF_BYTES, len);
                uint8_t* dst = got + GUARD + align;
                for (uint32_t i = 0; i < len; ++i) {
                    want[GUARD + align + i] = (uint8_t)values[v];
                }
                void* ret = arch_memset(dst, values[v], len);
                check(ret == dst, "memset returns dst", len, align, (uint32_t)values[v]);
                check(memcmp(got, want, BUF_BYTES) == 0,
                      "memset writes (uint8_t)c over exactly n bytes",
                      len,
                      align,
                      (uint32_t)values[v]);
            }
        }
    }
}

static void memcpy_matches_reference(void) {
    uint8_t src[BUF_BYTES];
    uint8_t got[BUF_BYTES];
    uint8_t want[BUF_BYTES];
    pattern(src, BUF_BYTES, 99u);
    for (uint32_t sa = 0; sa < 16u; ++sa) {
        for (uint32_t da = 0; da < 16u; ++da) {
            for (uint32_t len = 0; len <= LEN_MAX; ++len) {
                pattern(got, BUF_BYTES, len);
                pattern(want, BUF_BYTES, len);
                for (uint32_t i = 0; i < len; ++i) {
                    want[GUARD + da + i] = src[GUARD + sa + i];
                }
                uint8_t* dst = got + GUARD + da;
                void* ret = arch_memcpy(dst, src + GUARD + sa, len);
                check(ret == dst, "memcpy returns dst", len, sa, da);
                check(memcmp(got, want, BUF_BYTES) == 0,
                      "memcpy copies exactly n bytes",
                      len,
                      sa,
                      da);
            }
        }
    }
}

/* Both arguments point into one buffer, dst at `dst_off` and src at `src_off`,
 * so every distance below len overlaps. */
static void memmove_matches_reference(void) {
    uint8_t got[BUF_BYTES];
    uint8_t want[BUF_BYTES];
    uint8_t snapshot[BUF_BYTES];
    const uint32_t base = GUARD;
    for (uint32_t len = 0; len <= LEN_MAX; ++len) {
        for (uint32_t dst_off = base; dst_off <= base + 32u; ++dst_off) {
            for (uint32_t src_off = base; src_off <= base + 32u; ++src_off) {
                pattern(got, BUF_BYTES, len + dst_off);
                memcpy(snapshot, got, BUF_BYTES);
                memcpy(want, got, BUF_BYTES);
                for (uint32_t i = 0; i < len; ++i) {
                    want[dst_off + i] = snapshot[src_off + i];
                }
                void* ret = arch_memmove(got + dst_off, got + src_off, len);
                check(ret == got + dst_off, "memmove returns dst", len, dst_off, src_off);
                check(memcmp(got, want, BUF_BYTES) == 0,
                      "memmove copies n bytes as if through a temporary",
                      len,
                      dst_off,
                      src_off);
            }
        }
    }
}

/* A clear the size of the largest transfer buffers, as object_alloc_backing
 * issues (#174): one call, many 16-byte iterations, an odd tail. */
static void large_ranges(void) {
    enum { BIG = (3u << 20) + 5u };
    static uint8_t a[BIG + 2u * GUARD];
    static uint8_t b[BIG + 2u * GUARD];
    memset(a, 0x5a, sizeof(a));
    arch_memset(a + GUARD, 0, BIG);
    int ok = a[GUARD - 1u] == 0x5a && a[GUARD + BIG] == 0x5a;
    for (uint32_t i = 0; i < BIG && ok; ++i) {
        ok = a[GUARD + i] == 0u;
    }
    check(ok, "a 3 MiB memset clears every byte and nothing beyond", BIG, 0, 0);

    pattern(a, sizeof(a), 3u);
    memset(b, 0x5a, sizeof(b));
    arch_memcpy(b + GUARD, a + GUARD + 1u, BIG);
    check(memcmp(b + GUARD, a + GUARD + 1u, BIG) == 0 && b[GUARD - 1u] == 0x5a &&
              b[GUARD + BIG] == 0x5a,
          "a 3 MiB misaligned memcpy copies every byte and nothing beyond",
          BIG,
          1,
          0);
}

int main(void) {
    printf("test_arch_string_aarch64\n");
    memset_matches_reference();
    memcpy_matches_reference();
    memmove_matches_reference();
    large_ranges();
    printf("  %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        printf("test_arch_string_aarch64: FAIL\n");
        return 1;
    }
    printf("test_arch_string_aarch64: OK\n");
    return 0;
}
