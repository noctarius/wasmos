## Scheduling and Preemption

> **Documentation status: Implemented reference.**

This document describes the WASMOS scheduler: the tick, the priority-based
ready queues, per-thread state, the context-switch assembly, the preemption path,
and the guards that keep each phase safe.  The scheduler itself is
arch-neutral; the tick source, the context switch and the frame rewrite are
per architecture, and where this document names x86_64 mechanisms (PIT, IRETQ,
CR3, TSS) the aarch64 counterpart is the EL1 virtual timer, `ERET` with
ELR/SPSR, TTBR0 and the per-CPU entry stack
([38-aarch64-platform.md](38-aarch64-platform.md)).  The authoritative sources are
`src/kernel/process.c`, `src/kernel/sched_thread.c`,
`src/kernel/arch/<arch>/context_switch.S`, `src/kernel/timer.c`,
`src/kernel/arch/x86_64/timer_x86_64.c`, `src/kernel/arch/aarch64/timer_aarch64.c`,
`src/kernel/spinlock.c`, `src/kernel/include/process.h`, and
`src/kernel/include/sched.h`.

---

### Overview

The scheduler is a preemptive, priority-based scheduler with per-CPU ready
queues and work stealing when SMP is enabled. PIT/LAPIC timer interrupts drive
time-slice accounting. When a running thread's quantum expires the next timer
IRQ fires the preemption path, which rewrites the interrupted frame to redirect
IRETQ into a scheduler trampoline. The scheduler context then picks the
highest-priority ready thread for that CPU and resumes it. Blocking operations
(IPC wait, process wait, thread join, futex) suspend a thread without burning
quantum.

Threads are the unit of scheduling.  A process is purely a resource owner;
multiple threads of the same process may be simultaneously ready and run in
parallel on different CPUs or in sequence on one.  `process_t` keeps its own
lifecycle state (see "Process and Thread States"), but only a thread's READY
state makes it dispatchable.

---

### Tick Configuration

On aarch64 `arch_timer_start(hz)` reads the generic timer's frequency from
`CNTFRQ_EL0`, so no calibration is needed, and keeps the EL1 virtual timer
periodic by advancing its compare value by `CNTFRQ / hz` on every tick
(`timer_aarch64.c`). The rest of this section is x86_64's.

`timer_init(hz)` starts the periodic tick through `arch_timer_start(hz)`; the
kernel passes `WASMOS_SCHED_TICK_HZ`, and `timer_init` substitutes 250 for 0.
With `WASMOS_IRQ_MODE` 0 the source is PIT channel 0 in square-wave mode (command
byte `0x36`):

```
PIT_BASE_HZ = 1193182 Hz
divisor     = PIT_BASE_HZ / hz          (clamped to [1, 0xFFFF])
default hz  = 250 → divisor = 4772 → actual interval ≈ 4 ms per tick
```

In IRQ modes 1 and 2 each CPU's LAPIC timer, calibrated by `lapic_init(hz)`,
runs periodically at the same rate and arrives as IRQ line 0.

At 250 Hz, `PROCESS_DEFAULT_SLICE_TICKS = 5` ticks gives each thread a 20 ms
quantum.

`timer_handle_irq()` runs on every CPU's tick and calls `process_tick()`; only
CPU 0 advances the global `g_timer_ticks`.  Heavy scheduling work stays out of
the ISR body.

---

### Nanosecond Clock

`timer_now_ns()` (`timer.h`) is the kernel's monotonic nanosecond clock:
nanoseconds since `timer_init`, the same on every CPU (a value read after
another on any CPU is not smaller), never set, unrelated to the real-time
clock, readable from any context without a lock. Guests read it through the
`clock_monotonic_ns` host call, native processes through the
`clock_monotonic_ns` system call (`abi/hostcalls.yaml`, `abi/syscalls.yaml`).

It scales an architecture clock counter (`arch_clock_init`/`arch_clock_read`,
`arch/arch_timer.h`), whose value at `timer_init` is nanosecond 0, by one
128-bit multiply and shift (`clock_scale.h`: `mult = 10^9 * 2^32 / freq`,
relative error at most `0.5 / mult`):

| Architecture | Clock counter | Frequency |
|---|---|---|
| aarch64 | `CNTVCT_EL0`, read after an `ISB` (`timer_aarch64.c`) | `CNTFRQ_EL0` |
| x86_64, invariant TSC (`CPUID.80000007H:EDX[8]`) | the TSC, read after an `LFENCE` (`timer_x86_64.c`) | measured at boot over a 20 ms one-shot of PIT channel 2 |
| x86_64 without an invariant TSC | none | — |

