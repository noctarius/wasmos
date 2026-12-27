/* coroutines_native.c - the stackful native coroutine runtime
 * (wasmos/coroutine_native.h; docs/architecture/32-coroutines-futures-promises.md
 * §50).
 *
 * The future/promise core and the scheduler are coroutines_core.h, instantiated
 * here over the native records. What is native-specific is the execution
 * context: a coroutine owns a caller-supplied stack, and the worker moves
 * between that stack and the scheduler's by saving and restoring the
 * callee-saved registers (wasmos_native_coroutine_context_switch,
 * coroutines_<arch>.S). This file prepares a stack to enter the coroutine's
 * entry function and makes the switches: resume, park (await), yield and
 * exit. */
#include "wasmos/coroutine_native.h"

#if (!defined(__x86_64__) && !defined(__aarch64__)) || defined(__wasm__)
#error "native coroutines require x86_64 or aarch64 native code"
#endif

typedef wasmos_native_coroutine_runtime_t coroutines_runtime_t;
typedef wasmos_native_coroutine_t coroutines_coroutine_t;

enum {
    COROUTINES_NEW = WASMOS_NATIVE_COROUTINE_NEW,
    COROUTINES_READY = WASMOS_NATIVE_COROUTINE_READY,
    COROUTINES_RUNNING = WASMOS_NATIVE_COROUTINE_RUNNING,
    COROUTINES_WAITING = WASMOS_NATIVE_COROUTINE_WAITING,
    COROUTINES_DEAD = WASMOS_NATIVE_COROUTINE_DEAD,
};

#include "coroutines_core.h"

/* Saves the callee-saved registers, stack pointer and resume address into
 * `from` and continues at `to` (coroutines_<arch>.S). */
extern void wasmos_native_coroutine_context_switch(wasmos_native_coroutine_context_t* from,
                                                   const wasmos_native_coroutine_context_t* to);

#define WASMOS_NATIVE_COROUTINE_MIN_STACK 1024u

#if defined(__x86_64__)
_Static_assert(offsetof(wasmos_native_coroutine_context_t, rsp) == 0u,
               "context-switch assembly offset for rsp changed");
_Static_assert(offsetof(wasmos_native_coroutine_context_t, rbx) == 8u,
               "context-switch assembly offset for rbx changed");
_Static_assert(offsetof(wasmos_native_coroutine_context_t, rip) == 56u,
               "context-switch assembly offset for rip changed");
_Static_assert(sizeof(wasmos_native_coroutine_context_t) == 64u,
               "context-switch assembly context size changed");
#elif defined(__aarch64__)
_Static_assert(offsetof(wasmos_native_coroutine_context_t, sp) == 0u,
               "context-switch assembly offset for sp changed");
_Static_assert(offsetof(wasmos_native_coroutine_context_t, x19) == 8u,
               "context-switch assembly offset for x19 changed");
_Static_assert(offsetof(wasmos_native_coroutine_context_t, x30) == 96u,
               "context-switch assembly offset for x30 changed");
_Static_assert(sizeof(wasmos_native_coroutine_context_t) == 104u,
               "context-switch assembly context size changed");
#endif

/* Enters the coroutine's context; returns when it switches back to the
 * scheduler by yielding, parking on a future, or exiting. */
static void coroutines_resume(coroutines_runtime_t* runtime, coroutines_coroutine_t* coroutine) {
    wasmos_native_coroutine_context_switch(&runtime->scheduler_context, &coroutine->context);
}

/* Switches back to the scheduler; returns 0 once a settlement has made the
 * coroutine ready and the run loop has resumed it. */
static int coroutines_park(coroutines_runtime_t* runtime, coroutines_coroutine_t* coroutine) {
    wasmos_native_coroutine_context_switch(&coroutine->context, &runtime->scheduler_context);
    return 0;
}

/* First code a freshly spawned coroutine runs on its own stack. The run loop
 * publishes the runtime and its current coroutine before switching here, so
 * the stack carries no bootstrap record. Returning from the entry function is
 * exit(0). */
static void coroutine_trampoline(void) {
    coroutines_coroutine_t* coroutine;

    __asm__ volatile("" : : : "memory");
    coroutine = coroutines_current();
    if (!coroutine || !coroutine->entry)
        __builtin_trap();
    coroutine->entry(coroutine->arg);
    wasmos_native_coroutine_exit(0);
}

