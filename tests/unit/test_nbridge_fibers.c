/* Host unit test for the fibers of the bridge runtime of a native payload
 * (src/libnbridge/native/nbridge.c and its switch, nbridge_switch_<arch>.S;
 * wasmos/nbridge.h; docs/architecture/41-dynamic-libraries.md, "Native-Backed
 * Libraries"): a bridged call runs on a fiber and finishes or suspends in a
 * callback, a suspended fiber resumes with the callback's result, a callback
 * may call the library again on another fiber, every fiber in use answers
 * NO_FIBER, a fiber that is not suspended cannot be resumed or abandoned, and a
 * finished fiber is free again.
 *
 * Green-thread coroutines of one process (docs/architecture/32, §52) each have
 * a native stack of their own and may leave a call to the same library
 * suspended in a callback, then resume them in any order: a fiber resumes on
 * whichever native stack resumes it, and returns there. The out-of-order case
 * runs each step on a thread of its own, a native stack of its own.
 *
 * The test defines the descriptor the loader fills (wasmos_native_lib.h):
 * WASMOS_NLIB_MAX_FIBERS slots of a 4 KiB gap and FIBER_STACK bytes. The gap
 * is where the loader leaves its guard page; it stays accessible here, as a
 * host page may be larger than 4 KiB, and no case overflows a stack. The
 * linear memory is a static
 * buffer holding the reply record. Each case returns 0 to pass or __LINE__ to
 * fail (test_shuffle.h). */
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "nbridge_internal.h"
#include "test_shuffle.h"
#include "wasmos/nbridge.h"
#include "wasmos_status.h"

#define FIBER_STACK 0x10000u
#define FIBER_SLOT (FIBER_STACK + 4096u)
#define REPLY 64u

wasmos_nlib_descriptor_t wasmos_nlib_descriptor = {
    WASMOS_NLIB_MAGIC, WASMOS_NLIB_ABI_VERSION, 0u, FIBER_STACK, 0u, 0u, 0u, 0u};

static uint8_t g_linmem[4096] __attribute__((aligned(16)));

static wasmos_nlib_reply_t* reply(void) {
    return (wasmos_nlib_reply_t*)(void*)(g_linmem + REPLY);
}

/* The fiber slot `address` lies on, or -1 when it is on none. */
static int fiber_slot_of(uintptr_t address) {
    uintptr_t base = (uintptr_t)wasmos_nlib_descriptor.fiber_base;
    if (address < base || address >= base + (uintptr_t)WASMOS_NLIB_MAX_FIBERS * FIBER_SLOT) {
        return -1;
    }
    uintptr_t offset = address - base;
    if (offset % FIBER_SLOT < 4096u) {
        return -1; /* the guard page */
    }
    return (int)(offset / FIBER_SLOT);
}

/* Where the latest body ran: the fiber slot of one of its locals, and whether
 * wasmos_nbridge_on_fiber said so. */
static int g_body_slot;
static int g_body_on_fiber;

static void note_stack(void) {
    volatile uint8_t marker = 0;
    g_body_slot = fiber_slot_of((uintptr_t)&marker);
    g_body_on_fiber = wasmos_nbridge_on_fiber();
}

/* args[0] + args[1]. */
static uint64_t body_add(const uint64_t* args) {
    note_stack();
    return args[0] + args[1];
}

/* Suspends in callback args[2] with args[0] and args[1]; returns the
 * callback's result plus 3 * args[0], kept on the fiber's stack across the
 * suspension. */
static uint64_t body_callback(const uint64_t* args) {
    volatile uint64_t kept = args[0] * 3u;
    uint64_t callback_args[2] = {args[0], args[1]};
    note_stack();
    uint64_t result = wasmos_nbridge_callback((uint32_t)args[2], callback_args, 2u);
    return result + kept;
}

static int32_t call(wasmos_nbridge_body_t body, uint64_t a, uint64_t b, uint64_t c) {
    uint64_t args[3] = {a, b, c};
    return wasmos_nbridge_enter(body, args, 3u, g_linmem, REPLY);
}

/* Starts body_callback(seed, seed + 1, callback) and checks that it suspended
 * in that callback with those arguments. Returns its fiber, or 0. */
static uint32_t suspend_in_callback(uint64_t seed, uint32_t callback) {
    memset(reply(), 0xA5, sizeof(wasmos_nlib_reply_t));
    if (call(body_callback, seed, seed + 1u, callback) != WASMOS_NLIB_CALLBACK ||
        reply()->callback != callback || reply()->args[0] != seed ||
        reply()->args[1] != seed + 1u || reply()->args[2] != 0u || reply()->value != 0u) {
        return 0u;
    }
    return reply()->fiber;
}

/* Resumes `fiber` with `value` and returns the finished body's result, or
 * UINT64_MAX when it did not finish. */
