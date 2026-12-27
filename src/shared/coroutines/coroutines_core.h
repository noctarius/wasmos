/* coroutines_core.h - the future/promise core and the cooperative scheduler
 * shared by the native and the WASM coroutine runtimes
 * (docs/architecture/32-coroutines-futures-promises.md §49).
 *
 * This file is the implementation of everything both runtimes do the same way:
 * settlement, waiters, then/then_flat, race/all, continuation dispatch and
 * cancellation, the ready queue, the run loop, task start bookkeeping and join.
 * It is not compiled on its own. Each runtime has one translation unit that
 * instantiates it over that runtime's record types, which keep the layouts
 * their public headers and language bindings fix:
 *
 *   coroutines_wasm.c    the stackless WASM runtime (wasmos/coroutine_wasm.h)
 *   coroutines_native.c  the stackful native runtime (wasmos/coroutine_native.h)
 *                        over coroutines_<arch>.S
 *
 * Before including this file a runtime's translation unit includes its public
 * header and declares:
 *
 *   coroutines_runtime_t    its runtime record, with the fields `current`,
 *                           `ready_head`, `ready_tail`, `continuation_head`,
 *                           `continuation_tail` and `running`;
 *   coroutines_coroutine_t  its coroutine record, with the fields `runtime`,
 *                           `next`, `wait_next`, `state`, `result`,
 *                           `completion` and `completion_promise`;
 *   COROUTINES_NEW, _READY, _RUNNING, _WAITING, _DEAD
 *                           its coroutine states.
 *
 * and, after including it, defines the two operations whose mechanism differs
 * (coroutines_resume and coroutines_park, declared below). Everything else a
 * runtime exports is a thin wrapper over the static functions here.
 *
 * The core is single-worker and freestanding: it takes no lock, allocates
 * nothing and calls nothing outside this file and the two hooks. */
#ifndef WASMOS_COROUTINES_CORE_H
#define WASMOS_COROUTINES_CORE_H

/* Runs one step of `coroutine`, which the run loop has just made RUNNING and
 * the runtime's `current`. On return the coroutine has given the worker back:
 * it is READY again (queued), WAITING on a future, or DEAD with its completion
 * settled (coroutines_finish). A stackful runtime switches to the coroutine's
 * context; a stackless one calls its resume function and interprets the
 * result. */
static void coroutines_resume(coroutines_runtime_t* runtime, coroutines_coroutine_t* coroutine);

/* Gives the worker back after wasmos_future_await() parked `coroutine` on a
 * pending future (state WAITING, linked on the future's waiter list). Returns 0
 * once the coroutine is running again after the future settled, which only a
 * stackful runtime can do; a stackless runtime returns the positive code
 * wasmos_future_await() hands its caller instead of a result
 * (WASMOS_WASM_AWAIT_PENDING). */
static int coroutines_park(coroutines_runtime_t* runtime, coroutines_coroutine_t* coroutine);

/* The runtime whose run loop is resuming a coroutine on this worker, or NULL
 * outside a resume. A process links one copy of the core per runtime kind, and
 * the worker is single-threaded, so ordinary static storage holds it; a run
 * loop started from inside a coroutine restores the outer runtime when its
 * resume returns. Callee-saved registers are not used for it: C code is free
 * to reuse them while a coroutine runs. */
static coroutines_runtime_t* g_current_runtime;

/* The coroutine on this worker, or NULL outside a resume. */
static coroutines_coroutine_t* coroutines_current(void) {
    return g_current_runtime ? g_current_runtime->current : NULL;
}

static void coroutines_enqueue(coroutines_runtime_t* runtime, coroutines_coroutine_t* coroutine) {
    coroutine->next = NULL;
    if (runtime->ready_tail)
        runtime->ready_tail->next = coroutine;
    else
        runtime->ready_head = coroutine;
    runtime->ready_tail = coroutine;
}

static coroutines_coroutine_t* coroutines_dequeue(coroutines_runtime_t* runtime) {
    coroutines_coroutine_t* coroutine = runtime->ready_head;
    if (!coroutine)
        return NULL;
    runtime->ready_head = coroutine->next;
    if (!runtime->ready_head)
        runtime->ready_tail = NULL;
    coroutine->next = NULL;
    return coroutine;
}

