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
