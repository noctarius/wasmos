/* native_probe - a position-independent main module that calls
 * libnbprobe.wlp, a native-backed library (docs/architecture/
 * 41-dynamic-libraries.md, "Native-Backed Libraries"): the library's wasm
 * facade calls native code of the same package, which runs on fibers and
 * calls back into this module.
 *
 * Without an argument it prints one line per group of checks, each value
 * printed so a wrong one says which. `native_probe trap` traps inside a
 * callback, `native_probe overflow` overruns a fiber's stack: each ends the
 * process. `native_probe forge-free` frees a pointer the library's heap never
 * handed out and `native_probe forge-link` rewrites a free block's link to
 * an address outside linear memory: the heap refuses each by ending the
 * process. `native_probe dlopen` loads libnbprobej.wlp, the same library
 * packed without an AOT binary, while running. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nbprobe.h"
#include "wasmos/api.h"

static uint32_t g_compares;

static int32_t compare_ints(const void* a, const void* b) {
    int32_t x = *(const int32_t*)a;
    int32_t y = *(const int32_t*)b;
    ++g_compares;
    return (x > y) - (x < y);
}

static int32_t compare_trap(const void* a, const void* b) {
    (void)a;
    (void)b;
    __builtin_trap();
}

/* The callback of nb_reenter: calls the library again while the native frame
 * that called it is suspended. 1000 marks a refused call. */
static uint32_t visit(uint32_t depth) {
    uint32_t below = 0;
    if (depth == 0u) {
        return 0;
    }
    if (nb_reenter(depth - 1u, (wasmos_nlib_funcref_t)visit, &below) != WASMOS_NLIB_DONE) {
        return 1000u;
    }
    return below;
}

/* Prints "native_probe: add 5000000041 sort 1 calls 1 status 0": mixed-width
 * arguments and a 64-bit result; 64 values sorted by native code through 2016
 * comparisons in this module, each counted on both sides. */
static void check_calls(void) {
    int64_t sum = 0;
    int32_t values[64];
    uint32_t calls = 0;
    int sorted = 1;
    int32_t rc = nb_add(41, 5000000000ll, &sum);
    for (int i = 0; i < 64; ++i) {
        values[i] = 64 - i;
    }
    rc |= nb_sort(values, 64u, (wasmos_nlib_funcref_t)compare_ints, &calls);
    for (int i = 0; i < 64; ++i) {
        sorted &= values[i] == i + 1;
    }
    printf("native_probe: add %lld sort %d calls %d status %d\n",
           (long long)sum,
           sorted,
           calls == 2016u && g_compares == 2016u,
           (int)rc);
}

/* Prints "native_probe: reenter 4 exhausted 1 again 4": a recursion through
 * the library's four fibers; one level more is refused with NO_FIBER in the
 * innermost call, which the outer calls survive; the fibers are free again
 * afterwards. */
static void check_fibers(void) {
    uint32_t depth = 0;
    uint32_t over = 0;
    uint32_t again = 0;
    (void)nb_reenter(3u, (wasmos_nlib_funcref_t)visit, &depth);
    (void)nb_reenter(4u, (wasmos_nlib_funcref_t)visit, &over);
    (void)nb_reenter(3u, (wasmos_nlib_funcref_t)visit, &again);
    printf("native_probe: reenter %u exhausted %d again %u\n",
           (unsigned)depth,
           over == 1004u,
           (unsigned)again);
}

/* Prints "native_probe: deep 1 stack 0x...": native code used 384 KiB of
 * stack, more than the ring-3 stack wasm code runs on holds, at the printed
 * address. */
static void check_stack(void) {
    uint64_t where = 0;
    int32_t rc = nb_deep(384u * 1024u, &where);
    printf("native_probe: deep %d stack 0x%08x%08x\n",
           rc == WASMOS_NLIB_DONE && where != 0u,
           (unsigned)(where >> 32),
           (unsigned)where);
}

/* Prints "native_probe: fill 1 strlen 12 heap 1 big 1": native code wrote a
 * 1 MiB buffer this module allocated and never touched; read a string; and
 * allocated blocks this module reads, small ones and one larger than an
 * arena, and reuses a freed one. */
