#ifndef WASMOS_THREAD_H
#define WASMOS_THREAD_H

#include <stdint.h>
#include "process.h"

#include "sched_list.h"
#include "sched_event.h"
#ifdef WASMOS_WASM_RUNTIME_WARP
#include "warp_exception.h"
#endif

/* States of thread_t::dispatch_ref; see its declaration for the protocol. */
#define THREAD_SLOT_FREE 0u
#define THREAD_SLOT_DISPATCH 1u
#define THREAD_SLOT_FROZEN 2u
/* Bytes of thread_t::name_storage, NUL included. A longer name is refused
 * (the spawn fails) rather than truncated. */
#define THREAD_NAME_MAX 64

/* Thread lifecycle. Legal edges, enforced by thread_transit and thread_set_state:
 *
 *   UNUSED -> NEW -> READY|BLOCKED
 *   READY|RUNNING|BLOCKED -> each other, or -> ZOMBIE
 *   ZOMBIE -> UNUSED   (the reaper only)
 *
 * ZOMBIE is monotonic, which is what makes "all of this process's threads are
 * zombie" a stable observation for the reap gate. thread_reset_slot is the one
 * writer that bypasses the table, and the only path that may reach UNUSED from
 * NEW (spawn abort) as well as from ZOMBIE. */
typedef enum {
    THREAD_STATE_UNUSED = 0, /* DEAD/free: slot reclaimable; zero-initialised = free. */
    THREAD_STATE_READY,      /* runnable; may or may not currently be on a run queue */
    THREAD_STATE_RUNNING,    /* dispatched on some CPU */
    THREAD_STATE_BLOCKED,    /* parked: on an event wait list, or spawned parked */
    THREAD_STATE_ZOMBIE,     /* exited, exit_status valid, awaiting reap */
    THREAD_STATE_NEW, /* claimed + initialising; never schedulable; sole source of ->READY/->BLOCKED
                       */
} thread_state_t;

typedef enum {
    THREAD_BLOCK_NONE = 0,
    THREAD_BLOCK_IPC,
    THREAD_BLOCK_WAIT_PROCESS, /* in process_wait; wait_target_pid names the child */
    THREAD_BLOCK_WAIT_THREAD,  /* in process_thread_join */
    THREAD_BLOCK_EVENT,        /* blocked on a sched_event_t wait */
} thread_block_reason_t;

/* One slot of the global thread table. Most fields are written by whichever CPU
 * currently owns the thread (its dispatcher, or the spawn path before the
 * thread is published) and read without a lock; the exceptions are called out
 * individually below. thread_get / thread_owner_tid_at take the table lock but
 * return a raw pointer, so a slot can in principle be reaped between the lookup
 * and the caller's use -- callers rely on holding a reason to believe the
 * thread is alive, exactly as with process_t. */
