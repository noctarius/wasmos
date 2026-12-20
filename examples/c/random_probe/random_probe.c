/* random_probe - what WASI random_get gives a guest.
 *
 * Toolchains draw randomness through wasi_snapshot_preview1.random_get without
 * the program asking (Rust std's HashMap seeds, Zig std.crypto.random, Go
 * crypto/rand), so the call must either fill the buffer from a hardware source
 * or fail; bytes reported as success that are predictable are the one wrong
 * answer (#646). This reads two 32-byte blocks and prints one line:
 *
 *   "random-probe: entropy ok"       both succeeded, neither all zero, unequal;
 *   "random-probe: unavailable <rc>" the call failed (no hardware source);
 *   "random-probe: FAILED <why>"     it succeeded with predictable bytes, or
 *                                    one call failed and the other did not. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BLOCK 32

__attribute__((import_module("wasi_snapshot_preview1"), import_name("random_get"))) extern int32_t
wasi_random_get(uint8_t* buf, uint32_t len);

static int all_zero(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != 0) {
            return 0;
        }
    }
    return 1;
}

int main(int argc, char** argv) {
    static uint8_t first[BLOCK];
    static uint8_t second[BLOCK];
    (void)argc;
    (void)argv;

    int32_t rc1 = wasi_random_get(first, BLOCK);
    int32_t rc2 = wasi_random_get(second, BLOCK);
    if (rc1 != 0 && rc2 != 0) {
        printf("random-probe: unavailable %d\n", (int)rc1);
        return 0;
    }
    if (rc1 != 0 || rc2 != 0) {
        puts("random-probe: FAILED inconsistent");
        return 1;
    }
    if (all_zero(first, BLOCK) || all_zero(second, BLOCK) || memcmp(first, second, BLOCK) == 0) {
        puts("random-probe: FAILED predictable");
        return 1;
    }
    puts("random-probe: entropy ok");
    return 0;
}
