/* liba.wlp: the middle library of main3.wasm's chain (NEEDS libb.wlp). */
#include "interleave.h"

extern int32_t b_enter(int32_t id, int32_t seed, int32_t depth, void* cb);

INTERLEAVE_LEVEL(a)

static int32_t enter_b(int32_t id, int32_t seed, int32_t depth, void* cb) {
    return b_enter(id, seed, depth, cb);
}

/* `depth` frames on liba's shadow stack, then libb. Returns liba's corrupted
 * words | b_enter's result << 8. */
int32_t a_enter(int32_t id, int32_t seed, int32_t depth, void* cb) {
    int32_t down = 0;
    a_reset(id);
    int32_t bad = a_level(id, seed, depth, depth, cb, enter_b, &down);
    return bad | (down << 8);
}

/* One frame on liba's shadow stack across a suspension. Returns its corrupted
 * words. */
int32_t a_probe(int32_t id) {
    int32_t down = 0;
    a_reset(id);
    return a_level(id, 7000, 1, 1, 0, interleave_suspend_next, &down);
}

uint32_t a_sp(void) {
    return interleave_sp();
}