/* Makes a coroutine parked on a settled future runnable. A coroutine in any
 * other state is left alone, so a waiter is queued at most once. */
static void coroutines_make_ready(coroutines_coroutine_t* coroutine) {
    if (coroutine && coroutine->state == COROUTINES_WAITING) {
        coroutine->state = COROUTINES_READY;
        coroutines_enqueue(coroutine->runtime, coroutine);
    }
}

static void continuation_enqueue(coroutines_runtime_t* runtime,
                                 wasmos_future_continuation_t* continuation) {
    continuation->next = NULL;
    if (runtime->continuation_tail)
        runtime->continuation_tail->next = continuation;
    else
        runtime->continuation_head = continuation;
    runtime->continuation_tail = continuation;
}

static wasmos_future_continuation_t* continuation_dequeue(coroutines_runtime_t* runtime) {
    wasmos_future_continuation_t* continuation = runtime->continuation_head;
    if (!continuation)
        return NULL;
    runtime->continuation_head = continuation->next;
    if (!runtime->continuation_head)
        runtime->continuation_tail = NULL;
    continuation->next = NULL;
    return continuation;
}

/* Queues an active continuation for dispatch by the run loop. A future with
 * continuations is always bound to a runtime (then() binds it); a NULL runtime
 * queues nothing. */
static void continuation_schedule(coroutines_runtime_t* runtime,
                                  wasmos_future_continuation_t* continuation) {
    if (runtime && continuation && continuation->active)
        continuation_enqueue(runtime, continuation);
}

static void coroutines_runtime_init(coroutines_runtime_t* runtime) {
    if (runtime)
        *runtime = (coroutines_runtime_t){0};
}

/* ---- futures and promises ------------------------------------------------ */

void wasmos_future_init(wasmos_future_t* future, wasmos_promise_t* promise) {
    if (!future || !promise)
        return;
    *future = (wasmos_future_t){.state = WASMOS_FUTURE_PENDING};
    promise->future = future;
}

/* Settles the promise's future exactly once: publishes the outcome, makes every
 * parked waiter runnable and queues every registered continuation. Nothing user
 * supplied runs here; callbacks run from the run loop. */
static bool promise_complete(wasmos_promise_t* promise, int32_t status, uintptr_t value) {
    wasmos_future_t* future = promise ? promise->future : NULL;
    coroutines_coroutine_t* waiter;
    wasmos_future_continuation_t* continuation;
    if (!future || future->state != WASMOS_FUTURE_PENDING)
        return false;
    future->state = status == 0 ? WASMOS_FUTURE_READY : WASMOS_FUTURE_FAILED;
    future->status = status;
    future->value = value;
    waiter = future->waiters;
    future->waiters = NULL;
    while (waiter) {
        coroutines_coroutine_t* next = waiter->wait_next;
        waiter->wait_next = NULL;
        coroutines_make_ready(waiter);
        waiter = next;
    }
    continuation = future->continuations;
    future->continuations = NULL;
    while (continuation) {
        wasmos_future_continuation_t* next = continuation->next;
        continuation_schedule(future->runtime, continuation);
        continuation = next;
    }
    return true;
}

bool wasmos_promise_resolve(wasmos_promise_t* promise, uintptr_t value) {
    return promise_complete(promise, 0, value);
}

bool wasmos_promise_reject(wasmos_promise_t* promise, int32_t status) {
    return status < 0 && promise_complete(promise, status, 0);
}

bool wasmos_future_poll(const wasmos_future_t* future, int32_t* out_status, uintptr_t* out_value) {
    if (!future || future->state == WASMOS_FUTURE_PENDING)
        return false;
    if (out_status)
        *out_status = future->status;
    if (out_value)
        *out_value = future->value;
    return true;
}

/* TODO(#664): wasmos_future_await, the runtimes' join and run_budget, and the
 * native spawn refuse misuse (no future, no running coroutine, another runtime,
 * re-entry, an invalid spawn argument) with a bare -1, which a caller of await
 * or join cannot tell from a future rejected with -1. */
