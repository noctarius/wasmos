/* activation.h - the coroutine switcher of WARP link sets: what makes one
 * green-thread activation of a process's link set the running one
 * (docs/architecture/32-coroutines-futures-promises.md, §52;
 * docs/architecture/41-dynamic-libraries.md).
 *
 * An activation is one call into an export of a link set, the unit a
 * coroutine suspends and resumes. Each runs on a native stack of its own
 * (§52.3: a ring-3 stack per coroutine) and keeps, in every module of the set,
 * a shadow-stack region of its own. Exactly one activation runs at a time.
 *
 * The state an instance holds for the running activation, all of which the
 * switcher owns while more than one activation is live:
 *   - __stack_pointer of every member (doc 41 rule 3), a mutable global in
 *     the member's link data: it lies in the running activation's region of
 *     that member;
 *   - Basedata::FromEnd::stackFence and ::nativeStackFence of every instance:
 *     the running activation's native stack (stackFence = fence + 64,
 *     nativeStackFence = stackFence + STACKSIZE_LEFT_BEFORE_NATIVE_CALL,
 *     libs/warp/src/config.hpp). WARP sets nativeStackFence only in the
 *     outermost export call of an instance and checks it at every import
 *     call;
 *   - Basedata::FromEnd::trapStackReentry, ::trapHandlerPtr and
 *     ::lastFrameRefPtr of every instance: where a trap of the running
 *     activation unwinds to, on its own native stack. An export entered while
 *     trapStackReentry is set runs as a nested call and keeps it.
 *
 * Contract: warp_activation_enter makes `act` the running activation: it
 * installs act's saved __stack_pointers (the top of each region for a fresh
 * activation), points both fences of every instance at act's native stack and
 * installs act's trap target (none for a fresh activation, so its first
 * export call installs its own). warp_activation_leave saves all of it back
 * into `act` and clears the trap target, so the next activation's first
 * export call is an outermost one. A frame of act below stack_low of a member
 * traps, in act's own call, instead of writing into another activation's
 * region: through the guard gap below the region, which the switcher may
 * protect, or through a bound the switcher installs.
 *
 * Acceptance tests: tests/unit/test_warp_activation.cpp (#1129, #1130,
 * #1131). */
#ifndef WASMOS_WARP_ACTIVATION_H
#define WASMOS_WARP_ACTIVATION_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The alignment of a region's stack_low and the size of the guard gap below
 * it: 64 KiB, a multiple of every host page size and of the wasm page. */
#define WARP_ACTIVATION_PAGE 0x10000u

/* One member of the link set as an activation sees it. */
typedef struct warp_activation_member {
    /* The instance's linear memory base; its basedata lies below it. */
    uint8_t* linmem;
    /* The cell of the member's __stack_pointer in its link data, or NULL for
     * a module without one. */
    uint32_t* stack_pointer;
    /* The activation's shadow-stack region in this member, linear-memory
     * offsets [stack_low, stack_high). Caller-owned: stack_low is aligned to
     * WARP_ACTIVATION_PAGE, stack_high to 16 bytes, and the
     * WARP_ACTIVATION_PAGE bytes below stack_low are a guard gap that no
     * region of a live activation overlaps, which the switcher may protect.
     * Regions of live activations do not overlap. */
    uint32_t stack_low;
    uint32_t stack_high;
    /* Switcher-owned: the member's state while the activation is not
     * running. */
    uint32_t saved_stack_pointer;
    uint64_t saved_trap_reentry;
    uint64_t saved_trap_handler;
    uint64_t saved_frame_ref;
} warp_activation_member_t;

typedef struct warp_activation {
    warp_activation_member_t* members; /* caller-owned, `count` entries */
    uint32_t count;
    /* The lowest native stack address the activation's JIT code may reach,
     * inside its own native stack. */
    uint8_t* native_stack_fence;
} warp_activation_t;

/* Sets up `act` over `members` (count entries, every one's linmem,
 * stack_pointer and region filled in) and its native stack fence. Touches no
 * instance. The regions and the fence are the caller's precondition; none is
 * checked. */
void warp_activation_init(warp_activation_t* act, warp_activation_member_t* members, uint32_t count,
                          uint8_t* native_stack_fence);

/* Makes `act` the running activation (see the contract above). Called on
 * act's native stack before its first export call and after every resume. */
void warp_activation_enter(warp_activation_t* act);

/* Saves the running activation `act` (see the contract above). Called on
 * act's native stack before it suspends and after its export call returned
 * or trapped. */
void warp_activation_leave(warp_activation_t* act);

#ifdef __cplusplus
}
#endif

#endif
