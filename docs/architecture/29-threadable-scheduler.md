## Threadable Scheduler

> **Documentation status: Implemented reference.** Historical migration notes
> remain for context and are not pending implementation tasks.

This document describes the design of the WASMOS scheduler, historically
codenamed "Threadable Scheduler". It is a thread-centric priority scheduler
that replaced the earlier process-centric FIFO scheduler and draws concrete
inspiration from Minos2's kernel.

The threadable scheduler is the only scheduler and is always compiled in.  The
implementation lives in `src/kernel/sched_thread.c` plus the shared headers and
call sites described below.  [Scheduling and Preemption](07-scheduling-and-preemption.md)
holds the full field tables and the dispatch sequence.

---

### Motivation

The earlier process-centric scheduler had four structural defects:

| Defect                              | Consequence                                                                                      |
|-------------------------------------|--------------------------------------------------------------------------------------------------|
| `proc->state == READY` dequeue gate | On SMP, workers of a RUNNING process are silently orphaned (worked around with an inline worker pass)    |
| Shared `proc->ctx` for all workers  | Only one kernel worker per process may be blocked at a time (saves to one slot)                  |
| No priority model                   | Native IRQ-dispatch workers contend with idle WASM processes for the same queue                  |
| Ad-hoc per-endpoint `waiter_tid`    | No general multi-object wait; poll-hub required a new scan-on-send mechanism                     |

The threadable scheduler eliminates all four.

---

### Design Pillars

1. **Priority** — 7 priority levels; O(1) highest-ready find via per-CPU bitmap.
2. **Thread-centric dispatch** — dequeue guard is `thread->state == READY`, not
   `proc->state == READY`.  Multiple threads of one process may run on different
   CPUs simultaneously.
3. **Per-thread context** — every thread (including kernel workers) saves its
   blocked state in `thread->ctx`, not a shared `proc->ctx`.
4. **Unified event system** — a single `sched_event_t` struct serves IPC,
   select, futex, sleep, mutex, and semaphore waits.  Process wait and thread join
   still park through `process_set_blocked`.
5. **Futex** — two host functions let WASM userspace build any
   synchronization primitive on a word of its linear memory.
6. **Poll-hub** — an IPC endpoint carries a `poll_struct_t *` and calls
   `poll_notify(ps, ev, ep_id)` on readiness; select sets are the consumer side.

---

### Priority Model

```c
/* src/kernel/include/sched.h */
#define SCHED_PRIO_MAX     7   /* number of priority levels */
#define SCHED_PRIO_BITS    7   /* bitmask width; one bit per level */

typedef enum {
    SCHED_PRIO_REALTIME   = 0, /* IRQ handler workers, timer callbacks */
    SCHED_PRIO_DRIVER     = 1, /* native drivers (fbpci, serial, ata, kbd) */
    SCHED_PRIO_SERVICE    = 2, /* system services (device-manager, fs-manager) */
    SCHED_PRIO_SYSTEM     = 3, /* kernel services (process-manager, chardev) */
    SCHED_PRIO_WASM       = 4, /* default WASM processes */
    SCHED_PRIO_BACKGROUND = 5, /* batch / background jobs */
    SCHED_PRIO_IDLE       = 6, /* idle process only */
} sched_prio_t;
```

Priority is per-thread (`thread_t.sched_prio`).  A main thread spawns at
`SCHED_PRIO_WASM`; the process manager then raises a driver or a service with
`process_set_main_prio(pid, prio)`, which refuses a thread that is already queued:

| Process type                        | Default priority     |
|-------------------------------------|----------------------|
| `is_idle == 1`                      | `SCHED_PRIO_IDLE`    |
| Kernel worker thread                | `SCHED_PRIO_SYSTEM`  |
| Driver (`WASMOS_APP_FLAG_DRIVER`)   | `SCHED_PRIO_DRIVER`  |
| Service (`WASMOS_APP_FLAG_SERVICE`) | `SCHED_PRIO_SERVICE` |
| Application                         | `SCHED_PRIO_WASM`    |

---

### Per-CPU Scheduler State

Each CPU has its own priority queues in place of the former global FIFO:

```c
/* src/kernel/include/sched.h */
#define SCHED_PRIO_MAX 7

typedef struct cpu_sched_s {
    ksync_spinlock_t lock;                        /* protects all fields below */
    uint8_t          ready_bitmap;                /* bit i = 1 → ready_list[i] non-empty */
    list_head_t      ready_list[SCHED_PRIO_MAX];  /* one FIFO per priority */
    uint32_t         thread_count[SCHED_PRIO_MAX];/* threads in each list */
    struct thread   *running;                     /* set to NULL at init, not maintained */
    struct thread   *idle;                        /* this CPU's idle thread */
    uint8_t          last_dispatched_prio;        /* anti-starvation bookkeeping */
    uint8_t          high_prio_streak;
} cpu_sched_t;
```

One `cpu_sched_t` lives in the `cpu_local_t` struct (in
`src/kernel/include/cpu_local.h`), co-located with
`current_process`, `current_thread`, etc.

**O(1) find-highest-ready:**

```c
/* ffs_table[bitmap] = index of lowest set bit, or 0xFF if bitmap==0 */
static const uint8_t ffs_table[128] = { 0xFF,0,1,0,2,0,1,0,... };

static inline int cpu_sched_highest_prio(cpu_sched_t *cs) {
    return ffs_table[cs->ready_bitmap & 0x7F];  /* 7 levels */
}
```

Equivalent to Minos2's `ffs_one_table[pcpu->local_rdy_grp]`.

**Enqueue (`cpu_sched_enqueue(cs, t)`):**

1. Refuse a NULL thread, any CPU's idle thread, and a thread that is not READY.
2. If some CPU still names `t` as its current thread, record the enqueue in
   `t->enqueue_owed`; that CPU performs it when its dispatch ends
   (`sched_settle_deferred_enqueue`).
3. Claim the atomic `t->on_rq`; a thread already queued anywhere is dropped.
4. Under `cs->lock`, append `t->sched_node` to `ready_list[t->sched_prio]`, count
   it, set the bitmap bit, and record the queue and band in `t->rq` / `t->rq_prio`.

`sched_wake_thread` then requests a reschedule on the calling CPU when the woken
thread outranks the one running there.

**Dequeue (`cpu_sched_pick_next(cs)`, caller holds `cs->lock`):** takes the
highest occupied band, or the next lower one when the anti-starvation streak is
used up; unlinks its first thread and returns it.  Terminal threads found on the
way (reaped or ZOMBIE) are dropped.  With nothing runnable it returns the CPU's
idle thread.  The caller claims the returned thread for dispatch
(`cpu_sched_claim_for_dispatch`), the atomic READY → RUNNING edge only one CPU
wins.

**Round-robin / anti-starvation:** there is no per-CPU quantum timer.
Preemption is driven by the global timer tick (PIT or LAPIC timer on x86_64, the EL1 virtual timer on aarch64) via `process_tick()`, which expires the
running thread's quantum and sets the CPU's `need_resched` flag.  When several threads share
the highest ready priority, `cpu_sched_pick_next` rotates among them via the
per-priority FIFO plus a streak counter: after `SCHED_ANTISTARVATION_STREAK`
consecutive picks at one priority, the next pick is forced from a lower-priority
list so lower bands cannot starve.

**Thread affinity:** `thread_t.cpu_affinity` (`uint32_t`) is a CPU
mask.  Default `~0u` = any CPU.  A spawned thread goes to the least-loaded
eligible CPU (`sched_spawn_thread`) and a woken one to the waking CPU's queue;
cross-CPU redistribution is pull-based work stealing — an idle CPU
whose local queue is empty calls `cpu_sched_try_steal` to take a ready thread
from another CPU's queue, rather than a push onto a remote list.

---

### Thread-Centric Dispatch

#### 1. No proc->state gate at dequeue

The dispatcher runs any `THREAD_STATE_READY` thread whose owning process is not
exiting, `PROCESS_STATE_ZOMBIE` or already released.  Whether the process is
READY, RUNNING or BLOCKED does not matter, so multiple threads of the same process
may run on different CPUs simultaneously.  This requires:

#### 2. Atomic modifications to shared process state

`process_t.state`, `exiting` and `live_thread_count` are written by several CPUs
and are accessed with `__atomic` operations.  State changes go through
`process_transit`, which refuses an edge the state machine does not have.

`process_state_t` has eight values:

```c
typedef enum {
    PROCESS_STATE_UNUSED  = 0,
    PROCESS_STATE_READY   = 1,
    PROCESS_STATE_ALIVE   = 1,   /* alias of READY */
    PROCESS_STATE_RUNNING = 2,
    PROCESS_STATE_BLOCKED = 3,
    PROCESS_STATE_ZOMBIE  = 4,
    PROCESS_STATE_REAPING = 6,   /* being reaped, slot still valid */
    PROCESS_STATE_NEW     = 7,   /* being built */
    PROCESS_STATE_DEAD    = 8,   /* reaped; slot reusable */
} process_state_t;
```

READY, RUNNING and BLOCKED at the process level report what the process is doing;
`thread_state_t` is what makes a thread dispatchable.

#### 3. Per-thread context for all threads

`process_sched_ctx_for_thread` returns `&thread->ctx` for every thread, kernel
workers included.  `process_t` still embeds a `ctx` with its canaries, but only as
the template copied into the main thread at spawn; it is never restored.  The
`ctx_canary_pre` and `ctx_canary_post` fields of `thread_t` let dispatch validate
the thread slot before restoring `thread->ctx`.

The `thread_t` fields the scheduler and event system rely on (abridged;
[Threading and Lifecycle](08-threading-and-lifecycle.md) lists the whole struct):

```c
typedef struct thread {
    /* ... */
    uint64_t            ctx_canary_pre;
    process_context_t   ctx;              /* save/restore for this thread */
    uint64_t            ctx_canary_post;
    uint8_t             sched_prio;       /* scheduler priority */
    uint32_t            cpu_affinity;     /* allowed CPU mask */
    list_head_t         sched_node;       /* linkage in cpu_sched_t.ready_list */
    list_head_t         event_node;       /* linkage in sched_event_t.wait_list */
    sched_event_t      *wait_event;       /* event this thread is blocked on */
    uint32_t            pend_state;       /* SCHED_PEND_* set by the waker */
    uint64_t            pend_data;        /* value from waker (futex retcode etc.) */
    /* ... */
} thread_t;
```

#### 4. Worker scheduling in process_schedule_once_impl

A kernel worker (`is_kernel_worker`) has no trampoline.  Every dispatch calls its
entry function from the start on the worker's own kernel stack
(`process_run_worker_on_stack`); a worker that needs to continue where it left off
keeps that state in its argument, not on its stack.  Any other thread is resumed
with `context_switch` from `thread->ctx`.  Workers are dequeued like any other
thread.

---

### Unified Event System

Minos2's `struct event` is adapted to WASMOS:

```c
/* src/kernel/include/sched_event.h */

typedef enum {
    SCHED_EVENT_TYPE_IPC       = 0,  /* IPC endpoint message */
    SCHED_EVENT_TYPE_JOIN      = 1,  /* thread_t.join_event; no waiter uses it */
    SCHED_EVENT_TYPE_PROCESS   = 2,  /* process_t.wait_event; no waiter uses it */
    SCHED_EVENT_TYPE_SELECT    = 3,  /* select-set multi-endpoint wait */
    SCHED_EVENT_TYPE_FUTEX     = 4,  /* futex wait */
    SCHED_EVENT_TYPE_TIMER     = 5,  /* sched_sleep_ms */
    SCHED_EVENT_TYPE_MUTEX     = 6,  /* ksync_mutex_t */
    SCHED_EVENT_TYPE_SEMAPHORE = 7,  /* ksync_semaphore_t */
} sched_event_type_t;

typedef enum {
    SCHED_PEND_NONE    = 0,  /* set on entry; still set = spurious wake */
    SCHED_PEND_OK      = 1,  /* woken with data */
    SCHED_PEND_TIMEOUT = 2,  /* woken by timeout */
    SCHED_PEND_ABORT   = 3,  /* the object waited on is being destroyed */
} sched_pend_state_t;

typedef struct {
    ksync_spinlock_t   lock;
    list_head_t        wait_list;  /* thread_t.event_node members */
    uint32_t           cnt;        /* permit count; ksync_semaphore_t only */
    sched_event_type_t type;
} sched_event_t;
```

**Blocking a thread on an event** (condensed from `sched_event_wait` /
`sched_event_block`; the diagnostics and the unlink of a stale registration are
omitted):