void wasmos_native_coroutine_runtime_init(wasmos_native_coroutine_runtime_t* runtime) {
    coroutines_runtime_init(runtime);
}

int wasmos_native_coroutine_spawn(wasmos_native_coroutine_runtime_t* runtime,
                                  wasmos_native_coroutine_t* coroutine, void* stack_base,
                                  size_t stack_size, wasmos_native_coroutine_entry_t entry,
                                  void* arg) {
    uintptr_t top;

    if (!runtime || !coroutine || !stack_base || stack_size < WASMOS_NATIVE_COROUTINE_MIN_STACK ||
        !entry || !coroutines_startable(coroutine))
        return -1;
    top = ((uintptr_t)stack_base + stack_size) & ~(uintptr_t)0xFu;
#if defined(__x86_64__)
    /* The trampoline is entered by a jump with the stack 16-byte aligned plus
     * one return-address slot, as after a call (SysV §3.2.2); the slot holds 0
     * as the end of the frame chain. */
    if (top <= (uintptr_t)stack_base + sizeof(uintptr_t))
        return -1;
    top -= sizeof(uintptr_t);
    *(uintptr_t*)top = 0;
#elif defined(__aarch64__)
    if (top <= (uintptr_t)stack_base)
        return -1;
#endif
    coroutine->context = (wasmos_native_coroutine_context_t){0};
#if defined(__x86_64__)
    coroutine->context.rsp = top;
    coroutine->context.rip = (uintptr_t)coroutine_trampoline;
#elif defined(__aarch64__)
    coroutine->context.sp = top;
    coroutine->context.x30 = (uintptr_t)coroutine_trampoline;
#endif
    coroutine->entry = entry;
    coroutine->arg = arg;
    (void)coroutines_start(runtime, coroutine);
    return 0;
}

wasmos_future_t* wasmos_async_start(wasmos_native_coroutine_runtime_t* runtime,
                                    wasmos_native_coroutine_t* coroutine, void* stack_base,
                                    size_t stack_size, wasmos_native_coroutine_entry_t entry,
                                    void* arg) {
    if (wasmos_native_coroutine_spawn(runtime, coroutine, stack_base, stack_size, entry, arg) != 0)
        return NULL;
    return &coroutine->completion;
}

int wasmos_native_coroutine_run_budget(wasmos_native_coroutine_runtime_t* runtime, size_t budget) {
    return coroutines_run_budget(runtime, budget);
}

int wasmos_native_coroutine_run(wasmos_native_coroutine_runtime_t* runtime) {
    return coroutines_run_budget(runtime, (size_t)-1);
}

bool wasmos_native_coroutine_runtime_has_ready(const wasmos_native_coroutine_runtime_t* runtime) {
    return runtime && (runtime->ready_head != NULL || runtime->continuation_head != NULL);
}

void wasmos_native_coroutine_yield(void) {
    coroutines_runtime_t* runtime = g_current_runtime;
    coroutines_coroutine_t* coroutine = coroutines_current();

    if (!coroutine || coroutine->state != COROUTINES_RUNNING)
        __builtin_trap();
    coroutine->state = COROUTINES_READY;
    coroutines_enqueue(runtime, coroutine);
    wasmos_native_coroutine_context_switch(&coroutine->context, &runtime->scheduler_context);
}

void wasmos_native_coroutine_exit(int32_t result) {
    coroutines_runtime_t* runtime = g_current_runtime;
    coroutines_coroutine_t* coroutine = coroutines_current();

    if (!coroutine || coroutine->state != COROUTINES_RUNNING)
        __builtin_trap();
    /* A negative result rejects the completion future with itself; a
     * non-negative one resolves it with the result as the value (§49.2). */
    coroutines_finish(coroutine, result, result < 0 ? result : 0, (uintptr_t)result);
    wasmos_native_coroutine_context_switch(&coroutine->context, &runtime->scheduler_context);
    __builtin_trap();
}

int wasmos_native_coroutine_join(wasmos_native_coroutine_t* coroutine, int32_t* out_result) {
    return coroutines_join(coroutine, out_result);
}
