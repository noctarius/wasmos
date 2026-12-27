/* coroutines_core.h - the interface between the shared coroutine core
 * (coroutines_core.c) and the runtime it is compiled for
 * (docs/architecture/32-coroutines-futures-promises.md §49.3).
 *
 * Internal to src/shared/coroutines. A runtime's glue header
 * (coroutines_wasm.h, coroutines_native.h) includes it after declaring:
 *
 *   coroutines_runtime_t    the runtime record, with the fields `current`,
 *                           `ready_head`, `ready_tail`, `continuation_head`,
 *                           `continuation_tail` and `running`;
 *   coroutines_coroutine_t  the coroutine record, with the fields `runtime`,
 *                           `next`, `wait_next`, `state`, `result`,
 *                           `completion` and `completion_promise`;
 *   COROUTINES_NEW, _READY, _RUNNING, _WAITING, _DEAD
 *                           its coroutine states.
 *
 * The functions declared here cross the two translation units of one runtime
 * and nothing else: they have hidden visibility, so a shared library that
 * links the runtime (libc.wlp) does not export them, and the
 * wasmos_coroutines_ prefix keeps them apart from every public symbol. */
#ifndef WASMOS_COROUTINES_CORE_H
#define WASMOS_COROUTINES_CORE_H

#define WASMOS_COROUTINES_INTERNAL __attribute__((visibility("hidden")))

/* ---- defined by the runtime file ---------------------------------------- */

/* Runs one step of `coroutine`, which the run loop has just made RUNNING and
 * the runtime's `current`. On return the coroutine has given the worker back:
 * it is READY again (queued), WAITING on a future, or DEAD with its completion
 * settled (wasmos_coroutines_finish). A stackful runtime switches to the
 * coroutine's context; a stackless one calls its resume function and
 * interprets the result. */
WASMOS_COROUTINES_INTERNAL void wasmos_coroutines_resume(coroutines_runtime_t* runtime,
                                                         coroutines_coroutine_t* coroutine);

/* Gives the worker back after wasmos_future_await() parked `coroutine` on a
 * pending future (state WAITING, linked on the future's waiter list). Returns 0
 * once the coroutine is running again after the future settled, which only a
 * stackful runtime can do; a stackless runtime returns the positive code
 * wasmos_future_await() hands its caller instead of a result
 * (WASMOS_WASM_AWAIT_PENDING). */
WASMOS_COROUTINES_INTERNAL int wasmos_coroutines_park(coroutines_runtime_t* runtime,
                                                      coroutines_coroutine_t* coroutine);

/* ---- defined by coroutines_core.c --------------------------------------- */

/* The coroutine the run loop is resuming on this worker, or NULL outside a
 * resume. */
WASMOS_COROUTINES_INTERNAL coroutines_coroutine_t* wasmos_coroutines_current(void);

/* Queues a startable record (coroutines_startable), whose runtime-specific
 * fields the caller has already set, READY on `runtime` and returns its
 * completion future, bound to that runtime. */
WASMOS_COROUTINES_INTERNAL wasmos_future_t*
wasmos_coroutines_start(coroutines_runtime_t* runtime, coroutines_coroutine_t* coroutine);

/* Marks a coroutine DEAD with `result` as its recorded result and settles its
 * completion future by the contract of §49.2: a `status` of 0 resolves it with
 * `value`, a negative one rejects it with itself, and a positive one names no
 * failure and rejects it with WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS. */
WASMOS_COROUTINES_INTERNAL void wasmos_coroutines_finish(coroutines_coroutine_t* coroutine,
                                                         int32_t result, int32_t status,
                                                         uintptr_t value);

/* Resumes at most `budget` ready coroutines, then dispatches queued
 * continuations until that queue is empty; a coroutine made ready by a
 * continuation is resumed while budget remains. Returns the number of resumes,
 * or -1 for a NULL runtime or a run already in progress on it. */
WASMOS_COROUTINES_INTERNAL int wasmos_coroutines_run_budget(coroutines_runtime_t* runtime,
                                                            size_t budget);

/* Awaits a coroutine's completion future: 0 with the completion value written
 * to out_result for one that finished, its negative status for one that
 * failed, or what wasmos_future_await() returns while it is still running. */
WASMOS_COROUTINES_INTERNAL int wasmos_coroutines_join(coroutines_coroutine_t* coroutine,
                                                      int32_t* out_result);

/* ---- inline helpers ------------------------------------------------------ */

static inline void coroutines_runtime_init(coroutines_runtime_t* runtime) {
    if (runtime)
        *runtime = (coroutines_runtime_t){0};
}

/* Whether a coroutine record may be (re)started: only a fresh or a finished
 * one. A queued, running or waiting record is linked through its `next` or
 * `wait_next` field, which a restart would overwrite. */
static inline bool coroutines_startable(const coroutines_coroutine_t* coroutine) {
    return coroutine->state == COROUTINES_NEW || coroutine->state == COROUTINES_DEAD;
}

/* Appends `coroutine` to the ready queue of `runtime`; callers pass the
 * coroutine's own runtime. */
static inline void coroutines_enqueue(coroutines_runtime_t* runtime,
                                      coroutines_coroutine_t* coroutine) {
    coroutine->next = NULL;
    if (runtime->ready_tail)
        runtime->ready_tail->next = coroutine;
    else
        runtime->ready_head = coroutine;
    runtime->ready_tail = coroutine;
}

#endif /* WASMOS_COROUTINES_CORE_H */