```c
/* Called with ev->lock held; releases it */
void sched_event_wait(sched_event_t *ev, uint32_t timeout_ms) {
    thread_t *t = thread_get(thread_current_tid());
    if (timeout_ms > 0)
        sched_timeout_arm(t, timer_ticks() + timer_ms_to_ticks(timeout_ms));
    __atomic_store_n(&t->wait_event, ev, __ATOMIC_RELEASE);
    t->pend_state = SCHED_PEND_NONE;
    t->pend_data  = 0;
    __atomic_store_n(&t->blocking_transition, 1, __ATOMIC_RELEASE);
    list_head_add_tail(&ev->wait_list, &t->event_node);
    thread_set_state(t->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_EVENT);
    ksync_spinlock_unlock(&ev->lock);
    process_yield(PROCESS_RUN_BLOCKED);
    /* resumed: disarm the deadline */
    __atomic_store_n(&t->sched_timeout_tick, 0u, __ATOMIC_RELEASE);
}
```

**Waking**, always with `ev->lock` held:

```c
/* First waiter, or NULL when there is none. */
struct thread *sched_event_wake_one(sched_event_t *ev, uint64_t data,
                                    sched_pend_state_t pend);
/* Every waiter. */
int sched_event_wake_all(sched_event_t *ev, uint64_t data, sched_pend_state_t pend);
/* Every waiter, with SCHED_PEND_ABORT. */
void sched_event_abort_all(sched_event_t *ev);
```

Each detaches the thread from the wait list, writes `pend_state` and `pend_data`,
and calls `sched_wake_thread`.

**`sched_wake_thread(t)`** never waits.  A thread whose `blocking_transition` is
still set has not finished saving its context, so the waker marks it READY and
publishes `wake_pending`; the wake/block handshake (`sched_wake_claim_enqueue`,
`sched_block_complete_claim`) gives the enqueue to exactly one of the waker and the
CPU completing the block.  Otherwise the waker moves the thread BLOCKED → READY and
enqueues it on its own CPU's queue; `WASMOS_SCHED_CALLER_CPU_BIAS` (default on)
also records that CPU as `last_cpu`.  A thread that is not blocked is left alone.

#### Blocking sites

| Wait                    | Mechanism                                                            |
|-------------------------|----------------------------------------------------------------------|
| Endpoint receive        | `sched_event_wait(&ep->event, timeout)`                              |
| Select set              | `sched_event_wait(&sel->event, timeout)`                             |
| Futex                   | `sched_event_wait(&ft->event, timeout)`                              |
| Sleep                   | `thread_t.sleep_event`, ended by its deadline                        |
| Thread join             | `process_set_blocked` + `thread_t.join_waiter_tid`; `join_event` is initialized but unused |
| Process wait            | `process_set_blocked` + `wait_target_pid`; `process_t.wait_event` is initialized but unused |

A `sched_event_t.wait_list` can hold more than one waiter, which enables the
thread-pool pattern (multiple threads competing on one endpoint).

---

### Futex Primitive

Modelled directly on Minos2's `kernel/userspace/futex.c`.

#### Kernel structures

```c
/* src/kernel/futex.c */

typedef struct futex {
    uintptr_t     paddr;   /* physical address of the futex word */
    sched_event_t event;   /* embedded event for waiters */
    struct futex *next;    /* bucket linkage */
} futex_t;

#define FUTEX_TABLE_BITS  4                       /* 16 buckets */
#define FUTEX_TABLE_SIZE  (1u << FUTEX_TABLE_BITS)

static struct {
    ksync_spinlock_t lock;
    futex_t         *head;
} g_futex_table[FUTEX_TABLE_SIZE];
```

The bucket is the physical page number modulo the table size.  An entry is
allocated on the first wait on its address and never freed.

#### futex_wait

`int futex_wait(uint32_t uaddr, uint32_t expected, uint32_t timeout_ms, uint32_t context_id)`

1. Translate `uaddr`, an offset into the context's `MEM_REGION_WASM_LINEAR`
   region, to a physical address; out of bounds is `IPC_ERR_INVALID`.
2. Under the bucket lock, find or allocate the entry (`IPC_ERR_FULL` when the
   allocation fails), take `ft->event.lock`, then drop the bucket lock.
3. Read the word through its physmap alias under the event lock.  If it differs
   from `expected`, return 0; the caller re-reads the word.
4. `sched_event_wait(&ft->event, timeout_ms)` parks the thread and releases the
   event lock.
5. Return `IPC_ERR_TIMEOUT` when the deadline ended the wait, else 0.

#### futex_wake

`int futex_wake(uint32_t uaddr, uint32_t count, uint32_t context_id)`

