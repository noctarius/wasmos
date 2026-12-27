/* activation.cpp - the coroutine switcher of WARP link sets. See
 * activation.h for the contract. */
#include "warp/activation.h"

void warp_activation_init(warp_activation_t* act, warp_activation_member_t* members, uint32_t count,
                          uint8_t* native_stack_fence) {
    act->members = members;
    act->count = count;
    act->native_stack_fence = native_stack_fence;
    for (uint32_t i = 0; i < count; ++i) {
        members[i].saved_stack_pointer = members[i].stack_high;
        members[i].saved_trap_reentry = 0;
        members[i].saved_trap_handler = 0;
        members[i].saved_frame_ref = 0;
    }
}

void warp_activation_enter(warp_activation_t* act) {
    (void)act;
    /* TODO(#1129): install act's saved __stack_pointer into every member and
     * point every instance's stackFence and nativeStackFence at act's native
     * stack. Without it interleaved activations' frames land on each other,
     * and an activation on a native stack below a suspended one traps
     * STACKFENCEBREACHED at its first host call. */
    /* TODO(#1130): install act's trap target and frame chain into every
     * instance. Without it a trap of act unwinds onto the native stack of
     * whichever activation entered the instance first, or to address 0 once
     * that one has returned. */
    /* TODO(#1131): bound act's frames to its regions. Without it a frame
     * below stack_low silently overwrites a neighbouring activation's
     * suspended frames. */
}

void warp_activation_leave(warp_activation_t* act) {
    (void)act;
    /* TODO(#1129): save every member's __stack_pointer into act. Without it
     * act resumes with the pointers of whichever activation ran last. */
    /* TODO(#1130): save and clear every instance's trap target and frame
     * chain. Without it the next activation's export call runs as a nested
     * call of act and its traps unwind onto act's native stack. */
}