static void check_memory(void) {
    enum { BIG = 1024 * 1024 };
    uint8_t* big = malloc(BIG);
    uint32_t sum = 0;
    uint32_t expect = 0;
    uint32_t len = 0;
    void* blocks[8];
    void* large = NULL;
    void* reused = NULL;
    int heap = 1;
    int filled = big && nb_fill(big, BIG, 7u, &sum) == WASMOS_NLIB_DONE;
    for (uint32_t i = 0; filled && i < BIG; ++i) {
        expect += (uint8_t)(7u + i);
        filled = big[i] == (uint8_t)(7u + i);
    }
    (void)nb_strlen("native-probe", &len);
    for (int i = 0; i < 8; ++i) {
        blocks[i] = NULL;
        heap &= nb_alloc(1000u, &blocks[i]) == WASMOS_NLIB_DONE && blocks[i] != NULL;
        for (int j = 0; heap && j < 1000; ++j) {
            heap &= ((const uint8_t*)blocks[i])[j] == 0xA5u;
        }
        for (int k = 0; k < i; ++k) {
            heap &= blocks[k] != blocks[i];
        }
    }
    (void)nb_free(blocks[3]);
    heap &= nb_alloc(1000u, &reused) == WASMOS_NLIB_DONE && reused == blocks[3];
    int large_ok = nb_alloc(200000u, &large) == WASMOS_NLIB_DONE && large != NULL &&
                   ((const uint8_t*)large)[199999] == 0xA5u;
    printf("native_probe: fill %d strlen %u heap %d big %d\n",
           filled && sum == expect,
           (unsigned)len,
           heap,
           large_ok);
    free(big);
}

/* Prints "native_probe: dlopen add 7 sort 1": the library loaded while
 * running, its native payload bound at load. */
static int check_dlopen(void) {
    void* lib = dlopen("libnbprobej.wlp", RTLD_NOW);
    if (!lib) {
        const char* why = dlerror();
        printf("native_probe: dlopen: %s\n", why ? why : "(no error)");
        return 1;
    }
    int32_t (*add)(int32_t, int64_t, int64_t*) =
        (int32_t (*)(int32_t, int64_t, int64_t*))dlsym(lib, "nb_add");
    int32_t (*sort)(void*, uint32_t, wasmos_nlib_funcref_t, uint32_t*) =
        (int32_t (*)(void*, uint32_t, wasmos_nlib_funcref_t, uint32_t*))dlsym(lib, "nb_sort");
    if (!add || !sort) {
        printf("native_probe: dlsym failed\n");
        return 1;
    }
    int64_t sum = 0;
    int32_t values[4] = {4, 3, 2, 1};
    uint32_t calls = 0;
    (void)add(3, 4, &sum);
    (void)sort(values, 4u, (wasmos_nlib_funcref_t)compare_ints, &calls);
    printf("native_probe: dlopen add %lld sort %d\n",
           (long long)sum,
           values[0] == 1 && values[1] == 2 && values[2] == 3 && values[3] == 4 && calls == 6u);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "trap") == 0) {
        int32_t values[2] = {2, 1};
        printf("native_probe: trapping in a callback\n");
        (void)nb_sort(values, 2u, (wasmos_nlib_funcref_t)compare_trap, NULL);
        printf("native_probe: survived the trap\n");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "overflow") == 0) {
        printf("native_probe: overflowing a fiber stack\n");
        (void)nb_overflow(NULL);
        printf("native_probe: survived the overflow\n");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "dlopen") == 0) {
        return check_dlopen();
    }
    if (argc > 1 && strcmp(argv[1], "forge-free") == 0) {
        /* A pointer the library's heap never handed out: its header would lie
         * below the facade's linear memory. */
        printf("native_probe: freeing a forged block\n");
        (void)nb_free((void*)(uintptr_t)8u);
        printf("native_probe: survived the forged block\n");
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "forge-link") == 0) {
        /* A free block's list link, the first word of its payload, rewritten
         * to the ring-3 stack wasm code runs on (WARP_R3_STACK_BASE): the next
         * allocation of its size takes the block off its list and must not
         * follow the link. */
        void* a = NULL;
        void* b = NULL;
        void* c = NULL;
        printf("native_probe: following a forged link\n");
        (void)nb_alloc(64u, &a);
        (void)nb_alloc(64u, &b);
        (void)nb_free(a);
        if (a) {
            *(volatile uint64_t*)a = 0xA080002000ull;
        }
        (void)nb_alloc(64u, &c);
        printf("native_probe: survived the forged link\n");
        return 1;
    }
    check_calls();
    check_fibers();
    check_stack();
    check_memory();
    return 0;
}