static uint64_t resume_to_done(uint32_t fiber, uint64_t value) {
    if (wasmos_nbridge_resume(fiber, value, g_linmem, REPLY) != WASMOS_NLIB_DONE) {
        return UINT64_MAX;
    }
    return reply()->value;
}

static void use_fibers(uint32_t count) {
    wasmos_nlib_descriptor.fiber_count = count;
}

static int test_a_call_runs_to_completion_on_a_fiber(void) {
    use_fibers(WASMOS_NLIB_MAX_FIBERS);
    g_body_slot = -1;
    if (call(body_add, 40u, 2u, 0u) != WASMOS_NLIB_DONE || reply()->value != 42u) {
        return __LINE__;
    }
    if (g_body_slot < 0 || !g_body_on_fiber || wasmos_nbridge_on_fiber()) {
        return __LINE__;
    }
    return wasmos_nbridge_linmem() == g_linmem ? 0 : __LINE__;
}

static int test_a_callback_suspends_the_fiber_until_it_is_resumed(void) {
    use_fibers(WASMOS_NLIB_MAX_FIBERS);
    uint32_t fiber = suspend_in_callback(5u, 3u);
    if (fiber == 0u || fiber > WASMOS_NLIB_MAX_FIBERS || wasmos_nbridge_on_fiber()) {
        return __LINE__;
    }
    return resume_to_done(fiber, 100u) == 100u + 15u ? 0 : __LINE__;
}

/* A callback that calls the library again: the nested call runs on another
 * fiber and finishes while the first stays suspended (doc 41, "Fibers and
 * callbacks"), which then resumes with its own state. */
static int test_a_call_from_a_callback_takes_another_fiber(void) {
    use_fibers(WASMOS_NLIB_MAX_FIBERS);
    uint32_t outer = suspend_in_callback(7u, 1u);
    int outer_slot = g_body_slot;
    if (outer == 0u || outer_slot != (int)outer - 1) {
        return __LINE__;
    }
    if (call(body_add, 1u, 2u, 0u) != WASMOS_NLIB_DONE || reply()->value != 3u || g_body_slot < 0 ||
        g_body_slot == outer_slot) {
        return __LINE__;
    }
    return resume_to_done(outer, 1000u) == 1000u + 21u ? 0 : __LINE__;
}

/* One step of the out-of-order case, on a thread of its own. */
typedef struct {
    int (*step)(void);
    int rc;
} step_t;

static void* run_step(void* arg) {
    step_t* s = (step_t*)arg;
    s->rc = s->step();
    return 0;
}

/* Runs `step` on a new thread, a native stack of its own. */
static int on_own_stack(int (*step)(void)) {
    step_t s = {step, -1};
    pthread_t thread;
    if (pthread_create(&thread, 0, run_step, &s) != 0 || pthread_join(thread, 0) != 0) {
        return __LINE__;
    }
    return s.rc;
}

static uint32_t g_fiber_a;
static uint32_t g_fiber_b;

static int step_a_suspends(void) {
    g_fiber_a = suspend_in_callback(10u, 1u);
    return g_fiber_a != 0u ? 0 : __LINE__;
}

static int step_b_finishes_one_call_and_suspends_another(void) {
    if (call(body_add, 20u, 22u, 0u) != WASMOS_NLIB_DONE || reply()->value != 42u) {
        return __LINE__;
    }
    g_fiber_b = suspend_in_callback(30u, 2u);
    return g_fiber_b != 0u && g_fiber_b != g_fiber_a ? 0 : __LINE__;
}

static int step_a_resumes(void) {
    return resume_to_done(g_fiber_a, 500u) == 500u + 30u ? 0 : __LINE__;
}

static int step_b_resumes(void) {
    return resume_to_done(g_fiber_b, 700u) == 700u + 90u ? 0 : __LINE__;
}

/* Two coroutines' calls into one library, suspended in callbacks: A's fiber
 * suspends, B's call on another native stack finishes one call and suspends
 * another, then A's fiber resumes first, out of LIFO order, on a third native
 * stack, and B's on a fourth. Each finishes with its own result: every
 * switch into a fiber saves the native stack it came from. */
static int test_suspended_fibers_resume_out_of_order_on_other_native_stacks(void) {
    use_fibers(WASMOS_NLIB_MAX_FIBERS);
    int rc = on_own_stack(step_a_suspends);
    if (rc == 0) {
        rc = on_own_stack(step_b_finishes_one_call_and_suspends_another);
    }
    if (rc == 0) {
        rc = on_own_stack(step_a_resumes);
    }
    if (rc == 0) {
        rc = on_own_stack(step_b_resumes);
    }
    return rc;
}