typedef struct thread {
    uint32_t tid;       /* 0 in a free slot; monotonic, not reused within a boot */
    uint32_t owner_pid; /* owning process; the address space is the process's */
    /* Written with a CAS by thread_transit, and under the table lock by
     * thread_set_state / thread_wake_if_blocked. Both reject illegal edges. */
    thread_state_t state;
    thread_block_reason_t block_reason; /* meaningful in THREAD_STATE_BLOCKED */
    /* Kernel worker: runs its own worker_entry on its own stack rather than the
     * process entry point, skips the process runtime_lock, and is exempt from
     * the saved-context validation the dispatcher applies to other threads. */
    uint8_t is_kernel_worker;
    uint8_t blocking_transition; /* RUNNING→BLOCKED in-progress (atomic) */
    uint8_t wake_pending;        /* waker's half of the wake/block Dekker (atomic) */
    /* This thread's own kernel stack, as physmap VAs: [kstack_base,
     * kstack_top) usable, one unmapped guard page either side.
     * kstack_alloc_base_phys is the physical base of the whole allocation and
     * is what the reaper frees; kstack_pages counts usable pages only. Zero for
     * a main thread, which runs on the process's stack instead. */
    uintptr_t kstack_base;
    uintptr_t kstack_top;
    uintptr_t kstack_alloc_base_phys;
    uint32_t kstack_pages;
    uintptr_t worker_entry; /* process_thread_worker_entry_t; kernel workers only */
    void* worker_arg;       /* borrowed; passed through unchanged */
    /* Round-robin quantum. ticks_remaining is decremented by the timer tick on
     * the running CPU and reloaded from time_slice_ticks at dispatch; a zero
     * time_slice_ticks at dispatch is a scheduler invariant failure and panics.
     * ticks_total is the lifetime tick count `ps` reports. */
    uint32_t time_slice_ticks;
    uint32_t ticks_remaining;
    uint64_t ticks_total;
    /* Dispatches of THIS thread, one per context_switch into it.  ticks_total
     * cannot serve as a progress signal in its place: it only advances when a
     * timer interrupt lands on the thread, so an event-driven service that runs
     * briefly and often stays at 0 for its whole life.  This moves every time
     * the thread runs, which is what makes "did it run between two snapshots?"
     * answerable -- the question a wedged machine turns on. */
    uint64_t dispatch_count;
    /* The context the scheduler actually saves and restores for this thread.
     * arch_context_is_user(&ctx) decides kernel- versus user-mode resume. */
    process_context_t ctx;
    uint32_t wait_target_pid; /* child pid, while blocked in process_wait */
    uint32_t join_waiter_tid; /* tid joining this thread; 0 = none, so a second joiner
                               * can be refused with WASMOS_ERR_THREAD_BUSY */
    uint8_t detached;         /* unjoinable; reaped automatically on exit */
    /* 1 once a ZOMBIE's exit has been taken -- by its joiner, by a detach, or by
     * its own exit when detached -- and its thread_count share given back. The
     * slot may still await release (process_release_collected). join_waiter_tid,
     * detached and collected are accessed under process.c's g_thread_join_lock. */
    uint8_t collected;
    int32_t exit_status; /* valid from ZOMBIE onward */
    /* Saved per-CPU wasm3 heap binding, carried across a block so a thread that
     * resumes on a DIFFERENT CPU does not inherit that CPU's stale binding. */
    uint32_t wasm3_heap_bound_pid;
    /* The wasm3 trap checkpoint of the m3_Call this thread is in (NULL outside
     * one) and how many host calls it is inside of (wasm3_trap.h). Thread
     * state, because a host call can park and resume on another CPU. */
    struct wasm3_trap_ckpt* wasm3_trap_ckpt;
    uint32_t wasm3_hostcall_depth;
#ifdef WASMOS_WASM_RUNTIME_WARP
    /* Per-thread WARP ring-3 call state.  A ring-3 export call can block in a
     * hostcall (e.g. blocking IPC), yield, and later resume/migrate to a
     * different CPU, so this state must travel with the thread rather than live
     * in cpu_local.  Set just before the ring-3 IRET and consumed by the
     * WARP_RETURN syscall handler via warp_longjmp. */
    uint64_t warp_r3_old_cr3;    /* CR3 to restore when the ring-3 call returns */
    uint8_t warp_r3_active;      /* 1 while a ring-3 call is in progress */
    warp_jmp_buf_t warp_r3_jbuf; /* warp_setjmp checkpoint for WARP_RETURN */
    /* Kernel stack pointer at the ring-3 entry, 0 outside a ring-3 call.  The
     * kernel frames that made the call (the jump buffer's frame and its callers)
     * live above it on this thread's stack, so a trap, host call or interrupt
     * out of ring 3 must land below it.  The dispatch publishes it as the
     * CPU's kernel entry stack in place of the stack top; the stack top would
     * put the trap frame and the host-call handler's frames over the live ones
     * once their depth exceeds the red zone. */
    uintptr_t warp_r3_entry_sp;
    /* This thread's C++ exception checkpoint (warp_exception.h).  A ring-0 WARP
     * call runs with preemption enabled and can block in a host call, so the
     * checkpoint armed before it must stay with the thread across a switch and a
     * migration, like the ring-3 state above. */
    warp_exception_checkpoint_t warp_exc_ckpt;
#endif
    char name_storage[THREAD_NAME_MAX];
    const char* name; /* points into name_storage, or NULL in a free slot */
    /* Per-thread context canaries (moved from process_t).  Both must equal
     * PROCESS_CTX_CANARY_VALUE; the dispatcher and the preemption path check
     * them around ctx and panic on a mismatch rather than resuming. */
    uint64_t ctx_canary_pre;
    uint64_t ctx_canary_post;
    /* Scheduler priority and CPU placement. */
    uint8_t sched_prio;          /* SCHED_PRIO_* */
    uint8_t sched_sticky;        /* 1 if its last run ended in a yield;
                                  * work stealing leaves it on its home CPU for
                                  * SCHED_STICKY_HOLD_TICKS after it was queued,
                                  * so idle CPUs do not thrash re-running a
                                  * poller. Cleared on dispatch. */
    uint32_t cpu_affinity;       /* allowed CPU bitmask; ~0u = any */
    uint32_t last_cpu;           /* CPU where thread last ran */
    uint64_t sched_timeout_tick; /* deadline tick for a timed wait; 0 = none */
    /* Run-queue membership.  on_rq is the single atomic fact "this thread's
     * sched_node is linked into some ready_list", claimed by an exchange BEFORE
     * any queue lock is taken and released only AFTER the unlink completes under
     * the owning queue's lock.  Because per-CPU queues have per-CPU locks,
     * inferring membership from "is sched_node self-linked?" would read the
     * node under a *different* lock than the one protecting it; the claim
     * removes that cross-lock read.
     * rq names the owning queue so the reap path can unlink without knowing
     * which CPU last enqueued the thread.  Valid only while on_rq is 1. */
    uint8_t on_rq;
    /* Diagnostic breadcrumb: the return address of whoever last moved this thread
     * to READY, recorded by the three primitives that write the state
     * (thread_set_state, thread_transit, thread_wake_if_blocked) and scrubbed when
     * the slot is recycled.
     *
     * It answers the one question a stranded-READY thread cannot otherwise answer:
     * who made it runnable and then did not enqueue it. Every other field in a
     * stall dump describes the aftermath.
     *
     * Written cross-CPU with a relaxed atomic and read only by the dump; not
     * load-bearing, nothing schedules on it. */
    uint64_t ready_by;
    /* Run-queue forensics for a strand, and the only fields that separate its
     * two possible histories.  A thread found READY, on no run queue and owed
     * nothing was either LINKED and then unlinked by a picker whose caller
     * dropped it, or never linked because an enqueue attempt was skipped;
     * rq_enq_result says which, rq_unlink_site says who took it off a queue, and
     * rq_link_count says whether it was ever on one at all.  Values are
     * sched_enq_result_t / sched_unlink_site_t.
     *
     * rq_enq_by is the call site of that last enqueue attempt, carried in through
     * cpu_sched_enqueue_from, so for anything routed through
     * sched_enqueue_thread_from it names the caller that wanted the enqueue
     * rather than the funnel it passed through.
     *
     * rq_link_count is 32 bits and wraps only past four billion links, which no
     * boot approaches -- width chosen for that reason, because 0 is the one value
     * the dump draws a conclusion from and a wrapped counter would report it for a
     * thread that has been linked all along.
     *
     * Diagnostic only, like ready_by: written with relaxed atomics from whichever
     * CPU acts, read only by the stall dump, and scrubbed when the slot is
     * recycled.  Nothing schedules on them. */
    uint8_t rq_enq_result;
    uint8_t rq_unlink_site;
    uint32_t rq_link_count;
    uint64_t rq_enq_by;
    /* An enqueue this thread is OWED.  cpu_sched_enqueue refuses to link a
     * thread that some CPU still names as current -- it is executing, and
     * linking it would let a second CPU dispatch it -- so it records the debt
     * here instead.  A claim, not a flag: whoever exchanges it to zero performs
     * the enqueue, exactly like wake_pending, so the enqueuing CPU and the
     * holding CPU cannot both do it and cannot both skip it.  Marking the thread
     * READY was the whole hand-off before, and a mark is not a message: a holder
     * that had already run its check never saw it, and the thread stayed
     * runnable on no run queue forever. */
    uint8_t enqueue_owed;
    /* Single-owner claim on the SLOT, contested by CAS between the dispatcher and
     * whoever frees it. Three states:
     *
     *   THREAD_SLOT_FREE       (0) nobody owns the slot
     *   THREAD_SLOT_DISPATCH   (1) a CPU is dispatching this thread
     *   THREAD_SLOT_FROZEN     (2) thread_reset_slot is tearing it down
     *
     * Both sides CAS from FREE, so exactly one wins and the loser backs off:
     * process_schedule_once_impl gives up the dispatch (SCHED_R_STALE) and
     * thread_reset_slot refuses the free. A plain "test then act" cannot do this
     * -- the dispatcher takes its claim after cpu_sched_pick_next has dropped the
     * queue lock, and the reaper holds only the thread-table lock, so the two
     * share no mutual exclusion and only a CAS on one word orders them.
     *
     * This is a claim on the SLOT, not a thread state, and that distinction is
     * the point: a dispatch reads kstack_top, time_slice_ticks and worker_entry
     * after dropping the queue lock, and holds `proc` across the result handling
     * too, while the thread's STATE legitimately changes several times in that
     * window (READY -> RUNNING -> ZOMBIE for a thread that exits). No state is
     * true across it; the claim is. */
    uint32_t dispatch_ref;
    struct cpu_sched_s* rq;
    /* The band this thread was actually LINKED into, recorded at enqueue under
     * the queue lock.  Unlink accounting must use this rather than sched_prio:
     * a priority change while queued would otherwise drain a band the node was
     * never in, leaking the real band's counter and leaving its ready bit set
     * over an empty list -- a bit cpu_sched_highest_prio then selects forever.
     * Valid only while on_rq is 1. */
    uint8_t rq_prio;
    /* timer_ticks() when this thread was linked into rq, recorded at enqueue
     * under the queue lock; work stealing measures a sticky thread's hold from
     * it. Valid only while on_rq is 1. */
    uint64_t rq_enqueue_tick;
    /* Intrusive linkage for scheduler lists. */
    list_head_t sched_node; /* linkage in cpu_sched_t.ready_list */
    list_head_t event_node; /* linkage in sched_event_t.wait_list */
    /* Event blocking state.  wait_event is written with release/acquire atomics
     * because sched_timeout_fire loads it WITHOUT any event lock in order to
     * learn which lock to take, then re-validates under it. Cleared under the
     * event's lock by whichever waker detaches the thread. */
    sched_event_t* wait_event; /* event this thread is blocked on */
    uint32_t pend_state;       /* SCHED_PEND_* set by waker */
    uint64_t pend_data;        /* value from waker (futex retcode, etc.) */
    /* Waiters block here until this thread exits. join_waiter_tid above still
     * records WHO is joining, so that a second joiner can be refused. */
    sched_event_t join_event;
    /* The event sched_sleep_ms parks this thread on. Private to the thread:
     * nothing wakes it, so a sleep ends only at its deadline. */
    sched_event_t sleep_event;
} thread_t;

