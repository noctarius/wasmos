/* nbprobe_native.c - the native payload of libnbprobe.wlp: the functions
 * nbprobe.nlib.yaml bridges (docs/architecture/41-dynamic-libraries.md,
 * "Native-Backed Libraries"). Each runs on a fiber (wasmos/nbridge.h). */
#include "nbprobe_native.h"

/* Mixed-width arguments in their own slots. */
int64_t nb_add(int32_t a, int64_t b) {
    return (int64_t)a + b;
}

/* Insertion sort of `count` int32 values, every comparison a callback into
 * wasm on two elements of the array, which wasm code addresses; returns the
 * number of comparisons. */
uint32_t nb_sort(void* base, uint32_t count, uint32_t cmp) {
    int32_t* v = base;
    uint32_t calls = 0;
    for (uint32_t i = 1; i < count; ++i) {
        for (uint32_t j = i; j > 0; --j) {
            ++calls;
            if (nbprobe_call_compare(cmp, &v[j - 1u], &v[j]) <= 0) {
                break;
            }
            int32_t swap = v[j];
            v[j] = v[j - 1u];
            v[j - 1u] = swap;
        }
    }
    return calls;
}

/* One level of a recursion through wasm: the callback calls nb_reenter again
 * while this fiber is suspended, on a second fiber. */
uint32_t nb_reenter(uint32_t depth, uint32_t visit) {
    return 1u + nbprobe_call_visit(visit, depth);
}

/* Recurses until `bytes` of stack are in use and returns the address of the
 * deepest frame's buffer. Each frame writes its buffer, so every page of the
 * range is touched. */
__attribute__((noinline)) static int deep(uint32_t left, uint32_t salt, uint64_t* where) {
    volatile uint8_t frame[1024];
    for (uint32_t i = 0; i < sizeof(frame); ++i) {
        frame[i] = (uint8_t)(salt + i);
    }
    if (left <= sizeof(frame)) {
        *where = (uint64_t)(uintptr_t)&frame[0];
        return 1;
    }
    int below = deep(left - (uint32_t)sizeof(frame), salt + 1u, where);
    return below && frame[7] == (uint8_t)(salt + 7u);
}

uint64_t nb_deep(uint32_t bytes) {
    uint64_t where = 0;
    return deep(bytes, 1u, &where) ? where : 0u;
}

/* Writes seed, seed + 1, ... over the buffer and returns the sum of the bytes
 * written, read back from the buffer. */
uint32_t nb_fill(void* dst, uint32_t len, uint32_t seed) {
    uint8_t* p = dst;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < len; ++i) {
        p[i] = (uint8_t)(seed + i);
    }
    for (uint32_t i = 0; i < len; ++i) {
        sum += p[i];
    }
    return sum;
}

uint32_t nb_strlen(const char* s) {
    uint32_t n = 0;
    while (s && s[n]) {
        ++n;
    }
    return n;
}

/* A block of the library heap holding size bytes 0xA5, or NULL. */
void* nb_alloc(uint32_t size) {
    uint8_t* p = wasmos_nbridge_malloc(size);
    for (uint32_t i = 0; p && i < size; ++i) {
        p[i] = 0xA5u;
    }
    return p;
}

void nb_free(void* p) {
    wasmos_nbridge_free(p);
}

/* Recurses until g_overflow_stop is set, which nothing does: the fiber's
 * stack runs into the unmapped page below it and the process faults. */
static volatile uint32_t g_overflow_stop;

__attribute__((noinline)) static uint32_t overflow(uint32_t n) {
    volatile uint8_t frame[512];
    frame[0] = (uint8_t)n;
    if (g_overflow_stop) {
        return n;
    }
    return overflow(n + 1u) + frame[0];
}

uint32_t nb_overflow(void) {
    return overflow(0);
}
