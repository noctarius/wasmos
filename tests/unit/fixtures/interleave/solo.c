/* solo.wasm: a position-independent main module with no library, a link set
 * of one. Its activations suspend inside its own frames. */
#include "interleave.h"

INTERLEAVE_LEVEL(s)

/* `depth` frames on the shadow stack, suspended at the deepest. Returns the
 * corrupted words of the activation's frames. */
int32_t task(int32_t id, int32_t seed, int32_t depth) {
    s_reset(id);
    int32_t down = 0;
    return s_level(id, seed, depth, depth, 0, interleave_suspend_next, &down);
}

/* The deepest level of a chain that does not suspend. */
static int32_t no_suspend(int32_t id, int32_t seed, int32_t depth, void* cb) {
    (void)id;
    (void)seed;
    (void)depth;
    (void)cb;
    return 0;
}

/* `depth` frames on the shadow stack without suspending. Returns the
 * corrupted words of the activation's frames. */
int32_t deep(int32_t id, int32_t seed, int32_t depth) {
    s_reset(id);
    int32_t down = 0;
    return s_level(id, seed, depth, depth, 0, no_suspend, &down);
}

/* The deepest level of task_then_deep's chain: suspends, then, once resumed,
 * builds `depth` frames more below the suspended ones. Returns their corrupted
 * words. */
static int32_t deep_after_suspend(int32_t id, int32_t seed, int32_t depth, void* cb) {
    (void)cb;
    interleave_suspend(id);
    int32_t down = 0;
    return s_level(id, seed, depth, depth, 0, no_suspend, &down);
}

/* `depth` frames on the shadow stack, suspended at the deepest; once resumed,
 * `depth` frames more below them, which do not suspend. Returns the corrupted
 * words of the upper frames | those of the lower ones << 8. */
int32_t task_then_deep(int32_t id, int32_t seed, int32_t depth) {
    s_reset(id);
    int32_t down = 0;
    int32_t bad = s_level(id, seed, depth, depth, 0, deep_after_suspend, &down);
    return bad | (down << 8);
}

/* Suspends once and returns 0, calling nothing after the suspension. */
int32_t pause(int32_t id) {
    interleave_suspend(id);
    return 0;
}

/* Executes `unreachable`, at once or, when `after` is set, after one
 * suspension. */
int32_t boom(int32_t id, int32_t after) {
    if (after) {
        interleave_suspend(id);
    }
    __builtin_trap();
}

uint32_t s_sp(void) {
    return interleave_sp();
}

/* Writes `value` to the module's __stack_pointer with one global.set and
 * returns; the function keeps no frame of its own. */
void s_set_sp(uint32_t value) {
    __asm__ volatile("local.get %0\n\tglobal.set __stack_pointer" : : "r"(value));
}
