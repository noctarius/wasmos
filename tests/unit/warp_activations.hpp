/* warp_activations.hpp - green-thread activations of a WARP link set for the
 * host unit suites (test_warp_interleave): calls into exports that suspend and
 * resume in any order, one at a time, each on a native stack of its own
 * (docs/architecture/32-coroutines-futures-promises.md, §52.3: a ring-3 stack
 * per coroutine).
 *
 * An activation is one call into an export of an instance of the loaded link
 * set (warp_link_set.hpp), made on a thread whose stack the suite places. The
 * suite's env.suspend import calls yield_to_driver on the activation's
 * thread, which hands a baton to the driver -- the suite's main thread -- and
 * waits until the driver hands it back: exactly one activation runs at a time,
 * as in an M:1 green-thread scheduler. The baton names an activation by a
 * token no other activation of the process ever gets, so a thread left
 * suspended by a failed case never runs again. */
#ifndef WASMOS_TESTS_WARP_ACTIVATIONS_HPP
#define WASMOS_TESTS_WARP_ACTIVATIONS_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "src/WasmModule/WasmModule.hpp"

namespace warp_activations {

/* Native stacks of kStackBytes each, in one mapping: stack(i) lies below
 * stack(i + 1), so a suite decides which activation's stack lies above
 * another's. */
constexpr size_t kStackBytes = 1024u * 1024u;
constexpr int kStacks = 4;

/* The lowest address of stack `i` (0 <= i < kStacks), or nullptr when the
 * mapping failed. */
uint8_t* stack(int i);

struct Runner;

struct Activation {
    int32_t id = 0;                   /* the fixture's activation id, env.suspend's argument */
    vb::WasmModule* module = nullptr; /* the instance it enters; nullptr: configure's */
    const char* entry = "task";       /* the export it calls */
    std::vector<int32_t> args;        /* its i32 arguments (one to three) */
    int stack_index = 0;              /* the native stack it runs on, stack(stack_index) */
    void* user = nullptr;             /* the suite's per-activation state */

    /* Filled while it runs. */
    Runner* runner = nullptr; /* its thread, from start until reset; the scheduler's */
    uint8_t* fence = nullptr; /* the stack fence of its export call, set before before_call */
    bool done = false;        /* its export call returned or threw */
    int32_t result = -1;
    bool trapped = false;   /* its call ended in a WARP trap: trap_code */
    uint32_t trap_code = 0; /* vb::TrapCode */
    std::string error;      /* what() of whatever its call threw */
};

/* What the suite does on an activation's thread right before its export call
 * and right after it returned or threw; empty for nothing. */
struct Hooks {
    std::function<void(Activation&)> before_call;
    std::function<void(Activation&)> after_call;
};

/* The hooks the next start uses, and the instance an activation enters unless
 * it names its own. */
void configure(vb::WasmModule* module, const Hooks& hooks);

/* start, resume and finish hand the baton to one activation and return once
 * it suspended or ended. Each returns false, with failure() saying why, when
 * the switch cannot be made or did not end as the call requires; none of them
 * waits for an activation that cannot hand the baton back. Every activation
 * whose thread ended is joined before they return. A switch fails when any
 * activation's export call ended on another activation's thread: a trap
 * unwound onto a native stack not its own. */

/* Starts `a` on its stack and runs it until it suspends or ends. Fails when
 * `a` was started before, when its stack is still held by an activation that
 * never ended (also one of an earlier case), or when its thread cannot be
 * created. */
bool start(Activation& a);

/* Runs suspended `a` until it suspends again or ends. Fails when `a` is not
 * suspended. */
bool resume(Activation& a);

/* Runs suspended `a` until it ends. Fails when `a` is not suspended, or when
 * it suspends again: its thread then stays blocked on its stack. */
bool finish(Activation& a);

/* Why the last failed start, resume or finish failed. */
const char* failure();

/* The started activation whose id is `id`, or nullptr. */
Activation* find(int32_t id);

/* On activation `id`'s thread, from env.suspend: hands the baton to the driver
 * and returns when the driver resumes `id`. Aborts when called on any other
 * thread. */
void yield_to_driver(int32_t id);

/* Forgets every activation of the case. Returns how many never ended: their
 * threads stay blocked for the rest of the process, are never resumed, and
 * keep their native stacks, which no later start is given. */
int reset();

} // namespace warp_activations

#endif
