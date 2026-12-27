/* libb.wlp: the last library of every chain; it calls main back through a
 * function pointer, a call_indirect into main's instance. */
#include "interleave.h"

INTERLEAVE_LEVEL(b)

static int32_t call_back(int32_t id, int32_t seed, int32_t depth, void* cb) {
    return ((interleave_next_t)cb)(id, seed, depth, 0);
}

/* `depth` frames on libb's shadow stack, then main's callback `cb`. Returns
 * libb's corrupted words | the callback's result << 8. */
int32_t b_enter(int32_t id, int32_t seed, int32_t depth, void* cb) {
    int32_t down = 0;
    b_reset(id);
    int32_t bad = b_level(id, seed, depth, depth, cb, call_back, &down);
    return bad | (down << 8);
}

/* One frame on libb's shadow stack across a suspension. Returns its corrupted
 * words. */
int32_t b_probe(int32_t id) {
    int32_t down = 0;
    b_reset(id);
    return b_level(id, 8000, 1, 1, 0, interleave_suspend_next, &down);
}

/* Executes `unreachable` inside libb's instance, at once or, when `after` is
 * set, after one suspension. */
int32_t b_boom(int32_t id, int32_t after) {
    if (after) {
        interleave_suspend(id);
    }
    __builtin_trap();
}

uint32_t b_sp(void) {
    return interleave_sp();
}

/* The deepest level of a chain that does not suspend. */
static int32_t no_suspend(int32_t id, int32_t seed, int32_t depth, void* cb) {
    (void)id;
    (void)seed;
    (void)depth;
    (void)cb;
    return 0;
}

/* `depth` frames on libb's shadow stack without suspending or calling main.
 * Returns the corrupted words of the activation's frames. */
int32_t b_deep(int32_t id, int32_t seed, int32_t depth) {
    int32_t down = 0;
    b_reset(id);
    return b_level(id, seed, depth, depth, 0, no_suspend, &down);
}

/* Writes `value` to libb's __stack_pointer with one global.set and returns;
 * the function keeps no frame of its own. */
void b_set_sp(uint32_t value) {
    __asm__ volatile("local.get %0\n\tglobal.set __stack_pointer" : : "r"(value));
}