int wasmos_future_await(wasmos_future_t* future, uintptr_t* out_value) {
    if (!future)
        return -1;
    if (future->state == WASMOS_FUTURE_PENDING) {
        coroutines_runtime_t* runtime = g_current_runtime;
        coroutines_coroutine_t* coroutine = coroutines_current();
        int parked;
        if (!coroutine || coroutine->state != COROUTINES_RUNNING ||
            (future->runtime && future->runtime != runtime))
            return -1;
        future->runtime = runtime;
        coroutine->wait_next = future->waiters;
        future->waiters = coroutine;
        coroutine->state = COROUTINES_WAITING;
        parked = coroutines_park(runtime, coroutine);
        if (parked != 0)
            return parked;
        if (future->state == WASMOS_FUTURE_PENDING)
            return -1;
    }
    if (out_value)
        *out_value = future->value;
    return future->status;
}

/* ---- continuations ------------------------------------------------------- */

static int32_t flat_forward_success(void* user, uintptr_t value, uintptr_t* out_value);
static int32_t flat_forward_error(void* user, int32_t status, uintptr_t* out_value);

/* Runs one queued continuation and settles its child future: a callback's 0
 * resolves the child with the callback's output value, a negative return
 * rejects it with that status, and any other positive return rejects it with
 * WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS. A missing callback forwards the source
 * outcome. A then_flat() SUCCESS callback's WASMOS_FUTURE_CHAIN_NEXT hands the
 * child to the next future instead (wasmos_future_then_flat); from an error
 * callback it is a positive status like any other. */
static void continuation_dispatch(wasmos_future_continuation_t* continuation) {
    wasmos_future_t* future = continuation->future;
    uintptr_t value = 0;
    int32_t status;
    bool chains = false;
    continuation->active = false;
    continuation->future = NULL;
    if (!future || future->state == WASMOS_FUTURE_PENDING)
        return;
    if (future->status == 0) {
        status = continuation->on_success
                     ? continuation->on_success(continuation->user, future->value, &value)
                     : 0;
        if (!continuation->on_success)
            value = future->value;
        chains = status == WASMOS_FUTURE_CHAIN_NEXT && continuation->group;
    } else {
        status = continuation->on_error
                     ? continuation->on_error(continuation->user, future->status, &value)
                     : future->status;
    }
    if (chains) {
        /* then_flat() parked the caller's adoption continuation in `group`; the
         * child adopts the next future's outcome through it. */
        wasmos_future_t* next = (wasmos_future_t*)value;
        wasmos_future_continuation_t* adopt = (wasmos_future_continuation_t*)continuation->group;
        continuation->group = NULL;
        if (!next || !wasmos_future_then(continuation->child.runtime,
                                         next,
                                         adopt,
                                         flat_forward_success,
                                         flat_forward_error,
                                         &continuation->child_promise))
            (void)wasmos_promise_reject(&continuation->child_promise,
                                        WASMOS_ERR_LIBSYS_CHAIN_NOT_ADOPTED);
    } else if (status == 0) {
        (void)wasmos_promise_resolve(&continuation->child_promise, value);
    } else {
        (void)wasmos_promise_reject(&continuation->child_promise,
                                    status < 0 ? status : WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS);
    }
}

wasmos_future_t* wasmos_future_then(coroutines_runtime_t* runtime, wasmos_future_t* future,
                                    wasmos_future_continuation_t* continuation,
                                    wasmos_future_success_fn_t on_success,
                                    wasmos_future_error_fn_t on_error, void* user) {
    if (!runtime || !future || !continuation || continuation->active ||
        (future->runtime && future->runtime != runtime))
        return NULL;
    future->runtime = runtime;
    /* The whole record is rewritten, `group` included: a stale group pointer
     * from an earlier registration would read as a then_flat() adoption
     * record. */
    *continuation = (wasmos_future_continuation_t){.future = future,
                                                   .on_success = on_success,
                                                   .on_error = on_error,
                                                   .user = user,
                                                   .active = true};
    wasmos_future_init(&continuation->child, &continuation->child_promise);
    continuation->child.runtime = runtime;
    if (future->state == WASMOS_FUTURE_PENDING) {
        continuation->next = future->continuations;
        future->continuations = continuation;
    } else {
        continuation_schedule(runtime, continuation);
    }
    return &continuation->child;
}

