## Threading and Lifecycle

> **Documentation status: Implemented reference.** CPU hotplug and NUMA policy are
> deferred.

This document describes the kernel threading model, data structures, lifecycle
transitions, blocking primitives, and the WASM runtime thread mapping.

---

### Model Overview

- **Process** (`process_t`) — resource/address-space/capability owner.
  The process table grows on demand, so live processes are bounded by memory.
- **Thread** (`thread_t`) — schedulable execution context.
  The thread table, shared by all processes, grows on demand the same way.
- Both tables are `ktable_t`s (`src/kernel/include/ktable.h`; doc 35, "Tables
  read without a lock"): chunks that are never moved or freed, so a `process_t*`
  or `thread_t*` stays at its address for the life of the kernel and the
  dispatch path resolves a pid without a lock. A slot is reused once its
  process or thread is reaped; pids and tids are never reused.
- Threads in one process share `context_id`, virtual memory mappings, and the
  capability envelope.
- The priority queue stores thread pointers directly via intrusive list nodes;
  process ownership is derived from each dequeued thread's `owner_pid`.
- `WASMOS_SMP` enables AP bring-up and multi-CPU dispatch. Scheduler state is
  per CPU and ready queues support work stealing; CPU hotplug and NUMA policy
  remain deferred.

---

### Key Constants

Source: `src/kernel/include/process.h`, `src/kernel/include/thread.h`,
`src/kernel/process.c`

| Constant                      | Value                       | Meaning                                      |
|-------------------------------|-----------------------------|----------------------------------------------|
| `PROCESS_TABLE_CHUNK`         | 32                          | Process slots added per table growth         |
| `THREAD_TABLE_CHUNK`          | 64                          | Thread slots added per table growth          |
| `PROCESS_NAME_MAX`            | 64                          | Process name buffer bytes                    |
| `THREAD_NAME_MAX`             | 64                          | Thread name buffer bytes                     |
| `PROCESS_STACK_SIZE`          | 524288 (512 KiB)            | Kernel stack size per process/thread         |
| `STACK_REDZONE_BYTES`         | 4096                        | Margin from stack top to the initial kernel sp |
| `PROCESS_DEFAULT_SLICE_TICKS` | 5                           | Round-robin timeslice in timer ticks         |
| `PROCESS_CTX_CANARY_VALUE`    | `0xC0FFEE0DD15EA5EULL`      | Context struct guard canary                  |
| `STACK_GUARD_PAGES`           | 1                           | Guard pages on each side of every stack      |
| `PAGE_SIZE`                   | 4096 (0x1000)               | Physical/virtual page size                   |
| `SCHED_RESCHED_STALL_TICKS`   | 512                         | Ticks before stall watchdog fires            |

---

### CPU Context Layout

Source: `src/kernel/include/arch/<arch>/arch_context.h`

`process_context_t` is the register-save area used by the scheduler.  Every
`thread_t` embeds exactly one instance, and carries two canary words as separate
fields.  The x86_64 definition is:

```c
typedef struct {
    uint64_t r15;       /* offset   0 */
    uint64_t r14;       /* offset   8 */
    uint64_t r13;       /* offset  16 */
    uint64_t r12;       /* offset  24 */
    uint64_t r11;       /* offset  32 */
    uint64_t r10;       /* offset  40 */
    uint64_t r9;        /* offset  48 */
    uint64_t r8;        /* offset  56 */
    uint64_t rdi;       /* offset  64 */
    uint64_t rsi;       /* offset  72 */
    uint64_t rbp;       /* offset  80 */
    uint64_t rdx;       /* offset  88 */
    uint64_t rcx;       /* offset  96 */
    uint64_t rbx;       /* offset 104 */
    uint64_t rax;       /* offset 112 */
    uint64_t rsp;       /* offset 120 */
    uint64_t rip;       /* offset 128 */
    uint64_t rflags;    /* offset 136 */
    uint64_t cs;        /* offset 144 */
    uint64_t ss;        /* offset 152 */
    uint64_t user_rsp;  /* offset 160 — saved user RSP for ring3 return */
    uint64_t root_table;/* offset 168 — physical PML4 base for this thread */
    _Alignas(16) uint8_t fp_state[512]; /* offset 176 — FXSAVE64 image, ring-3 resume */
} process_context_t;
```

Offsets are verified by `_Static_assert` at compile time.  On aarch64 the struct holds
`x[31]`, `sp`, `pc`, `pstate`, `user_sp`, `root_table`, `fp_callee[8]` (d8–d15), and
`fp_state` (q0–q31, FPSR, FPCR; offset 352).

#### FP/SIMD state

Source: `src/kernel/include/arch/<arch>/arch_context.h`,
`src/kernel/arch/<arch>/context_switch.S`, `src/kernel/arch/x86_64/cpu_isr.S`,
`src/kernel/arch/aarch64/vectors.S`; regression test `tests/test_fp_preempt.py`
(#769).

Kernel C and C++ are compiled with `-mgeneral-regs-only` on both
architectures (`scripts/buildgen/toolchains.py`), so an interrupt handler
leaves the FP/SIMD registers of the code it interrupted untouched. The
vendored WARP sources are the exception: they hold wasm `f32`/`f64` values in
FP/SIMD registers (`-mno-implicit-float` keeps every other use out), only in
thread context, and ring-0 code is never preempted. The FP/SIMD state that
needs saving is user mode's (SSE on x86_64, FP/AdvSIMD on aarch64): ring-3
code uses it freely, and WARP code at ring 0 may overwrite it. Every kernel
entry from user mode hands user mode back exactly the FP/SIMD state it was
entered with, and a thread preempted out of user mode resumes with it:

- aarch64: every exception vector, SVC included, stores q0–q31, FPSR and FPCR
  in an area directly above `irq_frame_t` and loads them back on the way out.
  The preemption path copies that area into `ctx.fp_state`
  (`arch_context_save_irq_fp`), because the IRQ returns into
  `process_preempt_trampoline` and leaves the frame behind.
- x86_64: every stub that can return to ring 3 -- the timer (`isr_irq_0`),
  device IRQ, MSI, NMI, `#PF` and `int 0x80` -- on an entry from ring 3,
  FXSAVE64s the thread's x87/SSE state straight into its `ctx.fp_state` and
  FXRSTOR64s it on a return to ring 3 (`USER_FP_SAVE` / `USER_FP_RESTORE`).
  A return the handler redirected into the kernel (the preemption rewrite)
  restores nothing: the context switch loads `fp_state` when it resumes the
  thread. A syscall that blocks returns through its stub once the thread is
  dispatched again, and dispatch points the image at that thread. The stubs find
  the image through `cpu_local_t.arch.user_fp_state`, which the scheduler
  points at the dispatched thread's context on every dispatch
  (`cpu_set_user_fp_area`). CR4.OSXSAVE is clear, so AVX state does not exist
  and FXSAVE covers the whole x87/SSE state.

`context_switch.S` loads all of `fp_state` immediately before resuming any
user-mode context (FXRSTOR64 before the `iretq`; q0–q31/FPSR/FPCR before the
`ERET`). A new user context starts from the reset state
(`arch_context_set_user_entry`): x87 FCW `0x37F` and MXCSR `0x1F80` on
x86_64, all registers and FPCR zero on aarch64. A kernel-mode context is only
ever saved by a voluntary switch, which is a call, so it carries only what the
calling convention makes callee-saved (nothing vector on x86_64, d8–d15 on
aarch64). Switching is eager; lazy switching through CR0.TS or CPACR_EL1 traps
is not implemented.

A syscall therefore preserves XMM0–XMM15, FCW and MXCSR, blocking or not.
The x86_64 native wrappers (`wasmos/syscall_x86_64.h`) still declare the XMM
registers clobbered, as a SysV call's are, which asks less of the kernel than
it gives. A stub that does not return to the interrupted code needs no
restore: a fault that ends the process, and `WARP_RETURN`, which leaves
`int 0x80` by a longjmp into the kernel.

`irq_frame_t` is the register frame built by the timer ISR stub on top of the
hardware-pushed words.  The preemption
path copies it into the current thread's `process_context_t`.

---

### Process Structure

Source: `src/kernel/include/process.h`

```c
typedef struct process {
    uint32_t pid;                     /* 0 in a free slot */
    uint32_t parent_pid;
    uint32_t context_id;              /* mm/IPC/capability context; 0 once reaped */
    uint32_t main_tid;
    uint32_t thread_count;            /* created, minus joined or reaped */
    uint32_t live_thread_count;       /* of those, not yet ZOMBIE */
    uint8_t  exiting;                 /* exit or kill in progress */
    process_state_t state;
    process_block_reason_t block_reason; /* reporting only */
    int32_t  exit_status;             /* valid from ZOMBIE onward */
    uint32_t time_slice_ticks;        /* defaults; accounting is per thread */
    uint32_t ticks_remaining;
    uint64_t ticks_total;
    uint8_t  is_idle;
    uint8_t  in_hostcall;             /* set across a blocking IPC receive host call */
    uint8_t  auto_reap;
    uint8_t  reap_requested;          /* a refused reap to retry after the dispatch */
    uint8_t  needs_runtime_lock;
    uint8_t  ready;
    uint8_t  require_explicit_ready;
    uint8_t  exit_reason;             /* PROC_EXIT_REASON_* */
    struct ipc_owed* watch_ready;     /* reserved PROC_IPC_CHILD_READY */
    struct ipc_owed* watch_exit;      /* reserved PROC_IPC_CHILD_EXITED */
    uint32_t live_endpoint;           /* liveness endpoint, or IPC_ENDPOINT_NONE */
    uint8_t  critical;                /* exit is a kernel panic */
    uint8_t  from_image;              /* created from a package image */
    uint8_t  frame_violation;         /* end the process when it leaves the CPU */
    char     runtime_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1]; /* subsystem: "KERNEL", "WARP", a broker's "WSCRIPT", ... */
    char     host_tag[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];    /* what runs it: "KERNEL", "WARP", "NATIVE", ... */
    uint64_t ctx_canary_pre;
    process_context_t ctx;            /* template copied into the main thread */
    uint64_t ctx_canary_post;
    uintptr_t stack_base, stack_top;  /* main thread's kernel stack */
    uintptr_t stack_alloc_base_phys;
    uint32_t  stack_pages;            /* usable pages, guards excluded */
    process_entry_t entry;
    void*    arg;
    char     name_storage[PROCESS_NAME_MAX];
    const char* name;
    ksync_spinlock_t runtime_lock;    /* held across a runtime-locked entry call */
    uint32_t runtime_lock_owner;      /* TID holding runtime_lock; 0 = free */
    uint32_t spawn_info_buffer_id;    /* transfer buffer with wasmos_spawn_info_t, or 0 */
    uint32_t ctty;                    /* controlling text slot, or 0 */
} process_t;
```

The dispatcher saves and restores `thread_t.ctx`, and the canaries it checks are the
thread's.  `process_t.ctx` is the template filled at spawn and refreshed from the
interrupted frame on preemption; no context is restored from it.

#### Process States

| State                    | Value | Meaning                                             |
|--------------------------|-------|-----------------------------------------------------|
| `PROCESS_STATE_UNUSED`   | 0     | Slot never used                                     |
| `PROCESS_STATE_READY`    | 1     | Live                                                |
| `PROCESS_STATE_RUNNING`  | 2     | Live                                                |
| `PROCESS_STATE_BLOCKED`  | 3     | Live                                                |
| `PROCESS_STATE_ZOMBIE`   | 4     | Exited; `exit_status` valid, awaiting reap          |
| `PROCESS_STATE_REAPING`  | 6     | One CPU holds the reap claim and tears the slot down |
| `PROCESS_STATE_NEW`      | 7     | Slot claimed and being initialized; not schedulable |
| `PROCESS_STATE_DEAD`     | 8     | Reaped; slot reusable                               |

`PROCESS_STATE_ALIVE` is an alias for `PROCESS_STATE_READY`.  The state is written only
through `process_transit` and `process_force_transit`, which accept UNUSED or DEAD →
NEW; NEW → READY, BLOCKED, or ZOMBIE; READY, RUNNING, and BLOCKED to each other or to
ZOMBIE; and ZOMBIE → REAPING → DEAD.  Because the values are not ordered by liveness, a
liveness test must compare against the individual states.

#### WASM Reentrancy Guard

A runtime whose process entry must be single-threaded registers its subsystem with
`needs_runtime_lock`; the WASM handler declares it in `wasmos_app.c`.  For
such a process `process_trampoline` takes `runtime_lock` around every entry call, with
the `_noirq` spinlock variant so device interrupts stay enabled.  The lock is not
recursive.  `runtime_lock_owner` records the holder's TID for diagnostics.  Kernel
worker threads (`is_kernel_worker = 1`) never acquire `runtime_lock`.

---

### Thread Structure

Source: `src/kernel/include/thread.h`

```c
typedef struct thread {
    uint32_t tid;                     /* 0 in a free slot */
    uint32_t owner_pid;
    thread_state_t state;
    thread_block_reason_t block_reason;
    uint8_t  is_kernel_worker;
    uint8_t  blocking_transition;     /* atomic: RUNNING → BLOCKED in progress */
    uint8_t  wake_pending;            /* atomic: waker's half of the handshake */
    uintptr_t kstack_base, kstack_top; /* 0 for a main thread */
    uintptr_t kstack_alloc_base_phys;
    uint32_t  kstack_pages;
    uintptr_t worker_entry;
    void*    worker_arg;
    uint32_t time_slice_ticks;
    uint32_t ticks_remaining;
    uint64_t ticks_total;
    uint64_t dispatch_count;
    process_context_t ctx;            /* saved and restored by the dispatcher */
    uint32_t wait_target_pid;         /* child awaited in process_wait */
    uint32_t join_waiter_tid;         /* the one thread joining this one, or 0 */
    uint8_t  detached;
    uint8_t  collected;               /* exit taken by a joiner or a detach */
    int32_t  exit_status;
    uint32_t heap_bound_pid;          /* CPU heap binding saved across a block */
    uint64_t warp_r3_old_cr3;         /* root to restore after a ring-3 call */
    uint8_t  warp_r3_active;
    warp_jmp_buf_t warp_r3_jbuf;
    uintptr_t warp_r3_entry_sp;       /* kernel entry sp inside a ring-3 call */
    warp_exception_checkpoint_t warp_exc_ckpt;
    char     name_storage[THREAD_NAME_MAX];
    const char* name;
    uint64_t ctx_canary_pre;          /* == PROCESS_CTX_CANARY_VALUE */
    uint64_t ctx_canary_post;         /* == PROCESS_CTX_CANARY_VALUE */
    uint8_t  sched_prio;              /* 0 (highest) – 6 (idle) */
    uint8_t  sched_sticky;            /* last run was a voluntary yield */
    uint32_t cpu_affinity;            /* allowed CPU bitmask; ~0u = any */
    uint32_t last_cpu;
    uint64_t sched_timeout_tick;      /* deadline of a timed wait; 0 = none */
    uint8_t  on_rq;                   /* atomic run-queue membership claim */
    /* diagnostics: ready_by, rq_enq_result, rq_unlink_site, rq_link_count, rq_enq_by */
    uint8_t  enqueue_owed;            /* enqueue left for the CPU holding the thread */
    uint32_t dispatch_ref;            /* THREAD_SLOT_FREE 0 / _DISPATCH 1 / _FROZEN 2 */
    struct cpu_sched_s* rq;           /* owning queue, valid while on_rq */
    uint8_t  rq_prio;                 /* band actually joined, valid while on_rq */
    list_head_t sched_node;           /* linkage in ready_list[prio] */
    list_head_t event_node;           /* linkage in sched_event_t.wait_list */
    sched_event_t* wait_event;        /* event this thread is blocked on */
    uint32_t pend_state;              /* SCHED_PEND_NONE / OK / TIMEOUT / ABORT */
    uint64_t pend_data;               /* value from the waker */
    sched_event_t join_event;         /* initialized; no waiter uses it */
    sched_event_t sleep_event;        /* sched_sleep_ms parks here */
} thread_t;
```

#### Thread States

| State                   | Value | Meaning                                    |
|-------------------------|-------|--------------------------------------------|
| `THREAD_STATE_UNUSED`   | 0     | Slot free                                  |
| `THREAD_STATE_READY`    | 1     | Runnable; in priority queue                |
| `THREAD_STATE_RUNNING`  | 2     | Currently executing                        |
| `THREAD_STATE_BLOCKED`  | 3     | Parked on an event, a join, or a wait      |
| `THREAD_STATE_ZOMBIE`   | 4     | Exited; slot held for joiner or reap       |
| `THREAD_STATE_NEW`      | 5     | Slot claimed and being initialized         |

#### Thread Block Reasons

| Reason                      | Value | Meaning                                      |
|-----------------------------|-------|----------------------------------------------|
| `THREAD_BLOCK_NONE`         | 0     |                                              |
| `THREAD_BLOCK_IPC`          | 1     | Not set by an IPC wait, which reports EVENT  |
| `THREAD_BLOCK_WAIT_PROCESS` | 2     | Blocked in `process_wait`                    |
| `THREAD_BLOCK_WAIT_THREAD`  | 3     | Blocked in `process_thread_join`             |
| `THREAD_BLOCK_EVENT`        | 4     | Blocked via `sched_event_wait`: IPC receive, select, futex, mutex, sleep |

---

### Stack Layout

Each process and each thread gets a kernel stack.  Both use `PROCESS_STACK_SIZE`
(512 KiB = 128 pages).  Allocation includes one guard page on each side:

```
[guard page]  ← paged-out; #PF on underflow
[stack pages] ← 128 pages usable kernel stack
[guard page]  ← paged-out; #PF on overflow
```

Guard pages are restored before physical pages are freed so recycled pages
remain reachable through the shared higher-half alias window.

---

### Thread Spawn Paths

Source: `src/kernel/include/process.h`, `src/kernel/process.c`

| Function                                                                         | Use                                               |
|----------------------------------------------------------------------------------|---------------------------------------------------|
| `thread_spawn_main(owner_pid, name, *tid)`                                       | Creates the main thread for a new process (READY) |
| `thread_spawn_in_owner(pid, name, state, reason, *tid)`                          | Additional thread at given initial state          |
| `process_thread_spawn_internal(pid, name, *tid)`                                 | Kernel worker that exits at once (compatibility)  |
| `process_thread_spawn_worker_internal(pid, name, entry, arg, *tid)`              | Spawn kernel worker (runs C function on kstack)   |
| `process_thread_spawn_user_internal(pid, name, entry_rip, user_stack_top, *tid)` | Spawn user-mode ring3 thread                      |

`sched_thread_init(thread, prio)` is a consolidated helper called by all spawn paths.
It sets canary words, `sched_prio`, `cpu_affinity`, initializes `sched_node` and
`event_node` list heads, and the embedded `join_event` and `sleep_event`.  Worker and user threads are
spawned BLOCKED and promoted to READY after this step, because a READY thread can be
enqueued by any CPU.

User threads spawned via `WASMOS_SYSCALL_THREAD_CREATE` call
`process_thread_spawn_user_internal`, which initializes
`thread.ctx.rip = entry_rip`, `thread.ctx.cs = USER_CS_SELECTOR`,
`thread.ctx.user_rsp = user_stack_top & ~0xFULL`, and a dedicated kernel stack.

---

### IPC Blocking and Wakeup

Source: `src/kernel/ipc.c`, `src/kernel/sched_event.c`

IPC receive uses two variants:

**`ipc_recv_for(context_id, endpoint, out)`** — non-blocking.  If a message is
available, dequeues it and returns `IPC_OK`.  If empty, returns `IPC_EMPTY` without
registering a waiter: a sender must never "wake" a thread that did not block.

**`ipc_recv_blocking_for(context_id, endpoint, out)`** — blocking.  When the queue is
empty, takes `ep->event.lock` before dropping `ep->lock` and calls
`sched_event_wait(&ep->event, 0)`, which parks the thread until a sender wakes it.  It
returns `IPC_EMPTY` on a spurious wake, so callers loop, and `IPC_ERR_PEER_GONE` when
the endpoint was destroyed during the wait.  Used by the blocking WASM host calls
(`ipc_select_one`) and by kernel init paths.

`ipc_send_from` calls `sched_event_wake_one(&ep->event, ...)` to wake any
blocked receiver.  It also calls `poll_notify(ep->poll_struct, POLL_EV_IN,
ep->header.id)` to signal any registered select sets.

`ipc_endpoint_t` contains an embedded `sched_event_t event` and a pointer
`poll_struct_t *poll_struct`.

#### Single-Registration Invariant

A thread's `event_node` is in at most one `wait_list` at any time.
`sched_event_wait` removes the thread from a previous list before adding it to the
new one.

---

### Thread Lifecycle Transitions

```
UNUSED ──claim──▶ NEW ──spawn──▶ READY ──dispatch──▶ RUNNING ──yield/block──▶ READY/BLOCKED
                                                        │
                                                    exit/kill
                                                        │
                                                        ▼
                                                     ZOMBIE ──join/auto-reap──▶ UNUSED
```

#### Exit (`PROCESS_RUN_EXITED` / `PROCESS_RUN_THREAD_EXITED`)

**Thread-only exit** (`PROCESS_RUN_THREAD_EXITED`, `process_retire_thread`):
- Store exit status and move the thread to `ZOMBIE`, under `g_thread_join_lock`.
- Wake the thread recorded in `join_waiter_tid`, if any.
- Decrement `proc->live_thread_count`.
- If other threads remain: enqueue the next ready thread in the same process, if any.
- If last live thread: the process exits as below.

**Process exit** (`process_mark_exited`, from `PROCESS_RUN_EXITED` or a kill):
- Record the exit status and reason, and panic if the process is `critical`.
- `proc->exiting = 1`, then the process moves to `ZOMBIE`.
- All member threads are moved to `ZOMBIE`.
- `process_wake_waiters` wakes every thread whose `wait_target_pid` is this process.
- The slot is reaped (ZOMBIE → REAPING → DEAD) by the waiting parent, the process
  manager, or auto-reap.  A reap is refused while any CPU still holds a dispatch of one
  of the threads; `reap_requested` makes that dispatch retry it.

**Detached threads** (`thread.detached = 1`):
- Join attempts return `WASMOS_ERR_THREAD_JOIN_FAILED`.
- On exit: thread slot is auto-reaped instead of held as zombie.

#### Join (`process_thread_join`)

- Returns 0 when the exit status was collected, a positive value when the caller was
  parked and must yield and call again, and a negative code on error.
- Self-join: `WASMOS_INVAL`.
- Unknown or already collected target: `WASMOS_ERR_THREAD_NOT_FOUND`; a target in another
  process: `WASMOS_ERR_THREAD_NOT_OWNER`.
- Already-detached target: `WASMOS_ERR_THREAD_JOIN_FAILED`.
- One joiner per thread, recorded in `join_waiter_tid`; a second gets
  `WASMOS_ERR_THREAD_BUSY`.
- If target already zombie: returns immediately with stored `exit_status`.
- Otherwise the caller is marked BLOCKED with reason `THREAD_BLOCK_WAIT_THREAD`.  The
  test of the target's state and the registration are one step under
  `g_thread_join_lock`, so an exit cannot fall between them.

#### Detach (`process_thread_detach`)

- Sets `thread.detached = 1`.
- If another thread is already joining the target: `WASMOS_ERR_THREAD_BUSY`.
- If thread already zombie: auto-reap is triggered immediately.

#### Process Kill (`process_kill(pid, exit_status)`)

- Calls `process_kill_for` with the current process as requester and reason
  `PROC_EXIT_REASON_KILLED`.  Only the parent, or the kernel (requester 0), may kill;
  a self-kill and an unknown pid return -1, and an existing zombie returns 0.
- Runs the process exit above on the target, which wakes its waiters.
- `auto_reap = 1` processes are reaped once nothing waits on them.

---

### Context Switch

Source: `context_switch.S`, `src/kernel/process.c`

`context_switch_high(from_ctx, to_ctx)` calls the assembly `context_switch`:
1. Save all GPRs + rsp/rip/rflags/cs/ss into `from_ctx`.
2. Load GPRs + rsp/rip from `to_ctx`.
3. Switch the address-space root to `to_ctx.root_table`: CR3 unconditionally on
   x86_64, TTBR0 on aarch64 if it differs from the current value.
4. Return to `to_ctx.rip`.

The steps are x86_64's (`arch/x86_64/context_switch.S`); aarch64's
`context_switch.S` saves and restores the general registers and the
callee-saved FP registers (`d8`-`d15`) and resumes every context through `ERET`.
Resuming a user-mode context also loads its whole FP/SIMD register file
(`fp_state`, "FP/SIMD state" above) on both architectures. The syscall handler copies the full trap
frame into `current_thread->ctx` before any blocking path so resumed threads
continue at the correct post-syscall instruction.

---

### WASM Runtime Thread Mapping

Source: `src/kernel/warp_driver.cpp`, `src/kernel/warp/shim.cpp`

A WASM process runs its guest on its main thread.  The process owns one
`wasm_driver_t`, which holds one runtime instance; no host call creates a further
guest thread.

- **WARP**: `wasm_driver_t.wasm_module` is one `vb::WasmModule`.  Guest code runs in
  ring 3 on the process's own page tables and is timer-preemptible.  The state of a
  ring-3 call (`warp_r3_*`) and the C++ exception checkpoint live in `thread_t`, so a
  call that blocks in a host call can resume on another CPU.  The module allocator
  charges each block to the pid bound to the CPU (`heap_bound_pid`, set by
  `warp_runtime_enter`), keyed by PID, not TID.

`in_hostcall` is set only while a blocking IPC receive host call is in progress;
the preemption path skips a process with this flag set.

---

### Process Statistics (`ps` output)

Source: `src/kernel/include/process.h` (`process_stats_t`)

| Field                       | Meaning                                                        |
|-----------------------------|----------------------------------------------------------------|
| `state`                     | Derived from the threads: RUNNING if one is dispatched, READY if one is runnable, else BLOCKED |
| `block_reason`              | `process_block_reason_t`; when BLOCKED: IPC, wait/join, or event wait (receive, select, futex, sleep) |
| `runtime_tag`               | Subsystem the process belongs to ("KERNEL", "WARP", a broker's "WSCRIPT", ...); not NUL-terminated |
| `host_tag`                  | Execution environment that runs it ("KERNEL", "WARP", "NATIVE", ...); equals `runtime_tag` unless a broker realised the process; not NUL-terminated; not in the guest `proc_info_stats` record |
| `thread_count`              | Threads created, minus those joined or reaped                  |
| `live_thread_count`         | Non-zombie threads                                             |
| `current_tid`               | TID running on the reporting CPU, else 0                       |
| `context_id`                | MM context ID                                                  |
| `cpu_ticks`                 | Cumulative ticks from all threads                              |
| `linmem_bytes`              | Committed guest linear memory (`wasm_runtime_mem_usage`)       |
| `thread_kstack_total_bytes` | Main stack plus every thread kernel stack                      |
| `runtime_bytes`             | Runtime allocations for the pid, package image, native image   |
| `mem_total_bytes`           | `linmem_bytes + thread_kstack_total_bytes + runtime_bytes`     |
| `last_cpu`                  | CPU the main thread last ran on; 0 if it is gone               |
| `ring`                      | 3 once a thread was set up for CPL 3 / EL0 (`process_t.user_mode`), else 0 |

---

### Threading Test Markers

Threading correctness is validated by selftests that run automatically at boot.
Markers emitted to the serial log:

| Marker                                      | Condition                                         |
|---------------------------------------------|---------------------------------------------------|
| `[test] preempt ok`                         | First quantum expiry sets the resched flag        |
| `[test] sched progress ok`                  | Scheduler completes 256 dispatches                |
| `[test] threading internal worker ok`       | Two kernel workers run to completion              |
| `[test] threading ipc stress ok`            | Multi-thread IPC stress (32 exchanges) completes  |
| `[test] threading wait kill wake ok`        | Blocked waiter wakes correctly on target kill     |
| `[test] threading join wake order ok`       | Join waiter wakes after delayed target exit       |

---

### Structural Invariants

1. **Thread slot is never scheduled after reclamation.** `THREAD_STATE_UNUSED`
   slots are never enqueued.  Reclamation (`thread_reap`) clears `tid`, sets
   state to `UNUSED`.  Before the slot goes back to the allocator,
   `thread_reset_slot` (`thread.c`) unlinks it from any run queue still holding
   it (`cpu_sched_remove_thread`) and drops an owed enqueue
   (`sched_drop_owed_enqueue`): the next spawn's `sched_thread_init` self-links
   `sched_node`, and a node still linked in the old queue then has two owners,
   the band's counter underflows and its ready bit never clears.  The reset
   leaves `sched_node` in the canonical detached form (`list_head_init`),
   because `list_head_empty` reports a zero-filled node (`next == NULL`) as
   LINKED; a slot that is really queued has `on_rq = 1` and a non-NULL `rq`.

2. **Process slot is reclaimed only after all threads are zombie.**
   Process exit moves every member thread to ZOMBIE, and `process_reap_claim` refuses
   while a CPU still holds a dispatch of one of them.

3. **Capability checks are process-context-bound.** Thread identity does not
   grant additional capabilities.  `capability_has(context_id, kind)` uses the
   shared process `context_id`.

4. **Endpoint ownership is by context_id, not TID.** A thread can only receive from
   endpoints its process owns, and the `source` of a message it sends must be one of
   them; the destination may belong to any context.  IPC wake targets a specific thread via
   `sched_event_wake_one` but the endpoint remains owned by the process.

5. **Context canaries are checked before every dispatch.** `ctx_canary_pre` and
   `ctx_canary_post` are adjacent fields after `name`, not next to `ctx`, so they detect
   corruption of that part of the thread slot; the dispatcher also range-checks the saved
   resume address and kernel sp.  A mismatch is a `kpanic` (no silent bad dispatch).
   Kernel workers are exempt.

6. **The kernel entry stack is updated on every dispatch.**
   `cpu_set_kernel_stack(top - 16u)` is called in `process_schedule_once_impl`
   before `context_switch_high`, with `top` the thread's own `kstack_top`, or
   the process `stack_top` for a main thread (which has no kstack of its own).
   Ring3 interrupts and syscalls always land on the current thread's kernel
   stack, so a thread blocked in a syscall keeps its frame while a sibling
   enters the kernel. Inside a WARP ring-3 call `top` is
   `thread_t.warp_r3_entry_sp`. Everything below the entry stack is dead while
   the thread runs in user mode, and it is the only stack the kernel uses on
   that thread's behalf then: a user-mode context is resumed with it as its
   kernel sp, and a ring-3 preemption runs `process_preempt_trampoline` on it.

7. **`blocking_transition` guards against lost wakes.** When a thread sets
   `blocking_transition = 1` and begins saving its context, a concurrent
   `sched_wake_thread` publishes `wake_pending` and leaves the enqueue to the
   dispatcher, which performs it once the context is saved.  This prevents the thread from being scheduled before its context
   save is complete.

8. **`event_node` is in at most one wait_list.** Before adding a thread to a new
   event's wait_list, its current membership is always removed first.  This
   prevents list corruption on successive blocking calls.