Finds the entry the same way and calls `sched_event_wake_one` up to `count` times
under `ft->event.lock`.  Returns how many threads it woke; an address that does not
translate, or that nobody waits on, is 0.

#### WASM host functions

`futex_wait` and `futex_wake` are defined in `abi/hostcalls.yaml`, dispatched by
both runtimes (`src/kernel/wasm3/link.c`, `src/kernel/warp/link.cpp`) and declared
in `src/libc/include/wasmos/api.h`:

```c
extern int32_t wasmos_futex_wait(int32_t addr, int32_t val, int32_t timeout_ms)
    WASMOS_WASM_IMPORT("wasmos", "futex_wait");
extern int32_t wasmos_futex_wake(int32_t addr, int32_t count)
    WASMOS_WASM_IMPORT("wasmos", "futex_wake");
```

`addr` is a WASM linear-memory offset, passed through to the kernel functions.

With these two primitives, a WASM process can implement:

```c
/* illustration; no kernel involvement on an uncontended lock */
typedef struct { uint32_t state; } futex_mutex_t;   /* 0=free, 1=locked */

static void mutex_lock(futex_mutex_t *m) {
    while (__sync_val_compare_and_swap(&m->state, 0, 1) != 0)
        wasmos_futex_wait((int32_t)(uintptr_t)&m->state, 1, 0);
}
static void mutex_unlock(futex_mutex_t *m) {
    __atomic_store_n(&m->state, 0, __ATOMIC_RELEASE);
    wasmos_futex_wake((int32_t)(uintptr_t)&m->state, 1);
}
```

---

### Poll-Hub (Event Multiplexing)

Each IPC endpoint can carry a `poll_struct_t`, and a send pushes its notification
to the select sets registered there instead of scanning the select table.

#### poll_struct: per-object registration table

```c
/* src/kernel/include/poll.h */

#define POLL_EV_MAX 4   /* EV_IN, EV_OUT, EV_CLOSE, EV_KERNEL */

typedef enum {
    POLL_EV_IN     = 0,   /* data / message ready to read */
    POLL_EV_OUT    = 1,   /* space available to send */
    POLL_EV_CLOSE  = 2,   /* far end closed / endpoint destroyed */
    POLL_EV_KERNEL = 3,   /* kernel-internal (timer, IRQ, etc.) */
} poll_ev_t;

typedef struct poll_watcher {
    struct ipc_select  *sel;         /* select set watching this event */
    uint32_t            user_data;   /* caller-supplied opaque value */
    struct poll_watcher *next;       /* linked list per event type */
} poll_watcher_t;

typedef struct {
    poll_watcher_t *watchers[POLL_EV_MAX];  /* head of watcher list per event */
} poll_struct_t;
```

`poll_struct_t` is allocated lazily when the first `ipc_select_add` targets an
endpoint.  The pointer is stored in `ipc_endpoint_t.poll_struct`.  It carries no
lock of its own: every operation runs under the endpoint's lock.  IPC raises only
`POLL_EV_IN`.

#### Registration: ipc_select_add

`ipc_select_add(select_id, endpoint_id, owner_context_id)` runs under
`g_select_table_lock`, then the endpoint's lock:

1. Resolve the set and check its owner (`IPC_ERR_NOENT`, `IPC_ERR_PERM`).
2. An endpoint the set already watches is a no-op returning `IPC_OK`; a set with
   `IPC_SELECT_EPS_MAX` endpoints is `IPC_ERR_FULL`.
3. Resolve the endpoint (`IPC_ERR_NOENT`), allocate `ep->poll_struct` on the first
   watcher (`poll_struct_alloc`), and register the set for `POLL_EV_IN`
   (`poll_struct_add`); a failed allocation is `IPC_ERR_FULL`.
4. Record the endpoint in `sel->ep_ids`.

#### Notification: poll_notify

`poll_notify(ps, ev, ep_id)` walks `ps->watchers[ev]` and calls
`ipc_select_signal(w->sel, ep_id)` on each, which latches the endpoint and wakes one
waiter under the set's `event.lock`.  The send path calls it while it holds
`ep->lock`, so the hub cannot be freed underneath it.  The cost is O(watchers per
endpoint), typically O(1).

#### ipc_select_destroy: cleanup

`ipc_select_destroy(select_id, owner_context_id)` removes the set's watchers from
every endpoint (`poll_struct_remove`), aborts its waiters
(`sched_event_abort_all`; they see `IPC_EMPTY`), and frees the table entry.