/* Wake/block Dekker.  A waker on one CPU and the blocked-yield completion path
 * (PROCESS_RUN_BLOCKED in process_schedule_once_impl) can race around the same
 * thread; exactly one of them must enqueue it.  Both sides publish their own
 * flag BEFORE reading the other's, and both use seq_cst — which also supplies
 * the StoreLoad barrier that x86 does not give for free.  That makes "waker
 * sees blocking_transition set" and "completion sees wake_pending clear"
 * mutually exclusive, so the wake can never be dropped.  wake_pending is a
 * claim token: whoever swaps it to 0 owns the enqueue, so it also cannot be
 * done twice.
 *
 * Use these instead of open-coding the handshake — a site that reads the other
 * side's flag without publishing first strands the thread READY on no run
 * queue, and every CPU then idles forever with runnable work outstanding.
 *
 * sched_wake_claim_enqueue is the WAKER's half: returns 1 if this caller now
 * owns the enqueue and must perform it, 0 if the blocking thread's own
 * completion path will. sched_block_complete_claim is the completion half, run
 * once the context has been saved: returns 1 if a waker deferred an enqueue to
 * it, 0 if there is nothing pending. Neither blocks and neither touches
 * ->state; the caller does that. */
static inline int sched_wake_claim_enqueue(thread_t* t) {
    __atomic_store_n(&t->wake_pending, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&t->blocking_transition, __ATOMIC_SEQ_CST)) {
        return 0; /* completion path will consume the token and enqueue */
    }
    return __atomic_exchange_n(&t->wake_pending, 0, __ATOMIC_SEQ_CST) ? 1 : 0;
}

