/* libsys_pie - a position-independent main module that takes the service
 * runtime from libsys.wlp (docs/architecture/41-dynamic-libraries.md): the
 * runtime in libsys.wlp resumes a task and dispatches a continuation whose
 * functions are in the main module, through the link set's table. */
#include <stdio.h>
#include <wasmos/coroutine_wasm.h>

typedef struct {
    int steps;
} counter_t;

static int32_t count_to_three(void* user, uintptr_t* out_value) {
    counter_t* c = user;
    if (++c->steps < 3) {
        return wasmos_wasm_coroutine_yield();
    }
    *out_value = 7u;
    return WASMOS_WASM_TASK_COMPLETE;
}

static int32_t times_six(void* user, uintptr_t value, uintptr_t* out_value) {
    (void)user;
    *out_value = value * 6u;
    return 0;
}

int main(void) {
    wasmos_wasm_runtime_t runtime;
    wasmos_wasm_coroutine_t task;
    wasmos_future_continuation_t then = {0};
    counter_t counter = {0};
    wasmos_wasm_runtime_init(&runtime);
    task = (wasmos_wasm_coroutine_t){0};
    wasmos_future_t* done = wasmos_async_start(&runtime, &task, count_to_three, &counter);
    wasmos_future_t* product = wasmos_future_then(&runtime, done, &then, times_six, NULL, NULL);
    wasmos_wasm_coroutine_run(&runtime);
    int32_t status = -1;
    uintptr_t value = 0;
    if (!product || !wasmos_future_poll(product, &status, &value)) {
        printf("libsys_pie: not settled\n");
        return 1;
    }
    printf("libsys_pie: %d %u %d\n", counter.steps, (unsigned)value, (int)status);
    return 0;
}