Without a clock counter `timer_now_ns()` is `g_timer_ticks` times the tick
period, so it advances in 4 ms steps. Cross-CPU ordering rests on the counter
being common to all CPUs: the aarch64 system counter is, and an invariant
TSC is when firmware leaves the TSCs as reset started them, which this kernel
never writes. `tests/unit/test_timer_clock.c` checks the scaling and the tick
fallback; `tests/test_clock_monotonic.py` (`examples/c/clock_probe`) checks the
host call on a booted system.

---

### Key Constants

| Constant                         | Value                | Notes                                                         |
|----------------------------------|----------------------|---------------------------------------------------------------|
| `PROCESS_DEFAULT_SLICE_TICKS`    | 5                    | Fixed quantum per thread (20 ms at 250 Hz)                    |
| `PROCESS_STACK_SIZE`             | 524288               | 512 KB usable kernel stack per process/thread                 |
| `STACK_GUARD_PAGES`              | 1                    | Guard page count on each side of every stack                  |
| `STACK_REDZONE_BYTES`            | 4096                 | Margin from stack top to initial RSP                          |
| `STACK_CANARY_VALUE`             | `0xC0DEC0DEF00DFACE` | Written at base/mid/top of each process stack                 |
| `STACK_POISON_VALUE`             | `0xDEAD57ACDEAD57AC` | Fill pattern of a new kernel stack                            |
| `PROCESS_CTX_CANARY_VALUE`       | `0xC0FFEE0DD15EA5E`  | Per-thread context guard words in `thread_t`                  |
| `SCHED_PRIO_MAX`                 | 7                    | Number of priority levels                                     |
| `SCHED_ANTISTARVATION_STREAK`    | 4                    | Max consecutive picks at one priority before forced lower run |
| `SCHED_PROGRESS_MARKER_SWITCHES` | 256                  | Logs `[test] sched progress ok` after this many switches      |
| `SCHED_RESCHED_STALL_TICKS`      | 512                  | Watchdog: resched pending this long with preemption disabled  |
| `SCHED_TRAMPOLINE_STACK_BYTES`   | 8192                 | Private scheduler-trampoline stack, one per CPU               |

---

### Priority Model

Seven priority levels are defined in `src/kernel/include/sched.h`:

```c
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

Priority by process type. The main thread always spawns at `SCHED_PRIO_WASM`
(or `SCHED_PRIO_IDLE` for the idle task) via
`sched_default_prio(is_idle, 0, 0, 0)` in `process.c`; the DRIVER/SERVICE/SYSTEM
bands below are assigned by PM launch policy (post-spawn), where the process
manager calls `process_set_main_prio` with `pm_sched_prio_for_flags(flags)`:

| Process type                       | Default priority     |
|------------------------------------|----------------------|
| `is_idle == 1`                     | `SCHED_PRIO_IDLE`    |
| Kernel worker thread               | `SCHED_PRIO_SYSTEM`  |
| Driver (`WASMOS_APP_FLAG_DRIVER`)   | `SCHED_PRIO_DRIVER`  |
| Service (`WASMOS_APP_FLAG_SERVICE`) | `SCHED_PRIO_SERVICE` |
| Application                        | `SCHED_PRIO_WASM`    |
| User thread (`THREAD_CREATE`)      | `SCHED_PRIO_WASM`    |

Priority is stored in `thread_t.sched_prio` (`uint8_t`).

---

### Per-CPU Scheduler State

Source: `src/kernel/include/sched.h`, `src/kernel/sched_thread.c`

```c
typedef struct cpu_sched_s {
    ksync_spinlock_t lock;
    uint8_t          ready_bitmap;                /* bit i = 1 → ready_list[i] non-empty */
    list_head_t      ready_list[SCHED_PRIO_MAX];  /* one FIFO per priority */
    uint32_t         thread_count[SCHED_PRIO_MAX];
    struct thread*   running;
    struct thread*   idle;                        /* this CPU's idle thread */
    uint8_t          last_dispatched_prio;        /* anti-starvation bookkeeping */
    uint8_t          high_prio_streak;
} cpu_sched_t;
```

One `cpu_sched_t` lives in each `cpu_local_t`. `cpu_sched()` returns the
calling CPU's queue state; idle CPUs can steal runnable work from other CPUs'
queues when their local queue is empty.

**O(1) find-highest-ready** via `ffs_table[128]`:

```c
static const uint8_t ffs_table[128] = { 0xFF, 0, 1, 0, 2, 0, 1, 0, ... };
/* ffs_table[bitmap] = index of lowest set bit (= highest-priority slot),
 * or 0xFF when bitmap == 0. */