static inline int sched_block_complete_claim(thread_t* t) {
    __atomic_store_n(&t->blocking_transition, 0, __ATOMIC_SEQ_CST);
    return __atomic_exchange_n(&t->wake_pending, 0, __ATOMIC_SEQ_CST) ? 1 : 0;
}

/* Reset the whole thread table to free slots. BSP only, once, from
 * process_init, before any other thread exists -- it is the one caller that
 * does not hold the table lock. */
void thread_init(void);
/* thread_spawn_in_owner with initial_state == THREAD_STATE_READY. */
int thread_spawn_main(uint32_t owner_pid, const char* name, uint32_t* out_tid);
/*
 * Claim and initialise a thread slot for owner_pid, publishing it in
 * initial_state (READY or BLOCKED) once fully built. Returns 0 with *out_tid
 * set, WASMOS_ERR_PROCESS_THREAD_TABLE_FULL for an exhausted table, or -1 for
 * owner_pid 0, a NULL out_tid, or a name longer than THREAD_NAME_MAX-1.
 *
 * The slot carries NO stack and NO scheduler state: the caller must allocate a
 * kernel stack and call sched_thread_init before the thread is enqueued. Spawn
 * BLOCKED whenever that setup follows, because a READY thread is a legal wake
 * target on every CPU and an enqueue landing before sched_thread_init corrupts
 * the run queue. Takes the thread-table lock; does not block.
 */