static int test_every_fiber_in_use_answers_no_fiber(void) {
    use_fibers(2u);
    uint32_t first = suspend_in_callback(1u, 1u);
    uint32_t second = suspend_in_callback(2u, 1u);
    if (first == 0u || second == 0u || first == second) {
        return __LINE__;
    }
    if (call(body_add, 1u, 1u, 0u) != WASMOS_ERR_NLIB_NO_FIBER) {
        return __LINE__;
    }
    /* An abandoned fiber is free again; its frames are discarded. */
    if (wasmos_nbridge_abandon(first) != 0 || wasmos_nbridge_abandon(second) != 0) {
        return __LINE__;
    }
    if (call(body_add, 1u, 1u, 0u) != WASMOS_NLIB_DONE || reply()->value != 2u) {
        return __LINE__;
    }
    return 0;
}

static int test_a_fiber_that_is_not_suspended_cannot_be_resumed(void) {
    use_fibers(4u);
    uint32_t ids[] = {0u, 1u, 4u, 5u, WASMOS_NLIB_MAX_FIBERS + 1u, UINT32_MAX};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        if (wasmos_nbridge_resume(ids[i], 0u, g_linmem, REPLY) != WASMOS_ERR_NLIB_BAD_FIBER ||
            wasmos_nbridge_abandon(ids[i]) != WASMOS_ERR_NLIB_BAD_FIBER) {
            return __LINE__;
        }
    }
    /* A fiber that finished is free, not suspended. */
    uint32_t fiber = suspend_in_callback(3u, 1u);
    if (fiber == 0u || resume_to_done(fiber, 0u) != 9u) {
        return __LINE__;
    }
    if (wasmos_nbridge_resume(fiber, 0u, g_linmem, REPLY) != WASMOS_ERR_NLIB_BAD_FIBER ||
        wasmos_nbridge_abandon(fiber) != WASMOS_ERR_NLIB_BAD_FIBER) {
        return __LINE__;
    }
    return 0;
}

static int test_a_finished_fiber_is_reused(void) {
    use_fibers(1u);
    for (uint64_t i = 0; i < 3ull * WASMOS_NLIB_MAX_FIBERS; ++i) {
        if (call(body_add, i, 1u, 0u) != WASMOS_NLIB_DONE || reply()->value != i + 1u ||
            g_body_slot != 0) {
            return __LINE__;
        }
    }
    for (uint64_t i = 0; i < 3u; ++i) {
        uint32_t fiber = suspend_in_callback(i, 1u);
        if (fiber != 1u || resume_to_done(fiber, 1u) != 1u + 3u * i) {
            return __LINE__;
        }
    }
    return 0;
}

/* A reply record past the linear memory native code may address is refused
 * before any fiber runs or changes state. */
static int test_a_reply_outside_the_linear_memory_is_refused(void) {
    use_fibers(1u);
    uint32_t outside = (uint32_t)(WASMOS_NLIB_LINMEM_LIMIT - 8u);
    uint64_t args[1] = {0u};
    if (wasmos_nbridge_enter(body_add, args, 1u, g_linmem, outside) !=
            WASMOS_ERR_NLIB_BAD_POINTER ||
        wasmos_nbridge_enter(body_add, args, WASMOS_NBRIDGE_MAX_ARGS + 1u, g_linmem, REPLY) !=
            WASMOS_ERR_NLIB_BAD_POINTER) {
        return __LINE__;
    }
    uint32_t fiber = suspend_in_callback(4u, 1u);
    if (fiber == 0u ||
        wasmos_nbridge_resume(fiber, 0u, g_linmem, outside) != WASMOS_ERR_NLIB_BAD_POINTER) {
        return __LINE__;
    }
    return resume_to_done(fiber, 2u) == 2u + 12u ? 0 : __LINE__;
}

int main(void) {
    size_t bytes = (size_t)WASMOS_NLIB_MAX_FIBERS * FIBER_SLOT;
    uint8_t* region =
        (uint8_t*)mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (region == MAP_FAILED) {
        printf("test_nbridge_fibers: mmap failed\n");
        return 1;
    }
    wasmos_nlib_descriptor.fiber_base = (uint64_t)(uintptr_t)region;
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_call_runs_to_completion_on_a_fiber),
        WASMOS_TEST_CASE(test_a_callback_suspends_the_fiber_until_it_is_resumed),
        WASMOS_TEST_CASE(test_a_call_from_a_callback_takes_another_fiber),
        WASMOS_TEST_CASE(test_suspended_fibers_resume_out_of_order_on_other_native_stacks),
        WASMOS_TEST_CASE(test_every_fiber_in_use_answers_no_fiber),
        WASMOS_TEST_CASE(test_a_fiber_that_is_not_suspended_cannot_be_resumed),
        WASMOS_TEST_CASE(test_a_finished_fiber_is_reused),
        WASMOS_TEST_CASE(test_a_reply_outside_the_linear_memory_is_refused),
    };
    return wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0])));
}
