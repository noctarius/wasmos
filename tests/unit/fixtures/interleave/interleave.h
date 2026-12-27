/* interleave.h - shared by the fixture modules of test_warp_interleave: frames
 * on a module's own clang shadow stack (__stack_pointer: an imported global of
 * a position-independent module, bound by value per module, or the global a
 * fixed-layout main module defines and exports;
 * docs/architecture/41-dynamic-libraries.md, "The Link-Set Profile", rule 3,
 * and "Memory Layout").
 *
 * Every activation (a coroutine; docs/architecture/32, §52) has an id below
 * INTERLEAVE_ACTIVATIONS. A level keeps INTERLEAVE_WORDS words on the shadow
 * stack, filled from a seed before it goes deeper and checked on the way out,
 * and records the lowest and highest address its activation's frames reached
 * in this module, so the harness can check where they lie. */
#ifndef INTERLEAVE_FIXTURE_H
#define INTERLEAVE_FIXTURE_H

#include <stdint.h>

__asm__(".globaltype __stack_pointer, i32");

#define INTERLEAVE_WORDS 16
#define INTERLEAVE_ACTIVATIONS 8

/* Hands control back to the harness (the host import env.suspend); returns
 * when the harness resumes activation `id`. */
__attribute__((import_module("env"), import_name("suspend"))) void interleave_suspend(int32_t id);

/* The module's own __stack_pointer. */
static inline uint32_t interleave_sp(void) {
    uint32_t v;
    __asm__ volatile("global.get __stack_pointer\n\tlocal.set %0" : "=r"(v));
    return v;
}

__attribute__((noinline)) static void interleave_fill(volatile int32_t* b, int32_t seed) {
    for (int i = 0; i < INTERLEAVE_WORDS; ++i) {
        b[i] = seed + i;
    }
}

/* The words of `b` that no longer hold what interleave_fill wrote. */
__attribute__((noinline)) static int32_t interleave_check(volatile int32_t* b, int32_t seed) {
    int32_t bad = 0;
    for (int i = 0; i < INTERLEAVE_WORDS; ++i) {
        bad += b[i] != seed + i;
    }
    return bad;
}

/* Called through the link set's funcref table, so every module executes a
 * call_indirect and binds to the shared table (Runtime::bindLinkSetTable
 * needs the module's signature map). */
static void (*volatile interleave_fill_indirect)(volatile int32_t*, int32_t) = interleave_fill;

/* What the deepest level of a chain calls: the next module's entry, a
 * callback, or the suspension. Returns that callee's corrupted words. */
typedef int32_t (*interleave_next_t)(int32_t id, int32_t seed, int32_t depth, void* cb);

/* PREFIX##_level: `depth` nested frames on this module's shadow stack, then
 * next(id, seed + 10000, total, cb), whose result lands in *down. Returns the
 * corrupted words of this module's frames. PREFIX##_frame_lo/hi(id) are the
 * lowest and the end address activation `id` used since PREFIX##_reset(id). */
#define INTERLEAVE_LEVEL(PREFIX)                                                                   \
    static uint32_t PREFIX##_lo[INTERLEAVE_ACTIVATIONS];                                           \
    static uint32_t PREFIX##_hi[INTERLEAVE_ACTIVATIONS];                                           \
    static void PREFIX##_reset(int32_t id) {                                                       \
        PREFIX##_lo[id] = 0xFFFFFFFFu;                                                             \
        PREFIX##_hi[id] = 0u;                                                                      \
    }                                                                                              \
    __attribute__((noinline)) static int32_t PREFIX##_level(int32_t id,                            \
                                                            int32_t seed,                          \
                                                            int32_t depth,                         \
                                                            int32_t total,                         \
                                                            void* cb,                              \
                                                            interleave_next_t next,                \
                                                            int32_t* down) {                       \
        volatile int32_t buf[INTERLEAVE_WORDS];                                                    \
        uint32_t at = (uint32_t)(uintptr_t)buf;                                                    \
        if (at < PREFIX##_lo[id]) {                                                                \
            PREFIX##_lo[id] = at;                                                                  \
        }                                                                                          \
        if (at + sizeof(buf) > PREFIX##_hi[id]) {                                                  \
            PREFIX##_hi[id] = at + (uint32_t)sizeof(buf);                                          \
        }                                                                                          \
        interleave_fill_indirect(buf, seed + depth * 100);                                         \
        int32_t bad = 0;                                                                           \
        if (depth > 1) {                                                                           \
            bad = PREFIX##_level(id, seed, depth - 1, total, cb, next, down);                      \
        } else {                                                                                   \
            *down = next(id, seed + 10000, total, cb);                                             \
        }                                                                                          \
        return bad + interleave_check(buf, seed + depth * 100);                                    \
    }                                                                                              \
    uint32_t PREFIX##_frame_lo(int32_t id) {                                                       \
        return PREFIX##_lo[id];                                                                    \
    }                                                                                              \
    uint32_t PREFIX##_frame_hi(int32_t id) {                                                       \
        return PREFIX##_hi[id];                                                                    \
    }

/* The deepest level of a chain: suspends the activation. */
static inline int32_t interleave_suspend_next(int32_t id, int32_t seed, int32_t depth, void* cb) {
    (void)seed;
    (void)depth;
    (void)cb;
    interleave_suspend(id);
    return 0;
}

#endif