int thread_spawn_in_owner(uint32_t owner_pid, const char* name, thread_state_t initial_state,
                          thread_block_reason_t initial_reason, uint32_t* out_tid);
/* Look up by tid under the table lock, or NULL for tid 0, an unknown tid, or a
 * free slot. The pointer is returned without the lock, so it is valid only
 * while the caller has reason to believe the thread is alive. */
thread_t* thread_get(uint32_t tid);
/* Return the thread table slot at `index`, or NULL past the table's current
 * size: a table-wide scan (e.g. the scheduler timeout sweep) runs from 0 to the
 * first NULL. Lock-free; a slot is returned whatever its state, so a caller
 * filters on its fields. The table grows while a scan runs, so a scan may miss
 * a slot added behind it, never return a bad one. */
thread_t* thread_table_at(uint32_t index);
/* First live thread in table order belonging to owner_pid, or NULL. That is the
 * lowest-indexed slot, which is the main thread only while the process has not
 * reused a lower slot for a worker -- use process_t::main_tid where the main
 * thread specifically is meant. */
thread_t* thread_find_main_for_pid(uint32_t owner_pid);
/* Enumerate owner_pid's live threads by dense index, 0 upward, until -1.
 * Returns 0 with *out_tid set, or -1 for owner_pid 0, a NULL out_tid, or an
 * index past the end. Takes the table lock per call, so the set can change
 * between calls; every caller in-tree tolerates that. */