/* The adoption callbacks then_flat() registers on the next future: they settle
 * the flat child (`user` is its promise) with the next future's outcome. Their
 * own return settles only the adoption record's child, which nothing
 * observes. */
static int32_t flat_forward_success(void* user, uintptr_t value, uintptr_t* out_value) {
    wasmos_promise_t* promise = user;
    if (!promise || !wasmos_promise_resolve(promise, value))
        return WASMOS_ERR_LIBSYS_CHAIN_NOT_ADOPTED;
    *out_value = value;
    return 0;
}

static int32_t flat_forward_error(void* user, int32_t status, uintptr_t* out_value) {
    wasmos_promise_t* promise = user;
    if (!promise || !wasmos_promise_reject(promise, status))
        return WASMOS_ERR_LIBSYS_CHAIN_NOT_ADOPTED;
    *out_value = 0;
    return status;
}

wasmos_future_t* wasmos_future_then_flat(coroutines_runtime_t* runtime, wasmos_future_t* future,
                                         wasmos_future_continuation_t* continuation,
                                         wasmos_future_continuation_t* adopt_continuation,
                                         wasmos_future_success_fn_t on_success,
                                         wasmos_future_error_fn_t on_error, void* user) {
    wasmos_future_t* child;
    if (!adopt_continuation)
        return NULL;
    child = wasmos_future_then(runtime, future, continuation, on_success, on_error, user);
    if (!child)
        return NULL;
    continuation->group = (wasmos_future_group_t*)adopt_continuation;
    return child;
}

static void continuation_list_remove(wasmos_future_continuation_t** head,
                                     wasmos_future_continuation_t** tail,
                                     wasmos_future_continuation_t* target) {
    wasmos_future_continuation_t* prev = NULL;
    wasmos_future_continuation_t* cur = *head;
    while (cur) {
        if (cur == target) {
            if (prev)
                prev->next = cur->next;
            else
                *head = cur->next;
            if (tail && *tail == target)
                *tail = prev;
            return;
        }
        prev = cur;
        cur = cur->next;
    }
}

/* Detaches a still-registered continuation from wherever it sits: the pending
 * source future's list, or the runtime's dispatch queue once its source has
 * settled. A dispatched continuation has active == false and is left alone. */
static void continuation_cancel(coroutines_runtime_t* runtime,
                                wasmos_future_continuation_t* continuation) {
    wasmos_future_t* future;
    if (!continuation || !continuation->active)
        return;
    future = continuation->future;
    if (future && future->state == WASMOS_FUTURE_PENDING)
        continuation_list_remove(&future->continuations, NULL, continuation);
    else if (runtime)
        continuation_list_remove(
            &runtime->continuation_head, &runtime->continuation_tail, continuation);
    continuation->next = NULL;
    continuation->future = NULL;
    continuation->active = false;
}

/* ---- race / all ---------------------------------------------------------- */

static void group_callback_complete(wasmos_future_group_t* group) {
    group->completed++;
    if (group->completed == group->count)
        group->active = false;
}

/* Releases a settled group's remaining source continuations, so caller-owned
 * group storage need not outlive slow sources. */
static void future_group_abandon(wasmos_future_group_t* group) {
    if (!group || !group->continuations)
        return;
    for (size_t i = 0; i < group->count; ++i)
        continuation_cancel(group->runtime, &group->continuations[i]);
    group->active = false;
}

/* A group member's callbacks; `user` is the member's continuation record. Their
 * own return settles only that record's child, which nothing observes. */
static int32_t group_success(void* user, uintptr_t value, uintptr_t* out_value) {
    wasmos_future_continuation_t* continuation = user;
    wasmos_future_group_t* group = continuation ? continuation->group : NULL;
    if (!group || !group->active)
        return WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS;
    if (group->kind == WASMOS_FUTURE_GROUP_RACE) {
        if (!group->settled) {
            group->settled = true;
            (void)wasmos_promise_resolve(&group->promise, value);
            future_group_abandon(group);
        }
    } else {
        group->values[continuation->group_index] = value;
        if (!group->settled && group->completed + 1u == group->count) {
            group->settled = true;
            (void)wasmos_promise_resolve(&group->promise, (uintptr_t)group->values);
            future_group_abandon(group);
        }
    }
    group_callback_complete(group);
    *out_value = value;
    return 0;
}