```

This is equivalent to Minos2's `ffs_one_table[pcpu->local_rdy_grp]`.

**Enqueue** (`cpu_sched_enqueue`): claims the atomic `thread_t.on_rq` flag,
appends the thread to the tail of `ready_list[prio]`, sets the bitmap bit, and
records the queue and band in `thread_t.rq` / `rq_prio`.  A thread that is already
queued, is not READY, or is an idle thread is refused.  A thread that some CPU
still names as its current thread is not linked either: the enqueue is recorded in
`thread_t.enqueue_owed`, and the CPU holding the thread performs it when its
dispatch ends.

**Dequeue** (`cpu_sched_pick_next`): reads the bitmap, selects the highest
non-empty list, removes the head entry, clears the bitmap bit if the list
empties.  Terminal threads found on the queue are dropped.  Returns the CPU's idle
thread when nothing is runnable; the dispatcher then calls `cpu_sched_try_steal`,
which takes remote queue locks with a trylock and skips idle threads, threads whose
last run ended in a voluntary yield (`sched_sticky`), and threads whose affinity
excludes the calling CPU.

**Placement**: a spawned thread goes to the least-loaded allowed CPU
(`sched_spawn_thread`).  A woken thread goes to the waking CPU's queue; the
`WASMOS_SCHED_CALLER_CPU_BIAS` option (default on) also records that CPU as its
`last_cpu`.

**Anti-starvation**: `cpu_sched_pick_next` keeps a per-CPU streak counter
(`cpu_sched_t.high_prio_streak`).  After `SCHED_ANTISTARVATION_STREAK` consecutive
picks from priority level N, one pick is taken from the next occupied level > N,
preventing lower-priority threads from starving permanently.

---

### Data Structures

#### `process_context_t`

The x86_64 register save frame (`include/arch/x86_64/arch_context.h`; aarch64
defines its own).  Layout is verified by `_Static_assert`; the field
offsets are load-bearing in `context_switch.S`.

```c
typedef struct {
    uint64_t r15;        // offset 0
    uint64_t r14;        // 8
    uint64_t r13;        // 16
    uint64_t r12;        // 24
    uint64_t r11;        // 32
    uint64_t r10;        // 40
    uint64_t r9;         // 48
    uint64_t r8;         // 56
    uint64_t rdi;        // 64
    uint64_t rsi;        // 72
    uint64_t rbp;        // 80
    uint64_t rdx;        // 88
    uint64_t rcx;        // 96
    uint64_t rbx;        // 104
    uint64_t rax;        // 112
    uint64_t rsp;        // 120  ← kernel stack pointer
    uint64_t rip;        // 128
    uint64_t rflags;     // 136
    uint64_t cs;         // 144  ← KERNEL_CS (0x08) or USER_CS (0x1B)
    uint64_t ss;         // 152  ← KERNEL_DS (0x10) or USER_DS (0x23)
    uint64_t user_rsp;   // 160  ← user-mode stack pointer (ring3 contexts)
    uint64_t root_table; // 168  ← physical CR3 value for this context
} process_context_t;
```

Every `thread_t` embeds this struct as a regular member. The per-thread
`ctx_canary_pre`/`ctx_canary_post` guard words live elsewhere in `thread_t`,
so they detect broader thread-slot corruption but do not physically flank the
`rip`/`rflags` words inside `ctx`.

#### `irq_frame_t`

The x86_64 exception/IRQ frame captured by the timer ISR stub: the 15 GPRs in the
order of `process_context_t`, then the hardware-pushed words.

```c
typedef struct {
    uint64_t r15;       // offset 0   (pushed by ISR stub)
    ...
    uint64_t rax;       // 112
    uint64_t rip;       // 120  (pushed by CPU)
    uint64_t cs;        // 128
    uint64_t rflags;    // 136
    uint64_t user_rsp;  // 144  (pushed by CPU only for CPL change)
    uint64_t user_ss;   // 152
} irq_frame_t;
```

#### `process_t` (scheduling fields)

| Field                    | Type                     | Purpose                                                       |
|--------------------------|--------------------------|---------------------------------------------------------------|
| `state`                  | `process_state_t`        | Lifecycle state; see "Process and Thread States"              |
| `block_reason`           | `process_block_reason_t` | Why a BLOCKED process waits; reporting only                   |
| `exiting`                | `uint8_t`                | Set when exit or kill starts; refuses new threads             |
| `time_slice_ticks`       | `uint32_t`               | Default slice; accounting uses the thread's own field         |
| `is_idle`                | `uint8_t`                | Idle task marker                                              |
| `in_hostcall`            | `uint8_t`                | Set across a blocking IPC receive host call; blocks IRQ preemption |
| `needs_runtime_lock`     | `uint8_t`                | Entry calls are serialized by `runtime_lock`                  |
| `ctx`, `ctx_canary_pre/post` | `process_context_t`, `uint64_t` | Template copied into the main thread at spawn; never restored |
| `runtime_lock`           | `ksync_spinlock_t`       | Held around an entry call when `needs_runtime_lock` is set    |
| `runtime_lock_owner`     | `uint32_t`               | TID currently executing under the runtime lock (diagnostic)   |

The table is abridged; [08-threading-and-lifecycle.md](08-threading-and-lifecycle.md)
lists the whole struct.

#### `thread_t` (scheduling fields)

| Field                 | Type                    | Purpose                                               |
|-----------------------|-------------------------|-------------------------------------------------------|
| `tid`                 | `uint32_t`              | Thread identity                                       |
| `owner_pid`           | `uint32_t`              | Owning process                                        |
| `state`               | `thread_state_t`        | UNUSED / NEW / READY / RUNNING / BLOCKED / ZOMBIE     |
| `block_reason`        | `thread_block_reason_t` | NONE / IPC / WAIT_PROCESS / WAIT_THREAD / EVENT       |
| `is_kernel_worker`    | `uint8_t`               | Worker entry called on its kstack; no trampoline      |
| `time_slice_ticks`    | `uint32_t`              | Per-thread quantum                                    |
| `ticks_remaining`     | `uint32_t`              | Ticks left in current quantum                         |
| `ticks_total`         | `uint64_t`              | Cumulative ticks consumed by this thread              |
| `ctx_canary_pre`      | `uint64_t`              | Per-thread corruption guard for the thread slot       |
| `ctx`                 | `process_context_t`     | Per-thread register save for all thread types         |
| `ctx_canary_post`     | `uint64_t`              | Per-thread corruption guard for the thread slot       |
| `sched_prio`          | `uint8_t`               | Priority 0–6 (lower = higher priority)                |
| `cpu_affinity`        | `uint32_t`              | Allowed CPU bitmask; `~0u` except AP idle threads     |
| `last_cpu`            | `uint32_t`              | CPU where thread last ran                             |
| `sched_sticky`        | `uint8_t`               | Last run was a voluntary yield; not stolen            |
| `sched_timeout_tick`  | `uint64_t`              | Deadline of a timed wait; 0 = none                    |
| `on_rq`, `rq`, `rq_prio` | `uint8_t`, `cpu_sched_t *`, `uint8_t` | Queue membership claim, owning queue, and band |
| `enqueue_owed`        | `uint8_t`               | Enqueue left for the CPU that still holds the thread  |
| `dispatch_ref`        | `uint32_t`              | Slot claim: FREE 0 / DISPATCH 1 / FROZEN 2            |
| `dispatch_count`      | `uint64_t`              | Times this thread was dispatched                      |
| `sched_node`          | `list_head_t`           | Intrusive linkage in `cpu_sched_t.ready_list[prio]`   |
| `event_node`          | `list_head_t`           | Intrusive linkage in `sched_event_t.wait_list`        |
| `wait_event`          | `sched_event_t *`       | Event this thread is currently blocked on             |
| `pend_state`          | `uint32_t`              | `SCHED_PEND_NONE` 0, `_OK` 1, `_TIMEOUT` 2, `_ABORT` 3 |
| `pend_data`           | `uint64_t`              | Data from waker (futex return value, etc.)            |
| `blocking_transition` | `uint8_t` (atomic)      | 1 while transitioning to BLOCKED, before context save |
| `wake_pending`        | `uint8_t` (atomic)      | Waker's half of the wake/block handshake              |
| `join_event`          | `sched_event_t`         | Initialized, but no waiter uses it                    |
| `sleep_event`         | `sched_event_t`         | Embedded event `sched_sleep_ms` parks on; never woken |
| `kstack_base/top`     | `uintptr_t`             | Thread-private kernel stack                           |

The table is abridged; `include/thread.h` also carries join, WASM runtime, and
diagnostic fields.  `thread->ctx` is the context the dispatcher saves and restores.

---

### Process and Thread States

```
              ┌──────────┐
   spawn      │  READY   │◄──────────────────────────────┐
  ──────────► └──────────┘                               │
                   │ schedule                    sched_wake_thread
                   ▼                                     │
              ┌─────────┐  yield/preempt       ┌──────────────────┐
              │ RUNNING │─────────────────────►│     BLOCKED      │
              └─────────┘  sched_event_wait    └──────────────────┘
                   │
                   │ exit / kill
                   ▼
               ┌────────┐
               │ ZOMBIE │──► join/auto-reap ──► UNUSED
               └────────┘
