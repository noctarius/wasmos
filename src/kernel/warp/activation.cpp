/* activation.cpp - the coroutine switcher of WARP link sets. See
 * activation.h for the contract. */
#include "warp/activation.h"

#include <cstdint>
#include <cstring>

#include "src/config.hpp"
#include "src/core/common/basedataoffsets.hpp"

/* Both native stack fences exist only with WARP's active stack overflow
 * check, which every WASMOS WARP build enables (WARP_CODEGEN_DEFINES,
 * scripts/buildgen/toolchains.py); nativeStackFence only with a non-zero
 * STACKSIZE_LEFT_BEFORE_NATIVE_CALL, which config.hpp then defaults to
 * 4096. */
static_assert(ACTIVE_STACK_OVERFLOW_CHECK, "the switcher moves Basedata::FromEnd::stackFence");
static_assert(STACKSIZE_LEFT_BEFORE_NATIVE_CALL != 0,
              "the switcher moves Basedata::FromEnd::nativeStackFence");

namespace {

/* Runtime::setStackFence stores the given fence plus this many bytes, so the
 * JIT needs no check for frames of at most this size
 * (libs/warp/src/core/runtime/Runtime.cpp). */
constexpr uintptr_t kStackFenceSlack = 64u;

/* The basedata field `from_end` bytes below an instance's linear memory
 * (Basedata::FromEnd). Basedata fields are 8-byte aligned; they are copied
 * bytewise so the switcher makes no alignment assumption of its own. */
uint64_t load_field(const uint8_t* linmem, int32_t from_end) {
    uint64_t value = 0;
    std::memcpy(&value, linmem - from_end, sizeof value);
    return value;
}

void store_field(uint8_t* linmem, int32_t from_end, uint64_t value) {
    std::memcpy(linmem - from_end, &value, sizeof value);
}

/* Basedata::FromEnd::shadowStackLow, a u32: WARP traps a global.set of the
 * instance's __stack_pointer to a value below it, and never for 0. */
uint32_t load_bound(const uint8_t* linmem) {
    uint32_t value = 0;
    std::memcpy(&value, linmem - Basedata::FromEnd::shadowStackLow, sizeof value);
    return value;
}

void store_bound(uint8_t* linmem, uint32_t value) {
    std::memcpy(linmem - Basedata::FromEnd::shadowStackLow, &value, sizeof value);
}

} // namespace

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
    const uint64_t stack_fence = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(act->native_stack_fence) + kStackFenceSlack);
    const uint64_t native_fence = stack_fence + STACKSIZE_LEFT_BEFORE_NATIVE_CALL;
    for (uint32_t i = 0; i < act->count; ++i) {
        warp_activation_member_t& m = act->members[i];
        warp_activation_outside_t& o = m.outside;
        if (m.stack_pointer != nullptr) {
            o.stack_pointer = *m.stack_pointer;
            *m.stack_pointer = m.saved_stack_pointer;
        }
        o.stack_fence = load_field(m.linmem, Basedata::FromEnd::stackFence);
        o.native_stack_fence = load_field(m.linmem, Basedata::FromEnd::nativeStackFence);
        o.trap_reentry = load_field(m.linmem, Basedata::FromEnd::trapStackReentry);
        o.trap_handler = load_field(m.linmem, Basedata::FromEnd::trapHandlerPtr);
        o.frame_ref = load_field(m.linmem, Basedata::FromEnd::lastFrameRefPtr);
        o.shadow_stack_low = load_bound(m.linmem);
        store_field(m.linmem, Basedata::FromEnd::stackFence, stack_fence);
        store_field(m.linmem, Basedata::FromEnd::nativeStackFence, native_fence);
        store_field(m.linmem, Basedata::FromEnd::trapStackReentry, m.saved_trap_reentry);
        store_field(m.linmem, Basedata::FromEnd::trapHandlerPtr, m.saved_trap_handler);
        store_field(m.linmem, Basedata::FromEnd::lastFrameRefPtr, m.saved_frame_ref);
        store_bound(m.linmem, m.stack_pointer != nullptr ? m.stack_low : 0u);
    }
}

void warp_activation_leave(warp_activation_t* act) {
    for (uint32_t i = 0; i < act->count; ++i) {
        warp_activation_member_t& m = act->members[i];
        const warp_activation_outside_t& o = m.outside;
        if (m.stack_pointer != nullptr) {
            m.saved_stack_pointer = *m.stack_pointer;
            *m.stack_pointer = o.stack_pointer;
        }
        m.saved_trap_reentry = load_field(m.linmem, Basedata::FromEnd::trapStackReentry);
        m.saved_trap_handler = load_field(m.linmem, Basedata::FromEnd::trapHandlerPtr);
        m.saved_frame_ref = load_field(m.linmem, Basedata::FromEnd::lastFrameRefPtr);
        store_field(m.linmem, Basedata::FromEnd::stackFence, o.stack_fence);
        store_field(m.linmem, Basedata::FromEnd::nativeStackFence, o.native_stack_fence);
        store_field(m.linmem, Basedata::FromEnd::trapStackReentry, o.trap_reentry);
        store_field(m.linmem, Basedata::FromEnd::trapHandlerPtr, o.trap_handler);
        store_field(m.linmem, Basedata::FromEnd::lastFrameRefPtr, o.frame_ref);
        store_bound(m.linmem, o.shadow_stack_low);
    }
}