---

### WASM Reentrancy Guard

A WASM runtime entry is not reentrant.  With multiple threads per process
possible, a per-process guard prevents concurrent runtime entry.  It applies to a
process whose `needs_runtime_lock` is set, which its subsystem handler decides:

```c
/* process_t (abridged): */
uint8_t          needs_runtime_lock;   /* entry calls are serialized */
ksync_spinlock_t runtime_lock;         /* held for the duration of the entry_fn call */
uint32_t         runtime_lock_owner;   /* TID that currently holds the lock; 0 = free */
```

In `process_trampoline`, when `needs_runtime_lock` is set:

```c
ksync_spinlock_lock_noirq(&proc->runtime_lock);
proc->runtime_lock_owner = thread->tid;

cpu_local()->last_run_result = entry_fn(proc, proc->arg);

proc->runtime_lock_owner = 0;
ksync_spinlock_unlock_noirq(&proc->runtime_lock);
```

The no-IRQ variant leaves interrupts enabled, since the lock is held for the whole
entry call and no interrupt handler takes it.

If a second runtime-locked thread is dispatched and `runtime_lock` is held, it
will spin briefly. The spinlock must not be held across a `process_yield` —
the entry function must complete its current step (`PROCESS_RUN_YIELDED`)
before runtime state is safe for the next thread.

Kernel worker threads (native C, `is_kernel_worker = 1`) do not go through
`process_trampoline` and never acquire `runtime_lock`.

---

### Lock Hierarchy