```

The diagram shows thread states.  A slot passes through `THREAD_STATE_NEW` while
it is initialized (UNUSED → NEW → READY or BLOCKED), and `thread_transit` /
`thread_set_state` reject any edge outside that set.

`process_run_result_t` values returned from the process entry function:

| Value                       | Meaning                                  |
|-----------------------------|------------------------------------------|
| `PROCESS_RUN_YIELDED`       | 0: cooperative yield; re-enqueue         |
| `PROCESS_RUN_IDLE`          | 1: nothing to do; re-enqueue unless idle |
| `PROCESS_RUN_BLOCKED`       | 2: caller blocked; park                  |
| `PROCESS_RUN_EXITED`        | 3: process exit; mark zombie             |
| `PROCESS_RUN_THREAD_EXITED` | 4: thread exit; decrement live count     |

Process states (`process_state_t`):

| State                    | Value | Meaning                                             |
|--------------------------|-------|-----------------------------------------------------|
| `PROCESS_STATE_UNUSED`   | 0     | Slot never used                                     |
| `PROCESS_STATE_READY`    | 1     | Live; `PROCESS_STATE_ALIVE` is an alias             |
| `PROCESS_STATE_RUNNING`  | 2     | Live; one of its threads was dispatched last        |
| `PROCESS_STATE_BLOCKED`  | 3     | Live; parked at spawn, or its last thread blocked   |
| `PROCESS_STATE_ZOMBIE`   | 4     | Exited; exit status valid, awaiting reap            |
| `PROCESS_STATE_REAPING`  | 6     | Being reaped; teardown in progress                  |
| `PROCESS_STATE_NEW`      | 7     | Slot claimed and being initialized; not schedulable |
| `PROCESS_STATE_DEAD`     | 8     | Reaped; slot reusable                               |

`process_transition_legal` in `process.c` accepts UNUSED or DEAD → NEW; NEW →
READY, BLOCKED, or ZOMBIE; READY, RUNNING, and BLOCKED to each other or to ZOMBIE;
and ZOMBIE → REAPING → DEAD.  With several threads the READY/RUNNING/BLOCKED value
reflects the most recent transition of any one of them.  The dispatcher picks by
thread state; the process state gates preemption, tick accounting, and reaping.

---

### Unified Event System

Source: `src/kernel/include/sched_event.h`, `src/kernel/sched_event.c`

`sched_event_t` is the blocking primitive for IPC, select, futex, sleep, mutex and
semaphore waits:

```c
typedef struct {
    ksync_spinlock_t    lock;
    list_head_t         wait_list;   /* thread_t.event_node members */
    uint32_t            cnt;         /* permit count; ksync_semaphore_t only */
    sched_event_type_t  type;
} sched_event_t;
```

| Event type                   | Value | Used by                                                       |
|------------------------------|-------|---------------------------------------------------------------|
| `SCHED_EVENT_TYPE_IPC`       | 0     | `ipc_recv_blocking_for`, `ipc_endpoint_wait_for`              |
| `SCHED_EVENT_TYPE_JOIN`      | 1     | `thread_t.join_event`; no waiter uses it                      |
| `SCHED_EVENT_TYPE_PROCESS`   | 2     | TLB-shootdown boot self-test (`kernel_boot_runtime.c`)        |
| `SCHED_EVENT_TYPE_SELECT`    | 3     | Select-set multi-endpoint wait                                |
| `SCHED_EVENT_TYPE_FUTEX`     | 4     | Futex wait                                                    |
| `SCHED_EVENT_TYPE_TIMER`     | 5     | Sleep (`sched_sleep_ms`)                                      |
| `SCHED_EVENT_TYPE_MUTEX`     | 6     | `ksync_mutex_t`                                               |
| `SCHED_EVENT_TYPE_SEMAPHORE` | 7     | `ksync_semaphore_t`                                           |

Thread join and process wait do not use an event: they park the thread through
`process_set_blocked`, and the exit path finds the waiter through
`thread_t.join_waiter_tid` or `thread_t.wait_target_pid`.

**Blocking a thread** (`sched_event_wait(ev, timeout_ms)`; the caller holds
`ev->lock`):
- Arms the deadline when `timeout_ms` is non-zero
- Sets `thread->blocking_transition = 1`
- Appends `thread->event_node` to `ev->wait_list` and marks the thread BLOCKED
  with reason `THREAD_BLOCK_EVENT`
- Releases `ev->lock` and calls `process_yield(PROCESS_RUN_BLOCKED)`
- The dispatcher clears `blocking_transition` once the context is saved

**Waking one waiter** (`sched_event_wake_one`, called with `ev->lock` held):
- Removes the head entry from `ev->wait_list`
- Writes `pend_state` and `pend_data` to the woken thread
- Calls `sched_wake_thread(t)` which enqueues `t` back onto the priority queue

**Wake/block handshake**: `sched_wake_thread` does not wait for
`blocking_transition` to clear.  It marks the thread READY, publishes
`wake_pending`, and then reads `blocking_transition`; the dispatcher clears
`blocking_transition` and then takes `wake_pending`.  Exactly one side obtains the
claim and performs the enqueue (`sched_wake_claim_enqueue`,
`sched_block_complete_claim` in `thread.h`).

**Timeouts** are checked by `sched_timeout_check()` at each scheduler entry; an
expired waiter is detached and woken with `SCHED_PEND_TIMEOUT`. The scan fires
only BLOCKED threads. A RUNNING or READY thread holding a deadline has armed it
and not yet finished blocking -- `sched_event_wait` arms the deadline before it
marks the thread BLOCKED, so a scan on another CPU can land in between -- and
its deadline is kept and counted in the next-deadline bound, never cleared:
clearing it would leave the thread parked with no deadline. Every path that ends
a timed wait (a normal wake, a fire, the resume tail of `sched_event_block`)
clears the deadline itself. A dead or initialising slot's deadline is cleared,
since nothing will resume it (`sched_event.c`).

The `single-registration invariant`: a thread's `event_node` may only be in one
`wait_list` at a time.  Before adding to a new event, any existing membership
is removed.

**Sleeping** (`sched_sleep_ms`, the guest's `sched_sleep_ms` host call and libc
`sleep`/`usleep`): the thread waits on its own embedded `sleep_event` with a
deadline of `ms` rounded up to ticks plus one tick, because a tick read can lag
real time by up to one. Nothing else can reach that event, so only the deadline
ends the sleep, and a resume before it parks again on the same absolute tick: a
sleep lasts from `ms` to `ms` plus two ticks. A message to one of the thread's
endpoints does not end it; a timed select-set wait is the call that waits for
either. `ms` 0 yields. A thread killed while asleep is never resumed, and its
node stays linked on its own `sleep_event` until `sched_thread_init` re-initialises
the slot.

---

### Scheduler Entry: `process_schedule_once`

The main scheduling loop calls `process_schedule_once` after each dispatch.

1. **Stack safety**: if RSP is below the higher-half base, execute on this CPU's
   8 KB stack in `g_sched_trampoline_stacks` to avoid aliasing.
2. `sched_timeout_check()`, then `cpu_sched_pick_next(cpu_sched())` → next
   `thread_t`.  If that is the idle thread, try `cpu_sched_try_steal`.
3. Claim the slot (`dispatch_ref` FREE → DISPATCH), which keeps the thread from
   being freed during the dispatch.
4. Find owner `process_t` via `thread->owner_pid`.
5. Claim the dispatch (`cpu_sched_claim_for_dispatch`, thread READY → RUNNING) and
   call `process_set_running(proc, thread)`.  A lost claim or a stale thread ends
   this attempt.
6. Refresh `ticks_remaining` if zero.
7. Set the CPU's `current_pid`, `current_process`, and `current_thread`.
8. `cpu_set_kernel_stack(top - 16)` with the thread's `kstack_top` (the
   process `stack_top` for a main thread; `warp_r3_entry_sp` inside a WARP
   ring-3 call) → update TSS.rsp0 (`process_thread_entry_sp`). A context that
   resumes in user mode gets the same value as its kernel sp: a ring-3 save
   records only user state, so the sp it carries is a stale ring-0 one, and
   the x86_64 resume builds its iret frame at that sp.
9. Fill `root_table` from the process MM context if the thread has none, and
   validate the thread's context: canaries, resume address, and kernel sp.  A
   mismatch is a `kpanic`.  Kernel workers are exempt.
10. **Kernel workers** (`is_kernel_worker`): every dispatch builds a fresh ring-0
    context in `thread->ctx` (`arch_context_init_kernel_call`): pc =
    `process_worker_trampoline`, sp = the top of the worker's own `kstack`, the
    kernel's root table, and the dispatching CPU's interrupt mask.  It is entered
    with `context_switch_high(&sched_ctx, &thread->ctx)`, as in step 11, so
    `context_switch` saves the scheduler context.  The trampoline calls
    `entry(proc, tid, arg)`, publishes its return value as the run result and
    switches back to `sched_ctx`.  A yield or block inside the entry goes through
    `process_yield`, which publishes `PROCESS_RUN_BLOCKED` for a worker whatever
    result it was given.  Either way the worker's frames are discarded: the next
    dispatch calls the entry again from the start, so a worker that blocks must be
    written as a re-entrant step function.  `in_scheduler` stays set while a
    worker runs, so it is neither charged ticks nor preempted.
11. **Other threads**: `context_switch_high(&sched_ctx, &thread->ctx)`.  A WARP
    process has its linear-memory mappings synchronized first.
12. On return, settle any owed enqueue and handle the run result:
    - `YIELDED`, `IDLE` → drop a stale event registration, mark READY, and
      re-enqueue (idle threads are never queued).
    - `BLOCKED` → complete the wake/block handshake; the thread is enqueued only if
      a wake arrived meanwhile.
    - `EXITED` → `process_mark_exited`; wake waiters.  A worker other than the main
      thread retires only itself.
    - `THREAD_EXITED` → retire the thread; the last live thread ends the process.
13. Release the slot claim, then run a deferred reap or try auto-reap.

---

### Context Switch: `context_switch.S`

`context_switch_high` in `process.c` validates a kernel resume address and calls the
assembly entry `context_switch(process_context_t *out, process_context_t *in)`
through its higher-half alias.  The rest of this section describes the x86_64
assembly.  `context_switch` saves all 15 GPRs plus RSP, RIP (synthesized as `lea 1f(%rip)`), RFLAGS, CS, SS, user_rsp,
and root_table into `*out`.  Then restores the same set from `*in`.

The final resume step branches on privilege level (`testb $0x3, cs`):

- **Ring0**: push RFLAGS + RIP on the kernel stack, `popfq` + `ret`.
- **Ring3**: construct a five-word `iretq` frame (user_ss, user_rsp, RFLAGS, CS,
  RIP), then `iretq`, restoring CPL3 state and user RSP.

The restore path must keep the incoming GPR set intact while it stages the
final frame. Scratch assembly must not reuse live restored registers such as
`%rdi`, `%rsi`, `%r8`, or `%r10` to hold `CS`, `SS`, `user_rsp`, `CR3`, or the
temporary resume stack pointer.

For the ring0 `ret` fast path, the kernel also re-establishes the kernel
data/stack selectors before returning to resumed C code. This avoids carrying
stale segment state across mixed user/kernel activity on the same CPU.

Both paths load `root_table` into CR3 unconditionally, before the final stack switch.
The per-CPU `cpu_local_t.in_context_switch` is set at entry and cleared just before
`ret`/`iretq`.

`context_switch_to(process_context_t *in)` is the one-way variant (no save).
Used by `process_preempt_trampoline`.

---

### Process Trampoline

All non-worker threads start execution at `process_trampoline`:

1. Check the process stack's canaries at base, mid, and top.  `kpanic` on corruption.
2. `preempt_enable()` until `preempt_disable_depth() == 0`, then enable interrupts.
3. Call `entry(process, arg)`, under `runtime_lock` when `needs_runtime_lock` is set.
4. Hand back to the scheduler (`process_trampoline_hand_back`): set `in_scheduler`,
   `preempt_enable()` until `preempt_disable_depth() == 0`, then
   `context_switch_high(ctx, &sched_ctx)`.  When the thread is dispatched again,
   the loop restarts at step 1.

The CPU goes back to the scheduler at preemption depth 0.  The depth is per CPU,
and the dispatcher resumes saved contexts without passing the trampoline, so a
level held across the switch would be inherited by every thread resumed on that
CPU, and preemption would refuse them even in user mode.  The window between the
entry's return and the switch needs no level of its own: with `in_scheduler`
set, a tick neither charges nor preempts.

---

### Preemption Path

The flags named here (`in_scheduler`, `in_context_switch`, `need_resched`,
`sched_ctx`, `current_thread`, `preempt_disable_count`) are fields of the calling
CPU's `cpu_local_t`.

**Step 1** — `timer_handle_irq()` → `process_tick()`: increments `ticks_total`,
decrements `ticks_remaining`, sets `need_resched = 1` at zero.

**Step 2** — `x86_timer_irq_handler(irq_frame_t *frame)` calls
`process_preempt_from_irq(frame)`.

**Step 3** — Gate checks.  Preemption is refused if any of the following:

| Guard                       | Condition                                     |
|-----------------------------|-----------------------------------------------|
| `in_scheduler`              | Scheduler is running                          |
| `in_context_switch`         | Context switch in flight                      |
| PM guard                    | PM outside `pm_preempt_safe_enter` scope      |
| `!process_should_resched()` | Quantum not yet expired                       |
| `!preempt_is_enabled()`     | Preemption disabled                           |
| Not RUNNING                 | Current process not RUNNING                   |
| `in_hostcall`               | Inside a blocking IPC receive host call       |
| Kernel-origin frame         | `cs & 0x3 == 0x0`                             |
| Invalid frame               | `rip == 0`, wrong selectors, missing user_rsp |

Because a kernel-origin frame is refused, ring-0 code runs until it yields or
blocks.  WARP guest code in ring 3 and native ring-3 code are preemptible.

`in_scheduler` is set by the dispatcher once a thread's run has ended, and by
`process_trampoline`'s hand-back. The dispatcher clears it immediately before
`context_switch_high` into a non-worker thread, whether that context is fresh
(entering `process_trampoline`) or saved (left by `process_yield` or by a
preemption). While it is set, `process_tick` charges no one and preemption is
refused. A kernel worker is switched to without that clear, so it runs with the
flag set: it is never charged ticks and never preempted.

**Step 4** — Context capture into `current_thread->ctx`.

**Step 5** — Frame rewrite: overwrite frame `cs` → `KERNEL_CS`, `rip` →
`process_preempt_trampoline`, and the stack → the interrupted thread's entry
stack (`process_thread_entry_sp`), the one stack that holds no live frame while
the thread is in user mode.  Set the run result to `PROCESS_RUN_YIELDED` and clear
`need_resched`.

**Step 6** — IRETQ jumps to `process_preempt_trampoline` in ring0.

**Step 7** — `process_preempt_trampoline` calls `context_switch_to(&sched_ctx)`,
returning to `process_schedule_once`, which re-enqueues the thread.

---

### Preemption Disable and Spinlocks

The counters below are per-CPU fields of `cpu_local_t`.

**`preempt_disable_count`** — prevents scheduler preemption.  Does not disable
hardware interrupts.  It belongs to the CPU, not the thread: a level held when a
thread switches away stays on the CPU, and every thread resumed there inherits
it.  No level is held across a switch: `process_trampoline`'s hand-back unwinds
to 0, and the wasm runtime region (`warp_runtime_enter`) only binds the heap.

**`irq_disable_depth` + `irq_saved_flags`** — managed by spinlocks
(`sync/spinlock.h`).  `ksync_spinlock_lock` saves RFLAGS, issues `cli`, increments the
depth counter, calls `preempt_disable()`.  `ksync_spinlock_unlock` reverses on the
final release.  The `_noirq` variants, used for `runtime_lock`, leave interrupts
enabled.

`preempt_safepoint()` — cooperative resched checkpoint: yields if `need_resched` is
set.  It does not check the preemption-disable depth.

`pm_preempt_safe_enter()` / `pm_preempt_safe_leave()` — PM-scoped guard allowing
selective preemption inside the process manager.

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

### Kernel Stack Layout

```
Physical layout: [guard_low][usable][guard_high]
  guard_low:  STACK_GUARD_PAGES × 4 KB (unmapped → #PF on underflow)
  usable:     PROCESS_STACK_SIZE bytes (512 KB)
  guard_high: STACK_GUARD_PAGES × 4 KB (unmapped → #PF on overflow)
```

Initial RSP on spawn: `stack_top - (STACK_REDZONE_BYTES + 8)`, 16-byte aligned.

Process stacks carry three canary words at base/mid/top, checked by
`process_trampoline` before each entry call; thread stacks are poison-filled only.
TSS.rsp0 updated on every dispatch.

---

### Thread Types

| Type          | `is_kernel_worker` | Entry                            | Context                             | Stack              |
|---------------|--------------------|----------------------------------|-------------------------------------|--------------------|
| Main thread   | 0                  | via `process_trampoline`         | `thread->ctx`                       | `process_t` stack  |
| Kernel worker | 1                  | via `process_worker_trampoline`  | `thread->ctx`, rebuilt per dispatch | dedicated `kstack` |
| User thread   | 0                  | via `iretq` to user RIP          | `thread->ctx`                       | dedicated `kstack` |

A kernel worker enters its entry from the start on every dispatch; see step 10 of
"Scheduler Entry".

---

### Observability

- `[test] preempt ok` — first quantum expiry proves preemption works.
- `[test] sched progress ok` — 256 successful context switches (scheduler liveness).
- `[test] sched bitmap-ffs ok` — priority bitmap lookup table is correct.
- `[test] sched priority-ordering ok` — higher-priority threads are picked before lower ones.
- `[test] sched dequeue ok` — dequeue returns correct thread.
- `[test] sched event-wake-one ok` — `sched_event_wake_one` wakes exactly one waiter.
- `[test] sched event-wake-all ok` — `sched_event_wake_all` wakes all waiters.
- `[test] sched sched-list ok` — intrusive list operations are correct.
- `[test] sched wake-during-block-transition ok` — `blocking_transition` guard prevents lost wakes.
- `[test] sched target-cpu-selection ok` — placement picks the expected CPU.
- `[test] sched remove-thread-and-claim ok` — removal and the dispatch claim are exclusive.
- `[test] sched ready-bit-follows-list ok` — the ready bit tracks list occupancy.
- `[test] sched selftest all ok` — all scheduler selftests passed.
- `[watchdog] resched stall ticks=N` — resched pending too long while preemption is disabled.
- `[sched] stack canary tripped` — corrupted stack canary, followed by `kpanic`.
- `[sched] thread ctx canary corrupt` — corrupted context canary, followed by `kpanic`.
