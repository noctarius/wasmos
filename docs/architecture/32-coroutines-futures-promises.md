# Coroutine, Future, and Promise Runtime Design for WASMOS

> **Documentation status: Mixed reference and proposal.** Sections 50 and 51
> describe the shipped runtime: a single-worker, cooperative coroutine and
> future/promise core for native code (stackful) and for WASM guests
> (stackless), with IPC-to-future adapters and wrappers for C, Rust, Zig, Go, and
> AssemblyScript. Section 48 maps the design onto what the kernel and libsys
> provide. Sections 1–47 are the broader M:N design; identifiers such as
> `coroutine_spawn`, `future_t`, and `sys_ipc_submit` are design
> names that do not exist in the source. Section 49 is the layering decision and
> section 52 is an unimplemented green-thread proposal. Multi-worker scheduling,
> timer futures, generic cancellation, CQ integration, and preemption are
> proposals.

**Target:** WASMOS user-space runtime on an SMP, timer-preemptive microkernel  
**Primary language model:** C-compatible runtime API  
**Execution model:** design: M:N stackful coroutines over kernel-scheduled worker threads (native). Shipped: one cooperative worker per runtime, stackful for native code and stackless for WASM guests  

> **How to read this document.** Where a design section and the source differ:
>
> - **[§48 Implementation Reality Baseline](#48-implementation-reality-baseline-verified-2026-07-18)**
>   maps each primitive the design assumes to what exists, and lists the
>   adjustments. The largest: IPC futures are built on the non-blocking transport
>   and `request_id` correlation, so the `sys_ipc_submit`/completion-token
>   syscalls are neither present nor required.
> - **[§49 Wrapper Architecture](#49-wrapper-architecture-one-contract-native-and-wasm-cores)**
>   explains why one future/promise contract has two coroutine cores: a native
>   stack switch cannot swap a WARP-JIT guest stack, and the
>   per-process `runtime_lock` serializes WASM execution.
> - **[§50](#50-native-single-worker-baseline-implemented)** and
>   **[§51](#51-wasm-stackless-c-baseline-implemented)** are the reference for the
>   types and functions that exist.

---

## 1. Summary

This document defines a generic coroutine runtime for WASMOS and describes how futures and promises integrate with it.

The design separates three concerns:

1. The **kernel scheduler** schedules kernel threads onto CPUs.
2. The **coroutine scheduler** schedules user-space coroutines onto worker threads.
3. The **future/promise subsystem** represents asynchronous completion and wakes suspended coroutines when operations finish.

The proposed runtime uses an M:N model:

```text
M coroutines
    ↓ user-space scheduling
N worker threads
    ↓ kernel scheduling
P logical CPUs
```

The kernel does not schedule individual coroutines. It schedules worker threads. Coroutines are scheduled entirely by the runtime except where kernel facilities are needed for IPC, timers, waiting, waking, and optional preemption notifications.

The central runtime rule is:

> Blocking a coroutine must not block its worker thread unless the worker has no other runnable work.

IPC, timers, joins, synchronization operations, and device requests are therefore exposed to coroutines as asynchronous operations represented by futures. Awaiting a future suspends only the current coroutine.

---

## 2. Goals

The runtime shall:

- Support many lightweight stackful coroutines.
- Run coroutines concurrently across multiple CPUs.
- Use one or more kernel worker threads per process.
- Support coroutine migration between workers.
- Preserve cache locality through per-worker queues.
- Support cooperative yielding.
- Support timer-driven scheduling through safe-point preemption.
- Integrate naturally with asynchronous microkernel IPC.
- Provide generic futures, promises, timers, joins, and cancellation.
- Avoid lost wakeups and double execution under SMP.
- Permit incremental implementation, beginning with a simple lock-based design.
- Permit later replacement of internal queues with lock-free implementations.
- Keep the kernel independent of coroutine-specific data structures.

---

## 3. Non-goals

The initial implementation does not attempt to provide:

- Transparent asynchronous preemption at arbitrary machine instructions.
- Scheduler activations or arbitrary kernel-to-user upcalls.
- Distributed futures across process boundaries.
- Automatic deadlock detection.
- Priority inheritance between arbitrary futures.
- Fully lock-free runtime data structures.
- Automatic segmented or copying stacks.
- Language-level compiler transformation for stackless `async` functions.

These features may be added later without changing the core model.

---

## 4. Terminology

### 4.1 Kernel thread

A schedulable execution context known to the kernel. A kernel thread has kernel-managed CPU state and can be preempted by the kernel scheduler.

### 4.2 Worker

A kernel thread participating in the coroutine runtime. A worker executes at most one coroutine at a time and owns a local coroutine run queue.

### 4.3 Coroutine

A user-space execution context with its own stack, saved register state, lifecycle state, and scheduling metadata.

### 4.4 Future

A consumer-facing handle to a value or error that may become available later.

### 4.5 Promise

A producer-facing handle that may complete, reject, or cancel the shared state observed through a future.

### 4.6 Await

An operation that either returns an already available future result or suspends the current coroutine until completion.

### 4.7 Completion

A transition of a future from pending to a terminal state such as ready, failed, or cancelled.

### 4.8 Safe point

A location where coroutine code may yield without exposing partially modified runtime state or violating calling conventions.

---

## 5. Architectural Overview

```text
+--------------------------------------------------------------+
| Application / service code                                   |
|                                                              |
| coroutine_spawn()   future_await()   ipc_call_async()        |
+----------------------------+---------------------------------+
                             |
+----------------------------v---------------------------------+
| Coroutine runtime                                            |
|                                                              |
| - coroutine lifecycle                                        |
| - per-worker run queues                                      |
| - work stealing                                              |
| - timer queues                                               |
| - future/promise shared state                                |
| - cancellation                                               |
| - completion dispatch                                        |
+----------------------------+---------------------------------+
                             |
+----------------------------v---------------------------------+
| WASMOS syscall interface                                     |
|                                                              |
| - yield                                                      |
| - wait/wake                                                  |
| - asynchronous IPC submission                                |
| - completion/event waiting                                   |
| - monotonic clock                                            |
| - optional timer notification                                |
+----------------------------+---------------------------------+
                             |
+----------------------------v---------------------------------+
| WASMOS microkernel                                           |
|                                                              |
| - SMP kernel scheduler                                       |
| - timer preemption                                           |
| - IPC routing                                                |
| - event delivery                                             |
| - CPU wakeup                                                 |
+--------------------------------------------------------------+
```

The runtime is responsible for coroutine fairness within a process. The kernel remains responsible for fairness between kernel threads and processes.

A kernel preemption of a worker does not change the coroutine's runtime state. The coroutine remains `CORO_RUNNING`; its worker is merely not currently executing on a CPU.

---

## 6. Scheduling Model

### 6.1 M:N scheduling

The default model is M:N scheduling:

```text
coroutine 0 ─┐
coroutine 1 ─┼──> worker 0 ──> CPU 0
coroutine 2 ─┘

coroutine 3 ─┐
coroutine 4 ─┼──> worker 1 ──> CPU 1
coroutine 5 ─┘
```

The runtime normally creates one worker per CPU granted to the process. It may use fewer workers when CPU allocation is restricted.

### 6.2 Worker count

An initial policy may use:

```text
worker_count = min(online_cpu_count, configured_worker_limit)
```

A process may later support dynamic worker allocation.

### 6.3 Locality

A coroutine should normally resume on the same worker on which it last executed. This improves:

- stack cache locality;
- runtime metadata locality;
- JIT code and data locality;
- CPU-local allocator behavior.

Migration is allowed when another worker steals the coroutine.

---

## 7. Coroutine Data Model

### 7.1 States

```c
typedef enum coroutine_state {
    CORO_NEW = 0,
    CORO_RUNNABLE,
    CORO_RUNNING,
    CORO_WAIT_FUTURE,
    CORO_WAIT_TIMER,
    CORO_WAIT_IPC,
    CORO_WAIT_JOIN,
    CORO_CANCELLED,
    CORO_DEAD,
} coroutine_state_t;
```

`CORO_WAIT_TIMER`, `CORO_WAIT_IPC`, and `CORO_WAIT_JOIN` may be represented internally as specialized future waits. Keeping separate states during initial development improves diagnostics.

### 7.2 State machine

```text
                   +----------------+
                   |      NEW       |
                   +--------+-------+
                            |
                            v
                   +----------------+
          +------->|    RUNNABLE    |<--------------------+
          |        +--------+-------+                     |
          |                 |                             |
          |                 v                             |
          |        +----------------+                     |
          |        |    RUNNING     |                     |
          |        +--+---+---+--+--+                     |
          |           |   |   |  |                        |
          | yield     |   |   |  | return/exit            |
          +-----------+   |   |  +---------> DEAD         |
                          |   |                           |
                          |   +-------> WAIT_TIMER -------+
                          |                               |
                          +-----------> WAIT_FUTURE ------+
```

Cancellation may move a waiting coroutine toward `RUNNABLE` with a cancellation result or directly toward termination depending on API policy.

### 7.3 Core structure

```c
typedef struct cpu_context {
    uintptr_t rsp;
    uintptr_t rbx;
    uintptr_t rbp;
    uintptr_t r12;
    uintptr_t r13;
    uintptr_t r14;
    uintptr_t r15;
} cpu_context_t;

typedef struct coroutine coroutine_t;
typedef struct future_waiter future_waiter_t;

typedef struct coroutine {
    uint64_t id;

    cpu_context_t context;

    void *stack_mapping;
    size_t stack_mapping_size;
    void *stack_base;
    size_t stack_size;

    void (*entry)(void *arg);
    void *arg;
    void *result;

    _Atomic coroutine_state_t state;
    _Atomic uint32_t owner_worker;
    _Atomic uint32_t ref_count;

    uint32_t flags;
    int32_t pinned_worker;

    struct coroutine *run_next;
    struct coroutine *reap_next;

    future_waiter_t *active_waiter;

    int completion_status;
    bool detached;
} coroutine_t;
```

### 7.4 Ownership invariant

Every live coroutine must be in exactly one scheduling location:

- `RUNNING`: owned by exactly one worker and present in no queue;
- `RUNNABLE`: present in exactly one run queue;
- waiting: registered in exactly one logical wait operation;
- `DEAD`: present only in join, reference, or reap structures.

A coroutine must never be runnable and registered as a waiter simultaneously.

### 7.5 Owner field

```c
#define CORO_NO_OWNER UINT32_MAX
```

A worker claims a runnable coroutine before executing it:

```c
bool coroutine_claim(coroutine_t *coro, uint32_t worker_id)
{
    uint32_t expected = CORO_NO_OWNER;

    return atomic_compare_exchange_strong_explicit(
        &coro->owner_worker,
        &expected,
        worker_id,
        memory_order_acquire,
        memory_order_relaxed);
}
```

The owner field is a defensive mechanism. Correct queue ownership should already prevent double execution, but the atomic claim detects scheduler corruption.

---

## 8. Stack Management

### 8.1 Initial policy

Each coroutine receives:

- a reserved virtual-memory range;
- a fixed committed stack region;
- at least one unmapped guard page.

```text
high address
+----------------------------+
| usable coroutine stack     |
|                            |
+----------------------------+
| guard page                 |
+----------------------------+
low address
```

Suggested initial defaults:

```text
virtual reservation: 1 MiB
committed stack:     64 KiB
minimum guard:        4 KiB or architecture page size
```

If virtual-memory reservation and lazy commitment are not yet available, allocate a fixed stack and guard page.

### 8.2 Alignment

On x86-64 System V, the initial stack must preserve 16-byte alignment at function-call boundaries.

The initial stack is prepared so that the first context restore returns into `coroutine_trampoline()`.

### 8.3 Red zone

If asynchronous user-space preemption is introduced, runtime and coroutine code should be built with:

```text
-mno-red-zone
```

Cooperative switching alone does not require disabling the red zone because switches occur at explicit call boundaries.

### 8.4 Stack growth

Automatic stack growth is deferred. It may later be implemented with guard-page faults, provided page-fault resolution cannot deadlock the process when workers are suspended.

---

## 9. Context Switching

### 9.1 Cooperative context

A cooperative switch on x86-64 SysV needs to preserve callee-saved general-purpose registers:

- `RBX`;
- `RBP`;
- `R12` through `R15`;
- `RSP`.

The return address stored on the stack acts as the saved instruction pointer.

### 9.2 Interface

```c
void coroutine_switch(cpu_context_t *from, const cpu_context_t *to);
```

### 9.3 Conceptual x86-64 implementation

```asm
coroutine_switch:
    mov [rdi + CTX_RSP], rsp
    mov [rdi + CTX_RBX], rbx
    mov [rdi + CTX_RBP], rbp
    mov [rdi + CTX_R12], r12
    mov [rdi + CTX_R13], r13
    mov [rdi + CTX_R14], r14
    mov [rdi + CTX_R15], r15

    mov rsp, [rsi + CTX_RSP]
    mov rbx, [rsi + CTX_RBX]
    mov rbp, [rsi + CTX_RBP]
    mov r12, [rsi + CTX_R12]
    mov r13, [rsi + CTX_R13]
    mov r14, [rsi + CTX_R14]
    mov r15, [rsi + CTX_R15]

    ret
```

Exact offsets and unwind annotations are architecture-specific.

### 9.4 SIMD and FPU state

The initial cooperative runtime treats SIMD/FPU registers according to the normal ABI: caller-saved SIMD state need not survive an ordinary function call to `coroutine_yield()`.

Hard asynchronous preemption would require preserving the complete interrupted extended state, likely through `XSAVE`/`XRSTOR` or an equivalent kernel-provided context frame.

---

## 10. Coroutine Creation and Exit

### 10.1 Creation API

```c
typedef struct coroutine_options {
    size_t stack_size;
    uint32_t flags;
    int32_t pinned_worker;
    bool detached;
} coroutine_options_t;

int coroutine_spawn(
    coroutine_t **out,
    void (*entry)(void *),
    void *arg,
    const coroutine_options_t *options);
```

### 10.2 Trampoline

```c
static _Noreturn void coroutine_trampoline(void)
{
    worker_t *worker = worker_current();
    coroutine_t *coro = worker->current;

    coro->entry(coro->arg);
    coroutine_exit(NULL);
}
```

### 10.3 Exit

A coroutine may not free its own stack while executing on it.

```c
_Noreturn void coroutine_exit(void *result)
{
    worker_t *worker = worker_current();
    coroutine_t *coro = worker->current;

    coro->result = result;
    coro->completion_status = 0;

    coroutine_complete_join_future(coro);

    atomic_store_explicit(
        &coro->state,
        CORO_DEAD,
        memory_order_release);

    worker->current = NULL;

    coroutine_switch(
        &coro->context,
        &worker->scheduler_context);

    __builtin_unreachable();
}
```

The scheduler later queues the coroutine for reaping when no references remain.

---

## 11. Worker Runtime

### 11.1 Worker structure

```c
typedef struct worker {
    uint32_t id;
    uint32_t preferred_cpu;

    coroutine_t *current;
    cpu_context_t scheduler_context;

    run_queue_t run_queue;
    timer_queue_t timer_queue;

    _Atomic uint32_t sleep_word;
    _Atomic bool sleeping;

    uint32_t preemption_disable_count;
    bool preemption_pending;
    uint64_t slice_deadline;

    completion_buffer_t completions;
} worker_t;
```

### 11.2 Main loop

```c
static _Noreturn void worker_main(worker_t *worker)
{
    worker_set_current(worker);

    for (;;) {
        dispatch_pending_completions(worker);
        expire_local_timers(worker);
        reap_dead_coroutines(worker);

        coroutine_t *coro = run_queue_pop_local(&worker->run_queue);

        if (coro == NULL) {
            coro = worker_steal(worker);
        }

        if (coro == NULL) {
            worker_park(worker);
            continue;
        }

        if (!coroutine_claim(coro, worker->id)) {
            runtime_panic("coroutine double ownership");
        }

        coroutine_state_t expected = CORO_RUNNABLE;
        if (!atomic_compare_exchange_strong_explicit(
                &coro->state,
                &expected,
                CORO_RUNNING,
                memory_order_acq_rel,
                memory_order_acquire)) {
            runtime_panic("invalid runnable coroutine state");
        }

        worker->current = coro;
        worker->slice_deadline = runtime_now() + runtime_quantum();

        coroutine_switch(
            &worker->scheduler_context,
            &coro->context);

        worker->current = NULL;
        atomic_store_explicit(
            &coro->owner_worker,
            CORO_NO_OWNER,
            memory_order_release);
    }
}
```

---

## 12. Yielding

### 12.1 Coroutine yield

`coroutine_yield()` is a user-space scheduler operation. It does not normally invoke the kernel's `yield` syscall.

```c
void coroutine_yield(void)
{
    worker_t *worker = worker_current();
    coroutine_t *coro = worker->current;

    runtime_preempt_disable();

    atomic_store_explicit(
        &coro->state,
        CORO_RUNNABLE,
        memory_order_release);

    run_queue_push_local(&worker->run_queue, coro);

    coroutine_switch(
        &coro->context,
        &worker->scheduler_context);

    runtime_preempt_enable();
}
```

The exact placement of preemption enable/disable depends on the switch implementation. The scheduler must never observe the coroutine simultaneously as running and runnable.

### 12.2 Kernel yield

The kernel `yield` syscall is used only as a scheduling hint when a worker has no runnable coroutines and does not have a better blocking primitive available.

A proper wait/wake syscall is preferred over repeated yielding.

---

## 13. Run Queues and Work Stealing

### 13.1 Initial implementation

Use one lock-protected deque per worker.

```c
typedef struct run_queue {
    spinlock_t lock;
    coroutine_t **items;
    size_t capacity;
    size_t head;
    size_t tail;
} run_queue_t;
```

The owner pushes and pops from one end. Thieves remove work from the opposite end.

### 13.2 Future optimization

The queue may later be replaced with a Chase-Lev work-stealing deque.

### 13.3 Scheduling policy

The scheduler should:

1. prefer the local worker queue;
2. process a bounded batch of local completions;
3. expire local timers;
4. steal from another worker if local work is absent;
5. park only after a lost-wakeup-safe idle transition.

### 13.4 Pinned coroutines

```c
enum {
    CORO_FLAG_PINNED = 1u << 0,
    CORO_FLAG_NO_PREEMPT = 1u << 1,
};
```

Pinned coroutines may only run on `pinned_worker`. Thieves skip pinned entries they cannot execute.

---

## 14. Worker Parking and Lost Wakeups

### 14.1 Race to avoid

The following sequence is invalid:

```text
worker A observes no work
worker B enqueues work
worker B observes A as active and sends no wake
worker A enters kernel sleep
```

### 14.2 Correct parking protocol

```c
static void worker_park(worker_t *worker)
{
    atomic_store_explicit(
        &worker->sleeping,
        true,
        memory_order_release);

    if (worker_has_work(worker) || runtime_has_stealable_work()) {
        atomic_store_explicit(
            &worker->sleeping,
            false,
            memory_order_release);
        return;
    }

    uint32_t observed = atomic_load_explicit(
        &worker->sleep_word,
        memory_order_acquire);

    uint64_t deadline = timer_queue_next_deadline(&worker->timer_queue);

    sys_wait_u32(&worker->sleep_word, observed, deadline);

    atomic_store_explicit(
        &worker->sleeping,
        false,
        memory_order_release);
}
```

The kernel must atomically verify that `sleep_word` still equals `observed` before blocking.

### 14.3 Wake protocol

```c
static void worker_wake(worker_t *worker)
{
    atomic_fetch_add_explicit(
        &worker->sleep_word,
        1,
        memory_order_release);

    if (atomic_load_explicit(
            &worker->sleeping,
            memory_order_acquire)) {
        sys_wake_u32(&worker->sleep_word, 1);
    }
}
```

Spurious wakeups are permitted. Lost wakeups are not.

---

## 15. Preemption Model

### 15.1 Kernel preemption

The kernel may preempt a worker thread at any instruction. This does not alter the coroutine runtime state.

```text
worker running coroutine A
    ↓ kernel timer interrupt
worker descheduled
    ↓ later
same worker resumes coroutine A
```

`A` remains `CORO_RUNNING` throughout.

### 15.2 Coroutine preemption

Coroutine-level fairness is initially implemented through cooperative safe points driven by timer deadlines.

Each worker has a quantum deadline:

```c
worker->slice_deadline = runtime_now() + configured_quantum;
```

Coroutine or generated code checks:

```c
static inline void coroutine_preemption_point(void)
{
    worker_t *worker = worker_current();

    if (runtime_preemption_disabled()) {
        return;
    }

    if (runtime_now() >= worker->slice_deadline) {
        coroutine_yield();
    }
}
```

### 15.3 Safe-point locations

WARP should insert checks at:

- loop back edges;
- selected function prologues;
- long-running runtime calls;
- allocation slow paths;
- IPC boundaries;
- explicit user yield instructions.

### 15.4 Preemption disabling

Runtime internals use a per-worker nesting counter:

```c
void runtime_preempt_disable(void)
{
    worker_current()->preemption_disable_count++;
}

void runtime_preempt_enable(void)
{
    worker_t *worker = worker_current();

    runtime_assert(worker->preemption_disable_count != 0);
    worker->preemption_disable_count--;

    if (worker->preemption_disable_count == 0 &&
        worker->preemption_pending) {
        worker->preemption_pending = false;
        coroutine_yield();
    }
}
```

This mechanism affects only coroutine scheduling. It does not disable kernel interrupts or kernel thread preemption.

### 15.5 Hard asynchronous preemption

Hard preemption is deferred. It would require:

- a kernel-delivered interrupted register frame;
- alternate notification stacks;
- full SIMD/FPU context preservation;
- signal-safe runtime internals;
- red-zone handling;
- deferred preemption inside critical sections;
- careful syscall-return semantics.

Safe-point preemption is strongly preferred for WASM workloads.

---

## 16. Future and Promise Model

### 16.1 Shared state

A future and promise refer to the same shared completion object.

```text
producer owns Promise<T>
          |
          v
   shared future state
          ^
          |
consumers own Future<T>
```

The future cannot complete the state. The promise cannot await it through the public API, although internal code may retain both handles.

### 16.2 Future states

```c
typedef enum future_status {
    FUTURE_PENDING = 0,
    FUTURE_READY,
    FUTURE_FAILED,
    FUTURE_CANCELLED,
} future_status_t;
```

Allowed terminal transitions:

```text
PENDING -> READY
PENDING -> FAILED
PENDING -> CANCELLED
```

A future completes exactly once.

### 16.3 Shared state structure

```c
typedef struct future_value {
    void *data;
    size_t size;
    void (*destroy)(void *data);
} future_value_t;

typedef struct future_waiter future_waiter_t;

typedef struct future_state {
    _Atomic uint32_t ref_count;
    _Atomic future_status_t status;

    spinlock_t lock;
    future_waiter_t *waiters;

    future_value_t value;
    int error;

    void (*cancel_operation)(void *context);
    void *cancel_context;
} future_state_t;

typedef struct future {
    future_state_t *state;
} future_t;

typedef struct promise {
    future_state_t *state;
} promise_t;
```

The initial implementation uses a lock to synchronize waiter registration and completion. This is simpler and safer than beginning with a lock-free linked list.

---

## 17. Generic Waiters

### 17.1 Waiter abstraction

The future subsystem should not be permanently tied to stackful coroutines.

```c
typedef void (*future_wake_fn)(future_waiter_t *waiter);

typedef struct future_waiter {
    struct future_waiter *next;
    future_wake_fn wake;
    _Atomic bool active;
    void *context;
} future_waiter_t;
```

### 17.2 Coroutine waiter

```c
typedef struct coroutine_future_waiter {
    future_waiter_t base;
    coroutine_t *coroutine;
} coroutine_future_waiter_t;
```

### 17.3 Continuation waiter

A later stackless async implementation may register:

```c
typedef struct continuation_waiter {
    future_waiter_t base;
    void (*continuation)(void *context);
    void *continuation_context;
} continuation_waiter_t;
```

This permits stackful coroutines, callbacks, and compiler-generated async tasks to share one future implementation.

---

## 18. Creating Futures and Promises

```c
int future_create(future_t *future, promise_t *promise)
{
    future_state_t *state = runtime_alloc(sizeof(*state));
    if (state == NULL) {
        return ERROR_NO_MEMORY;
    }

    memset(state, 0, sizeof(*state));
    atomic_init(&state->ref_count, 2);
    atomic_init(&state->status, FUTURE_PENDING);
    spinlock_init(&state->lock);

    future->state = state;
    promise->state = state;
    return 0;
}
```

Both handles retain one reference. Copies must explicitly retain the state.

---

## 19. Awaiting a Future

### 19.1 Required behavior

`future_await()` shall:

- return immediately if the future is terminal;
- otherwise register the current coroutine as a waiter;
- transition the coroutine to `CORO_WAIT_FUTURE`;
- switch to the worker scheduler;
- return the value or error after wakeup.

### 19.2 Lost-wakeup prevention

The readiness check and waiter registration must be serialized with promise completion.

The invalid sequence is:

```text
awaiter checks PENDING
completer changes to READY and sees no waiter
awaiter registers waiter and sleeps forever
```

The future lock prevents this race.

### 19.3 Conceptual implementation

```c
int future_await(future_t *future, future_value_t *out)
{
    future_state_t *state = future->state;
    worker_t *worker = worker_current();
    coroutine_t *coro = worker->current;
    coroutine_future_waiter_t waiter;

    coroutine_waiter_init(&waiter, coro);

    runtime_preempt_disable();
    spin_lock(&state->lock);

    future_status_t status = atomic_load_explicit(
        &state->status,
        memory_order_relaxed);

    if (status != FUTURE_PENDING) {
        int result = future_copy_terminal_result_locked(state, out);
        spin_unlock(&state->lock);
        runtime_preempt_enable();
        return result;
    }

    waiter.base.next = state->waiters;
    state->waiters = &waiter.base;
    coro->active_waiter = &waiter.base;

    atomic_store_explicit(
        &coro->state,
        CORO_WAIT_FUTURE,
        memory_order_release);

    spin_unlock(&state->lock);

    coroutine_suspend_current();

    coro->active_waiter = NULL;
    runtime_preempt_enable();

    spin_lock(&state->lock);
    int result = future_copy_terminal_result_locked(state, out);
    spin_unlock(&state->lock);

    return result;
}
```

The waiter is stack-allocated on the coroutine stack and remains valid because that stack remains allocated while the coroutine is suspended.

### 19.4 Suspension boundary

`coroutine_suspend_current()` must switch directly to the scheduler without exposing a window in which the coroutine is waiting but continues executing application code.

---

## 20. Promise Completion

### 20.1 Completion procedure

Promise completion must:

1. acquire the state lock;
2. verify that the state is pending;
3. store the value or error;
4. publish the terminal state;
5. detach the waiter list;
6. release the lock;
7. wake waiters outside the lock.

### 20.2 Resolve

```c
bool promise_resolve(promise_t *promise, future_value_t value)
{
    future_state_t *state = promise->state;
    future_waiter_t *waiters;

    spin_lock(&state->lock);

    if (atomic_load_explicit(
            &state->status,
            memory_order_relaxed) != FUTURE_PENDING) {
        spin_unlock(&state->lock);
        return false;
    }

    state->value = value;

    atomic_store_explicit(
        &state->status,
        FUTURE_READY,
        memory_order_release);

    waiters = state->waiters;
    state->waiters = NULL;

    spin_unlock(&state->lock);

    future_wake_waiter_list(waiters);
    return true;
}
```

### 20.3 Reject

```c
bool promise_reject(promise_t *promise, int error);
```

This performs `PENDING -> FAILED` and wakes all waiters.

### 20.4 Cancel

```c
bool promise_cancel(promise_t *promise, int reason);
```

This performs `PENDING -> CANCELLED` and wakes all waiters.

### 20.5 Wake outside the lock

Waiters must be scheduled after releasing the future lock. Scheduling can involve run-queue locks, worker wake syscalls, allocator activity, or callbacks. Executing these while holding the future lock risks lock inversion and long critical sections.

---

## 21. Waking Coroutine Waiters

```c
static void coroutine_future_wake(future_waiter_t *base)
{
    coroutine_future_waiter_t *waiter =
        container_of(base, coroutine_future_waiter_t, base);

    coroutine_t *coro = waiter->coroutine;

    if (!atomic_exchange_explicit(
            &base->active,
            false,
            memory_order_acq_rel)) {
        return;
    }

    coroutine_state_t expected = CORO_WAIT_FUTURE;

    if (!atomic_compare_exchange_strong_explicit(
            &coro->state,
            &expected,
            CORO_RUNNABLE,
            memory_order_acq_rel,
            memory_order_acquire)) {
        return;
    }

    runtime_schedule(coro);
}
```

Exactly one completion, timeout, or cancellation path may win the transition to `CORO_RUNNABLE`.

---

## 22. Future Result Semantics

### 22.1 Shared versus moved values

The generic future supports a stored value with an optional destructor.

For multiple waiters, the value must either:

- be immutable and shared;
- be copied for each waiter;
- contain a reference-counted object.

Move-only result types require a single-consumer future variant.

### 22.2 Typed wrappers

Public APIs should prefer typed wrappers over raw `void *` values.

```c
typedef struct ipc_future {
    future_t base;
} ipc_future_t;

int ipc_future_await(
    ipc_future_t *future,
    ipc_result_t *result);
```

Potential wrappers include:

- `ipc_future_t`;
- `timer_future_t`;
- `process_future_t`;
- `io_future_t`;
- `coroutine_join_future_t`.

---

## 23. IPC Integration

> **In the implementation:** two things are kept separate.
> **(a) The synchronous request/response *pattern*** — `wasmos_ipc_call`, the
> native `IPC_CALL` syscall, and a blocking `ipc_select_one` used as a nested
> reply-wait inside a handler — still exists and has callers; retiring it is
> tracked in [#139](https://github.com/noctarius/wasmos/issues/139). The
> future/promise model is its replacement, not a layer on top of it.
> **(b) The non-blocking transport** — `ipc_send` plus one receive pump per
> endpoint — is what an IPC future is built on, because a reply is an ordinary
> message delivered to the caller's own endpoint and correlated by `request_id`.
> The shipped adapters ([§50](#50-native-single-worker-baseline-implemented),
> [§51](#51-wasm-stackless-c-baseline-implemented)) promote one
> `wasmos_sys_event_loop` intent into a future this way. The
> `sys_ipc_submit`/`sys_ipc_cancel`/completion-token syscalls below **do not exist
> and are not required**. See [§48.2](#482-required-adjustments) and
> [§23.3](#233-runtime-request-table). The deadlock that motivates retiring
> synchronous IPC is documented in
> [`09-process-and-ipc.md`](09-process-and-ipc.md)
> ("Synchronous request/response IPC — deadlock hazard").

### 23.1 Requirement

A synchronous blocking IPC syscall must not be used directly from a coroutine worker when other coroutines may need to run.

Otherwise:

```text
coroutine blocks in IPC
    ↓
worker kernel thread blocks
    ↓
all coroutines assigned to that worker stop
```

### 23.2 Asynchronous IPC API

Suggested syscall:

```c
int sys_ipc_submit(
    endpoint_t endpoint,
    const ipc_request_t *request,
    uint64_t completion_token);
```

Suggested completion event:

```c
typedef struct ipc_completion {
    uint64_t token;
    int status;
    size_t result_size;
    uint64_t result_handle;
} ipc_completion_t;
```

### 23.3 Runtime request table

The runtime maintains:

```text
request ID -> promise
```

Use monotonically increasing 64-bit IDs or generation-tagged slots. Never rely solely on recycled pointers because late completions may target a newly allocated operation.

### 23.4 IPC submission

```c
ipc_future_t ipc_call_async(
    endpoint_t endpoint,
    const ipc_request_t *request)
{
    ipc_future_t result;
    promise_t promise;

    future_create(&result.base, &promise);

    uint64_t id = request_id_allocate();
    request_table_insert(id, promise);

    int error = sys_ipc_submit(endpoint, request, id);
    if (error != 0) {
        request_table_remove(id, NULL);
        promise_reject(&promise, error);
    }

    promise_release(&promise);
    return result;
}
```

The request table retains the promise state until completion or cancellation.

### 23.5 Completion dispatch

```c
static void dispatch_ipc_completion(const ipc_completion_t *completion)
{
    promise_t promise;

    if (!request_table_remove(completion->token, &promise)) {
        return; /* cancelled, stale, or duplicate completion */
    }

    if (completion->status == 0) {
        future_value_t value = ipc_completion_to_value(completion);
        promise_resolve(&promise, value);
    } else {
        promise_reject(&promise, completion->status);
    }

    promise_release(&promise);
}
```

### 23.6 Incoming message streams

A future represents one completion. Repeated incoming IPC messages should use a channel or stream abstraction:

```text
future: one result
channel: repeated values
```

A channel receive operation may itself return a future.

---

## 24. Kernel Event Waiting

### 24.1 Unified event syscall

A useful kernel primitive is:

```c
int sys_wait_events(
    event_t *events,
    size_t capacity,
    uint64_t absolute_deadline);
```

Possible events include:

- asynchronous IPC completion;
- endpoint readability;
- endpoint writability;
- timer expiration;
- process death;
- IRQ notification;
- worker wake event;
- service lifecycle notification.

### 24.2 Event token

```c
typedef struct event {
    uint64_t token;
    uint32_t type;
    int32_t status;
    uint64_t value;
} event_t;
```

Tokens should identify runtime requests, not raw coroutine pointers.

### 24.3 Dispatcher model

Two valid runtime models are supported.

#### Per-worker event wait

Each worker waits for events when idle. This is simple and naturally parallel.

#### Dedicated event worker

One or more workers primarily consume kernel completions and enqueue resumed coroutines onto normal workers. This can reduce contention in kernels whose event queue has one consumer.

The initial implementation should use per-worker waits unless the kernel completion API requires centralized consumption.

---

## 25. Timers as Futures

### 25.1 API

```c
timer_future_t timer_at(uint64_t absolute_deadline);
timer_future_t timer_after(uint64_t duration);
```

### 25.2 Implementation

A timer object owns a promise. On expiration it resolves the promise.

```text
timer queue entry
    ↓ deadline expires
promise_resolve()
    ↓
waiting coroutine becomes runnable
```

### 25.3 Timer queues

The initial runtime may use one binary min-heap per worker.

```c
typedef struct timer_entry {
    uint64_t deadline;
    promise_t promise;
    _Atomic bool active;
} timer_entry_t;
```

For large timer counts, replace the heap with a hierarchical timing wheel.

### 25.4 Timer ownership

The worker owning the timer entry is responsible for resolving it. The resumed coroutine may be scheduled on any eligible worker.

### 25.5 Sleep API

```c
int coroutine_sleep_until(uint64_t deadline)
{
    timer_future_t timer = timer_at(deadline);
    int result = timer_future_await(&timer);
    timer_future_release(&timer);
    return result;
}
```

---

## 26. Timeouts and Multi-Wait

### 26.1 Await with deadline

```c
int future_await_until(
    future_t *future,
    uint64_t deadline,
    future_value_t *result);
```

This waits for either:

- the future completion;
- the deadline expiration;
- cancellation.

### 26.2 Shared wait operation

A multi-wait uses one atomic winner field:

```c
typedef enum wait_winner {
    WAIT_WINNER_NONE = 0,
    WAIT_WINNER_FUTURE,
    WAIT_WINNER_TIMEOUT,
    WAIT_WINNER_CANCEL,
} wait_winner_t;

typedef struct wait_operation {
    _Atomic wait_winner_t winner;
    coroutine_t *coroutine;
} wait_operation_t;
```

Each candidate attempts:

```c
wait_winner_t expected = WAIT_WINNER_NONE;
if (atomic_compare_exchange_strong(
        &operation->winner,
        &expected,
        WAIT_WINNER_FUTURE)) {
    runtime_make_runnable(operation->coroutine);
}
```

Losing registrations must be removed or marked inactive before their memory is reclaimed.

### 26.3 General select

A future version may support:

```c
int future_select(
    future_t **futures,
    size_t count,
    uint64_t deadline,
    size_t *completed_index,
    future_value_t *value);
```

The first implementation may limit select to one future plus one timeout to reduce cancellation complexity.

---

## 27. Cancellation

### 27.1 Cancellation meanings

Two operations must be distinguished:

1. stop waiting for a result;
2. attempt to cancel the underlying operation.

Stopping a wait does not guarantee that the IPC, I/O, or device operation has stopped.

### 27.2 Cancellation token

```c
typedef struct cancellation_token {
    _Atomic bool cancelled;
    spinlock_t lock;
    cancellation_waiter_t *waiters;
} cancellation_token_t;
```

### 27.3 Future cancellation

A future may register an operation-specific cancellation callback:

```c
state->cancel_operation = ipc_cancel_request;
state->cancel_context = request;
```

Cancellation attempts the state transition:

```text
PENDING -> CANCELLED
```

If cancellation wins:

- waiters wake with `ERROR_CANCELLED`;
- the runtime attempts to cancel the kernel operation;
- late completions are discarded using the request ID/generation;
- operation resources are released when the kernel confirms or completes.

If normal completion wins first, cancellation has no effect on the result.

### 27.4 Coroutine cancellation

Coroutine cancellation should initially be cooperative. Cancellation sets a flag that is observed at:

- future awaits;
- timer waits;
- explicit cancellation points;
- preemption safe points;
- runtime calls.

Asynchronously destroying a running coroutine is unsafe because it may hold locks or own partially initialized resources.

---

## 28. Joining Coroutines

### 28.1 Join as a future

Each joinable coroutine owns an internal completion promise and exposes a join future.

```c
typedef struct coroutine {
    ...
    promise_t join_promise;
    future_t join_future;
} coroutine_t;
```

On exit:

```c
promise_resolve(&coro->join_promise, completion_value);
```

### 28.2 Join API

```c
int coroutine_join(
    coroutine_t *coro,
    void **result);
```

Internally:

```c
return future_await(&coro->join_future, ...);
```

### 28.3 Detached coroutines

A detached coroutine has no required joiner and may be reaped after:

- it reaches `CORO_DEAD`;
- its scheduler reference is released;
- all external handles are released.

---

## 29. Channels and Streams

Futures are single-completion objects. Channels represent repeated communication.

```c
typedef struct channel channel_t;

future_t channel_send_async(channel_t *channel, value_t value);
future_t channel_receive_async(channel_t *channel);
```

A channel may internally match senders and receivers directly or buffer values.

Repeated microkernel endpoint messages are better represented as a stream or channel than as one shared future.

---

## 30. Synchronization Primitives

Coroutine-aware synchronization must suspend coroutines rather than worker threads.

Possible primitives include:

- coroutine mutex;
- semaphore;
- condition variable;
- event;
- barrier;
- read-write lock.

They can use the same waiter abstraction as futures.

Example mutex slow path:

```text
mutex unavailable
    ↓
register coroutine waiter
    ↓
CORO_RUNNING -> CORO_WAIT_FUTURE-like state
    ↓
unlock wakes one waiter
    ↓
CORO_RUNNABLE
```

Kernel-backed blocking primitives remain necessary for worker parking and interprocess synchronization.

---

## 31. Memory Management and Lifetime

### 31.1 Future state references

References may be held by:

- future handles;
- promise handles;
- request tables;
- timer entries;
- registered wait operations;
- continuation chains.

The shared state is freed when the reference count reaches zero.

### 31.2 Promise destruction

Destroying the last promise while the future is pending should reject the future with a broken-promise error:

```text
ERROR_BROKEN_PROMISE
```

This prevents waiters from sleeping forever when the producer disappears.

### 31.3 Waiter lifetime

A waiter must remain valid until one of these is true:

- it has been detached by completion;
- it has been removed by timeout or cancellation;
- it has been marked inactive and the future implementation guarantees it will no longer dereference the waiter.

Stack-allocated coroutine waiters are valid while the coroutine stack exists, but must be unregistered before the coroutine returns from `await`.

### 31.4 Coroutine lifetime

A coroutine structure and stack remain allocated while:

- it is runnable or running;
- it is registered as a waiter;
- a join handle exists;
- diagnostic or tracing references exist.

---

## 32. Memory Ordering

The initial implementation should prefer locks for complex object transitions. Atomics are still required for visible state and ownership.

Recommended ordering:

- publishing a terminal future state: `memory_order_release`;
- reading terminal state without lock: `memory_order_acquire`;
- publishing runnable coroutine state before queue insertion: release;
- consuming queue entries before execution: acquire;
- coroutine ownership claim: acquire or acquire-release;
- worker sleep publication: release;
- worker sleep observation before wake: acquire.

Locks provide acquire/release synchronization for protected fields.

Do not rely on `volatile` for inter-CPU synchronization.

---

## 33. Scheduler Invariants

The runtime shall continuously preserve these invariants:

1. A coroutine executes on at most one worker.
2. A worker executes at most one coroutine.
3. A runnable coroutine appears in exactly one run queue.
4. A running coroutine appears in no run queue.
5. A waiting coroutine appears in no run queue.
6. A waiter is woken at most once.
7. A future transitions from pending to exactly one terminal state.
8. Promise completion never schedules waiters while holding the future lock.
9. A coroutine stack is not freed while executing or registered as a waiter.
10. A worker never sleeps without an atomic recheck of work availability.
11. Kernel preemption does not modify coroutine scheduler state.
12. Runtime preemption-disable sections do not disable kernel scheduling.

Debug builds should assert these invariants aggressively.

---

## 34. Error Handling

Suggested generic errors:

```c
enum {
    ERROR_OK = 0,
    ERROR_NO_MEMORY,
    ERROR_INVALID_ARGUMENT,
    ERROR_INVALID_STATE,
    ERROR_TIMEOUT,
    ERROR_CANCELLED,
    ERROR_BROKEN_PROMISE,
    ERROR_ALREADY_COMPLETED,
    ERROR_COROUTINE_DEAD,
    ERROR_IPC_FAILED,
    ERROR_STACK_OVERFLOW,
};
```

Promise completion functions return `false` when the state is already terminal. Public APIs may map this to `ERROR_ALREADY_COMPLETED` where useful.

---

## 35. Observability and Diagnostics

### 35.1 Coroutine metadata

Track at least:

- unique coroutine ID;
- creation timestamp;
- current state;
- last worker;
- current wait reason;
- future/request ID;
- stack bounds;
- optional name;
- accumulated runtime;
- number of yields and migrations.

### 35.2 Runtime metrics

Expose:

- runnable coroutine count;
- waiting coroutine count by reason;
- queue length per worker;
- steals attempted and completed;
- worker park and wake counts;
- context-switch count;
- future completion count;
- stale/duplicate completion count;
- cancellation count;
- average wait duration;
- timer lateness;
- stack high-water mark where measurable.

### 35.3 Debug dump

A runtime dump should show:

```text
worker 0: running coro 42, local queue 3, sleeping false
worker 1: idle, local queue 0, sleeping true

coro 42: RUNNING, stack 31/64 KiB, worker 0
coro 51: WAIT_IPC, request 0x109a
coro 52: WAIT_TIMER, deadline 81234567
```

---

## 36. Security and Isolation

The kernel must not trust runtime-provided tokens as pointers.

Recommended properties:

- completion tokens are opaque 64-bit values;
- request IDs include generation protection;
- kernel validates user buffers and lengths;
- runtime validates event type and request ownership;
- stale completions cannot access freed future state;
- stack guard pages are non-present;
- executable stacks are prohibited unless explicitly required;
- future result destructors run in trusted runtime context.

Cross-process promises are not part of the generic runtime. IPC transports serialized results; the receiving process resolves its own local promise.

---

## 37. Suggested Kernel Interface

> **In the implementation:** mapping of the idealized names below to what the kernel
> actually exposes (see [§48.1](#481-primitive-mapping)):
>
> | Idealized (below)                 | Actual WASMOS facility                                                                     | Gap                                                                                                      |
> |-----------------------------------|--------------------------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------|
> | `sys_thread_yield`                | `WASMOS_SYSCALL_YIELD`(3)/`THREAD_YIELD`(8); wasm hostcalls `sched_yield`/`thread_yield`   | none                                                                                                     |
> | `sys_wait_u32`/`sys_wake_u32`     | `futex_wait`/`futex_wake` host calls, keyed by physical address | WASM guests only (`wasmos_futex_wait`/`wasmos_futex_wake`); no native syscall or `wasmos_driver_api_t` entry |
> | `sys_ipc_submit`/`sys_ipc_cancel` | *none* — `ipc_send` + `ipc_select_*`; replies correlate by `request_id` | IPC futures are built in user space ([§50](#50-native-single-worker-baseline-implemented), [§51](#51-wasm-stackless-c-baseline-implemented)); no submit/completion/cancel syscalls exist |
> | `sys_wait_events` (unified)       | `ipc_select_wait` / `ipc_select_wait_timeout` (≤ `IPC_SELECT_EPS_MAX = 8` endpoints)       | no single unified event syscall; timers/proc-death/IRQ already arrive as endpoint messages/notifications |
> | `sys_clock_monotonic`             | `clock_monotonic_ns` host call and system call → `timer_now_ns()` (doc 07, "Nanosecond Clock"); `sched_ticks` → `timer_ticks()` for tick deadlines | one host call per read, **no vDSO time page**; 4 ms steps on an x86_64 CPU without an invariant TSC |
> | `sys_arm_thread_timer`            | *none* — `sched_sleep_ms(ms)` blocks for a duration; `ipc_select_wait_timeout(ms)` or `futex_wait(…, timeout_ms)` bound a wait | ms granularity, tick-quantized                                                                           |
>
> The missing native-side wait/wake is the concrete kernel change this runtime
> needs before worker parking ([§14](#14-worker-parking-and-lost-wakeups)) can be implemented as written.

The minimal useful interface is:

```c
void sys_thread_yield(void);

int sys_wait_u32(
    _Atomic uint32_t *address,
    uint32_t expected,
    uint64_t absolute_deadline);

int sys_wake_u32(
    _Atomic uint32_t *address,
    uint32_t count);

int sys_ipc_submit(
    endpoint_t endpoint,
    const ipc_request_t *request,
    uint64_t completion_token);

int sys_ipc_cancel(uint64_t completion_token);

int sys_wait_events(
    event_t *events,
    size_t capacity,
    uint64_t absolute_deadline);

uint64_t sys_clock_monotonic(void);
```

A vDSO-like read-only shared time page is preferred for frequent safe-point deadline checks.

Optional additions:

```c
int sys_arm_thread_timer(
    uint64_t deadline,
    uint64_t event_token);

int sys_signal_event(event_handle_t event);
```

---

## 38. Public Runtime API Sketch

```c
/* Runtime */
int coroutine_runtime_init(const runtime_options_t *options);
void coroutine_runtime_shutdown(void);

/* Coroutines */
int coroutine_spawn(
    coroutine_t **out,
    void (*entry)(void *),
    void *arg,
    const coroutine_options_t *options);

coroutine_t *coroutine_current(void);
void coroutine_yield(void);
_Noreturn void coroutine_exit(void *result);
int coroutine_join(coroutine_t *coro, void **result);
int coroutine_detach(coroutine_t *coro);
int coroutine_cancel(coroutine_t *coro);

/* Futures and promises */
int future_create(future_t *future, promise_t *promise);
void future_retain(future_t *future);
void future_release(future_t *future);
void promise_retain(promise_t *promise);
void promise_release(promise_t *promise);

bool future_is_ready(const future_t *future);
int future_poll(const future_t *future, future_value_t *value);
int future_await(future_t *future, future_value_t *value);
int future_await_until(
    future_t *future,
    uint64_t deadline,
    future_value_t *value);

bool promise_resolve(promise_t *promise, future_value_t value);
bool promise_reject(promise_t *promise, int error);
bool promise_cancel(promise_t *promise, int reason);

/* Timers */
timer_future_t timer_at(uint64_t deadline);
timer_future_t timer_after(uint64_t duration);

/* IPC */
ipc_future_t ipc_call_async(
    endpoint_t endpoint,
    const ipc_request_t *request);

/* Cancellation */
void cancellation_token_init(cancellation_token_t *token);
void cancellation_request(cancellation_token_t *token);
bool cancellation_is_requested(const cancellation_token_t *token);
```

---

## 39. Example Flow

### 39.1 Application code

```c
static void service_request(void *arg)
{
    request_t *request = arg;

    ipc_future_t query = ipc_call_async(
        DATABASE_ENDPOINT,
        build_database_request(request));

    ipc_result_t response;
    int error = ipc_future_await_until(
        &query,
        runtime_now() + seconds(5),
        &response);

    if (error == ERROR_TIMEOUT) {
        send_timeout_response(request);
        return;
    }

    if (error != 0) {
        send_error_response(request, error);
        return;
    }

    send_success_response(request, &response);
}
```

### 39.2 Runtime sequence

```text
worker 0 executes coroutine A
    ↓
A submits async IPC request 72
    ↓
runtime stores request 72 -> promise
    ↓
A awaits the future
    ↓
future is pending
    ↓
A registers as waiter and becomes WAIT_FUTURE
    ↓
worker 0 executes coroutine B
    ↓
kernel reports completion for request 72
    ↓
runtime removes request 72 from request table
    ↓
promise is resolved
    ↓
A transitions WAIT_FUTURE -> RUNNABLE
    ↓
A is enqueued, possibly on worker 1
    ↓
worker 1 resumes A after future_await()
```

---

## 40. Structured Concurrency

A later high-level API should group child coroutines under a parent scope.

```c
task_group_t group;
task_group_init(&group);

task_group_spawn(&group, fetch_a, arg_a);
task_group_spawn(&group, fetch_b, arg_b);

int error = task_group_join(&group);
task_group_destroy(&group);
```

A task group ensures that children are joined or cancelled before parent-owned resources leave scope.

Detached coroutines should be reserved for process-lifetime services or explicitly supervised tasks.

---

## 41. Priority and Fairness

The initial scheduler may use equal-priority FIFO behavior within each worker queue.

Later extensions may add:

- coroutine priorities;
- deadline scheduling;
- latency-sensitive queues;
- priority donation for coroutine mutexes;
- worker affinity classes.

Priority must be considered across both scheduler layers. A high-priority coroutine cannot run if all of its workers are low-priority kernel threads.

The first implementation should avoid exposing coroutine priorities until kernel-thread priority semantics are stable.

---

## 42. Failure Modes

### 42.1 Double scheduling

**Symptom:** One coroutine executes on two CPUs.

**Prevention:** Queue uniqueness, owner CAS, state CAS, assertions.

### 42.2 Lost future wakeup

**Symptom:** A completed future has a permanently sleeping waiter.

**Prevention:** Serialize readiness check and registration under the future lock.

### 42.3 Lost worker wakeup

**Symptom:** Runnable work exists while all workers sleep.

**Prevention:** Atomic wait-if-equal kernel primitive and queue recheck after publishing sleep state.

### 42.4 Use-after-free from late IPC completion

**Symptom:** Completion resolves a recycled future or promise.

**Prevention:** Unique request IDs, generation counters, request-table-held references.

### 42.5 Stack freed while waiting

**Symptom:** Completion accesses a waiter stored on a freed stack.

**Prevention:** Waiting coroutine retains itself; waiter is unregistered before stack reclamation.

### 42.6 Blocking syscall on worker

**Symptom:** Unrelated coroutines stall.

**Prevention:** Runtime wrappers use asynchronous IPC and event waits. Mark unsafe blocking syscalls explicitly.

### 42.7 Preemption inside runtime critical section

**Symptom:** Queue or future state corruption.

**Prevention:** Safe-point-only preemption and runtime preemption-disable nesting.

---

## 43. Testing Strategy

### 43.1 Context switching

Test:

- register preservation;
- stack alignment;
- nested calls across yields;
- large local variables;
- coroutine exit;
- guard-page overflow.

### 43.2 Scheduler tests

Test:

- one worker, many coroutines;
- many workers, one coroutine;
- many workers, many coroutines;
- repeated migration;
- pinned coroutines;
- stealing from empty and non-empty queues;
- worker park/wake races;
- shutdown with sleeping workers.

### 43.3 Future tests

Test all races between:

- await and resolve;
- await and reject;
- await and cancel;
- timeout and resolve;
- cancellation and resolve;
- final promise release and await;
- multiple waiters and one completion;
- duplicate completion attempts.

Each race test should run for many iterations under SMP.

### 43.4 IPC tests

Test:

- immediate submission failure;
- normal completion;
- completion before await;
- completion during waiter registration;
- cancellation before completion;
- late completion after cancellation;
- duplicate completion;
- service death;
- process shutdown with requests pending.

### 43.5 Stress and fault injection

Inject:

- forced yields at runtime critical boundaries;
- random worker migration;
- delayed wake syscalls;
- duplicate and reordered completion events;
- allocation failures;
- timer lateness;
- worker termination;
- high request ID reuse pressure.

---

## 44. Implementation Phases

| Phase | State |
|---|---|
| 1. Cooperative single-worker runtime | Implemented with caller-owned records and stacks; no stack allocator, guard pages, or detached reaping |
| 2. Futures and promises | Implemented for one worker; no locks, broken-promise state, or cancelled state |
| 3. Timers | Event-loop timers implemented: caller-owned one-shot records on a deadline-sorted list in both loops (§50, §51); per-future deadlines are not |
| 4. SMP scheduling | Not implemented |
| 5. Asynchronous IPC | IPC futures implemented over event-loop intents; the syscalls listed below are not needed |
| 6. Safe-point preemption | Not implemented |
| 7. Advanced features | `race` and `all` implemented; the rest is not |

### Phase 1: Cooperative single-worker runtime

Implement:

- stack allocation;
- context initialization;
- context switch;
- spawn;
- yield;
- exit;
- join;
- detached reaping.

### Phase 2: Futures and promises

Implement:

- shared future state;
- lock-protected waiter registration;
- resolve, reject, and broken promise;
- coroutine-aware await;
- typed wrappers.

### Phase 3: Timers

Implement:

- monotonic clock access;
- per-worker timer heap;
- timer futures;
- sleep;
- await-with-timeout.

### Phase 4: SMP scheduling

Implement:

- one worker per CPU;
- per-worker queues;
- remote enqueue;
- work stealing;
- worker parking and waking;
- ownership and state assertions.

### Phase 5: Asynchronous IPC

Implement:

- IPC submission syscall;
- completion tokens;
- request table;
- event wait syscall;
- IPC futures;
- cancellation and stale-completion handling.

### Phase 6: Safe-point preemption

Implement:

- worker slice deadlines;
- cheap monotonic clock reads;
- WARP safe-point insertion;
- preemption-disable counters;
- scheduler fairness metrics.

### Phase 7: Advanced features

Consider:

- general future select;
- channels and streams;
- structured concurrency;
- priority scheduling;
- lock-free work-stealing deques;
- dynamic worker allocation;
- hard asynchronous coroutine preemption.

---

## 45. Recommended Initial Decisions

For the first production-capable version:

| Area                 | Decision                                      |
|----------------------|-----------------------------------------------|
| Coroutine type       | Stackful                                      |
| Scheduler            | M:N                                           |
| Workers              | One per available CPU                         |
| Run queues           | Per-worker, lock-protected deque              |
| Load balancing       | Work stealing                                 |
| Coroutine preemption | Cooperative safe points with timer deadline   |
| Kernel preemption    | Existing timer-based kernel scheduling        |
| IPC                  | Asynchronous submission and completion events |
| Wait API             | Kernel wait-if-equal plus event wait          |
| Future waiters       | Lock-protected linked list                    |
| Timer structure      | Per-worker binary min-heap                    |
| Cancellation         | Cooperative, state-transition based           |
| Join                 | Internal future/promise                       |
| Result API           | Generic core plus typed wrappers              |
| Stack growth         | Fixed stack plus guard page                   |
| Hard preemption      | Deferred                                      |

---

## 46. Open Questions

The following decisions depend on the final WASMOS kernel ABI:

1. Can one event wait consume IPC completions, timers, process-death events, and runtime wake events?
2. Can asynchronous IPC safely pin or copy user request buffers?
3. Is an IPC cancellation syscall available, and what are its completion guarantees?
4. Can a completion be delivered to any worker, or is it bound to the submitting thread?
5. Is a vDSO-like monotonic clock page available?
6. Does the process receive a fixed CPU allocation or dynamically varying virtual processors?
7. Can workers share one address space while retaining distinct kernel scheduling identities?
8. Are WASM executions permitted to migrate between workers without rebuilding CPU-local JIT state?
9. Does TLS identify workers, coroutines, or both?
10. Are runtime stacks mapped by a user-space pager, and can that pager deadlock on worker exhaustion?

---

## 47. Final Design Principle

The coroutine scheduler and future subsystem meet at one state transition:

```text
future_await():
    CORO_RUNNING -> CORO_WAIT_FUTURE

promise completion:
    CORO_WAIT_FUTURE -> CORO_RUNNABLE
```

The future records what the coroutine is waiting for. The promise represents the authority to complete that wait. The coroutine scheduler decides where and when the resumed coroutine runs.

The kernel remains responsible for CPUs, kernel threads, timer interrupts, IPC transport, and event delivery. The runtime remains responsible for user-space execution contexts, coroutine queues, asynchronous composition, and coroutine-level fairness.

This separation provides a generic foundation for IPC, timers, process waits, device I/O, channels, joins, and structured concurrency without teaching the kernel about individual coroutines.

---

## 48. Implementation Reality Baseline (verified 2026-07-18)

This section reconciles sections 1–47 with the WASMOS implementation.
Authoritative sources: `src/kernel/include/{thread,process,sched,sched_event,futex,ipc}.h`,
`src/kernel/{process,ipc,futex,sched_event,timer}.c`, `src/kernel/syscall.c`,
`abi/hostcalls.yaml` (host calls), `src/kernel/warp/link.cpp`
(their implementations), `src/libc/include/wasmos/{api,thread,thread_native,syscall_native,ipc}.h`,
`src/drivers/include/wasmos_native_driver.h`, and the sibling architecture docs
[`07-scheduling-and-preemption.md`](07-scheduling-and-preemption.md),
[`08-threading-and-lifecycle.md`](08-threading-and-lifecycle.md),
[`09-process-and-ipc.md`](09-process-and-ipc.md), and
[`29-threadable-scheduler.md`](29-threadable-scheduler.md).

### 48.1 Primitive mapping

| Design assumption (§) | What exists | Verdict |
|---|---|---|
| Kernel schedules **threads**, not coroutines (§1, §5) | `thread_t` is the schedulable unit; per-CPU ready queues `cpu_sched_t` with 7 priority levels; work stealing in `cpu_sched_try_steal` (`sched_thread.c`); up to `WASMOS_MAX_CPUS = 16` | **Matches.** |
| **N worker threads per process** (§6) | `process_t.thread_count`/`live_thread_count`; `process_thread_spawn_worker_internal` and `process_thread_spawn_user_internal` (`process.c`); native code can use the `THREAD_CREATE` syscall (10). WASM guests have no thread-creation host call | **Native only.** |
| **Parallel** coroutines across CPUs (§6.1) | Threads are scheduled and stolen across all CPUs, but a process with `needs_runtime_lock` (WARP) holds its per-process `runtime_lock` around every entry call (`process_trampoline`). Native processes do not take it | **Split.** Native code could run in parallel; WASM guests get concurrency only. |
| `sys_wait_u32` / `sys_wake_u32` for worker parking (§14, §37) | `futex_wait(uaddr, expected, timeout_ms, ctx)` / `futex_wake(uaddr, count, ctx)` (`futex.c`), keyed by **physical** address. Libc exposes the host calls as `wasmos_futex_wait`/`wasmos_futex_wake` through `api.h` | **WASM only.** No native syscall or driver-API entry. The guest mutexes do not use it (`TODO(user-mutex-futex)`). |
| `sys_thread_yield` (§12.2, §37) | Syscalls `YIELD` (3) and `THREAD_YIELD` (8); host calls `sched_yield` and `thread_yield` | **Matches.** |
| **Asynchronous IPC** `sys_ipc_submit` + completion tokens (§23, §37) | **Does not exist.** `ipc_send` enqueues and wakes the receiver; the reply is a separate message correlated by `request_id` and drained by the endpoint's pump. The event loop tracks outgoing requests as **intents** (`request_id → on_resolve`), and `wasmos_sys_{native,wasm}_ipc_future_t` turns one intent into a future | **Replaced.** Futures sit on the non-blocking transport; no submit/completion/cancel syscall is needed. |
| Unified `sys_wait_events` (§24) | `ipc_select_wait` / `ipc_select_wait_timeout` block on up to `IPC_SELECT_EPS_MAX = 8` endpoints; process death and IRQs arrive as messages or notifications | **Maps to select sets.** A worker's wake doorbell would be a notification endpoint or a futex word. |
| `sys_clock_monotonic`, vDSO time page (§15, §25, §37) | `clock_monotonic_ns` (host call and system call) → `timer_now_ns()`, 64-bit nanoseconds at the platform counter's resolution (doc 07, "Nanosecond Clock"); `sched_ticks` → `timer_ticks()`, 250 Hz, 32-bit. No vDSO page. Timeouts are in ms and tick-quantized | **Partial.** Safe-point deadline checks (§15.2) would pay a host call per clock read, and timers still fire at the 4 ms tick. |
| Stackful `coroutine_switch` swaps `RSP` between coroutine stacks (§9) | `wasmos_native_coroutine_context_switch` (`src/shared/coroutines/coroutines_<arch>.S`) does this for native code | **Native only.** A WARP guest runs JIT code in ring 3 on a stack it cannot swap. See [§49](#49-wrapper-architecture-one-contract-native-and-wasm-cores). |
| Guard-page / reserve-then-commit stacks (§8) | The kernel supports guard pages and reserved-VA linear memory. The shipped runtime takes caller-owned stacks and adds neither | **Feasible**, not implemented. |
| Generic waiter abstraction (§17) | A future holds two lists: waiting coroutines and continuations (`wasmos_future_continuation_t`) | **Implemented** in this simpler form. |
| Join via internal future (§28) | Every coroutine record embeds a completion future; `join` awaits it | **Implemented.** |

### 48.2 Required adjustments

1. **IPC futures replace synchronous IPC; they are not layered on it.** A request
   returns a future, the event loop records its `request_id`, and the endpoint's
   receive pump settles the promise when the correlated reply arrives, never
   parking in a nested receive. No `sys_ipc_submit`/`sys_ipc_cancel`/
   completion-token syscalls are needed. This is the documented cure for the
   `fs-manager ↔ device-manager` boot deadlock
   ([`09-process-and-ipc.md`](09-process-and-ipc.md)). Synchronous callers remain;
   see [#139](https://github.com/noctarius/wasmos/issues/139).

2. **The coroutine substrate is split by execution model.** The native stackful
   core cannot serve WASM guests, which use stackless resumable tasks. See
   [§49](#49-wrapper-architecture-one-contract-native-and-wasm-cores).

3. **WASM concurrency is M:1, not M:N.** `runtime_lock` serializes runtime
   execution within a WARP process, so the "one worker per CPU" policy
   (§6.2) yields no parallelism for WASM. Coroutines still hide IPC and timer
   latency on one worker. WASM parallelism would require reentrant runtime
   instances or one process per parallel lane.

4. **Native worker parking needs a wait primitive (§14).** `futex_wait` has no
   native entry point. Either add a syscall path (`int 0x80` / `svc #0`) or park
   native workers on a notification endpoint.

5. **Timing is in ms/ticks (§15, §25, §26).** Deadlines are
   `sched_ticks()`-based and 4 ms-quantized; there is no ns clock and no vDSO page.
   Safe-point checks (§15.2) cost a host call, so budget accordingly, or gate
   preemption checks behind a loop-iteration counter rather than a per-iteration
   clock read.

6. **Worker count comes from `wasmos_sched_cpu_count()`, and the process holds no CPU
   reservation (§6.2).** Threads are globally scheduled with stealing; there is no
   per-process virtual-CPU allocation. `worker_count = min(sched_cpu_count(),
   configured_limit)` is a hint, not a guaranteed parallelism width.

### 48.3 Answers to the §46 open questions (as of 2026-07-18)

1. **One event wait for IPC + timers + proc-death + wake?** Partially — `ipc_select_wait[_timeout]` covers up to 8 endpoints, and process death and IRQs arrive as endpoint traffic, so a select set with a timeout *is* the unified wait; there is no single `sys_wait_events` beyond it.
2. **Async IPC buffer pinning/copy?** Not applicable — IPC copies a fixed 32-byte `ipc_message_t` (eight 32-bit words: type, source, destination, request ID, and four arguments); bulk data moves through the borrow/xfer-buffer model, not the async path.
3. **IPC cancellation syscall?** No. Cancellation is local: the intent is removed, and a late reply matches nothing.
4. **Completion bound to submitter or any worker?** The reply is a message on the caller's reply endpoint; **any thread of that context that owns/pumps the endpoint** can consume it.
5. **vDSO monotonic clock page?** No — only the `sched_ticks` hostcall (4 ms granularity).
6. **Fixed CPU allocation vs dynamic?** Dynamic. Global scheduling with work-stealing across up to 16 CPUs; **no per-process reservation**.
7. **Workers share one address space with distinct kernel identities?** Yes — threads share `context_id`/address space and each has its own `tid` and saved `thread->ctx`.
8. **WASM migration between workers rebuilding CPU-local JIT state?** Constrained. WARP execution is serialized by `runtime_lock` and carries per-thread ring-3 return state; migration is a kernel scheduler decision, but WASM parallel migration across workers is not a supported concurrency model yet.
9. **Does TLS identify workers or coroutines?** The kernel identifies the current thread/CPU via `GS`-based per-CPU data (`cpu_local()`); coroutine identity is a user-space runtime concept with no TLS backing.
10. **User-space pager deadlock on worker exhaustion?** Not a current risk — thread kernel stacks and committed regions are kernel-mapped; there is no user-space pager in the fault path that could deadlock on worker starvation.

---

## 49. Wrapper Architecture: One Contract, Native and WASM Cores

The driving requirement is that **coroutines and futures are usable from native
drivers and services *and* from WASM guests**. The shape is **one shared
*future/promise* contract over two distinct *coroutine* cores**, wrapped across the
two build axes WASMOS already maintains.

### 49.1 The two axes that already exist

Every user-space facility in WASMOS is duplicated along two axes, and any
coroutine/future API must follow the same layout:

- **Axis A — execution model:** `src/libsys/wasm` (C sources and headers built on
  `"wasmos"` host calls) vs `src/libsys/native` (C sources and Zig wrappers in
  `src/libsys/native/zig/` driving the `wasmos_driver_api_t` table, whose ABI
  stamp is `WASMOS_NATIVE_ABI_MAGIC`, `'WNAP'`, and
  `WASMOS_NATIVE_ABI_VERSION`). The coroutine runtimes of both models, the
  assembly context switches included, live in `src/shared/coroutines/` (§49.3).
- **Axis B — language shim:** `src/libc/include/wasmos/*.h` + `src/libc/src/*.c`
  (C), and one shim per guest language: `src/libc/{rust,go,zig,assemblyscript}/`.
  Each carries the general shim (`wasmos.<ext>`) and a coroutine binding
  (`coroutine.<ext>`).

### 49.2 Layering: shared contract, divergent core

```text
L2  Coroutine scheduler          NATIVE stackful core        WASM stackless core
    (execution contexts)         (§50; §7–§15 the design)    (§51: resumable tasks)
                                        │                              │
                                        └──────────────┬───────────────┘
L1  Future / Promise core  ── single CONTRACT (§16–§22; shipped subset in §50, §51) ──
    (waiter-agnostic; intents = continuation waiters)
                                        │
L0  Kernel primitives  ── threads · futex · sched_event · ipc_send · ipc_select[_timeout] · sched_ticks ──
    (shared by everyone; §48.1)
```

- **L0 (kernel):** shared by native and WASM (native via syscalls and
  `wasmos_driver_api_t`; WASM via `"wasmos"` host calls).

- **L1 — Future/Promise (single contract, one C implementation and one port):**
  the state machine `PENDING → READY/FAILED`, waiters, continuations, and
  settlement are pure logic over L0 with no stack switching. One C source,
  `src/shared/coroutines/coroutines_core.c`, implements them for both runtimes,
  together with the parts of L2 that do not depend on how a coroutine suspends
  (§49.3). The names and semantics are the same in `coroutine_native.h` and
  `coroutine_wasm.h`, `wasmos_future_then_flat` included. Rust, Zig, and Go link
  the WASM C runtime; AssemblyScript carries a port because `asc` cannot link C
  objects.

  The contract fixes how a failure is signalled. A future resolves with a value
  and rejects with a negative status, a packed code from `abi/errors.yaml`. A
  coroutine's completion future follows the same rule in both cores: a task that
  fails rejects it with its negative status, and a value goes through resolve.
  `join` therefore returns 0 and writes the value to its out-parameter for a
  coroutine that finished, and returns the negative status, leaving the
  out-parameter untouched, for one that failed. A status that names no failure
  where one is required -- a positive continuation-callback return, or a
  positive task return other than `YIELDED` -- rejects with
  `WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS`.

  A `race`/`all` registers every source or none. A group record still active from
  an earlier unsettled call is refused, and a registration that fails after some
  sources are linked unlinks them again, so a `NULL` return leaves no
  continuation registered and no input bound to a runtime it did not have.
  Settlement alone does not make a record reusable: starting a new group resets
  the group future, so a record is reused only after every consumer of its
  previous group future has run. A continuation chained on the old future that is
  still queued at reuse is stranded or receives the next group's result; the
  runtime does not refuse that reuse (#989).

  A caller-owned record starts zeroed (`= {0}`, or static storage), because
  the runtime reads its state before it writes it: `wasmos_async_start`
  refuses a coroutine whose state is neither `NEW` (0) nor `DEAD`, and
  `wasmos_future_then`/`_then_flat` refuse a continuation whose `active` is
  set (`coroutines_startable`, `src/shared/coroutines/coroutines_core.h`;
  `wasmos_future_then`, `coroutines_core.c`). An uninitialised stack record
  holds garbage there, so the call returns `NULL` depending on what the stack
  held before.

  An await binds the future to the runtime whose loop is resuming the caller. A
  run loop started from inside a coroutine restores the outer runtime when its
  resume returns, so the outer coroutine can still await, yield and exit; an
  await on a future pinned to a runtime other than the resuming one is refused.

- **L2 — Coroutine scheduler (the part that diverges):** the ready queue, the
  run loop, start bookkeeping and `join` are shared with L1; how a coroutine
  suspends and resumes is not.

  - **Native core.** Stackful: `coroutines_native.c` plus an assembly context
    switch per architecture, with C and Zig interfaces. It is single-worker. Native
    processes take no `runtime_lock`, so the M:N design of §7–§15 remains possible
    there.

  - **WASM core.** A stackless task whose resume function records its own progress.
    Fibers built on guest threads were considered and rejected: guests have no
    thread-creation host call. Green threads suspended at the host-call boundary are
    the open proposal of [§52](#52-green-thread-coroutines-for-wasm-guests-spike).

### 49.3 Concrete placement

The coroutine runtime lives in `src/shared/coroutines`, split by target:

- `coroutines_core.c` is everything both runtimes do the same way: settlement,
  waiters, `then`/`then_flat`, `race`/`all` with their input validation,
  continuation dispatch and cancellation, the ready queue, the run loop, task
  start bookkeeping, completion settlement and `join`. It is compiled once per
  runtime, over that runtime's record types, because the records keep the
  layouts their public headers and the Rust, Go and Zig bindings fix. Exactly
  one define selects the runtime: `WASMOS_COROUTINES_RUNTIME_WASM` or
  `WASMOS_COROUTINES_RUNTIME_NATIVE`; neither or both is a compile error. The
  define, not the target, decides, because the WASM runtime is also compiled
  for the host by the unit tests.
- The define picks the runtime's internal glue header, `coroutines_wasm.h` or
  `coroutines_native.h`, which maps `coroutines_runtime_t`,
  `coroutines_coroutine_t` and the `COROUTINES_*` states onto the public
  records. Both include `coroutines_core.h`, the interface between the core and
  the runtime file: the hooks and core functions that cross the two translation
  units, with hidden visibility and the `wasmos_coroutines_` prefix, so
  `libc.wlp` exports none of them.
- The runtime file supplies the two operations whose mechanism differs:
  `wasmos_coroutines_resume` (run one step of a coroutine) and
  `wasmos_coroutines_park` (give the worker back after an await parked the
  caller). `coroutines_wasm.c` calls a task's resume function and reports
  `WASMOS_WASM_AWAIT_PENDING`; `coroutines_native.c` prepares a coroutine's
  stack and switches contexts for resume, park, yield and exit through
  `coroutines_{x86_64,aarch64}.S`.
- `scripts/buildgen/coroutines_sources.py` names each runtime's C sources and
  its define; the build manifests take them from there.
- libsys logic above the core that does not depend on the runtime is one
  source in `src/shared/libsys`, selected by the same define, because it
  settles futures of the core built for that runtime; an internal transport
  header per runtime maps the event loop, intents, transfer buffers (owned and
  lent), replies and the tick counter onto it
  ([libsys](14-libsys-and-service-runtime.md), "Shared Sources").
  `scripts/buildgen/libsys_sources.py` names those sources.

| Layer | Native (`src/libsys/native`) | WASM (`src/libsys/wasm`, `src/libc`) |
|---|---|---|
| L1 + L2 core | `src/shared/coroutines/coroutines_core.c` (shared), built with `WASMOS_COROUTINES_RUNTIME_NATIVE` | `src/shared/coroutines/coroutines_core.c` (shared), built with `WASMOS_COROUTINES_RUNTIME_WASM`; port in `src/libc/assemblyscript/coroutine.ts` |
| L2 mechanism | `src/shared/coroutines/coroutines_native.c` (glue `coroutines_native.h`), `coroutines_{x86_64,aarch64}.S` | `src/shared/coroutines/coroutines_wasm.c` (glue `coroutines_wasm.h`) |
| Event loop | `src/shared/libsys/event_loop.c` (shared), built with `WASMOS_COROUTINES_RUNTIME_NATIVE` (transport `transport_native.h`); `park` is native-only | `src/shared/libsys/event_loop.c` (shared), built with `WASMOS_COROUTINES_RUNTIME_WASM` (transport `transport_wasm.h`); `poll` parks on the loop's select set; port in `src/libc/assemblyscript/eventloop.ts` |
| IPC futures | `ipc_future_native.c` | `ipc_future_wasm.c`; `src/libc/assemblyscript/eventloop.ts` |
| Service runtime and entry | `service_runtime_native.c`, `service_async_entry_native.c` | `service_runtime_wasm.c`, `service_async_entry_wasm.c`, `app_async_entry_wasm.c`, `go_async_app_wasm.c` |
| Service watch and await | `src/shared/libsys/svc_watch.c` (shared), built with `WASMOS_COROUTINES_RUNTIME_NATIVE` (transport `transport_native.h`) | `src/shared/libsys/svc_watch.c` (shared), built with `WASMOS_COROUTINES_RUNTIME_WASM` (transport `transport_wasm.h`) |
| sysfs owner | `src/shared/libsys/sysfs_owner.c` (shared), built with `WASMOS_COROUTINES_RUNTIME_NATIVE` (transport `transport_native.h`) | `src/shared/libsys/sysfs_owner.c` (shared), built with `WASMOS_COROUTINES_RUNTIME_WASM` (transport `transport_wasm.h`); stream serving WASM-only |
| Language bindings | `zig/libsys.zig` | `src/libc/{rust/coroutine.rs,zig/coroutine.zig,go/coroutine.go}`, `go_coroutine_trampoline.c` |
| Kernel gap for M:N | native `futex_wait`/`futex_wake`, or parking on endpoints | none; one worker per instance |
| Built into | each native service or driver's image | `libc.a` and `libc.wlp` (the core, event loop, IPC futures, service runtime, watch and sysfs owner; a Zig guest compiles the same list, `libsys_sources.wasm_runtime()`); the entry shims and `go_coroutine_trampoline.c` into each module that uses them |

### 49.4 Recommended sequencing (supersedes §44 phase boundaries where they conflict)

1. **Native single-worker core.** Done ([§50](#50-native-single-worker-baseline-implemented)).
2. **C WASM L1/L2 baseline.** Done ([§51](#51-wasm-stackless-c-baseline-implemented)).
3. **Language shims.** Done for Zig, Rust, Go, and AssemblyScript (§51).
4. WASM parallelism (the `runtime_lock` question) and hard preemption (§15.5)
   remain deferred.

## 50. Native Single-Worker Baseline (implemented)

`src/shared/coroutines/{coroutines_native.c,coroutines_x86_64.S}` implements
the x86-64 target over the shared core (§49.3); `coroutines_aarch64.S` is the
AAPCS64 counterpart for the AArch64 target. Both use caller-owned coroutine
records and stacks plus one cooperative ready queue. No kernel worker is
created: the runtime runs on the calling native thread.

The types in `coroutine_native.h` (abridged to the fields that matter to a
caller; the header is complete):

```c
typedef enum {
    WASMOS_NATIVE_COROUTINE_NEW = 0,
    WASMOS_NATIVE_COROUTINE_READY,    /* 1 */
    WASMOS_NATIVE_COROUTINE_RUNNING,  /* 2 */
    WASMOS_NATIVE_COROUTINE_WAITING,  /* 3 */
    WASMOS_NATIVE_COROUTINE_DEAD,     /* 4 */
} wasmos_native_coroutine_state_t;

typedef enum {
    WASMOS_FUTURE_PENDING = 0,
    WASMOS_FUTURE_READY,              /* 1 */
    WASMOS_FUTURE_FAILED,             /* 2 */
} wasmos_future_state_t;

typedef struct wasmos_future {
    wasmos_future_state_t state;
    int32_t status;                   /* negative once FAILED, else 0 */
    uintptr_t value;
    wasmos_native_coroutine_runtime_t* runtime;  /* bound on first use; a task's
                                                    completion: at spawn */
    wasmos_native_coroutine_t* waiters;
    wasmos_future_continuation_t* continuations;
} wasmos_future_t;

typedef struct wasmos_promise {
    wasmos_future_t* future;
} wasmos_promise_t;
```

The saved context is the stack pointer, the callee-saved registers, and the
resume address: `rsp`, `rbx`, `rbp`, `r12`–`r15`, `rip` on x86-64 (64 bytes) and
`sp`, `x19`–`x30` on AArch64 (104 bytes). Floating-point and SIMD state is not
saved. A stack must be at least 1024 bytes.

| Function | Result |
|---|---|
| `wasmos_native_coroutine_runtime_init(runtime)` | |
| `wasmos_native_coroutine_spawn(runtime, coroutine, stack, size, entry, arg)` | 0, or -1 for invalid input |
| `wasmos_async_start(...)` (same arguments) | completion future, or `NULL` |
| `wasmos_native_coroutine_run_budget(runtime, budget)` / `_run(runtime)` | coroutines resumed, or -1 for invalid or reentrant use |
| `wasmos_native_coroutine_runtime_has_ready(runtime)` | whether work is queued |
| `wasmos_native_coroutine_yield()` | |
| `wasmos_native_coroutine_exit(result)` | does not return; rejects the completion future with a negative result, resolves it with a non-negative one |
| `wasmos_native_coroutine_join(coroutine, &result)` | 0 with the exit result written, or the negative exit result (§49.2) |
| `wasmos_future_init(future, promise)` | |
| `wasmos_future_poll(future, &status, &value)` | whether it has settled |
| `wasmos_future_await(future, &value)` | 0 or the rejection status; -1 outside a coroutine |
| `wasmos_future_then(runtime, future, continuation, on_success, on_error, user)` | child future, or `NULL` |
| `wasmos_future_then_flat(runtime, future, continuation, adopt_continuation, on_success, on_error, user)` | child future, or `NULL`; a success callback returns `WASMOS_FUTURE_CHAIN_NEXT` (2) with the next future as its value, and the child adopts that future's outcome; with no future, or one `adopt_continuation` cannot register on, the child rejects with `WASMOS_ERR_LIBSYS_CHAIN_NOT_ADOPTED`; from an error callback `WASMOS_FUTURE_CHAIN_NEXT` is a positive status and rejects the child with `WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS` |
| `wasmos_future_race(...)` / `wasmos_future_all(...)` | group future, or `NULL` with nothing registered |
| `wasmos_promise_resolve(promise, value)` / `_reject(promise, status)` | `false` if already settled; a reject status must be negative |

The future/promise core is local and single-worker:

- a future is `PENDING`, `READY`, or `FAILED`;
- `await` parks the current coroutine in the future's waiter list;
- resolve/reject settles exactly once and makes all waiters runnable;
- caller-owned `future_then` registrations provide separate success/error
  callbacks and return a child future held by the continuation record; a
  callback resolves that child with its output value or rejects it by returning
  a negative status (a positive return rejects it with
  `WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS`), while a missing callback forwards the
  parent outcome;
  callbacks are dispatched by `wasmos_native_coroutine_run[_budget]()` and never
  invoked inline by registration or settlement;
- every coroutine exposes its exit result as a join future, rejected for a
  negative result and resolved for a non-negative one (§49.2).

`wasmos_async_start()` is the native C async-function boundary: it starts a
caller-owned coroutine and returns that coroutine's completion future. The
worker body remains an ordinary C function and can use `await` and `yield`.

The same caller-storage model supports `wasmos_future_race()` and
`wasmos_future_all()`, with `WASMOS_FUTURE_RACE(...)` and
`WASMOS_FUTURE_ALL(...)` variadic convenience macros. `race` settles from the
first source outcome; `all` resolves to the caller's value array after every
source succeeds, or rejects on the first failure. When the group settles, the runtime
unlinks the continuations of the sources that are still pending, so the group
state, continuation array, and value array must remain live only until the group
future settles.
The Zig wrappers take slices for inputs, values, and continuations, checking
their matching lengths before registering the group.

`wasmos_sys_native_ipc_future_t` promotes one native event-loop intent into a
caller-owned future. `wasmos_sys_native_ipc_future_send()` posts the ordinary
non-blocking IPC request and records its generated `request_id`; the existing
single endpoint pump resolves the operation with a copy of the matched reply.
A protocol-specific reply-status callback may reject the future; a non-negative
rejection status becomes `WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS`. It may also
answer `WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT` after sending on the same record,
as the WASM bridge's `WASMOS_SYS_IPC_FUTURE_RESENT` (§51): the reply settles
nothing and the future waits for the next one; RESENT with no request in flight
rejects. Local
`wasmos_sys_native_ipc_future_cancel()` removes the intent and rejects it; it
does not cancel transport work, so a later reply matches no intent and goes to the
loop's type or default handler.
The future follows the server it was sent to, as the WASM bridge does
([§51](#51-wasm-stackless-c-baseline-implemented)): each send first registers
`api->ipc_peer_await` from the source endpoint on the destination, and the
loop's hangup for that destination rejects the future with `WASMOS_PEER_GONE`
through the intent's reject callback (`wasmos_sys_native_intent_on_reject`).
An `api` without `ipc_peer_await` or `sched_current_pid` cannot follow the
server, so the send rejects with `WASMOS_ERR_LIBSYS_BAD_ARGS` and nothing is
sent.
The C and Zig wrappers expose the same caller-storage contract.
The native net-stack uses this path for `NETDRV_IPC_LINK_GET`: a coroutine per
interface awaits the driver's reply before the interface comes up.

The native loop (`wasmos_sys_native_event_loop_t`) keeps the same doorbells,
timers and hooks as the WASM loop of §51, each a caller-owned record
(docs/architecture/33-completion-ports.md, "Event-Loop Support"):

| Function | Contract |
|---|---|
| `wasmos_sys_native_event_loop_add_doorbell(loop, endpoint, on_ring, user)` | up to `WASMOS_SYS_NATIVE_LOOP_DOORBELLS` (2) notification endpoints the service owns, while the select set `park` waits on has room: the receiver, the added endpoints and the doorbells number at most `WASMOS_SYS_NATIVE_LOOP_SELECT_EPS` (8, `IPC_SELECT_EPS_MAX`), and `add_endpoint` and `add_doorbell` refuse the one past that with `WASMOS_FULL`; every poll takes each (`api->ipc_notification_take`) and runs `on_ring` for a raised one |
| `wasmos_sys_native_event_loop_add_timer(loop, timer, deadline_ms, on_expire, user)` / `_cancel_timer` | one-shot `wasmos_sys_native_timer_t` on a deadline-sorted list in `api->sched_ticks`, compared wrap-safe; every poll runs the expired ones before it takes a message |
| `wasmos_sys_native_event_loop_add_hangup_hook(loop, hook)` / `_remove_hangup_hook` | `wasmos_sys_native_hangup_hook_t`, run for every `WASMOS_IPC_HANGUP` after the intents are released and before the type or default handler |
| `wasmos_sys_native_event_loop_add_park_hook(loop, hook)` / `_remove_park_hook` | `wasmos_sys_native_park_hook_t`, run at the start of every `park` that is to wait, ahead of the set it waits on and the wait's bound, so an endpoint or doorbell a hook adds is watched and a timer a hook arms bounds that wait; a hook may remove itself, never another |
| `wasmos_sys_native_event_loop_park(loop, timeout_ms)` | for an idle hook: waits on a select set over the receiver, the added endpoints and the doorbells, bounded by the earliest timer; the set is rebuilt (`ipc_select_destroy` + `ipc_select_listen`) whenever `endpoint_generation`, bumped by `add_endpoint` and `add_doorbell`, has changed; a due timer returns at once |

The poll itself never blocks.

Native services may use libsys's `async_initialize` ELF entry: it starts the
service runtime over the global `wasmos_async_service` configuration and invokes
its `main` callback as the root coroutine with the loader-provided
`wasmos_driver_api_t *`. The pump resumes one coroutine at a time and then calls the
service's `idle` hook, or `sched_yield` when it has none. The hook runs on the
thread's own stack, outside every coroutine, and may block. A coroutine must
not: while it waits, no other coroutine of the service runs. In a ring-0 native
image the scheduler also refuses to suspend a thread whose stack pointer lies
outside the kernel's shared address range (`process_validate_thread_context`,
`src/kernel/process.c`), where a coroutine stack in the image's own data lies.

Deadlines, generic future cancellation, multi-worker synchronization, CQ
dispatch, allocator ownership, and guard-page stack allocation are deferred.
The caller must retain all coroutine and stack storage until the coroutine is
dead and no joiner can reference it.

The public C ABI is in
`src/libsys/native/include/wasmos/coroutine_native.h`. `libsys.zig` exposes the
same C types and functions to Zig native services. The native `net-stack` service
runs on this runtime.

`tests/unit/test_native_coroutine.c` validates cooperative yield order,
pending-future suspension/wakeup, duplicate promise settlement rejection,
join, value-transforming chains, rejection recovery, callback-caused
rejection, and `wasmos_async_start()` completion-future return on x86-64 and
AArch64 hosts. It also covers waiter and joiner fan-out, terminal callback
registration, unchanged-outcome forwarding, re-entrant callback dispatch,
contract rejection, yield stress, race/all success and failure paths, exit
polarity, all-or-none group registration, named rejections for positive
callback statuses, `then_flat` adoption of a later resolution or rejection,
its named rejections and an error callback's `WASMOS_FUTURE_CHAIN_NEXT`
rejecting rather than chaining, and a run loop nested in a coroutine.
`tests/unit/test_native_coroutine.zig` covers the Zig wrappers, `futureThenFlat`
included.

`tests/unit/test_native_ipc_future.c` validates request construction and reply
copying, protocol-directed rejection, immediate transport-send failure, and
local cancellation and late-reply handling through a fake native driver API.

`wasmos_future_then` returns the continuation record's caller-owned child future,
so native C and Zig can build value-transforming, rejection-propagating chains
without allocation.

## 51. WASM Stackless C Baseline (implemented)

`src/shared/coroutines/coroutines_wasm.c` (over the shared core, §49.3) and
`src/libsys/wasm/include/wasmos/coroutine_wasm.h` provide the C WASM
counterpart. It has the same caller-owned `Future`, `Promise`,
`then`, `race`, `all`, completion-future, and `wasmos_async_start()` concepts
as the native core, but it never attempts to capture a C/WASM call stack.

A task supplies `wasmos_wasm_task_resume_fn` and records its own program
counter in caller-owned state. A task written as a resumable macro step (`fat_co.h` in
fs-fat) places its resume label BEFORE the statement that awaits or submits, so
a resumed task executes that statement again. Every function such a statement
calls must therefore be idempotent across the resume: it latches its
submission and reports completion on the second entry, otherwise each resume
submits again and the task never finishes (fs-fat,
[Filesystem Stack](18-filesystem-stack.md), "Resumable steps"). When `wasmos_future_await()` returns
`WASMOS_WASM_AWAIT_PENDING`, the task is parked and its resume function must
return `WASMOS_WASM_TASK_YIELDED`; after settlement the scheduler invokes it
again. A task returns zero with an output value to resolve its completion
future, or a negative status to reject it (§49.2); any other positive return
rejects it with `WASMOS_ERR_LIBSYS_BAD_FUTURE_STATUS`. This is the portable C substrate
that language wrappers bind directly while retaining their own task-state
machines.

Future callbacks are always queued through `wasmos_wasm_coroutine_run()`;
neither registration nor promise settlement invokes user callbacks inline.
`race` settles on the first source outcome, and `all` resolves to the supplied
value array only after every input succeeds. Group and continuation storage is
caller-owned and must remain live until the group future settles; the runtime then
unlinks the sources that are still pending.

`coroutine_wasm.h` uses the names of §50 with these differences:

| Item | WASM |
|---|---|
| Records | `wasmos_wasm_runtime_t`, `wasmos_wasm_coroutine_t`; states `WASMOS_WASM_COROUTINE_NEW`..`DEAD` = 0..4, as in the native core |
| Task body | `int32_t (*wasmos_wasm_task_resume_fn)(void *user, uintptr_t *out_value)` |
| Task results | `WASMOS_WASM_TASK_COMPLETE` 0, `WASMOS_WASM_TASK_YIELDED` 1, negative = failure |
| Await | `wasmos_future_await` returns `WASMOS_WASM_AWAIT_PENDING` (1) after parking the task |
| Start | `wasmos_async_start(runtime, coroutine, resume, user)`; there is no `spawn`, stack, or `exit` |
| Run | `wasmos_wasm_coroutine_run_budget`, `wasmos_wasm_coroutine_run` |

`service_runtime_wasm.c` supplies the async entry points. `async_initialize`
(drivers and services) runs the global `wasmos_async_service` configuration and
`async_wasmos_main` (applications) runs `wasmos_async_app`. Both create the reply
endpoint and the event loop, start the root task, and alternate one task resume with
one turn of the event loop while the root task waits. With another task ready that
turn drains what is queued without parking; with none it is a poll, which parks on
the loop's select set.

`tests/unit/test_wasm_coroutine.c` runs the C core as host code and validates
cooperative yield order, plain pending-future runtime binding, parking/wakeup,
completion join, duplicate settlement rejection, deferred `then` callbacks,
value and error propagation, race/all success and failure behavior, completion
polarity, refusal of an active group record and of every invalid group input,
all-or-none group registration, named chain rejections, and a run loop nested
in a task. The
`test_warp_wasm_coroutine` suite, built on x86-64 hosts in WARP configurations,
additionally compiles
`tests/unit/wasm_coroutine_warp_fixture.c` to wasm32 and executes it through
the WARP JIT.

`src/libc/rust/coroutine.rs` links the same
`coroutines_wasm.c` runtime into Rust WASM modules and presents `Runtime`,
`Future`, `Promise`, `Coroutine`, `Continuation`, and `FutureGroup` as Rust
types with methods. Thus `Future::poll`, `Future::await_value`,
`Future::then`, `Promise::resolve`, `Promise::reject`, `Coroutine::start`,
`Coroutine::join`, and `FutureGroup::{race,all}` do not duplicate or reinterpret
the scheduling semantics. `tests/unit/test_wasm_coroutine.rs` links that Rust
wrapper to the host build of the same C core and exercises task wakeup, join,
deferred chaining, race, and all.

`src/libc/zig/coroutine.zig` provides the matching Zig method surface under
`wasmos.coroutine`. Its `Runtime`, `Future`, `Promise`, `Coroutine`, and
`FutureGroup` methods bind directly to the same C symbols. The host test
`tests/unit/test_wasm_coroutine.zig` covers task wakeup/join, deferred chaining, and
race behavior against that C core.

`src/libc/go/coroutine.go` provides the matching TinyGo caller-storage surface.
`Runtime`, `Future`, `Promise`, `Coroutine`, `Continuation`, and `FutureGroup`
bind to the C ABI through TinyGo extern declarations.
Go has no portable C function-pointer value, so `Coroutine.Start` and
`Future.Then` take a wasm table-address `Callback`. `Coroutine.StartTask`,
`Future.ThenGo`, `Future.ThenFlatGo`, and `Future.CatchGo` accept Go code instead:
`go_coroutine_trampoline.c` passes a 32-bit ID through C and calls back into an
exported Go function. The Go records are opaque word arrays whose sizes
`tests/unit/test_go_abi_sizes.c` checks against the C structs.

`src/libc/assemblyscript/coroutine.ts` is a port of the C core rather than a
binding; the C runtime is its reference. An AssemblyScript program that loads
`libc.wlp` through dylink can call the C core itself
([Dynamic Libraries → Consumers in Other Languages](41-dynamic-libraries.md)).
A task is a subclass of `Task` with a `resume` method. `eventloop.ts` provides the
event loop, `IpcFuture`, and `coroutineMain`, the pump for a driver written as one
coroutine. `tools/as_coroutine_transform.mjs` lowers a function marked `@coroutine`
into such a task, with calls to `@suspend` functions as its suspension points.
`tests/unit/test_as_{coroutine,coroutine_transform,eventloop}.ts` cover them.

`wasmos_sys_wasm_ipc_future_t` adapts one `wasmos_sys_event_loop_t` intent
into a caller-owned future. It copies the correlated reply before resolving,
allows a protocol callback to reject it, and rejects immediately on local send
failure. Local cancellation removes the intent and rejects the future; it does
not cancel transport work, so any late reply follows ordinary event-loop
dispatch. Rust, Zig, and Go expose the same event-loop and IPC-future storage
records over that C implementation. An intent matches a reply by `request_id` and by
the endpoint the request was sent to. A loop holds up to 16 outstanding intents and
takes messages from its receiver and up to 7 more endpoints.

Besides its message endpoints the loop keeps four caller-owned extensions
(docs/architecture/33-completion-ports.md, "Event-Loop Support"), mirrored in
Rust, Go, Zig (`add_doorbell`/`AddDoorbell`/`addDoorbell` and their siblings)
and AssemblyScript (`EventLoop.addDoorbell`, `Timer`, `HangupHook`,
`ParkHook`):

- **Doorbells.** `wasmos_sys_event_loop_add_doorbell(loop, endpoint, on_ring,
  user)` adds a notification endpoint the process owns to the select set and to
  `doorbells[]` (`WASMOS_SYS_LOOP_DOORBELLS`, 2), outside the message rotation.
  Every `poll` and `drain` takes each doorbell (`ipc_notification_take`) and
  runs `on_ring` for a raised one, whether or not a message was delivered too:
  `ipc_select_wait_recv` returns a queued message whenever there is one, so a
  loop that took doorbells only on a wake without a message would never take
  them under steady traffic.
- **Timers.** `wasmos_sys_event_loop_add_timer(loop, timer, deadline_ms,
  on_expire, user)` arms a one-shot `wasmos_sys_timer_t` on a deadline-sorted
  list in `sched_ticks`, compared with a wrap-safe signed difference;
  `wasmos_sys_event_loop_cancel_timer` unlinks it. A park is bounded by the
  earliest timer or `poll_timeout_ms`, whichever is sooner, and a poll with a
  timer already due does not park. Expired timers run after the wait, before
  dispatch. `on_timeout` runs only when the wait itself timed out on
  `poll_timeout_ms`; a doorbell or timer wake never runs it.
- **Hangup hooks.** `wasmos_sys_event_loop_add_hangup_hook(loop, hook)` adds a
  `wasmos_sys_hangup_hook_t` to an intrusive list with no size limit. Every
  `WASMOS_IPC_HANGUP` runs every hook after the intents are released and
  before the type or default handler, so a library hears of a peer's end
  without taking the app's one `WASMOS_IPC_HANGUP` handler.
- **Pre-park hooks.** `wasmos_sys_event_loop_add_park_hook(loop, hook)` adds a
  `wasmos_sys_park_hook_t` that runs immediately before every park. The park
  is bounded after the hooks ran, so a timer a hook arms bounds that park, and
  one already due means no park.

The bridge follows the server it sends to, with no code in the caller:

- **Every send awaits its destination.** Before the request goes out, the
  source endpoint registers `ipc_peer_await` on the destination (doc 09, "Peer
  Hangup"; one kernel record per pair, so a repeated registration costs
  nothing). A server that ends before it ever answers is still reported to the
  source endpoint. A destination with no owner left rejects the future with
  `WASMOS_PEER_GONE`, and nothing is sent.
- **A hangup rejects every future addressed to the server that ended.** The
  loop's dispatch matches a `WASMOS_IPC_HANGUP` against each pending intent's
  destination (`arg0` names the endpoint that ended) and releases every match
  through its reject callback, which rejects the future with
  `WASMOS_PEER_GONE`; a hangup never reaches an intent's resolve callback.
  Raw intents get the same path through `wasmos_sys_intent_on_reject`
  (`wasmos_sys_native_intent_on_reject`, `EventLoop.intentOnReject` in
  AssemblyScript and Zig); a raw intent without one is released silently.
- **The hangup is still dispatched.** After the intents, the hangup goes to the
  loop's `WASMOS_IPC_HANGUP` handler or default handler, so a service releases
  a client's state as before and a client may still note the end for waits
  that are not intents (a doorbell, for instance).

The service-name watch and the random-bytes helpers register reject callbacks
on their intents: the process manager's end fails a pending watch with
`WASMOS_PEER_GONE` through its `fail` callback, and the entropy provider's end
completes a pending random request with that code. The AssemblyScript
`IpcFuture` follows the same rules.

A protocol callback may also answer `WASMOS_SYS_IPC_FUTURE_RESENT`: it has sent
the request again on the same record, the reply settles nothing, and the future
waits for the next one. RESENT with no request in flight rejects, since nothing
would settle the future otherwise. The native bridge
(`WASMOS_SYS_NATIVE_IPC_FUTURE_RESENT`, §50) and the AssemblyScript
`ReplyStatus` (`IPC_FUTURE_RESENT`) answer it the same way.

The fs request (`wasmos_sys_wasm_fs_request_t`, the libsys fs layer of
`wasmos/libsys.h`) is the one FS exchange of the C bindings: a future submitted
on the fs channel of the event loop it is sent on (doc 33 §"First User:
fs-manager"). The layer opens a loop's channel at that loop's first file call
and keeps one channel per loop, so a future settles only through polls of its
own loop; libc's file calls are this record on libc's private loop, waited
for by libc's synchronous fs client (`wasmos_sys_wasm_fs_call`; doc 14, "libc
File Calls"). The future resolves when the request completes with status 0,
the completion's reply words kept in the record, and rejects with the packed
code the completion carries (`WASMOS_ERR_FS_BUSY` is final), with
`WASMOS_PEER_GONE` when fs-manager ends or has ended, or with the channel's
own code. Nothing goes to fs-manager's message queue, so nothing is refused or
sent again. A read's destination and a write's source stay live until the
future settles, since the layer moves the bytes when the request completes.
The Rust, Go and Zig shims' synchronous calls (`wasmos::fs`, Go's `fs`,
`wasmos.fs`) are requests of libc's synchronous fs client; the AssemblyScript
binding's (`File`, `fs`) are requests of its port of that client over the AS
channel client (`chan.ts`; doc 14, "libc File Calls"), and it has no
asynchronous fs entry point. The other shims' additive
async entry points (`fs.RequestAsync`,
`wasmos::fs::request_async`, and `wasmos.fs.requestAsync`) submit one request
of the layer through a caller-owned `FSRequest` and return its future.

Typed requests build on it: `wasmos_sys_wasm_fs_{open,read,write,close,unlink,stat}_async`
fill the request record of their opcode, and `wasmos_sys_wasm_fs_request_result()`
reports the settled outcome (the reply's arg0 or the rejection's code). Rust,
Zig, and Go wrap them as chainable operations (`open_async`, `openAsync`, and
`OpenAsync`, and their siblings). Two more layers return futures: a service
await (`wasmos_sys_svc_await_start`) and the generated request stubs in
`abi/generated/c/wasmos_rpc_wasm.h`.

Per-future deadlines, transport cancellation, CQ dispatch, and parallel workers are
deferred.

---

## 52. Green-thread coroutines for WASM guests (spike)

> **Status: spike / proposal (2026-08-03).** Not implemented:
> `abi/hostcalls.yaml` has no coroutine host-call family, and all guest languages use
> the stackless runtime of §51. This section revisits §49's conclusion that WASM
> guests must be stackless and records a mechanism §49 did not evaluate, with the
> design decisions taken on it.

### 52.1 What this revisits

§49 concluded that the coroutine context-switch layer cannot be shared because
the user-space `coroutine_switch` cannot swap a WARP-JIT
**guest** stack, and it therefore adopted the stackless C baseline (§51) for WASM.
That reasoning holds for `coroutine_switch`. It does not consider a different
switch that never touches the guest's wasm stack at all: **suspension at the
host-call boundary.** WARP already returns control to kernel-side
glue on every host call; suspending there is a context switch the system already
performs. On that mechanism, stackful coroutines are available to WASM guests —
reopening the door §49 closed.

### 52.2 Model: coroutine (concept) over green threads (mechanism)

The public surface is unchanged from §1–§47: cooperative **coroutines** with
futures and promises (`wasmos_async_start`, `wasmos_future_await/then/race/all`,
`wasmos_promise_*`). "Coroutine" is the concept apps hold.

The mechanism is **green threads, M:1**: N coroutines multiplexed onto **one**
OS-scheduled entity per instance. The kernel scheduler never sees a coroutine.
This deliberately trades away in-instance parallelism for the property that makes
it usable in WASM: with only one coroutine touching linear memory at a time there
are no data races and no atomics, so shared state "just works" — the opposite of
the shared-memory WASM threading model, which the toolchains barely support.

Vocabulary discipline: the guest-facing API speaks `coroutine`/`future`. "Green
thread" is an implementation detail and never a public name. In particular the
remaining `thread_*` host calls (`thread_yield`, `thread_gettid`, both used by
the guest mutex) are **not** the coroutine API, and the public verb stays
`coroutine`. The threading half of that family — `thread_create`, `thread_join`,
`thread_detach`, `thread_exit` — does not exist for guests. A green-thread
substrate suspends at the host-call boundary (§52.3) and does not need
guest-visible thread verbs.

### 52.3 Suspension mechanism

WARP treats a host call as an ordinary C call returning a value and cannot
distinguish a suspended host call from a slow one. Suspension is therefore a
context switch performed in **our** glue at that boundary.

- **WARP.** The guest runs as ring-3 native code; a host call traps via
  `int 0x80` into `syscall_dispatch`, which already mirrors the full ring-3
  frame into `thread_t::ctx` for resumption. Suspend/resume is the kernel thread
  context switch at that boundary, which works for one invocation (`warp_thread_yield` is
  a `process_yield()` in a host call; blocking IPC resumes the guest identically).
  Suspension changes no line of `libs/warp`. Concurrent coroutines of one instance need
  per-coroutine ring-3 stacks (there is one fixed 256 KiB stack, `WARP_R3_STACK_SIZE`, per address space),
  glue in `ring3_trampolines.c` / `warp_driver.cpp`.

Per-invocation register/PC state is carried on the switched native stack. A
WARP instance, however, holds more state for its one running call than that
stack, and every piece of it is per-coroutine. A coroutine is one
**activation** of the process's link set (one module, or a main module and
its libraries, [Dynamic Libraries](41-dynamic-libraries.md)), and the
coroutine switcher (`src/kernel/warp/activation.h`,
`warp_activation_enter` / `warp_activation_leave`) carries, per activation:

- **its native stack**: the ring-3 stack it runs on;
- **every member's `__stack_pointer`**: each module keeps its shadow stack
  pointer in a mutable global of its own (doc 41 rule 3), and each activation
  has a **shadow-stack region of its own in every member**, so interleaved
  activations' frames never share a region. The pointer is the
  `env.__stack_pointer` a position-independent module imports, or the global
  a fixed-layout main module defines and exports as `__stack_pointer`
  ([Dynamic Libraries](41-dynamic-libraries.md), "Memory Layout"). A main
  module whose pointer is neither imported nor exported cannot take part: the
  switcher finds no cell to switch and cannot tell whether the module has a
  shadow stack at all, so its activations would share its one shadow stack,
  unbounded; the kernel's loader is to refuse such a module (#1156);
- **both native stack fences of every instance**: `stackFence` and
  `nativeStackFence` (`Basedata::FromEnd`), which point at the running
  activation's native stack. WARP sets `nativeStackFence` only in an
  instance's outermost export call and checks it at every import call;
- **the trap target of every instance**: `trapStackReentry`,
  `trapHandlerPtr` and `lastFrameRefPtr`, so a trap unwinds to the call of
  the activation that trapped, on its own native stack. A fresh activation
  enters with none, so its first export call is an outermost one;
- **the shadow-stack bound of every instance**: `shadowStackLow`
  (`Basedata::FromEnd`), the running activation's `stack_low` in that member.

The same state outside every activation belongs to whatever export call of
the instance runs there: none, or a call no coroutine runs, such as the
process's own export call, which may be suspended in a host call on its own
native stack while activations run. `warp_activation_enter` saves that
outside state of every instance as it finds it (every `__stack_pointer`,
both fences, the trap target and the bound), and `warp_activation_leave`
puts it back unchanged. Exactly one activation runs at a time and every
enter is followed by the same activation's leave, so the saved state is
always the outside one: an export call outside the switcher resumes with
its own `__stack_pointer`s, fences and trap target, builds its frames on
each module's own shadow stack and never in a suspended activation's
region, and a trap in it unwinds to its own call.

The switcher works only on modules loaded as a link set: only a link-set
member keeps every global, `__stack_pointer` included, in link data, where
the switcher saves and installs it and WARP bounds it. A module loaded as a
plain module may keep `__stack_pointer` in a register and cannot take part.
The kernel loads a module as a link set when it carries `dylink.0` or names a
library ([Dynamic Libraries](41-dynamic-libraries.md), "Loading at Spawn");
a fixed-layout main module linked without a library region and loaded
without libraries is a plain module (#1156).

Each activation's region in a member is aligned to 64 KiB
(`WARP_ACTIVATION_PAGE`) above a **guard gap** of the same size that no live
region overlaps. A frame below its region traps in its own activation's call
instead of writing into another activation's region (#1131). WARP compiles
every `global.set` of a link-set member's `__stack_pointer`, imported or
defined and exported, with a check against the instance's `shadowStackLow`,
and traps with
`SHADOW_STACK_OVERFLOW` when the new value is below a non-zero bound (a
sanctioned patch, `libs/SANCTIONED_PATCHES.md`). A frame that moves the
pointer is checked as it sets it; a leaf frame, which uses the memory below
the pointer without setting it, lies within its own size below a checked
value, so the guard gap holds a leaf frame of up to 64 KiB. A bound of 0
never traps, so an instance outside every activation runs as before. The
check is deterministic on the host and in the kernel and costs no page-table
work per switch.

Linear memory and every other global stay shared — the same semantics as
threads sharing memory, which is safe here because execution is cooperative
and non-parallel. The acceptance tests are `tests/unit/test_warp_activation.cpp`,
on host WARP over the link-set fixtures of `test_warp_interleave`.

### 52.4 Invariants

1. **A wait must yield through the scheduler, never block the OS entity.** If one
   coroutine issues a genuinely blocking host call, every sibling stalls. Awaits
   route through the scheduler; the OS entity blocks only when all coroutines are
   idle. This is §1's central rule, specialised to M:1.
2. **Cooperative scheduling needs safepoints.** A compute-bound coroutine that
   never awaits starves siblings. WARP relies on explicit yields.

### 52.5 Language parity and the AssemblyScript story

The coroutine primitives would be exposed as a generated **host-call family**
(`abi/hostcalls.yaml`; wired by construction via the
generated dispatch — see doc 34). Every guest language reaches the same surface.

This would replace §51's stackless C baseline as the cross-language story.
AssemblyScript carries a separate port of the C coroutine runtime
(`coroutine.ts`). An AssemblyScript program can instead link the C runtime,
which `libc.wlp` contains, through dylink like a program in any other language
([Dynamic Libraries → Consumers in Other Languages](41-dynamic-libraries.md));
the host-call family would remove the second implementation either way, because
AssemblyScript reaches any host call via `@external`. The
`coroutine.{rs,go,zig}` bindings would collapse onto the same surface. For I/O-bound
coroutines the per-yield cost is largely absorbed, because the yield rides the
same host-call trap the awaited IPC already performs.

### 52.6 Concurrency boundary

This buys in-instance **concurrency**, not parallelism. A single instance runs on
one core. Cross-core **parallelism** stays at the process level — separate
services/drivers on separate CPUs, which the microkernel already provides. The
rule: coroutines for concurrency within a process; processes for parallelism
across cores. M:N (kernel worker threads each running a coroutine scheduler, per
§1's original diagram) is declined for WASM guests — it reintroduces the
shared-memory WASM threading problem this model exists to avoid.

### 52.7 Decision record: native stackless engine support declined

Modifying the engines to provide stackless coroutines (compiler-split resumable
state machines, or the WebAssembly stack-switching / typed-continuations
proposal) was evaluated and **declined**. Its only advantage over stackful green
threads is scale — heap-sized activation frames instead of a full stack per
coroutine, i.e. millions of coroutines — a regime WASMOS's driver / service / CLI
/ network workloads do not approach. The cost is disproportionate: a permanent
fork of two vendored engines, and adding suspension to a **single-pass JIT**
(WARP) is research-grade (single-pass compilers lack the IR/liveness needed to
split functions; the standard fallback is spilling to native stacks — i.e. the
stackful approach obtained here for free). The stackful ceiling (per-coroutine
stacks/buffers, bounded to hundreds/low-thousands) is sufficient. Adopt the
stack-switching proposal only if a tracked upstream engine ships it.

### 52.8 Status and remaining work

Single-invocation suspend/resume already works on WARP (`process_yield`
/ blocking host calls). The coroutine switcher of §52.3
(`src/kernel/warp/activation.{h,cpp}`) is part of the kernel's WARP glue and
carries every member's `__stack_pointer`, imported or defined and exported,
both native stack fences and the trap target of every instance, puts back
the outside state it saved on enter when an activation leaves, and bounds every member's shadow-stack pointer by the running
activation's region (#1131).
`tests/unit/test_warp_activation.cpp` runs it on host WARP, and
`tests/unit/test_warp_interleave.cpp` pins WARP's bound check on its own; no
kernel code calls the switcher yet. The kernel still has to load every
module that runs coroutines as a link set, locate each member's
`__stack_pointer` cell and refuse a member with a shadow stack but no
locatable pointer (#1156).

The guard is WARP's bound check, not a protected page. WASMOS builds WARP
with active bounds and stack checks (`WARP_CODEGEN_DEFINES`), so WARP installs
no fault handler and a protected page does not become a WARP trap: on the
host the access ends the process with `SIGBUS`/`SIGSEGV`, and in the kernel an
unresolved ring-3 fault ends the process with -11 (§6.3 of
[WARP Ring 3](31-warp-ring3-implementation.md)).

To realise multi-coroutine-per-instance: per-coroutine
ring-3 stacks and regions in the kernel driven through the switcher (§52.3),
the coroutine host-call family (§52.5), and rebasing the native (§50) and WASM
(§51) baselines onto this one mechanism. The
async runtime is load-bearing (net stack, TLS), so migration must keep those
green throughout.