[Kernel Lock Hierarchy](../LOCK_HIERARCHY.md) is the authority for every lock
order; `src/kernel/include/ipc.h` ("LOCK ORDER") states the IPC part. The
scheduler-relevant chains, outermost first (an arrow reads "is held while
acquiring"):

```
process_t.runtime_lock         (held for a whole wasm timeslice; outermost)

g_endpoint_table_lock          (released once ep->lock is held)
  └─► ipc_endpoint_t.lock      (message queue, poll state)
        └─► sched_event_t.lock (wait list, signal state)
              ├─► g_thread_table_lock
              └─► cpu_sched_t.lock   (per-CPU ready queue)

futex bucket lock
  └─► sched_event_t.lock
```

The endpoint lock is outside the event lock: a send queues the message and
wakes the receiver under `ep->lock`, and the receiver checks the queue and
blocks under the same lock, so the wakeup cannot be lost.

Rules:
- Never acquire a lock while holding one that the chains above place inside it.
- A wake changes the thread's state under `g_thread_table_lock`, releases it,
  and only then enqueues under `cpu_sched_t.lock`; nothing takes
  `g_thread_table_lock` while holding a queue lock.
- `sched_event_t.lock` is acquired before the thread transitions to BLOCKED
  and released before `process_yield`.

---

### Data Structure Summary

What the threadable scheduler introduced, as shipped.

#### `thread_t`

| Field                 | Type               | Purpose                                |
|-----------------------|--------------------|----------------------------------------|
| `ctx_canary_pre`      | `uint64_t`         | Thread-slot guard word                 |
| `ctx_canary_post`     | `uint64_t`         | Thread-slot guard word                 |
| `sched_prio`          | `uint8_t`          | Priority 0–6                           |
| `cpu_affinity`        | `uint32_t`         | Allowed CPU bitmask                    |
| `sched_node`          | `list_head_t`      | Linkage in `cpu_sched_t.ready_list`    |
| `event_node`          | `list_head_t`      | Linkage in `sched_event_t.wait_list`   |
| `wait_event`          | `sched_event_t *`  | Event this thread is blocked on        |
| `pend_state`          | `uint32_t`         | `SCHED_PEND_*` set by waker            |
| `pend_data`           | `uint64_t`         | Value from waker (futex retcode, etc.) |
| `blocking_transition` | `uint8_t` (atomic) | Context save of a block in progress    |
| `wake_pending`        | `uint8_t` (atomic) | Waker's half of the handshake          |
| `on_rq`, `rq`, `rq_prio` | `uint8_t`, `cpu_sched_t *`, `uint8_t` | Queue membership    |
| `enqueue_owed`        | `uint8_t`          | Enqueue left for the holding CPU       |
| `dispatch_ref`        | `uint32_t`         | Slot claim of a dispatch or a reap     |
| `last_cpu`            | `uint32_t`         | CPU where thread last ran              |

#### `process_t`

| Field                       | Role                                             |
|-----------------------------|--------------------------------------------------|
| `ctx`, `ctx_canary_pre/post` | Template for the main thread; never restored    |
| `state`, `block_reason`     | Process-level lifecycle and reporting; not a dispatch gate |
| `needs_runtime_lock`        | Entry calls are serialized                       |
| `runtime_lock`              | Per-process runtime reentrancy spinlock          |
| `runtime_lock_owner`        | TID of current runtime-lock occupant             |

#### `ipc_endpoint_t`

| Field         | Role                                                |
|---------------|-----------------------------------------------------|
| `event`       | `sched_event_t` holding the blocked receivers       |
| `poll_struct` | `poll_struct_t *` (lazily allocated)                |

---

### Historical Migration Notes

The migration from the process-centric scheduler is complete. The notes below are
kept only as a record of how the transition, behind a `WASMOS_SCHED_THREADABLE`
flag since removed, was carried out; file names are those of that time.

1. **New files:**
   - `src/kernel/sched_thread.c` — `cpu_sched_t` operations, enqueue/dequeue, priority logic
   - `src/kernel/sched_event.c` — `sched_event_t` wait/wake
   - `src/kernel/futex.c` — futex hash table, wait/wake
   - `src/kernel/poll.c` — `poll_struct_t` notify, register, destroy
   - `src/kernel/include/sched.h`, `sched_event.h`, `poll.h`, `futex.h`
3. **Modified files:** `process.c`, `process.h`, `thread.h`, `ipc.c`, `ipc.h`,
   `wasm3_link.c`, `api.h`, `libsys.h`
4. **Removed code (after flag flip):** inline worker pass,
   `g_active_select_count` global, `g_ready_queue` FIFO.
5. **Test gate:** all existing `run-qemu-test` and `run-qemu-cli-test` markers
   must pass under the new scheduler before the flag defaults to ON.

---

### What Stayed Unchanged

- `context_switch.S` assembly and its register save/restore format
  (`process_context_t`).
- `process_trampoline` — same trampoline, plus the runtime_lock acquire/release.
- Preemption path (`process_preempt_from_irq`) — still fires on user-mode frames, plus the
  process manager, which opts in;
  rewrites the frame to jump to `process_preempt_trampoline`.
- IPC message format (`ipc_message_t`) and endpoint creation API.
- WASM packaging, app format, and libsys IPC call patterns.
- Select-set WASM API (`wasmos_ipc_select_*`) — the implementation uses
  poll_struct push rather than scan-on-send.

---

### Relationship to Minos2 Concepts

| Minos2 construct                              | WASMOS adaptation                                                       |
|-----------------------------------------------|-------------------------------------------------------------------------|
| `pcpu.local_rdy_grp` bitmap + `ffs_one_table` | `cpu_sched_t.ready_bitmap` + `ffs_table`                                |
| `pcpu.ready_list[OS_PRIO_MAX]`                | `cpu_sched_t.ready_list[SCHED_PRIO_MAX]`                                |
| `task.prio`                                   | `thread_t.sched_prio`                                                   |
| `struct event` + `wait_list`                  | `sched_event_t`                                                         |
| `__wait_event` / `do_wait_event`              | `sched_event_wait`                                                      |
| `__wake_up_event_waiter`                      | `sched_event_wake_one` / `sched_event_wake_all`                         |
| `TASK_STATE_WAKING`                           | thread BLOCKED → READY with `blocking_transition` / `wake_pending`       |
| `futex_t` hash table                          | `g_futex_table[FUTEX_TABLE_SIZE]`                                       |
| `poll_struct` + `pevent_item`                 | `poll_struct_t` + `poll_watcher_t`                                      |
| `poll_event_send`                             | `poll_notify`                                                           |
| `poll_hub` + `__poll_hub_read`                | `ipc_select_t` + `ipc_select_wait`                                      |
| `sem_pend` via `iqueue.isem`                  | endpoint blocking via `sched_event_wait(&ep->event, to)`                |

Key divergence from Minos2: WASMOS does not adopt Minos2's user-kernel kobject
hierarchy (`struct kobject`, handles, `right_t`).  The existing capability model
(`capability_has`) and endpoint ownership (`owner_context_id`) are retained.
The poll-hub is implemented at the IPC layer only, not as a general kobject
property.
