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
 * as in an M:1 green-thread scheduler. */
#ifndef WASMOS_TESTS_WARP_ACTIVATIONS_HPP
#define WASMOS_TESTS_WARP_ACTIVATIONS_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <pthread.h>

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

struct Activation {
    int32_t id = 0;                   /* the fixture's activation id, env.suspend's argument */
    vb::WasmModule* module = nullptr; /* the instance it enters; nullptr: configure's */
    const char* entry = "task";       /* the export it calls */
    std::vector<int32_t> args;        /* its i32 arguments (one to three) */
    int stack_index = 0;              /* the native stack it runs on, stack(stack_index) */
    void* user = nullptr;             /* the suite's per-activation state */

    /* Filled while it runs. */
    pthread_t thread = {};
    uint8_t* fence = nullptr; /* the stack fence of its export call, set before before_call */
    bool started = false;
    bool done = false;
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

/* Starts `a` on its stack and runs it until it suspends or ends. Returns
 * false when its thread cannot be created. */
bool start(Activation& a);

/* Runs suspended `a` until it suspends again or ends. */
void resume(Activation& a);

/* Runs suspended `a` until it ends and joins its thread. */
void finish(Activation& a);

/* The started activation whose id is `id`, or nullptr. */
Activation* find(int32_t id);

/* On activation `id`'s thread, from env.suspend: hands the baton to the driver
 * and returns when the driver resumes `id`. */
void yield_to_driver(int32_t id);

/* Forgets every activation; their threads must have ended. */
void reset();

} // namespace warp_activations

#endif