int thread_owner_tid_at(uint32_t owner_pid, uint32_t index, uint32_t* out_tid);
/* Tombstone every thread of owner_pid: record exit_status and drive each to
 * ZOMBIE through the state machine (idempotent for threads already there).
 * Does not free stacks or slots -- thread_reap_owner does that. */
void thread_mark_owner_exited(uint32_t owner_pid, int32_t exit_status);
/* Free every thread slot of owner_pid, unlinking each from whatever run queue
 * still holds it first. Called from the process reap path, which owns the
 * process slot exclusively. Lock order: takes the thread-table lock and, inside
 * it, the owning run queue's lock (via cpu_sched_remove_thread) -- so never
 * call it while holding a cpu_sched_t lock. */
/* Releases every slot owned by `owner_pid`. Returns the number it could NOT
 * release because a CPU still held that slot's dispatch claim; 0 is the normal
 * answer. Retries internally -- a refusal is short-lived by construction -- so a
 * non-zero return means something is holding a claim far longer than a dispatch
 * does, which is worth reporting rather than looping on. */
uint32_t thread_reap_owner(uint32_t owner_pid);
/* Non-zero if any slot owned by `owner_pid` is claimed for dispatch or RUNNING.
 * One locked pass: the ordinal accessors drop the table lock between calls, so a
 * caller walking by index can have entries shift under it and miss the very
 * thread it is checking for. */
uint8_t thread_owner_has_active_dispatch(uint32_t owner_pid);
/* Set state and block_reason under the thread-table lock. Illegal edges per the
 * thread state machine -- notably any attempt to leave ZOMBIE, which would
 * resurrect a thread the reaper is tearing down -- are silently dropped, as is
 * an unknown tid, so the caller learns nothing about what happened. Use
 * thread_transit instead wherever the outcome decides a run-queue side effect. */
void thread_set_state(uint32_t tid, thread_state_t state, thread_block_reason_t reason);

/* Attempt an atomic (CAS) transition `from`->`to`, taking no lock. Returns 1 iff
 * the state was exactly `from` and is now `to`; 0 if another CPU changed it
 * first or the edge is illegal per the thread state machine. Writes only
 * ->state: callers set block_reason and perform run-queue side effects
 * themselves, and only on success. */
int thread_transit(thread_t* t, thread_state_t from, thread_state_t to);

/* Atomically move a thread BLOCKED->READY under the table lock. Returns 1 when
 * the state changed, 0 if the thread was not BLOCKED or not found. Does NOT
 * enqueue: the caller must do that when this returns 1. */
int thread_wake_if_blocked(uint32_t tid);
/* Record an exit status under the table lock without changing state. An
 * unknown tid is silently ignored. */
void thread_set_exit_status(uint32_t tid, int32_t exit_status);
/* Free one thread slot: unlinks it from any run queue, then resets it to
 * UNUSED. No state check -- it will reset a thread in ANY state, so callers
 * must already know the thread is finished (a zombie, or a spawn being aborted
 * before publication). Silently ignores an unknown tid. Same lock order as
 * thread_reap_owner: table lock, then the run queue's. */
/* Releases one slot. Returns 1 when the slot is free (including when it was
 * already gone), 0 when a CPU holds its dispatch claim and the caller must retry
 * rather than account it as reaped. */
int thread_reap(uint32_t tid);
/* Publish the calling CPU's current thread (tid 0 clears it). Resolves the tid
 * through the table, so an unknown tid leaves current_thread NULL. */
void thread_set_current(uint32_t tid);
/* tid of the thread running on the calling CPU, or 0 in scheduler context. */
uint32_t thread_current_tid(void);

#endif
