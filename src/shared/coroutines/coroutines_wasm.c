/* coroutines_wasm.c - the stackless WASM coroutine runtime
 * (wasmos/coroutine_wasm.h; docs/architecture/32-coroutines-futures-promises.md
 * §51).
 *
 * The future/promise core and the scheduler are coroutines_core.c, compiled for
 * this runtime with WASMOS_COROUTINES_RUNTIME_WASM over the WASM records
 * (coroutines_wasm.h). What is WASM-specific is how a task runs and
 * suspends: a task is a resume function that records its own progress, is
 * called once per step, and gives the worker back by returning. Nothing here
 * captures a C/WASM call stack. */
#include "coroutines_wasm.h"

/* One step of a task. TASK_YIELDED leaves it READY again unless it parked
 * itself on a future during the step; any other return ends it: COMPLETE
 * resolves the completion future with the output value, a negative status
 * rejects it with itself, and a positive one other than YIELDED names no
 * failure and rejects it with WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS, so the
 * completion never stays PENDING behind a DEAD task. */
void wasmos_coroutines_resume(coroutines_runtime_t* runtime, coroutines_coroutine_t* coroutine) {
    uintptr_t value = 0;
    int32_t status = coroutine->resume(coroutine->user, &value);
    if (status == WASMOS_WASM_TASK_YIELDED) {
        if (coroutine->state == COROUTINES_RUNNING) {
            coroutine->state = COROUTINES_READY;
            coroutines_enqueue(runtime, coroutine);
        }
        return;
    }
    wasmos_coroutines_finish(coroutine, status, status, value);
}

/* A stackless task cannot be suspended inside a call: await reports
 * AWAIT_PENDING, and the task returns TASK_YIELDED to give the worker back. */
int wasmos_coroutines_park(coroutines_runtime_t* runtime, coroutines_coroutine_t* coroutine) {
    (void)runtime;
    (void)coroutine;
    return WASMOS_WASM_AWAIT_PENDING;
}

void wasmos_wasm_runtime_init(wasmos_wasm_runtime_t* runtime) {
    coroutines_runtime_init(runtime);
}

wasmos_future_t* wasmos_async_start(wasmos_wasm_runtime_t* runtime,
                                    wasmos_wasm_coroutine_t* coroutine,
                                    wasmos_wasm_task_resume_fn resume, void* user) {
    if (!runtime || !coroutine || !resume || !coroutines_startable(coroutine))
        return NULL;
    *coroutine = (wasmos_wasm_coroutine_t){.resume = resume, .user = user};
    return wasmos_coroutines_start(runtime, coroutine);
}

int wasmos_wasm_coroutine_run_budget(wasmos_wasm_runtime_t* runtime, size_t budget) {
    return wasmos_coroutines_run_budget(runtime, budget);
}

int wasmos_wasm_coroutine_run(wasmos_wasm_runtime_t* runtime) {
    return wasmos_coroutines_run_budget(runtime, (size_t)-1);
}

int wasmos_wasm_coroutine_yield(void) {
    return WASMOS_WASM_TASK_YIELDED;
}

int wasmos_wasm_coroutine_join(wasmos_wasm_coroutine_t* coroutine, int32_t* out_result) {
    return wasmos_coroutines_join(coroutine, out_result);
}