static int32_t group_error(void* user, int32_t status, uintptr_t* out_value) {
    wasmos_future_continuation_t* continuation = user;
    wasmos_future_group_t* group = continuation ? continuation->group : NULL;
    int32_t error = status < 0 ? status : WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS;
    if (!group || !group->active)
        return error;
    if (!group->settled) {
        group->settled = true;
        (void)wasmos_promise_reject(&group->promise, error);
        future_group_abandon(group);
    }
    group_callback_complete(group);
    *out_value = 0;
    return error;
}

/* Whether a race/all call may register: every argument present, count > 0, a
 * values array for all(), the group record not active from an earlier
 * unsettled call, and every input present, unpinned or pinned to `runtime`,
 * with an inactive continuation record. */
static bool future_group_inputs_valid(coroutines_runtime_t* runtime, wasmos_future_group_t* group,
                                      wasmos_future_t* const* inputs, size_t count,
                                      uintptr_t* values,
                                      wasmos_future_continuation_t* continuations,
                                      wasmos_future_group_kind_t kind) {
    if (!runtime || !group || group->active || !inputs || !continuations || count == 0 ||
        (kind == WASMOS_FUTURE_GROUP_ALL && !values))
        return false;
    for (size_t i = 0; i < count; ++i) {
        if (!inputs[i] || continuations[i].active ||
            (inputs[i]->runtime && inputs[i]->runtime != runtime))
            return false;
    }
    return true;
}

/* Registers every source or none. A record whose group is still active is
 * refused: resetting it would leave the live group's continuations pointing at
 * a record that now describes another group. A registration that fails after
 * some sources are linked -- possible only when linking rewrites caller storage
 * the validation pass already read -- unlinks those sources again, so a NULL
 * return leaves no continuation registered. A source that had no runtime takes
 * the binding only once every source is linked, so a NULL return also leaves
 * it unbound.
 *
 * TODO(#989): a record whose group future has settled is accepted again even
 * while a continuation chained on that future is still queued; resetting the
 * future strands that continuation or hands it the next group's result. */
static wasmos_future_t*
future_group_start(coroutines_runtime_t* runtime, wasmos_future_group_t* group,
                   wasmos_future_t* const* inputs, size_t count, uintptr_t* values,
                   wasmos_future_continuation_t* continuations, wasmos_future_group_kind_t kind) {
    if (!future_group_inputs_valid(runtime, group, inputs, count, values, continuations, kind))
        return NULL;
    *group = (wasmos_future_group_t){.runtime = runtime,
                                     .continuations = continuations,
                                     .values = values,
                                     .count = count,
                                     .kind = kind,
                                     .active = true};
    wasmos_future_init(&group->future, &group->promise);
    group->future.runtime = runtime;
    for (size_t i = 0; i < count; ++i) {
        wasmos_future_t* input = inputs[i];
        bool unbound = input && !input->runtime;
        if (!input ||
            !wasmos_future_then(
                runtime, input, &continuations[i], group_success, group_error, &continuations[i])) {
            for (size_t linked = 0; linked < i; ++linked)
                continuation_cancel(runtime, &continuations[linked]);
            group->active = false;
            return NULL;
        }
        /* Nothing settles or dispatches while sources are linked, so an unbound
         * source can stay unbound until the loop below binds every source. */
        if (unbound)
            input->runtime = NULL;
        continuations[i].group = group;
        continuations[i].group_index = i;
    }
    for (size_t i = 0; i < count; ++i)
        continuations[i].future->runtime = runtime;
    return &group->future;
}

wasmos_future_t* wasmos_future_race(coroutines_runtime_t* runtime, wasmos_future_group_t* group,
                                    wasmos_future_t* const* inputs, size_t count,
                                    wasmos_future_continuation_t* continuations) {
    return future_group_start(
        runtime, group, inputs, count, NULL, continuations, WASMOS_FUTURE_GROUP_RACE);
}

