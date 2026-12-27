/* The main module of the library link sets: main2.wasm, a position-
 * independent main module that NEEDS libb.wlp; built with INTERLEAVE_VIA_LIBA,
 * main3.wasm (NEEDS liba.wlp, which NEEDS libb.wlp); built with
 * INTERLEAVE_FIXED_MAIN, fixed.wasm, a fixed-layout main module loaded with
 * libb.wlp, which defines and exports its __stack_pointer (build.sh). An
 * activation's chain is task -> [liba] -> libb -> main's callback, through
 * the shared funcref table back into this instance, which suspends: a
 * suspended activation has frames on every member's shadow stack, main's
 * twice. */
#include "interleave.h"

#ifdef INTERLEAVE_VIA_LIBA
extern int32_t a_enter(int32_t id, int32_t seed, int32_t depth, void* cb);
extern int32_t a_probe(int32_t id);
#define INTERLEAVE_NEXT_ENTER a_enter
#define INTERLEAVE_NEXT_PROBE a_probe
#else
extern int32_t b_enter(int32_t id, int32_t seed, int32_t depth, void* cb);
extern int32_t b_probe(int32_t id);
#define INTERLEAVE_NEXT_ENTER b_enter
#define INTERLEAVE_NEXT_PROBE b_probe
#endif

INTERLEAVE_LEVEL(m)
INTERLEAVE_LEVEL(cb)

/* The callback libb makes: frames on main's shadow stack again, then the
 * suspension. */
static int32_t main_callback(int32_t id, int32_t seed, int32_t depth, void* cb) {
    (void)cb;
    int32_t down = 0;
    cb_reset(id);
    return cb_level(id, seed, depth, depth, 0, interleave_suspend_next, &down);
}

static int32_t enter_next(int32_t id, int32_t seed, int32_t depth, void* cb) {
    (void)cb;
    return INTERLEAVE_NEXT_ENTER(id, seed, depth, (void*)main_callback);
}

/* `depth` frames per module of the chain. Returns the corrupted words of the
 * activation's frames, one byte per module in chain order: main, [liba,]
 * libb, main's callback. */
int32_t task(int32_t id, int32_t seed, int32_t depth) {
    int32_t down = 0;
    m_reset(id);
    int32_t bad = m_level(id, seed, depth, depth, 0, enter_next, &down);
    return bad | (down << 8);
}

/* Calls the next library's probe without a frame of main's own: main's
 * __stack_pointer does not move. */
int32_t probe_lib(int32_t id) {
    return INTERLEAVE_NEXT_PROBE(id);
}

uint32_t m_sp(void) {
    return interleave_sp();
}

#ifdef INTERLEAVE_FIXED_MAIN
/* The deepest level of a chain that does not suspend. */
static int32_t no_suspend(int32_t id, int32_t seed, int32_t depth, void* cb) {
    (void)id;
    (void)seed;
    (void)depth;
    (void)cb;
    return 0;
}

/* `depth` frames on main's shadow stack without suspending or calling a
 * library. Returns the corrupted words of the activation's frames. */
int32_t deep(int32_t id, int32_t seed, int32_t depth) {
    int32_t down = 0;
    m_reset(id);
    return m_level(id, seed, depth, depth, 0, no_suspend, &down);
}

/* Writes `value` to main's __stack_pointer with one global.set and returns;
 * the function keeps no frame of its own. */
void m_set_sp(uint32_t value) {
    __asm__ volatile("local.get %0\n\tglobal.set __stack_pointer" : : "r"(value));
}
#endif
