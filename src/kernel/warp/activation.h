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
 *     that member. A member's __stack_pointer is its imported
 *     env.__stack_pointer (a position-independent module) or the defined
 *     mutable i32 global it exports as __stack_pointer (a fixed-layout main
 *     module, doc 41 "Memory Layout"). A main module whose __stack_pointer is
 *     neither imported nor exported has no cell the switcher can find
 *     (stack_pointer NULL): its frames stay on its one shadow stack, so at
 *     most one live activation of its link set may have frames in it, and
 *     WARP bounds none of them;
 *   - Basedata::FromEnd::stackFence and ::nativeStackFence of every instance:
 *     the running activation's native stack (stackFence = fence + 64,
 *     nativeStackFence = stackFence + STACKSIZE_LEFT_BEFORE_NATIVE_CALL,
 *     libs/warp/src/config.hpp). WARP sets nativeStackFence only in the
 *     outermost export call of an instance and checks it at every import
 *     call;
 *   - Basedata::FromEnd::trapStackReentry, ::trapHandlerPtr and
 *     ::lastFrameRefPtr of every instance: where a trap of the running
 *     activation unwinds to, on its own native stack. An export entered while
 *     trapStackReentry is set runs as a nested call and keeps it;
 *   - Basedata::FromEnd::shadowStackLow of every instance: the lower bound
 *     of its __stack_pointer. WARP traps a global.set of a link-set member's
 *     __stack_pointer, imported or exported, to a value below a non-zero
 *     bound (TrapCode::SHADOW_STACK_OVERFLOW) in the call that set it
 *     (libs/SANCTIONED_PATCHES.md, "Shadow-stack bound of a link-set
 *     member").
 *
 * Contract: warp_activation_init records every member's __stack_pointer as
 * it is outside every activation, on the module's own shadow stack.
 * warp_activation_enter makes `act` the running activation: it installs
 * act's saved __stack_pointers (the top of each region for a fresh
 * activation), points both fences of every instance at act's native stack,
 * installs act's trap target (none for a fresh activation, so its first
 * export call installs its own) and bounds every member's __stack_pointer by
 * act's stack_low there. warp_activation_leave saves the pointers and the
 * trap target back into `act`, puts back the __stack_pointers recorded at
 * init and clears the trap target and the bound, so the next activation's
 * first export call is an outermost one, and an export call outside every
 * activation builds its frames on each module's own shadow stack, unbounded,
 * never in a suspended activation's region.
 *
 * A frame of act below stack_low of a member therefore traps in act's own
 * call instead of writing into another activation's region: a frame that
 * moves __stack_pointer is checked as it sets it, and a leaf frame that uses
 * the memory below __stack_pointer without setting it lies within its own
 * size below a checked value, inside the guard gap for a frame of up to
 * WARP_ACTIVATION_PAGE bytes.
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
    /* The cell of the member's __stack_pointer in its link data: the
     * link-data slot of its imported env.__stack_pointer, or of the defined
     * mutable i32 global it exports as __stack_pointer (its WARP
     * exported-globals entry); NULL for a module with neither (see above). */
    uint32_t* stack_pointer;
    /* The activation's shadow-stack region in this member, linear-memory
     * offsets [stack_low, stack_high). Caller-owned: stack_low is aligned to
     * WARP_ACTIVATION_PAGE, stack_high to 16 bytes, and the
     * WARP_ACTIVATION_PAGE bytes below stack_low are a guard gap in linear
     * memory (so stack_low is never 0, which WARP reads as no bound) that no
     * region of a live activation overlaps. Regions of live activations do
     * not overlap. */
    uint32_t stack_low;
    uint32_t stack_high;
    /* Switcher-owned: the member's __stack_pointer outside every activation
     * (recorded by warp_activation_init, put back by warp_activation_leave),
     * and its state while the activation is not running. */
    uint32_t outside_stack_pointer;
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
 * stack_pointer and region filled in) and its native stack fence, and records
 * every member's __stack_pointer. Called outside every activation: no
 * activation entered and not left since. Writes to no instance. The regions
 * and the fence are the caller's precondition; none is checked. */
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