wasmos_future_t* wasmos_future_all(coroutines_runtime_t* runtime, wasmos_future_group_t* group,
                                   wasmos_future_t* const* inputs, size_t count, uintptr_t* values,
                                   wasmos_future_continuation_t* continuations) {
    return future_group_start(
        runtime, group, inputs, count, values, continuations, WASMOS_FUTURE_GROUP_ALL);
}

/* ---- the scheduler ------------------------------------------------------- */

/* Whether a coroutine record may be (re)started: only a fresh or a finished
 * one. A queued, running or waiting record is linked through its `next` or
 * `wait_next` field, which a restart would overwrite. */
static bool coroutines_startable(const coroutines_coroutine_t* coroutine) {
    return coroutine->state == COROUTINES_NEW || coroutine->state == COROUTINES_DEAD;
}

/* Queues a startable record, whose runtime-specific fields the caller has
 * already set, READY on `runtime` and returns its completion future, bound to
 * that runtime. */
static wasmos_future_t* coroutines_start(coroutines_runtime_t* runtime,
                                         coroutines_coroutine_t* coroutine) {
    coroutine->runtime = runtime;
    coroutine->next = NULL;
    coroutine->wait_next = NULL;
    coroutine->result = 0;
    coroutine->state = COROUTINES_READY;
    wasmos_future_init(&coroutine->completion, &coroutine->completion_promise);
    coroutine->completion.runtime = runtime;
    coroutines_enqueue(runtime, coroutine);
    return &coroutine->completion;
}

/* Marks a coroutine DEAD with `result` as its recorded result and settles its
 * completion future by the contract of §49.2: a `status` of 0 resolves it with
 * `value`, a negative one rejects it with itself, and a positive one names no
 * failure and rejects it with WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS. */
static void coroutines_finish(coroutines_coroutine_t* coroutine, int32_t result, int32_t status,
                              uintptr_t value) {
    coroutine->result = result;
    coroutine->state = COROUTINES_DEAD;
    if (status == 0)
        (void)wasmos_promise_resolve(&coroutine->completion_promise, value);
    else
        (void)wasmos_promise_reject(&coroutine->completion_promise,
                                    status < 0 ? status : WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS);
}

/* Resumes at most `budget` ready coroutines, then dispatches queued
 * continuations until that queue is empty; a coroutine made ready by a
 * continuation is resumed while budget remains. Returns the number of resumes,
 * or -1 for a NULL runtime or a run already in progress on it. */
static int coroutines_run_budget(coroutines_runtime_t* runtime, size_t budget) {
    int resumed = 0;
    if (!runtime || runtime->running)
        return -1;
    runtime->running = true;
    for (;;) {
        coroutines_coroutine_t* coroutine = budget != 0u ? coroutines_dequeue(runtime) : NULL;
        wasmos_future_continuation_t* continuation;
        if (coroutine) {
            coroutines_runtime_t* outer = g_current_runtime;
            runtime->current = coroutine;
            coroutine->state = COROUTINES_RUNNING;
            resumed++;
            budget--;
            g_current_runtime = runtime;
            coroutines_resume(runtime, coroutine);
            g_current_runtime = outer;
            runtime->current = NULL;
            continue;
        }
        continuation = continuation_dequeue(runtime);
        if (!continuation)
            break;
        continuation_dispatch(continuation);
    }
    runtime->running = false;
    return resumed;
}

/* Awaits a coroutine's completion future: 0 with the completion value written
 * to out_result for one that finished, its negative status for one that
 * failed, or what wasmos_future_await() returns while it is still running. */
static int coroutines_join(coroutines_coroutine_t* coroutine, int32_t* out_result) {
    uintptr_t value = 0;
    int status;
    if (!coroutine)
        return -1;
    status = wasmos_future_await(&coroutine->completion, &value);
    if (status == 0 && out_result)
        *out_result = (int32_t)(intptr_t)value;
    return status;
}

#endif /* WASMOS_COROUTINES_CORE_H */
