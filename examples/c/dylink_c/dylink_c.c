/* dylink_c - a C main module that is not position-independent and takes the
 * service runtime from libsys.wlp and the C library from libc.wlp
 * (docs/architecture/41-dynamic-libraries.md, "Consumers in Other Languages").
 * It is a fixed-layout main module: the libraries are placed in its library
 * region, below its data, and it links neither libc.a nor libsys.a.
 *
 * The runtime in libsys.wlp resumes a task and dispatches a continuation whose
 * functions are in this module, through the link set's table. malloc is
 * libc.wlp's, and its heap is this module's own: a block lies between the
 * __heap_base this module exports and the end of its initial memory. The
 * standard streams are libc.wlp's too: the result line goes to stdout through
 * fprintf and is flushed, which a module that reaches no data of the library
 * can do because the streams are function values (Regression: #688). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wasmos/coroutine_wasm.h>

/* The end of this module's data, where its heap starts (wasm-ld). */
extern unsigned char __heap_base;

/* [link] initial_memory in linker.metadata. */
#define INITIAL_MEMORY (1024u * 1024u)
#define BLOCK_SIZE (384u * 1024u)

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

static int heap_is_this_modules(void) {
    unsigned char* block = malloc(BLOCK_SIZE);
    if (!block) {
        return 0;
    }
    uintptr_t at = (uintptr_t)block;
    int inside = at >= (uintptr_t)&__heap_base && at + BLOCK_SIZE <= INITIAL_MEMORY;
    free(block);
    return inside;
}

int main(void) {
    wasmos_wasm_runtime_t runtime;
    wasmos_wasm_coroutine_t task = {0};
    wasmos_future_continuation_t then = {0};
    counter_t counter = {0};
    wasmos_wasm_runtime_init(&runtime);
    wasmos_future_t* done = wasmos_async_start(&runtime, &task, count_to_three, &counter);
    wasmos_future_t* product = wasmos_future_then(&runtime, done, &then, times_six, NULL, NULL);
    wasmos_wasm_coroutine_run(&runtime);
    int32_t status = -1;
    uintptr_t value = 0;
    if (!product || !wasmos_future_poll(product, &status, &value)) {
        printf("dylink_c: not settled\n");
        return 1;
    }
    fprintf(stdout,
            "dylink_c: %d %u heap %s\n",
            counter.steps,
            (unsigned)value,
            heap_is_this_modules() ? "ok" : "elsewhere");
    fflush(stdout);
    return 0;
}
