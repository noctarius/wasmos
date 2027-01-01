/* test_process_lifecycle.c — process.c's lifecycle state machine, driven from
 * real threads.
 *
 * Regression: 2026-08-22-set-ready-on-exiting-owner -- a worker thread exiting
 * while its own process was concurrently being killed panicked the kernel
 * ("set_ready zombie"). process_schedule_once_impl's PROCESS_RUN_THREAD_EXITED
 * branch decrements live_thread_count, finds a surviving sibling and makes it
 * READY; nothing between that decision and process_set_ready excludes another
 * CPU marking the process exited, so the guard inside process_set_ready fired
 * on a legitimate interleaving and took the machine down. The window is a few
 * instructions wide, so it presented as an unreproducible ~1-in-N CI boot
 * failure in the boot selftests and could not be reproduced under
 * single-threaded TCG at all (40 clean local boots).
 *
 * Why this suite and not test_sched_concurrency.c: that suite has the same
 * pthread-as-CPU harness but links only sched_thread.c and STUBS the process
 * layer (process_set_need_resched, thread_transit, thread_table_at). The
 * lifecycle state machine it stubs away is exactly what panicked, so it could
 * never have caught this. This suite links the real process.c, which is what
 * WASMOS_PROCESS_TEST_SEAMS exists for: it replaces process.c's six inline-asm
 * sites -- two stack switches, sti, the higher-half self-relocation probe and
 * the scheduler-context register capture -- none of which a lifecycle question
 * depends on.
 *
 * WASMOS_HOST_TEST_SMP routes cpu_local() through a _Thread_local, so a pthread
 * genuinely IS a CPU: it has its own cpu_local, its own run queue, and it
 * contends for the same locks and atomics the kernel does.
 *
 * The suite is in two layers, and the division is deliberate.
 *
 * The CONTRACT cases drive process.c's two lifecycle transitions directly, via
 * the WASMOS_PROCESS_TEST_SEAMS entries in process.h, and cannot miss. They own
 * the per-branch coverage: each transition's refusal under an exiting owner, the
 * promotion of a BLOCKED target and the clearing of its block_reason, the
 * inertness of a requeue aimed at a READY one, and the rule that a promotion
 * never overwrites a live dispatch claim. They are single-threaded: the
 * interleavings these transitions absorb are stated as a starting state rather
 * than raced for, because every production caller filters its target's state
 * first and the windows are a few instructions wide -- unreachable from outside
 * process.c on a host, and NOT what makes the transitions safe.
 *
 * The SOAK proves the real interleaving is survived end to end. Both halves of
 * the transition pair are counted (SCHED_DEBUG_SET_READY_EXITING,
 * SCHED_DEBUG_SET_RUNNING_EXITING) and it asserts their SUM is non-zero, so a run
 * that never reached the window fails rather than passing vacuously -- the
 * failure mode a race test normally has.
 *
 * The sum, and not each half, because of how narrow one of them is. set_running
 * (the dispatch half) is hit hundreds of times per run at every width: once an
 * owner is exiting, every attempt to dispatch one of its threads lands there.
 * set_ready (the requeue half, the one the CI panic named) is hit 0-7 times per
 * 300 rounds, because process_mark_exited publishes `exiting` four statements
 * before it marks the owner's threads (the store to ->exiting, then
 * block_reason, wait_target_pid and the force-transit to ZOMBIE, then
 * thread_mark_owner_exited), and a requeue arriving after that finds no READY
 * sibling and parks instead. Landing in that sub-window -- what process.h
 * describes as "1 slightly ahead of ->state" -- is luck, and structurally so: the
 * retiring worker below observes `exiting` at the window's FIRST statement and
 * then has to travel all the way back through the dispatch return before the
 * killer reaches its fourth. Aiming the two more tightly cannot change that, and
 * widening the window itself would mean a behavioural hook inside a hot path.
 * The per-branch claim therefore rests on the contract case above; the soak's job
 * is the race, and the printout reports both counters so a reader can see which
 * half a given run explored.
 *
 * Either half was a kpanic before the fix, so the suite is red-to-green on the
 * family: with the guards restored it aborts with "set_running zombie" at every
 * width (verified at 2 and 4 CPUs, exit 134).
 *
 * The assertions themselves are deterministic throughout: they must hold after
 * ANY interleaving. Only which interleavings get explored varies.
 */

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "memory.h"
#include "native_driver.h"
#include "physmap.h"
#include "process.h"
#include "thread.h"
#include "sched.h"
#include "cpu_local.h"
#include "frame_violation.h"
#include "stubs_process_platform.h"
#include "wasmos_status.h"

/* ktable.c test seam (WASMOS_KTABLE_TEST_SEAMS): while set, a table cannot grow. */
extern uint32_t g_ktable_test_fail_alloc;

/* ------------------------------------------------------------------ harness */

/* The CPU table the linked scheduler and process layer see. cpu_local() is the
 * WASMOS_HOST_TEST_SMP arm in cpu_local.h, reading g_host_cpu_local -- a
 * _Thread_local pointer into g_cpus[]. A pthread picks which CPU it is by
 * calling be_cpu() once; every kernel call it makes afterwards runs on that
 * CPU. A worker that never calls be_cpu() leaves the pointer NULL and the first
 * cpu_local() dereference faults. */
cpu_local_t g_cpus[WASMOS_MAX_CPUS];
uint32_t g_cpu_count = 4;
_Thread_local cpu_local_t* g_host_cpu_local;

/* CPU count is a build parameter so the gate can run the same race at several
 * widths, exactly as test_sched_concurrency.c does. It is not cosmetic here
 * either: every CPU but one runs a scheduler loop, which is what the kernel
 * does, so widening it adds dispatchers that can retire a thread of the SAME
 * process concurrently -- the shape the CI capture had, where the panic landed
 * on CPU 0 while CPU 3 was spawning workers. More CPUs than host cores is a
 * feature: the preemption that causes explores interleavings a 1:1 mapping
 * never reaches. */
#ifndef WASMOS_TEST_NCPU
#define WASMOS_TEST_NCPU 4
#endif
#if WASMOS_TEST_NCPU > WASMOS_MAX_CPUS
#error "WASMOS_TEST_NCPU exceeds WASMOS_MAX_CPUS"
#endif
#if WASMOS_TEST_NCPU < 2
#error "the race needs at least one dispatcher and one killer"
#endif
#define NCPU WASMOS_TEST_NCPU
/* The killer is the last CPU; every lower-numbered CPU dispatches. */
#define KILLER_CPU (NCPU - 1u)

/* Rounds of the kill race. Each round is a whole spawn/exit/reap cycle, so this
 * is bounded by process-table churn rather than atomics throughput. The count is
 * not load-bearing -- the refusal assertion is -- but it has to be large enough
 * to land inside a window a few instructions wide.
 *
 * The ceiling is not arbitrary, but it is no longer about a bug. It used to bound
 * the soak below the slot-recycle race, which is now fixed (thread_t::
 * dispatch_ref). It stays because round throughput tracks the host's spare cores
 * rather than the kernel -- see the assertion notes further down -- so a larger
 * number would buy variance, not coverage. */
#define KILL_ROUNDS 300

/* Dispatch attempts, as a BOUND rather than a count. sched_spawn_thread
 * places a new worker on a CPU of its own choosing, so a worker is usually on
 * some other CPU's queue and only reaches this one by work-stealing, which
 * cpu_sched_try_steal does from inside the scheduler loop. A fixed handful of
 * dispatches therefore misses the worker most of the time; the loops below spin
 * up to this bound and stop as soon as the worker has retired. */
#define DISPATCH_BOUND 2000u

/* The healthy case waits for ONE retirement and has no later round to make up
 * for a miss, so it gets a far larger bound than a soak round does. It is a
 * ceiling, not a cost: the loop stops the moment the worker retires, and only a
 * core-starved host ever walks far into it. */
#define HEALTHY_DISPATCH_BOUND 200000u

static int g_failures;
static int g_checks;

/* stubs_kpanic.c declares these weak so a suite can supply its own. Discard
 * them: process.c reports every refusal here through the rate-limited writer,
 * and on a soak of this size that buries the suite's own output. The refusals
 * are asserted through sched_debug_count(), which is the honest total anyway
 * (the log is power-of-two rate-limited and cannot be counted from). */
void serial_printf(const char* fmt, ...) {
    (void)fmt;
}
void serial_printf_unlocked(const char* fmt, ...) {
    (void)fmt;
}

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

/* Make the calling pthread act as CPU `id` for every kernel call afterwards. */
static void be_cpu(uint32_t id) {
    g_host_cpu_local = &g_cpus[id];
}

/* The idle thread's entry. Like idle_main it never really executes -- an idle
 * thread is not a kernel worker, so it goes through the inert context_switch --
 * but it has to EXIST, for a reason that is not obvious and cost this harness
 * several dead ends: work-stealing in process_schedule_once_impl runs only when
 * cpu_sched_pick_next returned this CPU's idle thread. With no idle thread a CPU
 * whose queue is empty returns SCHED_R_PICK and never steals, so every worker
 * sched_spawn_thread placed on another CPU's queue is unreachable forever. */
static process_run_result_t idle_entry(process_t* process, void* arg) {
    (void)process;
    (void)arg;
    return PROCESS_RUN_IDLE;
}

static void harness_init(void) {
    uint32_t idle_pid = 0;

    memset(g_cpus, 0, sizeof(g_cpus));
    for (uint32_t i = 0; i < NCPU; ++i) {
        g_cpus[i].cpu_id = i;
        g_cpus[i].self = &g_cpus[i];
        g_cpus[i].started = 1;
    }
    g_cpu_count = NCPU;
    be_cpu(0);
    process_init();

    /* Same order as kernel.c: the BSP's idle thread comes from
     * process_spawn_idle, then each AP initialises its own per-CPU scheduler
     * state and adds its own idle thread. process_ap_init and
     * process_spawn_idle_ap both reach through cpu_local(), so the caller has to
     * BE that CPU while they run; done here while still single-threaded, which
     * is the ordering the kernel requires anyway -- before anything can dispatch
     * or enqueue on that CPU. Skipping process_ap_init leaves that CPU's run
     * queue with uninitialised list heads and the first cross-CPU enqueue walks
     * a NULL. */
    if (process_spawn_idle("idle", idle_entry, 0, &idle_pid) != 0) {
        printf("  [FATAL] no idle process; nothing can steal\n");
        return;
    }
    for (uint32_t i = 1; i < NCPU; ++i) {
        be_cpu(i);
        process_ap_init();
        if (process_spawn_idle_ap(i) != 0) {
            printf("  [FATAL] no idle thread for cpu %u\n", (unsigned)i);
        }
    }
    be_cpu(0);
}

/* Shared soak state. Plain types with explicit __atomic_* orderings, which is
 * how the kernel itself expresses shared scheduler state (see
 * sched_wake_claim_enqueue in thread.h).
 *
 * g_target_pid is the process every thread is currently working on;
 * g_worker_retiring is the aiming mechanism. The requeue that panicked runs
 * immediately after the retiring worker returns, so the kill has to arrive
 * between the dispatch that started that worker and the requeue. Publishing
 * only the pid puts the kill BEFORE the dispatch, where process_set_running
 * refuses it and the worker never runs at all -- an unaimed soak reports
 * thousands of set_running refusals and no set_ready ones. The worker therefore
 * announces that it is inside the window and spins briefly; the killer waits for
 * that announcement. */
static uint32_t g_target_pid;
static uint32_t g_worker_retiring;
static uint32_t g_soak_done;
static uint32_t g_kills_landed;
static uint32_t g_workers_retired;

/* Iterations the retiring worker spins for. Not a timeout: it retires either
 * way, so a killer that never arrives costs a round rather than hanging. */
#define RETIRE_SPIN 200000u

/* ---------------------------------------------------------- test processes */

/* Never actually executes: only threads with is_kernel_worker take the
 * WASMOS_PROCESS_TEST_SEAMS path in process_schedule_once_impl, so a main thread
 * is dispatched through context_switch_high, which the platform stub models as
 * an inert "dispatched and yielded". The process still has to be RUNNABLE --
 * a BLOCKED owner is never dispatched at all and its workers never get picked
 * up -- which is why the target is spawned normally rather than parked. Two
 * worker threads play both roles the race needs. */
static process_run_result_t idle_main(process_t* process, void* arg) {
    (void)process;
    (void)arg;
    return PROCESS_RUN_YIELDED;
}

/* The surviving sibling: stays READY forever, so it is what
 * process_first_owner_ready_thread returns when the other worker retires.
 * Whether it may be made READY while the owner is dying is the whole question. */
static process_run_result_t sibling_worker(process_t* process, uint32_t tid, void* arg) {
    (void)process;
    (void)tid;
    (void)arg;
    return PROCESS_RUN_YIELDED;
}

/* Set by the retiring worker as it enters, cleared by the killer once it has
 * acted. This is the aiming mechanism: the requeue that panicked happens
 * immediately AFTER this worker returns, so the kill has to arrive between the
 * dispatch that started it and that requeue. Publishing only the pid puts the
 * kill BEFORE the dispatch instead, where process_set_running refuses it and
 * the worker never runs at all -- which is why an unaimed soak reports
 * thousands of set_running refusals and no set_ready ones. */

/* Retires the first time it runs, taking the THREAD_EXITED branch -- the site
 * that requeues a sibling and panicked. The spin deliberately widens a window
 * that is a few instructions wide in the kernel; without it the interleaving is
 * reachable in principle and not in practice. */
static process_run_result_t exit_immediately_worker(process_t* process, uint32_t tid, void* arg) {
    (void)tid;
    (void)arg;
    __atomic_fetch_add(&g_workers_retired, 1u, __ATOMIC_RELAXED);
    /* Tell the killer a worker is inside the window. */
    __atomic_store_n(&g_worker_retiring, 1u, __ATOMIC_RELEASE);
    /* Then wait for the owner to actually start dying, and retire INTO that.
     * This is the CI interleaving stated as an ordering rather than left to
     * chance: the requeue that panicked runs immediately after this returns, so
     * returning once `exiting` is visible puts process_set_ready in exactly the
     * state that used to be fatal. Aiming a race deliberately is the point of a
     * regression test -- the claim is not "races are absent", it is "this
     * interleaving is handled" -- and it is what makes the refusal count below
     * assertable instead of probabilistic. Bounded, so a round where no kill
     * arrives costs a spin rather than hanging. */
    for (uint32_t i = 0; i < RETIRE_SPIN; ++i) {
        if (process && __atomic_load_n(&process->exiting, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    return PROCESS_RUN_THREAD_EXITED;
}

/* Spawns a parked target with a surviving sibling worker and a retiring worker.
 * Returns 0 and sets *out_pid, or -1 when the process table is full. */
/* Retiring workers per target. One kill per target lands while several of them
 * are inside their window at once (one per dispatching CPU), so a single kill
 * yields several passes through the requeue instead of one -- and it does so
 * without more spawn/reap churn, which is what the round ceiling above is
 * really bounding. */
#define EXITERS_PER_TARGET 6u

static int spawn_race_target(uint32_t* out_pid) {
    uint32_t pid = 0;
    uint32_t tid = 0;

    if (process_spawn("race-target", idle_main, 0, &pid) != 0) {
        return -1;
    }
    /* The surviving sibling must exist before any exiter retires: it is what
     * process_first_owner_ready_thread returns, and with no READY sibling the
     * THREAD_EXITED branch parks the process instead of taking the requeue. */
    if (process_thread_spawn_worker_internal(pid, "race-sibling", sibling_worker, 0, &tid) != 0) {
        (void)process_kill(pid, 0);
        return -1;
    }
    for (uint32_t i = 0; i < EXITERS_PER_TARGET; ++i) {
        if (process_thread_spawn_worker_internal(
                pid, "race-exiter", exit_immediately_worker, 0, &tid) != 0) {
            break; /* fewer exiters is fine; zero is not, and the sibling is up */
        }
    }
    *out_pid = pid;
    return 0;
}

/* --------------------------------------- the transitions, driven directly */

/* Spawns a live process with one kernel-worker thread and hands back that
 * thread, unlinked from every run queue.
 *
 * Unlinked because that is the disposition a dispatcher sees: cpu_sched_pick_next
 * unlinks a thread before the dispatcher claims it, so "is it linked" afterwards
 * is an observation about what the transition under test did, not a leftover from
 * the spawn. Returns 0, or -1 when the process table is full.
 *
 * The worker never runs in these cases -- nothing dispatches -- so its entry is
 * irrelevant; sibling_worker is reused for it. */
static int spawn_transition_target(uint32_t* out_pid, thread_t** out_thread) {
    uint32_t pid = 0;
    uint32_t tid = 0;
    thread_t* thread = 0;

    if (process_spawn("xition-target", idle_main, 0, &pid) != 0) {
        return -1;
    }
    if (process_thread_spawn_worker_internal(pid, "xition-worker", sibling_worker, 0, &tid) != 0) {
        (void)process_kill(pid, 0);
        return -1;
    }
    thread = thread_get(tid);
    if (!thread) {
        (void)process_kill(pid, 0);
        return -1;
    }
    cpu_sched_remove_thread(thread);
    *out_pid = pid;
    *out_thread = thread;
    return 0;
}

/* Kill and reap, so a case cannot starve the next one of table slots. The
 * dispatch loop is what lets the owner's threads retire; 16 rounds is ample with
 * no other CPU competing for them. */
static void drop_transition_target(uint32_t pid) {
    (void)process_kill(pid, 0);
    for (uint32_t i = 0; i < 16u; ++i) {
        (void)process_schedule_once();
    }
    process_reap_zombie_pid(pid);
}

/* Regression: 2026-08-23-set-ready-demotes-a-running-thread -- process_set_ready
 * promoted its target with an unconditional thread_set_state, so a sibling
 * requeue aimed at a thread another CPU had just claimed for dispatch wrote
 * READY over RUNNING.
 *
 * What that costs: RUNNING *is* the exclusive dispatch claim
 * (cpu_sched_claim_for_dispatch is a READY->RUNNING CAS), so overwriting it
 * re-arms the claim -- a second CPU then wins it on a thread that is already
 * executing, and two CPUs resume one process_context_t on one kernel stack. That
 * is the torn-rip cpu_exception the claim was introduced to stop. The enqueue
 * side's last-resort guard is "state != READY, skip", so a demotion silences
 * that too and the executing thread can be linked into a ready queue as well.
 *
 * Driven directly because every production call site filters its target's state
 * first (a BLOCKED waiter, a READY sibling): the demotion is reachable only when
 * the target moves between that filter and the transition, a window a few
 * instructions wide that cannot be produced from outside process.c. The
 * filtering is not what makes the transition safe, which is exactly the claim
 * this case pins.
 *
 * The window modelled here is the one inside a dispatch: the claim is taken and
 * cpu_local()->current_thread is NOT yet published (process_schedule_once_impl
 * publishes it only after process_set_running). Inside it the RUNNING state is
 * the only record anywhere that the thread is spoken for -- sched_enqueue_thread's
 * holder scan cannot see it -- which is why losing that state is unrecoverable
 * rather than merely untidy. */
static void s_promotion_never_destroys_a_dispatch_claim(void) {
    uint32_t pid = 0;
    thread_t* t = 0;

    sched_debug_reset();
    be_cpu(0);
    if (spawn_transition_target(&pid, &t) != 0) {
        CHECK(0, "spawned a target with one worker thread");
        return;
    }

    CHECK(cpu_sched_claim_for_dispatch(t) == 1, "a dispatcher took the thread's dispatch claim");
    CHECK(t->state == THREAD_STATE_RUNNING, "the claim is recorded as RUNNING");

    int runnable = process_test_set_ready(process_get(pid), t);

    /* The owner is healthy, so the wake is permitted and its caller still owes
     * the wake/block handshake. A 0 here is the OTHER half of this pair of
     * regressions (fixed in d8d6bf3958): the return value answers "may this
     * owner's thread be made runnable", not "did this call change the thread's
     * state", and reporting the latter suppresses sched_wake_claim_enqueue and
     * loses the wake for precisely the target that is executing. */
    CHECK(runnable == 1, "the transition reported that the owner permits the wake");
    CHECK(t->state == THREAD_STATE_RUNNING, "the dispatch claim survived the promotion");

    /* And the enqueue a permitted wake performs must not link it either. Observed
     * BEFORE the second claim attempt below, which would otherwise repair the
     * state it is meant to catch: a claim that wrongly succeeds writes RUNNING
     * back, and both assertions here would then pass on a demoted thread. */
    if (sched_wake_claim_enqueue(t)) {
        sched_enqueue_thread(t);
    }
    CHECK(t->on_rq == 0, "an executing thread was not linked into a ready queue");
    CHECK(sched_debug_count(SCHED_DEBUG_ENQUEUE_FROM_NON_READY) > 0,
          "the enqueue was refused because the thread was not READY");

    CHECK(cpu_sched_claim_for_dispatch(t) == 0,
          "no second CPU can claim a thread that is already executing");

    thread_set_state(t->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_NONE);
    drop_transition_target(pid);
}

/* The half the guard above must not break: a genuinely BLOCKED target is
 * promoted, and its block_reason goes with the state.
 *
 * Regression: 2026-08-22-promote-leaves-stale-block-reason (fixed 06b77e3c43) --
 * promoting with the state alone left the waiter READY still carrying the reason
 * it had blocked for, and the wait paths read that reason and put it straight
 * back to sleep. */
static void s_promotion_wakes_a_blocked_target_and_clears_its_reason(void) {
    uint32_t pid = 0;
    thread_t* t = 0;

    sched_debug_reset();
    be_cpu(0);
    if (spawn_transition_target(&pid, &t) != 0) {
        CHECK(0, "spawned a target with one worker thread");
        return;
    }

    thread_set_state(t->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_WAIT_PROCESS);
    /* Cleared before the transition under test, and that is the whole point of the
     * assertion below. process_thread_spawn_worker_internal already promotes the
     * worker via thread_transit(BLOCKED, READY), so this field was ALREADY set
     * before this case ran: asserting it non-zero without clearing it passed even
     * with the recorder in thread_wake_if_blocked deleted, which is exactly the dud
     * it was meant to catch. */
    t->ready_by = 0;
    CHECK(process_test_set_ready(process_get(pid), t) == 1, "the owner permits the wake");
    CHECK(t->state == THREAD_STATE_READY, "a blocked target is promoted to READY");
    CHECK(t->block_reason == THREAD_BLOCK_NONE, "and its block reason is cleared with the state");
    /* Non-zero rather than a specific address, which would pin the linker's layout
     * instead of the behaviour. */
    CHECK(t->ready_by != 0, "and the promotion recorded its call site");

    drop_transition_target(pid);
}

/* An already-READY target -- the sibling-requeue case, where the scan that found
 * the thread found it READY -- must be reported as permitted so the caller
 * completes the handshake, and must not be touched. */
static void s_promotion_of_a_ready_target_is_permitted_and_inert(void) {
    uint32_t pid = 0;
    thread_t* t = 0;

    sched_debug_reset();
    be_cpu(0);
    if (spawn_transition_target(&pid, &t) != 0) {
        CHECK(0, "spawned a target with one worker thread");
        return;
    }

    CHECK(t->state == THREAD_STATE_READY, "the spawned worker is READY");
    CHECK(process_test_set_ready(process_get(pid), t) == 1,
          "requeueing a READY sibling is permitted");
    CHECK(t->state == THREAD_STATE_READY, "and leaves it READY");

    drop_transition_target(pid);
}

/* Regression: 2026-08-22-set-ready-on-exiting-owner -- the panic this suite was
 * built for, driven as a contract rather than as a race.
 *
 * The soak below reproduces the real interleaving, but reaches the set_ready half
 * of the pair only 0-7 times in 300 rounds: process_kill marks the owner's
 * threads within a few instructions of setting `exiting`, so a requeue arriving
 * afterwards finds no READY sibling and parks the process instead of transitioning
 * it. Reaching it needs the sub-window process.h describes as "`exiting` 1
 * slightly ahead of ->state", which the soak can only be lucky enough to land in
 * -- which is why its assertion is on the SUM of the two counters and cannot
 * speak for either half alone. Publishing the flag here reproduces that window
 * exactly, so both halves are covered by a case that cannot miss.
 *
 * ZOMBIE is deliberately not poked in: it is refused twice over (the state test
 * here, then process_force_transit, which has no ZOMBIE->READY edge), and the CI
 * panic's cause was the `exiting` flag -- the process was still in a live state
 * when the transition arrived. */
static void s_exiting_owner_refuses_both_transitions(void) {
    uint32_t pid = 0;
    thread_t* t = 0;
    process_t* proc = 0;

    sched_debug_reset();
    be_cpu(0);
    if (spawn_transition_target(&pid, &t) != 0) {
        CHECK(0, "spawned a target with one worker thread");
        return;
    }
    proc = process_get(pid);
    if (!proc) {
        CHECK(0, "the target is resident");
        return;
    }

    thread_set_state(t->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_NONE);
    __atomic_store_n(&proc->exiting, 1u, __ATOMIC_RELEASE);

    CHECK(process_test_set_ready(proc, t) == 0, "a requeue under an exiting owner is refused");
    CHECK(sched_debug_count(SCHED_DEBUG_SET_READY_EXITING) == 1, "and counted, not fatal");
    CHECK(t->state == THREAD_STATE_BLOCKED, "and left its target alone");

    CHECK(process_test_set_running(proc, t) == 0, "a dispatch under an exiting owner is refused");
    CHECK(sched_debug_count(SCHED_DEBUG_SET_RUNNING_EXITING) == 1, "and counted, not fatal");
    CHECK(t->state == THREAD_STATE_BLOCKED, "and left its target alone");

    __atomic_store_n(&proc->exiting, 0u, __ATOMIC_RELEASE);
    drop_transition_target(pid);
}

/* Regression: 2026-08-23-aborted-dispatch-strands-its-thread -- a dispatch that
 * aborts after its thread has been taken off a run queue leaves it on no queue,
 * because `dispatch_done` releases the slot claim and handles reaps but never
 * re-enqueues (`src/kernel/process.c`, the label body).
 *
 * By the time any of those aborts is reachable the thread is ALREADY unlinked:
 * cpu_sched_pick_next unlinks under the queue lock and cpu_sched_try_steal
 * unlinks from the remote queue, both before the dispatcher claims it. So the
 * run queue is not a place the thread can be "left"; it has to be put back, and
 * two of the aborts explicitly hand back only the STATE
 * (`thread_transit(RUNNING, READY)`) before jumping to the label.
 *
 * The abort driven here is the one that needs no race: process_set_running
 * refuses because the owner is `exiting`, which this case publishes directly.
 * The refusal itself is correct and is asserted elsewhere in this file -- the
 * question is what happens to the thread AFTER it.
 *
 * Why this is the shape to test now: six CI captures of a whole-session stall all
 * report the same thread as READY, on no run queue, with no wake token and no owed
 * enqueue (`stranded(ready,no-rq)=1`, gfx-compositor, `disp` frozen across every
 * sample; see #166). That is the state an aborted dispatch leaves behind,
 * and no other mechanism in the tree has been shown to produce it.
 *
 * REACHABILITY is the open question this case does not settle, and it must not be
 * read as settling it. `exiting` is set in exactly one place
 * (`process_mark_exited`) and is followed by a forced transition to ZOMBIE, so a
 * thread stranded by THIS abort belongs to a process that is being torn down and
 * would be reaped anyway. What makes it worth pinning regardless: the strand is a
 * property of the abort path, not of the reason for the abort, and the other two
 * aborts (`SCHED_R_STALE`, and a claim lost to another CPU) reach the same label
 * by the same route. */
static void s_aborted_dispatch_leaves_its_thread_reachable(void) {
    uint32_t pid = 0;
    uint32_t tid = 0;
    thread_t* t = 0;
    process_t* proc = 0;

    sched_debug_reset();
    be_cpu(0);

    if (process_spawn("abort-target", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a target");
        return;
    }
    if (process_thread_spawn_worker_internal(pid, "abort-worker", sibling_worker, 0, &tid) != 0) {
        CHECK(0, "spawned a worker");
        (void)process_kill(pid, 0);
        return;
    }
    t = thread_get(tid);
    proc = process_get(pid);
    if (!t || !proc) {
        CHECK(0, "the worker and its owner are resident");
        (void)process_kill(pid, 0);
        return;
    }

    /* The worker is READY and queued: process_thread_spawn_worker_internal
     * publishes it and calls sched_spawn_thread, which is the state a dispatcher
     * finds it in. */
    CHECK(t->state == THREAD_STATE_READY, "the worker is READY");
    CHECK(t->on_rq == 1, "and queued, so a dispatch has something to unlink");

    /* Publish the refusal condition without killing the process, so the abort is
     * the only thing that touches the worker. */
    __atomic_store_n(&proc->exiting, 1u, __ATOMIC_RELEASE);

    /* Drive the REAL dispatch path rather than re-implementing its sequence.
     * sched_spawn_thread may have placed the worker on another CPU's queue, so
     * this CPU reaches it by stealing, which only happens when pick_next returns
     * this CPU's idle thread -- hence a bounded loop rather than one call. Stops
     * as soon as the worker is off every queue, which is the moment the abort has
     * happened. */
    for (uint32_t i = 0; i < 20000u && t->on_rq; ++i) {
        (void)process_schedule_once();
    }

    CHECK(sched_debug_count(SCHED_DEBUG_SET_RUNNING_EXITING) > 0,
          "a dispatch of the worker was refused, so the abort was reached");

    /* What the abort actually does, recorded because it is the CI signature
     * exactly: READY (1), on no run queue, owed nothing, no wake token. */
    printf("  ... after the abort: state=%u on_rq=%u owed=%u wake=%u\n",
           (unsigned)t->state,
           (unsigned)t->on_rq,
           (unsigned)t->enqueue_owed,
           (unsigned)t->wake_pending);
    CHECK(t->state == THREAD_STATE_READY && !t->on_rq && !t->enqueue_owed && !t->wake_pending,
          "the abort left the thread runnable, unqueued and owed nothing");

    /* DELIBERATELY NOT asserted here: "a runnable thread is reachable unless its
     * owner is dying". That disjunction lived here and was VACUOUS -- this case
     * sets proc->exiting itself a few lines above and does not clear it until after
     * the assertion, so the "owner is dying" term was true by construction and the
     * CHECK could not fail. It also asserted strictly less than the CHECK above,
     * which already pins state/on_rq/owed/wake unconditionally.
     *
     * The live-owner abort -- the case the CI captures show -- is not constructible
     * from here: `exiting` is written in exactly one place (process_mark_exited),
     * and every other abort with a live owner needs a race (a recycled slot, or a
     * claim lost to another CPU). This case therefore documents what the
     * dying-owner abort does, and the tripwire-silence assertion below carries the
     * load. Do not re-add a disjunction over state this case controls; it reads
     * like a safety argument and is a loophole. */

    /* And the kernel's own tripwire for that case must agree: it excludes a dying
     * owner, so this abort must NOT have reported one. A count here would mean
     * the tripwire over-reports and would bury the real signal in CI. */
    CHECK(sched_debug_count(SCHED_DEBUG_DISPATCH_LEFT_STRANDED) == 0,
          "the stranded-dispatch tripwire stayed silent for a dying owner");

    __atomic_store_n(&proc->exiting, 0u, __ATOMIC_RELEASE);
    drop_transition_target(pid);
}

/* Regression: 2026-08-23-lost-slot-claim-strands-a-live-thread
 *
 * The live-owner abort that s_aborted_dispatch_leaves_its_thread_reachable says
 * is "not constructible from here". It is: that case names "a claim lost to
 * another CPU" as one of the races needed, and a lost claim is a value in one
 * word. Holding thread_t::dispatch_ref before the dispatch runs reproduces
 * exactly what a second CPU that won the same pick, or a reaper mid-teardown,
 * presents -- with no race and no second thread.
 *
 * What it establishes, and why it matters more than the dying-owner case: this
 * exit strands a thread whose owner is LIVE. The dispatch has already had the
 * thread unlinked by cpu_sched_pick_next -- which releases on_rq before
 * returning -- and then returns SCHED_R_STALE without re-enqueueing it, so the
 * thread ends READY, on no run queue, owed no enqueue and with no wake token.
 * Nothing will enqueue it again: sched_sweep_owed_enqueues is gated on the global
 * debt counter and this thread carries no debt. That is candidate A of the two
 * histories in the wedge issue (#166), demonstrated rather than argued, and
 * it is the CI signature field for field.
 *
 * THE REPAIR THIS NOW ASSERTS: the loser of the claim owns a thread it has
 * already taken off every queue, so it must leave a DEBT -- an owed-enqueue
 * claim -- before returning. It must not link the thread itself: the winner is
 * still dispatching it, and linking a thread another CPU is mid-dispatch lets a
 * third CPU resume a context nobody has finished writing (sched_owe_enqueue's
 * comment records the kernel panic that produced, rip inside g_threads). The
 * debt is what sched_sweep_owed_enqueues is gated on, so publishing it is
 * exactly what makes the thread findable again.
 *
 * Both halves are asserted, because either alone can pass while the thread is
 * still lost: that the debt exists after the exit, and that the sweep actually
 * re-links the thread once the claim is released.
 *
 * The comment in s_aborted_dispatch_leaves_its_thread_reachable that calls the
 * live-owner abort unconstructible describes the SET_RUNNING_EXITING route only.
 * It stands for that route and is superseded for this one. */
static void s_a_lost_slot_claim_leaves_the_thread_reachable(void) {
    uint32_t pid = 0;
    uint32_t tid = 0;
    thread_t* t = 0;
    process_t* proc = 0;

    sched_debug_reset();
    be_cpu(0);

    if (process_spawn("claim-target", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a target");
        return;
    }
    if (process_thread_spawn_worker_internal(pid, "claim-worker", sibling_worker, 0, &tid) != 0) {
        CHECK(0, "spawned a worker");
        (void)process_kill(pid, 0);
        return;
    }
    t = thread_get(tid);
    proc = process_get(pid);
    if (!t || !proc) {
        CHECK(0, "the worker and its owner are resident");
        (void)process_kill(pid, 0);
        return;
    }

    /* Re-place the worker on THIS CPU's queue. sched_spawn_thread put it on the
     * least-loaded CPU, and this CPU can only reach another CPU's queue by
     * stealing -- which happens only when pick_next returns its idle thread,
     * and CPU 0's queue holds the target's forever-yielding main thread, so it
     * never idles. Without this the worker is simply never picked and the case
     * asserts nothing. Which queue the thread came from is not part of what the
     * exit under test does. */
    cpu_sched_remove_thread(t);
    cpu_sched_enqueue(&g_cpus[0].sched, t);

    CHECK(t->state == THREAD_STATE_READY, "the worker is READY");
    CHECK(t->on_rq == 1, "and queued on this CPU, so a dispatch will pick it");
    CHECK(t->rq_link_count > 0u, "and its record says it was linked");
    CHECK(proc->state != PROCESS_STATE_ZOMBIE && !proc->exiting,
          "and its owner is LIVE -- the whole point of this case");

    /* The lost claim. THREAD_SLOT_DISPATCH is what a second CPU that raced this
     * one to the same pick leaves in the word; THREAD_SLOT_FROZEN (a reaper
     * mid-teardown) fails the dispatcher's CAS-from-FREE identically. */
    __atomic_store_n(&t->dispatch_ref, THREAD_SLOT_DISPATCH, __ATOMIC_RELEASE);

    /* Drive the REAL dispatch path rather than re-implementing its sequence.
     * Bounded and stopping the moment the worker is off every queue, which is the
     * moment the exit under test has run: the target's main thread shares the
     * queue and may be picked first. */
    for (uint32_t i = 0; i < 20000u && t->on_rq; ++i) {
        (void)process_schedule_once();
    }

    CHECK(sched_debug_count(SCHED_DEBUG_DISPATCH_DROPPED_SLOT_LOST) > 0,
          "the lost-claim exit counted its drop");

    printf("  ... after the lost claim: state=%u on_rq=%u owed=%u wake=%u links=%u unlink=%s\n",
           (unsigned)t->state,
           (unsigned)t->on_rq,
           (unsigned)t->enqueue_owed,
           (unsigned)t->wake_pending,
           (unsigned)t->rq_link_count,
           sched_unlink_site_name(t->rq_unlink_site));

    CHECK(t->state == THREAD_STATE_READY && (t->on_rq || t->enqueue_owed),
          "a live owner's thread is left reachable: linked, or owed an enqueue");
    CHECK(proc->state != PROCESS_STATE_ZOMBIE && !proc->exiting,
          "with its owner still live, so nothing else would reap or requeue it");

    /* Which of the two histories the forensics report. A capture reading these
     * values sends the reader to the dispatch exits; reading skip:* instead would
     * send them to the enqueue guards. Getting this backwards is the failure mode
     * the fields exist to prevent, so it is asserted where the state is known.
     *
     * A real capture may show enq=skip:already-queued rather than linked, since a
     * redundant enqueue records itself; `links` and `unlink` are the fields that
     * discriminate, and only this construction's clean path guarantees `linked`. */
    CHECK(t->rq_unlink_site == SCHED_UNLINK_PICK_NEXT || t->rq_unlink_site == SCHED_UNLINK_STEAL,
          "the forensics name a picker, not an enqueue skip");
    CHECK(t->rq_enq_result == SCHED_ENQ_LINKED, "and the last enqueue attempt was a link");

    /* And the tripwire that exists for this state cannot see it: the exit returns
     * before dispatch_done, where the check lives. Asserted so the silence is a
     * documented property rather than a reading someone takes as a negative --
     * every "the tripwire never fired for X" conclusion in this investigation so
     * far has been void. */
    CHECK(sched_debug_count(SCHED_DEBUG_DISPATCH_LEFT_STRANDED) == 0,
          "and the dispatch_done tripwire is structurally blind to this exit");

    /* Release the claim, as the winning CPU's dispatch_done does, and let the
     * safety net run. The debt only means something if a sweep can act on it:
     * asserting the flag alone would pass for a claim published on a thread the
     * sweep skips (still current somewhere, or refused by cpu_sched_enqueue). */
    __atomic_store_n(&t->dispatch_ref, THREAD_SLOT_FREE, __ATOMIC_RELEASE);
    sched_sweep_owed_enqueues();
    CHECK(t->on_rq == 1, "and an idle CPU's sweep puts it back on a run queue");
    CHECK(!t->enqueue_owed, "consuming the debt exactly once");

    drop_transition_target(pid);
}

/* Regression: 2026-08-28-tripwire-reports-non-live-owners
 *
 * The stranded-dispatch tripwire decides whether an unqueued READY thread has a
 * LIVE owner, and excluded only ZOMBIE and `exiting`. process_find_by_pid
 * returns any slot that is not UNUSED, so PROCESS_STATE_REAPING, _DEAD and _NEW
 * all read as live. For a reaping or dead owner, leaving the thread unqueued is
 * deliberate -- the reaper collects it -- exactly as it is for a ZOMBIE, so each
 * one was a false report.
 *
 * The cost was not a wrong log line; it was a counter that could not be read.
 * DISPATCH_LEFT_STRANDED fired 7-14 times in runs that passed and 9 times in one
 * that failed, which is what a tripwire looks like when it reports a state that
 * is usually benign. An investigation into the remaining whole-session wedge has
 * to be able to treat a non-zero count as evidence.
 *
 * Constructed, not raced: the owner's state is a word this test can publish, and
 * the tripwire samples it at dispatch_done. */
static void s_the_tripwire_ignores_a_reaping_owner(void) {
    uint32_t pid = 0;
    uint32_t tid = 0;
    thread_t* t = 0;
    process_t* proc = 0;

    sched_debug_reset();
    be_cpu(0);

    if (process_spawn("reaping-target", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a target");
        return;
    }
    if (process_thread_spawn_worker_internal(pid, "reaping-worker", sibling_worker, 0, &tid) != 0) {
        CHECK(0, "spawned a worker");
        (void)process_kill(pid, 0);
        return;
    }
    t = thread_get(tid);
    proc = process_get(pid);
    if (!t || !proc) {
        CHECK(0, "the worker and its owner are resident");
        (void)process_kill(pid, 0);
        return;
    }

    /* The thread state the tripwire looks for, published directly: runnable, on
     * no queue, owed nothing. Reached in production by any exit that drops a
     * thread a picker had already unlinked. */
    cpu_sched_remove_thread(t);
    __atomic_store_n((uint32_t*)&t->state, (uint32_t)THREAD_STATE_READY, __ATOMIC_RELEASE);
    __atomic_store_n(&t->enqueue_owed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&t->wake_pending, 0u, __ATOMIC_RELEASE);

    /* An owner mid-teardown that has NOT reached ZOMBIE. */
    proc->state = PROCESS_STATE_REAPING;

    for (uint32_t i = 0; i < 64u; ++i) {
        (void)process_schedule_once();
    }

    CHECK(sched_debug_count(SCHED_DEBUG_DISPATCH_LEFT_STRANDED) == 0,
          "a reaping owner's unqueued thread is not reported as stranded");

    proc->state = PROCESS_STATE_ZOMBIE;
    (void)process_kill(pid, 0);
    for (uint32_t i = 0; i < 16u; ++i) {
        (void)process_schedule_once();
    }
    process_reap_zombie_pid(pid);
}

/* Regression: 2026-08-23-refused-reset-leaks-a-frozen-slot
 *
 * thread_reset_slot wins the slot claim by CAS'ing dispatch_ref from FREE to
 * FROZEN, then re-reads the thread's state and refuses to tear down a RUNNING
 * thread. It returned without restoring the word, so a refused reset left the
 * slot FROZEN forever -- and FROZEN is a value nothing recovers from:
 *
 *   - thread_reset_slot's own CAS is from FREE, so every later reap of that slot
 *     fails the claim instead of the state check. The comment promising the
 *     teardown is "deferred rather than dropped" and "retried from there" is
 *     then false: the retry cannot succeed, and thread_reap_owner burns all 64
 *     passes before reporting a leftover.
 *   - process_schedule_once_impl's claim is also a CAS from FREE, so the thread
 *     can never be dispatched again either. It is picked, unlinked, refused, and
 *     dropped without a re-enqueue on every attempt.
 *
 * So one refused reset costs a thread slot permanently AND strands the thread it
 * refused to free. The slot table is fixed-size.
 *
 * Driven as a contract, not a race: the refusal only needs the thread to read
 * RUNNING while dispatch_ref reads FREE, which is a state a test can simply
 * publish. The second early exit in the same function -- a lost race on the
 * state CAS -- has the identical defect and the identical fix, but needs a
 * concurrent transition between the load and the CAS and is not constructible
 * from one host thread; it is fixed by inspection alongside this one. */
static void s_a_refused_reset_does_not_leak_a_frozen_slot(void) {
    uint32_t pid = 0;
    uint32_t tid = 0;
    thread_t* t = 0;

    sched_debug_reset();
    be_cpu(0);

    if (process_spawn("frozen-target", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a target");
        return;
    }
    if (process_thread_spawn_worker_internal(pid, "frozen-worker", sibling_worker, 0, &tid) != 0) {
        CHECK(0, "spawned a worker");
        (void)process_kill(pid, 0);
        return;
    }
    t = thread_get(tid);
    if (!t) {
        CHECK(0, "the worker is resident");
        (void)process_kill(pid, 0);
        return;
    }
    cpu_sched_remove_thread(t);

    /* The refusal condition: RUNNING, with the slot claim free. That is what a
     * reaper meets when a dispatch has published RUNNING and released its claim
     * -- and what thread_reap_owner meets for every RUNNING thread of a process
     * it is tearing down, since it resets every slot of the owner whatever its
     * state. */
    __atomic_store_n((uint32_t*)&t->state, (uint32_t)THREAD_STATE_RUNNING, __ATOMIC_RELEASE);
    __atomic_store_n(&t->dispatch_ref, THREAD_SLOT_FREE, __ATOMIC_RELEASE);

    CHECK(thread_reap(tid) == 0, "a RUNNING thread's slot is refused, which is correct");
    CHECK(__atomic_load_n(&t->dispatch_ref, __ATOMIC_ACQUIRE) == THREAD_SLOT_FREE,
          "and the refusal leaves the slot claimable, not FROZEN");

    /* The consequence, and the assertion that would still catch this if the one
     * above were ever relaxed: the retry the refusal promises must be able to
     * succeed once the thread is terminal. */
    __atomic_store_n((uint32_t*)&t->state, (uint32_t)THREAD_STATE_ZOMBIE, __ATOMIC_RELEASE);
    CHECK(thread_reap(tid) == 1, "so the deferred teardown can actually be retried");
    CHECK(t->tid == 0u, "and the slot really was released to the allocator");

    (void)process_kill(pid, 0);
    for (uint32_t i = 0; i < 16u; ++i) {
        (void)process_schedule_once();
    }
    process_reap_zombie_pid(pid);
}

/* Regression: 2026-08-23-wake-marks-without-claiming -- sched_wake_thread's
 * claim-lost arm marks the target READY and returns without leaving a claim, so
 * a wake that arrives while the target's blocking transition is in flight can be
 * lost entirely and the thread never runs again.
 *
 * The arm reads: if sched_wake_claim_enqueue returns 0, the completion path is
 * said to own the enqueue, so this side calls sched_mark_ready_if_live and
 * returns. That holds only while the completion path has not YET made its
 * decision. Once it has -- it clears blocking_transition, takes the token, reads
 * the state, sees BLOCKED and correctly declines to enqueue a blocked thread --
 * the mark lands after the last thing that would have acted on it. The thread is
 * then READY, on no run queue, with no wake token and no owed enqueue, and the
 * owed-enqueue sweep cannot recover it either because its gate is the global debt
 * counter and this thread carries no debt.
 *
 * This is the same defect the enqueue-current path already had and fixed with
 * sched_owe_enqueue, whose comment states the rule outright: a mark is not a
 * message, because a holder that has already run its check never sees it. The
 * fix there was to publish a CLAIM alongside the mark. This arm still publishes
 * only the mark.
 *
 * Found by the breadcrumb, not by reading: six CI captures showed a thread READY
 * on no run queue with nothing owing it, the tripwire narrowed it to the normal
 * dispatch exit with no enqueue ever attempted, and thread_t::ready_by then named
 * the promoter -- `ready_by=ffffffff80227a12 (sched_wake_thread)`, stranding the
 * ata driver's thread at disp=85. Two earlier hypotheses (the claim consumers,
 * an aborted dispatch) were refuted the same way.
 *
 * The interleaving is stated as a starting state rather than raced for: the
 * blocking transition is published, which is what sched_event_wait does before
 * yielding, and the completion path's decision is then simply not run -- exactly
 * the ordering where it has already declined. */
static void s_a_wake_that_defers_leaves_something_actionable(void) {
    uint32_t pid = 0;
    thread_t* t = 0;

    sched_debug_reset();
    be_cpu(0);
    if (spawn_transition_target(&pid, &t) != 0) {
        CHECK(0, "spawned a target with one worker thread");
        return;
    }

    /* The target is blocked with its transition published -- the state a thread is
     * in between sched_event_wait and its holder's completion handling. */
    thread_set_state(t->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_IPC);
    __atomic_store_n(&t->blocking_transition, 1u, __ATOMIC_SEQ_CST);
    CHECK(t->on_rq == 0, "and not queued");

    sched_wake_thread(t);

    /* The wake must leave the thread ACTIONABLE, by one of the two mechanisms the
     * scheduler has: linked in a ready queue, or carrying an owed-enqueue claim
     * that a settle or the sweep will honour. A bare READY mark is neither -- it
     * is a note left for a reader who may already have gone. */
    printf("  ... after the deferred wake: state=%u on_rq=%u owed=%u wake=%u\n",
           (unsigned)t->state,
           (unsigned)t->on_rq,
           (unsigned)t->enqueue_owed,
           (unsigned)t->wake_pending);
    CHECK(t->on_rq || t->enqueue_owed,
          "a wake that declines to enqueue left a claim rather than only a mark");

    __atomic_store_n(&t->blocking_transition, 0u, __ATOMIC_SEQ_CST);
    thread_set_state(t->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_NONE);
    drop_transition_target(pid);
}

/* Regression: 2026-08-23-settle-destroys-a-claim-it-declines -- a claim consumer
 * that declines to enqueue destroys the claim anyway, so the hand-off it was
 * carrying is lost and no later mechanism can recover it.
 *
 * sched_take_owed_enqueue's own comment states the contract it breaks:
 * "Consume the claim, returning 1 to the single caller that owns the enqueue."
 * Owning the enqueue and then not performing it is the contradiction --
 * sched_settle_deferred_enqueue takes the claim first and only then reads the
 * state, so a thread that is momentarily not enqueueable leaves the consumer
 * holding a debt it discards. Nothing recovers it: sched_sweep_owed_enqueues is
 * gated on g_enqueue_owed_count, which sched_take_owed_enqueue has already
 * decremented.
 *
 * This is the mechanism six CI captures point at, and it is also the hypothesis
 * this investigation refuted IN ERROR (by checking the dispatch exits, which do
 * enqueue unconditionally, rather than the consumers, which do not -- see
 * #166). What this case pins is the consumer contract itself, which is
 * provable here regardless of how the CI strand is finally shown to arise.
 *
 * The claim is published the way the kernel publishes it -- an enqueue refused
 * because another CPU still names the thread as current -- rather than by poking
 * the field, so the test exercises the real protocol end to end. */
static void s_a_consumer_that_declines_keeps_the_claim(void) {
    uint32_t pid = 0;
    thread_t* t = 0;

    sched_debug_reset();
    be_cpu(0);
    if (spawn_transition_target(&pid, &t) != 0) {
        CHECK(0, "spawned a target with one worker thread");
        return;
    }

    /* Publish a claim through the real path: CPU 1 names the thread as current, so
     * cpu_sched_enqueue refuses to link it and records the debt instead. */
    g_cpus[1].current_thread = t;
    sched_enqueue_thread(t);
    CHECK(t->enqueue_owed == 1, "an enqueue refused for a running thread left a claim");
    CHECK(t->on_rq == 0, "and did not link it");

    /* The thread is no longer enqueueable -- it blocked again, which is the whole
     * reason the consumer has a state test at all. */
    thread_set_state(t->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_IPC);
    g_cpus[1].current_thread = 0;

    sched_settle_deferred_enqueue(t);

    /* The consumer declined, correctly -- a BLOCKED thread must not be linked into
     * a ready queue. What it must NOT do is take the claim with it. Either the
     * thread is queued, or the debt is still outstanding for whoever can honour
     * it; a consumer that leaves neither has silently absorbed a wake. */
    printf("  ... after a declining settle: state=%u on_rq=%u owed=%u\n",
           (unsigned)t->state,
           (unsigned)t->on_rq,
           (unsigned)t->enqueue_owed);
    CHECK(t->on_rq || t->enqueue_owed,
          "a consumer that declined to enqueue left the claim outstanding");

    drop_transition_target(pid);
}

/* ------------------------------------------------------- the kill race soak */

/* Nothing here is serialised against dispatch. Spawn, kill and reap all run
 * concurrently with every dispatcher, which is the point: this suite used to need
 * a park barrier around spawn and reap because a slot could be recycled under a
 * CPU mid-dispatch, and thread_t::dispatch_ref closed that. Re-adding a barrier
 * would hide a regression in it. */

static void* dispatcher_thread(void* arg) {
    uint32_t cpu = (uint32_t)(uintptr_t)arg;
    be_cpu(cpu);
    while (!__atomic_load_n(&g_soak_done, __ATOMIC_ACQUIRE)) {
        (void)process_schedule_once();
    }
    return 0;
}

/* One scheduler loop per CPU other than this thread's (CPU 0), which is what the
 * kernel runs and what a test needs for a reason worth stating: sched_spawn_thread
 * places a new worker on a CPU of its own choosing, and work-stealing in
 * process_schedule_once_impl only fires when cpu_sched_pick_next returned the
 * CPU's IDLE thread. CPU 0's queue holds the target's forever-yielding main
 * thread, so CPU 0 never goes idle and never steals -- a worker placed on CPU 2
 * is unreachable from CPU 0 for as long as the process lives, however many times
 * this thread dispatches. Draining every queue from its own CPU is the fix; it is
 * also simply what the real system does. `upto` is exclusive, so the soak can
 * hold the last CPU back for the killer. */
static pthread_t g_dispatchers[WASMOS_MAX_CPUS];
static uint32_t g_dispatchers_upto;

static void start_dispatchers(uint32_t upto) {
    __atomic_store_n(&g_soak_done, 0u, __ATOMIC_RELEASE);
    g_dispatchers_upto = upto;
    for (uint32_t cpu = 1; cpu < upto; ++cpu) {
        pthread_create(&g_dispatchers[cpu], 0, dispatcher_thread, (void*)(uintptr_t)cpu);
    }
}

static void stop_dispatchers(void) {
    __atomic_store_n(&g_soak_done, 1u, __ATOMIC_RELEASE);
    for (uint32_t cpu = 1; cpu < g_dispatchers_upto; ++cpu) {
        pthread_join(g_dispatchers[cpu], 0);
    }
    g_dispatchers_upto = 0;
}

static void* killer_thread(void* arg) {
    (void)arg;
    be_cpu(KILLER_CPU);
    while (!__atomic_load_n(&g_soak_done, __ATOMIC_ACQUIRE)) {
        uint32_t pid = __atomic_load_n(&g_target_pid, __ATOMIC_ACQUIRE);
        if (pid == 0 || __atomic_load_n(&g_worker_retiring, __ATOMIC_ACQUIRE) == 0u) {
            continue; /* no target, or its worker is not inside the window yet */
        }
        if (process_kill(pid, 0) == 0) {
            __atomic_fetch_add(&g_kills_landed, 1u, __ATOMIC_RELAXED);
        }
        /* Release the worker's spin and stop targeting this pid: one aimed kill
         * per window, not a tight loop on an already-dead process. */
        __atomic_store_n(&g_worker_retiring, 0u, __ATOMIC_RELEASE);
        (void)__atomic_compare_exchange_n(
            &g_target_pid, &pid, 0u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    return 0;
}

/* The bug, driven directly. On the unfixed tree a dispatcher reaches
 * process_set_ready (or process_set_running) with the owner already `exiting`
 * and kpanics; the harness's kpanic aborts, so this case does not report a
 * failure, it kills the binary -- which is exactly what it did in CI.
 *
 * The assertions are deterministic: they must hold after ANY interleaving. Only
 * which interleavings get explored varies, which is why the refusal count is
 * asserted non-zero -- otherwise a run that never entered the window would look
 * like a pass. */
static void s_kill_races_the_lifecycle_transitions(void) {
    pthread_t killer;
    uint32_t rounds_run = 0;
    uint32_t spawn_failures = 0;

    sched_debug_reset();
    __atomic_store_n(&g_target_pid, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_worker_retiring, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_soak_done, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kills_landed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_workers_retired, 0u, __ATOMIC_RELEASE);

    /* CPU 0 stays with this thread: it owns spawning and reaping, so the
     * process table has one producer and the soak cannot exhaust it by racing
     * itself. Every other CPU below the killer runs a scheduler loop. */
    be_cpu(0);
    start_dispatchers(KILLER_CPU); /* the last CPU is the killer's */
    pthread_create(&killer, 0, killer_thread, 0);

    /* Bounded by COMPLETED rounds, not by loop iterations. A spawn can fail for
     * want of a recycled slot -- a reap is refused while any thread of that
     * process is still being dispatched, and under heavy oversubscription (more
     * NCPU than host cores, which is the interesting regime) a dispatch holds its
     * reference for a long wall-clock time, so the table runs short in bursts.
     * Counting attempts instead would make the soak's strength depend on the host
     * core count: a 4-core CI runner at NCPU=16 spent 182 of 300 iterations on
     * failed spawns and did only 118 rounds, while an 10-core dev box did 300.
     * The attempt cap is the liveness guard -- if slots never come back this ends
     * rather than spins -- and `spawn_failures` is reported so the throttling
     * stays visible. */
    uint32_t attempts = 0;
    while (rounds_run < KILL_ROUNDS && attempts < KILL_ROUNDS * 16u) {
        uint32_t pid = 0;

        attempts++;
        if (spawn_race_target(&pid) != 0) {
            spawn_failures++;
            (void)process_schedule_once();
            continue;
        }

        __atomic_store_n(&g_worker_retiring, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_target_pid, pid, __ATOMIC_RELEASE);

        /* Dispatch alongside the other CPUs until this target's exiters have all
         * had a turn (or the bound is hit), then stop aiming at this pid. */
        uint32_t retired_before = __atomic_load_n(&g_workers_retired, __ATOMIC_ACQUIRE);
        for (uint32_t i = 0; i < DISPATCH_BOUND; ++i) {
            (void)process_schedule_once();
            if (__atomic_load_n(&g_workers_retired, __ATOMIC_ACQUIRE) - retired_before >=
                EXITERS_PER_TARGET) {
                break;
            }
        }
        __atomic_store_n(&g_target_pid, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_worker_retiring, 0u, __ATOMIC_RELEASE);

        /* Whether or not the killer got there, the round's process must end up
         * gone -- otherwise the table fills and later rounds stop spawning. */
        (void)process_kill(pid, 0);
        for (uint32_t i = 0; i < 16u; ++i) {
            (void)process_schedule_once();
        }
        process_reap_zombie_pid(pid);
        rounds_run++;
    }

    stop_dispatchers();
    pthread_join(killer, 0);

    uint32_t refused_ready = sched_debug_count(SCHED_DEBUG_SET_READY_EXITING);
    uint32_t refused_running = sched_debug_count(SCHED_DEBUG_SET_RUNNING_EXITING);

    printf("  ... cpus=%u rounds=%u spawn_retries=%u retired=%u kills=%u"
           " set_ready_refused=%u set_running_refused=%u\n",
           (unsigned)NCPU,
           rounds_run,
           spawn_failures,
           __atomic_load_n(&g_workers_retired, __ATOMIC_ACQUIRE),
           __atomic_load_n(&g_kills_landed, __ATOMIC_ACQUIRE),
           refused_ready,
           refused_running);

    /* The soak has to have actually run, or every assertion below is trivially
     * satisfiable. The EVENT counts are the real floor -- retirements and kills are
     * the work this suite is about -- and the round count is only a coarse "the
     * loop made progress" check. Both are set far below what any host produces and
     * exist to catch a soak that silently stopped doing anything.
     *
     * Deliberately not "every round", and deliberately not a FRACTION of them
     * either: how many rounds fit depends on the host's core count, not on the
     * kernel. A reap is refused while any thread of that process is still being
     * dispatched, and the fewer real cores back the NCPU pthreads, the longer
     * each dispatch holds its reference in wall-clock terms, so the process table
     * runs short in bursts. Measured on a 10-core host under 5 concurrent
     * instances (~8x oversubscription): 148-300 rounds against 732-1501
     * retirements. The events stay plentiful; the round count does not.
     *
     * A quarter-of-the-rounds floor was tried and is what this comment already
     * warned against: a CI runner at NCPU=8 reported rounds=73 against the
     * required 75 -- with spawn_retries=4727 and retired=420, so the soak was
     * working hard and the kernel was fine -- while the same commit passed on the
     * run before. The gate then reports the runner's spare capacity, which is the
     * one thing this suite must not assert. Rounds must therefore only witness
     * that the loop turned at all; the event floors below carry the weight. */
    CHECK(rounds_run > 0u, "the soak's loop turned");
    CHECK(__atomic_load_n(&g_workers_retired, __ATOMIC_ACQUIRE) >= 100u,
          "workers retired in quantity");
    CHECK(__atomic_load_n(&g_kills_landed, __ATOMIC_ACQUIRE) >= 20u,
          "the killer landed kills in quantity");

    /* The exploration assertion. Reaching either transition with an owner that is
     * already exiting is the interleaving that used to panic; a non-zero count
     * proves this run entered that window and refused instead of dying, and a
     * zero count means this arm explored nothing and its soak has demonstrated
     * only that the churn does not corrupt anything.
     *
     * Asserted from width 4 up, and REPORTED at width 2, because width 2 does not
     * drive the race hard enough to promise a hit. start_dispatchers(KILLER_CPU)
     * spawns no dispatcher threads at all there -- its loop is `for cpu = 1;
     * cpu < 1` -- so the only dispatcher is this thread, which also owns every
     * spawn, kill and reap and is therefore inside process_schedule_once for a
     * fraction of the run, against a full-time killer. Measured across three CI
     * runs: 0, 2 and 9 refusals at width 2, versus 76-110 at widths 4 and 8. A
     * gate whose verdict is a coin flip reports the runner's scheduling, not the
     * kernel's behaviour, and it already turned a docs-only commit red on main.
     *
     * Nothing is lost by not asserting it here. Widths 4 and 8 assert it on the
     * same code, and the refusal behaviour itself is proved outright by the
     * contract cases above, which cannot miss. What width 2 is really for is the
     * concurrent kill/retire churn against a single dispatcher, and the work
     * counters above are what establish that it ran. */
    if (NCPU >= 4) {
        CHECK(refused_ready + refused_running > 0,
              "a lifecycle transition raced an exit and was refused rather than fatal");
    } else if (refused_ready + refused_running == 0) {
        printf("  ... note: width %u explored no exiting-owner transition this run;"
               " the contract cases cover the branches\n",
               (unsigned)NCPU);
    }
}

/* The same target with no killer: a worker retiring under a healthy owner must
 * still requeue its sibling, and its siblings must still be dispatchable. This
 * is the half the fix must not break -- a set_ready that refused
 * unconditionally would satisfy the case above and silently stop scheduling
 * every multi-threaded process. */
static void s_healthy_owner_still_runs_and_requeues(void) {
    uint32_t pid = 0;

    sched_debug_reset();
    be_cpu(0);
    start_dispatchers(NCPU); /* no killer in this case: every other CPU dispatches */

    CHECK(spawn_race_target(&pid) == 0, "spawned a target with a sibling and a retiring worker");

    uint32_t retired_before = __atomic_load_n(&g_workers_retired, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < HEALTHY_DISPATCH_BOUND; ++i) {
        (void)process_schedule_once();
        if (__atomic_load_n(&g_workers_retired, __ATOMIC_ACQUIRE) != retired_before) {
            break;
        }
    }

    CHECK(__atomic_load_n(&g_workers_retired, __ATOMIC_ACQUIRE) > retired_before,
          "the retiring worker actually ran");

    process_t* proc = process_get(pid);
    CHECK(proc != 0, "the process is still resident");
    if (proc) {
        CHECK(proc->state != PROCESS_STATE_ZOMBIE, "a retiring worker did not kill its owner");
    }
    CHECK(sched_debug_count(SCHED_DEBUG_SET_READY_EXITING) == 0,
          "no ready transition was refused with no kill in flight");
    CHECK(sched_debug_count(SCHED_DEBUG_SET_RUNNING_EXITING) == 0,
          "no dispatch was refused with no kill in flight");
    /* Every dispatch here ends under a healthy owner, so every one of them must
     * leave its thread reachable -- queued, owed an enqueue, or not runnable. This
     * is the invariant a stranded compositor violates in CI, asserted over the
     * hundreds of dispatches this case performs, and it doubles as the guard that
     * the tripwire does not over-report: a false positive on an ordinary dispatch
     * would fail here rather than flooding a CI log. */
    CHECK(sched_debug_count(SCHED_DEBUG_DISPATCH_LEFT_STRANDED) == 0,
          "no dispatch left a runnable thread unreachable under a healthy owner");

    (void)process_kill(pid, 0);
    for (uint32_t i = 0; i < 16u; ++i) {
        (void)process_schedule_once();
    }
    process_reap_zombie_pid(pid);
    stop_dispatchers();
}

/* Every capture of the SMP scheduler stress panic transferred to a SMALL
 * INTEGER: 0x50 raw, and 0x507/0x512 with the higher-half base applied, which
 * lands 2 MiB below __kernel_start where nothing is mapped.
 *
 * These cases pin the PREDICATE the guards ask, and nothing more. They do not
 * establish which transfer carried the bad value, and that is deliberately not
 * claimed: panic_backtrace walks the RBP chain, and a ring-0 context restore
 * returns with `ret` without touching RBP, so the captured backtrace cannot
 * distinguish an indirect call in the scheduler from a context resumed into a
 * bad rip. The guards cover every such transfer rather than a chosen one.
 *
 * The predicate takes its bounds rather than reading the linker symbols so it
 * can be exercised here, where there is no kernel image to bound against.
 *
 * Regression: 2026-10-18-scheduler-transferred-to-a-small-integer */
static void s_entry_pointer_guard_rejects_what_is_not_in_the_image(void) {
    const uint64_t start = 0xffffffff80200000ull;
    const uint64_t end = 0xffffffff80500000ull;

    /* The captured values. The aliased pair are the higher-half alias of a
     * sub-page physical address; 0x50 was captured raw, from a transfer that
     * applies no alias -- which is itself why the guards cover more than one
     * site. */
    CHECK(!process_entry_ptr_in_image(0xffffffff80000512ull, start, end),
          "the captured entry pointer is refused");
    CHECK(!process_entry_ptr_in_image(0xffffffff80000507ull, start, end),
          "the other captured entry pointer is refused");

    /* NULL was already refused by the old test and must stay refused. */
    CHECK(!process_entry_ptr_in_image(0ull, start, end), "null is refused");
    /* Raw, unaliased small integers: the form the most recent capture took. */
    CHECK(!process_entry_ptr_in_image(0x512ull, start, end), "a bare small integer is refused");
    CHECK(!process_entry_ptr_in_image(0x50ull, start, end), "the raw captured value is refused");

    /* A real entry point, and both edges. The guard panics, so a false
     * positive turns a working boot into a dead one: the bounds have to be
     * exact, not approximate. */
    CHECK(process_entry_ptr_in_image(start, start, end), "the first byte of the image is callable");
    CHECK(process_entry_ptr_in_image(start + 0x1234ull, start, end),
          "an address inside the image is callable");
    CHECK(process_entry_ptr_in_image(end - 1ull, start, end),
          "the last byte of the image is callable");
    CHECK(!process_entry_ptr_in_image(end, start, end), "one past the image is refused");
    CHECK(!process_entry_ptr_in_image(start - 1ull, start, end), "one before the image is refused");

    /* A user-space address. The callers skip a ring-3 context before asking --
     * its rip is a user address by construction -- so anything that reaches
     * this predicate is meant to be a kernel address. */
    CHECK(!process_entry_ptr_in_image(0x400000ull, start, end), "a user address is refused");

    /* Degenerate bounds admit nothing, which is what makes a separate
     * fail-closed branch unnecessary rather than merely absent: an empty or
     * inverted range cannot contain anything, so the comparison IS the guard. */
    CHECK(!process_entry_ptr_in_image(start, 0ull, 0ull), "empty bounds refuse");
    CHECK(!process_entry_ptr_in_image(start, end, start), "inverted bounds refuse");
}

/* Regression: 2026-11-16-ctty-lost-at-spawn -- a child that does not want a tty
 * prints where its requester prints, and the process manager looked the
 * requester up by parent_pid only when the child first ran (pm_app_entry). A
 * spawn that replies immediately lets the requester exit and be reaped first;
 * the child then found no parent, took slot 0, and its output became kernel log
 * on vt-1 and COM2 instead of reaching the shell's tty. The slot has to be taken
 * while the requester is the process being served: at spawn. */
static void s_a_child_takes_its_parents_slot_at_spawn(void) {
    uint32_t parent = 0;
    uint32_t child = 0;

    be_cpu(0);
    if (process_spawn("ctty-parent", idle_main, 0, &parent) != 0) {
        CHECK(0, "spawned a parent");
        return;
    }
    process_get(parent)->ctty = 3;
    if (process_spawn_as_parked(parent, "ctty-child", idle_main, 0, &child) != 0) {
        CHECK(0, "spawned a parked child");
        drop_transition_target(parent);
        return;
    }
    /* The requester exits and is reaped before the child is ever unparked. */
    drop_transition_target(parent);
    CHECK(process_get(parent) == 0, "the parent is gone");
    process_t* proc = process_get(child);
    CHECK(proc && proc->ctty == 3, "the child still prints on its parent's slot");

    drop_transition_target(child);
}

/* Regression: 2026-11-20-reused-slot-keeps-ready-gate -- a process slot kept
 * require_explicit_ready from a ready-gated occupant (a service) after its
 * reap, so an app spawned into the slot never latched its implicit READY on
 * its first receive. Under the supervisor that app was killed at its READY
 * deadline on every restart: menu_bar, restarted after the font service, took
 * the font service's slot. */
static void s_a_reused_slot_does_not_keep_the_ready_gate(void) {
    uint32_t parent = 0;
    uint32_t gated = 0;
    uint32_t plain = 0;

    be_cpu(0);
    if (process_spawn("gate-parent", idle_main, 0, &parent) != 0) {
        CHECK(0, "spawned a parent");
        return;
    }
    if (process_spawn_as_ready_gated_parked(parent, "gated", idle_main, 0, &gated) != 0) {
        CHECK(0, "spawned a ready-gated child");
        drop_transition_target(parent);
        return;
    }
    process_t* slot = process_get(gated);
    CHECK(slot && slot->require_explicit_ready, "the service waits for an explicit READY");
    drop_transition_target(gated);
    if (process_spawn_as_parked(parent, "plain", idle_main, 0, &plain) != 0) {
        CHECK(0, "spawned a plain child");
        drop_transition_target(parent);
        return;
    }
    process_t* proc = process_get(plain);
    CHECK(proc == slot, "the plain child reuses the service's slot");
    CHECK(proc && !proc->require_explicit_ready, "and is not ready-gated");
    drop_transition_target(plain);
    drop_transition_target(parent);
}

/* Copies a process_stats_t tag (NUL-padded, not NUL-terminated) into a C
 * string. */
static void stats_tag(const char tag[WASMOS_APP_SUBSYSTEM_TAG_LEN],
                      char out[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1]) {
    memcpy(out, tag, WASMOS_APP_SUBSYSTEM_TAG_LEN);
    out[WASMOS_APP_SUBSYSTEM_TAG_LEN] = '\0';
}

/* Regression: #1265 -- a process carried one tag, so a child a subsystem
 * broker realised reported the host package's runtime (WARP) and nothing could
 * tell the subsystem it ran under (WSCRIPT). The contract checked: a process
 * holds its subsystem tag and its host tag apart, the stats snapshot behind
 * /sys/proc/<pid>/{runtime,host} reports both, a spawn starts both at KERNEL,
 * and a reused slot does not keep its last occupant's. */
static void s_a_process_reports_its_subsystem_and_its_host_apart(void) {
    uint32_t parent = 0;
    uint32_t child = 0;
    uint32_t next = 0;
    const char* name = 0;
    process_stats_t stats;
    char runtime[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];
    char host[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];

    be_cpu(0);
    if (process_spawn("tag-parent", idle_main, 0, &parent) != 0) {
        CHECK(0, "spawned a parent");
        return;
    }
    if (process_spawn_as_parked(parent, "tag-child", idle_main, 0, &child) != 0) {
        CHECK(0, "spawned a parked child");
        drop_transition_target(parent);
        return;
    }
    CHECK(process_stats_for_pid(child, &name, &stats) == 0, "the child is reportable");
    stats_tag(stats.runtime_tag, runtime);
    stats_tag(stats.host_tag, host);
    CHECK(strcmp(runtime, "KERNEL") == 0, "a fresh process runs under the kernel");
    CHECK(strcmp(host, "KERNEL") == 0, "and the kernel hosts it");

    CHECK(process_set_runtime_tag(child, "WSCRIPT") == 0, "the subsystem tag is set");
    CHECK(process_set_host_tag(child, "WARP") == 0, "the host tag is set");
    CHECK(process_stats_for_pid(child, &name, &stats) == 0, "the child is still reportable");
    stats_tag(stats.runtime_tag, runtime);
    stats_tag(stats.host_tag, host);
    CHECK(strcmp(runtime, "WSCRIPT") == 0, "runtime reports the broker's subsystem");
    CHECK(strcmp(host, "WARP") == 0, "host reports the executor that runs it");

    CHECK(process_set_host_tag(child, "TOOLONGTAG") == -1, "an overlong host tag is refused");
    CHECK(process_set_host_tag(0x7fffffffu, "WARP") == -1, "an unknown pid is refused");

    process_t* slot = process_get(child);
    drop_transition_target(child);
    if (process_spawn_as_parked(parent, "tag-next", idle_main, 0, &next) != 0) {
        CHECK(0, "spawned the next child");
        drop_transition_target(parent);
        return;
    }
    CHECK(process_get(next) == slot, "the next child reuses the slot");
    CHECK(process_stats_for_pid(next, &name, &stats) == 0, "the next child is reportable");
    stats_tag(stats.runtime_tag, runtime);
    stats_tag(stats.host_tag, host);
    CHECK(strcmp(runtime, "KERNEL") == 0 && strcmp(host, "KERNEL") == 0,
          "a reused slot starts both tags at KERNEL again");
    drop_transition_target(next);
    drop_transition_target(parent);
}

/* The exit reason travels with the exit status from the point a process ends
 * to whoever collects it (the PROC_IPC_WAIT reply's arg2, PROC_IPC_STATUS's
 * arg3), so a supervisor can tell a crash from a clean stop: a guest may exit
 * with any status, including the -1 and -11 the kernel uses itself.
 *
 * These cases end the process through the dispatcher's real EXITED branch
 * (g_stub_exit_on_dispatch_pid), which is where a staged reason has to survive
 * process_mark_exited, and through process_kill. */

/* Dispatches on every CPU until `pid` is a zombie. Returns 1 once it is. */
static int dispatch_until_zombie(uint32_t pid) {
    for (uint32_t round = 0; round < 256u; ++round) {
        for (uint32_t cpu = 0; cpu < NCPU; ++cpu) {
            be_cpu(cpu);
            (void)process_schedule_once();
            process_t* proc = process_get(pid);
            if (proc && proc->state == PROCESS_STATE_ZOMBIE) {
                be_cpu(0);
                return 1;
            }
        }
    }
    be_cpu(0);
    return 0;
}

static void s_an_exit_publishes_the_reason_it_staged(void) {
    static const struct {
        const char* what;
        int32_t status;
        uint32_t reason;
    } cases[] = {
        {"a clean exit", 0, PROC_EXIT_REASON_EXITED},
        {"an exit with an error status", 3, PROC_EXIT_REASON_EXITED},
        {"a trap", -1, PROC_EXIT_REASON_TRAPPED},
        {"a CPU fault", -11, PROC_EXIT_REASON_FAULTED},
        {"a refused start", -1, PROC_EXIT_REASON_START_FAILED},
    };

    be_cpu(0);
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint32_t pid = 0;
        if (process_spawn("exit-reason", idle_main, 0, &pid) != 0) {
            CHECK(0, "spawned an exit-reason target");
            return;
        }
        process_set_exit(process_get(pid), cases[i].status, cases[i].reason);
        g_stub_exit_on_dispatch_pid = pid;
        int ended = dispatch_until_zombie(pid);
        g_stub_exit_on_dispatch_pid = 0;
        CHECK(ended, cases[i].what);

        int32_t status = 0x7777;
        uint32_t reason = 0x7777u;
        CHECK(process_get_exit_info(pid, &status, &reason) == 0, cases[i].what);
        CHECK(status == cases[i].status, cases[i].what);
        CHECK(reason == cases[i].reason, cases[i].what);
        drop_transition_target(pid);
    }
}

/* An exit path that staged nothing -- an in-kernel process returning EXITED --
 * is a process ending on its own. */
static void s_an_exit_with_nothing_staged_is_exited(void) {
    uint32_t pid = 0;

    be_cpu(0);
    if (process_spawn("exit-unstaged", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned an unstaged target");
        return;
    }
    CHECK(process_get(pid)->exit_reason == PROC_EXIT_REASON_NONE, "a new process has no reason");
    g_stub_exit_on_dispatch_pid = pid;
    CHECK(dispatch_until_zombie(pid), "the unstaged target exited");
    g_stub_exit_on_dispatch_pid = 0;

    int32_t status = 0x7777;
    uint32_t reason = 0;
    CHECK(process_get_exit_info(pid, &status, &reason) == 0, "an unstaged exit is collectable");
    CHECK(status == 0 && reason == PROC_EXIT_REASON_EXITED, "an unstaged exit reads as EXITED 0");
    drop_transition_target(pid);
}

/* A staged exit is not an exit until the process yields EXITED: a kill that
 * lands first ends it, and the record says so. Once it HAS exited, a late kill
 * changes nothing. */
static void s_a_kill_overrides_a_staged_exit_but_not_a_finished_one(void) {
    uint32_t pid = 0;
    int32_t status = 0;
    uint32_t reason = 0;

    be_cpu(0);
    if (process_spawn("kill-staged", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a kill target");
        return;
    }
    CHECK(process_get_exit_info(pid, &status, &reason) == 1, "a live process has no exit info");
    process_set_exit(process_get(pid), -11, PROC_EXIT_REASON_FAULTED);
    CHECK(process_kill(pid, 9) == 0, "the kill landed");
    CHECK(process_get_exit_info(pid, &status, &reason) == 0, "the killed process is collectable");
    CHECK(status == 9 && reason == PROC_EXIT_REASON_KILLED, "the kill replaced the staged exit");
    drop_transition_target(pid);

    if (process_spawn("kill-late", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a late-kill target");
        return;
    }
    process_set_exit(process_get(pid), -1, PROC_EXIT_REASON_TRAPPED);
    g_stub_exit_on_dispatch_pid = pid;
    CHECK(dispatch_until_zombie(pid), "the late-kill target exited");
    g_stub_exit_on_dispatch_pid = 0;
    CHECK(process_kill(pid, 9) == 0, "killing a zombie is accepted");
    CHECK(process_get_exit_info(pid, &status, &reason) == 0, "the zombie is still collectable");
    CHECK(status == -1 && reason == PROC_EXIT_REASON_TRAPPED, "a late kill kept the real exit");
    drop_transition_target(pid);

    CHECK(process_get_exit_info(pid, &status, &reason) == -1, "a reaped pid has no exit info");
}

/* #709: a frame-allocator violation raised while the kernel serves a process
 * ends that process -- kernel.FRAME_VIOLATION, reason KILLED -- once its
 * thread is off the CPU, never while it runs there. The worker raises it from
 * inside its own dispatch, the way a host call would, and returns as if the
 * call had completed: the process must still be marked live at that point
 * and dead after the dispatch. */
static uint32_t g_violation_seen_live;

static process_run_result_t violating_worker(process_t* process, uint32_t tid, void* arg) {
    (void)tid;
    (void)arg;
    process_frame_violation_kill(process->pid);
    g_violation_seen_live = process->state != PROCESS_STATE_ZOMBIE &&
                            !__atomic_load_n(&process->exiting, __ATOMIC_ACQUIRE);
    return PROCESS_RUN_YIELDED;
}

static void s_a_frame_violation_ends_its_process_off_cpu(void) {
    uint32_t pid = 0;
    uint32_t tid = 0;
    int32_t status = 0;
    uint32_t reason = 0;

    be_cpu(0);
    CHECK(process_frame_violation_culprit() == 0,
          "with no process running the culprit is the kernel");
    if (process_spawn("frame-violator", idle_main, 0, &pid) != 0 ||
        process_thread_spawn_worker_internal(pid, "violator", violating_worker, 0, &tid) != 0) {
        CHECK(0, "spawned a violating process");
        return;
    }
    g_violation_seen_live = 0;
    CHECK(dispatch_until_zombie(pid), "the violating process ended");
    CHECK(g_violation_seen_live, "it was not killed while its thread ran");
    CHECK(process_get_exit_info(pid, &status, &reason) == 0, "it is collectable");
    CHECK(status == WASMOS_ERR_KERNEL_FRAME_VIOLATION, "its status is kernel.FRAME_VIOLATION");
    CHECK(reason == PROC_EXIT_REASON_KILLED, "its reason is KILLED");
    drop_transition_target(pid);

    if (process_spawn("frame-reuse", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned into a reused slot");
        return;
    }
    process_t* proc = process_get(pid);
    CHECK(proc && proc->frame_violation == 0, "a reused slot carries no violation");
    drop_transition_target(pid);
}

/* #709: a process reaping its child tears the child's address space
 * down in its own call, and a frame-allocator violation there is the kernel's
 * bookkeeping bug, not the parent's: the culprit inside the teardown is the
 * kernel, while outside it the parent's call is the parent's. */
static void s_a_reap_on_a_processs_behalf_is_kernel_work(void) {
    uint32_t parent_pid = 0;
    uint32_t child_pid = 0;

    be_cpu(0);
    if (process_spawn("reap-parent", idle_main, 0, &parent_pid) != 0 ||
        process_spawn("reap-child", idle_main, 0, &child_pid) != 0) {
        CHECK(0, "spawned a parent and a child");
        return;
    }
    (void)process_kill(child_pid, 0);
    for (uint32_t i = 0; i < 16u; ++i) {
        (void)process_schedule_once();
    }

    process_t* parent = process_get(parent_pid);
    cpu_local_t* cpu = cpu_local();
    process_t* saved_process = cpu->current_process;
    thread_t* saved_thread = cpu->current_thread;
    parent->from_image = 1;
    cpu->current_process = parent;
    cpu->current_thread = thread_get(parent->main_tid);
    CHECK(process_frame_violation_culprit() == parent_pid,
          "a package process's own call is the process's");
    g_stub_culprit_at_destroy = 0xFFFFFFFFu;
    process_reap_zombie_pid(child_pid);
    CHECK(g_stub_culprit_at_destroy == 0, "the child's teardown is the kernel's");
    CHECK(process_frame_violation_culprit() == parent_pid, "and the parent's call is again");
    cpu->current_process = saved_process;
    cpu->current_thread = saved_thread;
    drop_transition_target(parent_pid);
}

/* The reap ends a dying context's borrow DMA mappings, freeing their frames,
 * only when pci_quiesce_context reports the context's device can no longer
 * master, and does it before xfer_buffer_drop_context, which strands whatever
 * is left (docs/architecture/12-dma-transfers.md, "Deterministic teardown").
 * Regression: #850 -- a dying driver's mappings were cleared and their frames
 * freed with no regard to whether its device was still writing them. */
static void reap_and_log_dma_teardown(int quiesce_answer, uint32_t* out_context) {
    uint32_t pid = 0;

    *out_context = 0;
    if (process_spawn("dma-mapper", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a mapper");
        return;
    }
    *out_context = process_get(pid)->context_id;
    (void)process_kill(pid, 0);
    for (uint32_t i = 0; i < 16u; ++i) {
        (void)process_schedule_once();
    }
    g_stub_quiesce_answer = quiesce_answer;
    g_stub_dma_teardown_count = 0;
    process_reap_zombie_pid(pid);
    g_stub_quiesce_answer = 0;
}

static void s_a_reap_frees_dma_frames_only_after_a_quiesce(void) {
    uint32_t ctx = 0;

    be_cpu(0);
    reap_and_log_dma_teardown(1, &ctx);
    CHECK(ctx != 0u && g_stub_dma_teardown_count == 3u, "quiesced: three teardown steps");
    CHECK(g_stub_dma_teardown_log[0].step == STUB_DMA_TEARDOWN_QUIESCE &&
              g_stub_dma_teardown_log[1].step == STUB_DMA_TEARDOWN_RELEASE &&
              g_stub_dma_teardown_log[2].step == STUB_DMA_TEARDOWN_DROP,
          "quiesced: quiesce, then the DMA release, then drop_context");
    CHECK(g_stub_dma_teardown_log[0].context_id == ctx &&
              g_stub_dma_teardown_log[1].context_id == ctx &&
              g_stub_dma_teardown_log[2].context_id == ctx,
          "quiesced: every step names the dying context");

    reap_and_log_dma_teardown(0, &ctx);
    CHECK(ctx != 0u && g_stub_dma_teardown_count == 2u &&
              g_stub_dma_teardown_log[0].step == STUB_DMA_TEARDOWN_QUIESCE &&
              g_stub_dma_teardown_log[1].step == STUB_DMA_TEARDOWN_DROP,
          "not quiesced: no DMA release, so drop_context strands the mappings");
}

/* A watched spawn (PROC_IPC_SPAWN_WATCHED) hands process.c two reserved
 * messages. What the spawner receives is decided here: CHILD_READY once, from
 * the READY latch, and never for a child that ended first; CHILD_EXITED at reap,
 * with the status and reason; nothing twice. The stub records each post and
 * cancel (stubs_process_platform.h); the records are made-up tokens. */
static char g_tok_ready;
static char g_tok_exit;
#define TOK_READY ((struct ipc_owed*)(void*)&g_tok_ready)
#define TOK_EXIT ((struct ipc_owed*)(void*)&g_tok_exit)

static uint32_t spawn_watched(const char* name) {
    uint32_t pid = 0;
    be_cpu(0);
    if (process_spawn(name, idle_main, 0, &pid) != 0) {
        return 0;
    }
    g_stub_owed_count = 0;
    if (process_set_watch(pid, TOK_READY, TOK_EXIT) != 0) {
        drop_transition_target(pid);
        return 0;
    }
    return pid;
}

static void s_a_watched_child_reports_ready_once_then_its_exit(void) {
    uint32_t pid = spawn_watched("watch-ready");
    CHECK(pid != 0, "spawned a watched child");
    if (!pid) {
        return;
    }
    CHECK(process_set_watch(pid, TOK_READY, TOK_EXIT) != 0, "a second watch is refused");

    process_notify_ready(process_get(pid));
    process_notify_ready(process_get(pid));
    CHECK(g_stub_owed_count == 1, "READY was posted exactly once");
    CHECK(g_stub_owed_log[0].owed == TOK_READY && g_stub_owed_log[0].posted &&
              g_stub_owed_log[0].arg0 == pid,
          "READY names the child");
    CHECK(g_stub_owed_log[0].arg1 == IPC_ENDPOINT_NONE,
          "a child that named no liveness endpoint is reported without one");

    CHECK(process_kill(pid, 5) == 0, "the watched child was killed");
    drop_transition_target(pid);
    CHECK(g_stub_owed_count == 2, "the reap posted one more message");
    CHECK(g_stub_owed_log[1].owed == TOK_EXIT && g_stub_owed_log[1].posted &&
              g_stub_owed_log[1].arg0 == pid && g_stub_owed_log[1].arg1 == 5u &&
              g_stub_owed_log[1].arg2 == PROC_EXIT_REASON_KILLED,
          "EXITED carries pid, status and reason");
}

/* A liveness endpoint recorded before READY (PROC_READY_FLAG_LIVENESS, which the
 * PM checks the child owns) travels in CHILD_READY's arg1 to the supervisor. */
static void s_ready_carries_the_liveness_endpoint(void) {
    uint32_t pid = spawn_watched("watch-live");
    CHECK(pid != 0, "spawned a watched child");
    if (!pid) {
        return;
    }
    process_get(pid)->live_endpoint = 77u;
    process_notify_ready(process_get(pid));
    CHECK(g_stub_owed_count == 1 && g_stub_owed_log[0].owed == TOK_READY &&
              g_stub_owed_log[0].arg0 == pid && g_stub_owed_log[0].arg1 == 77u,
          "READY carries the endpoint to probe");
    drop_transition_target(pid);
}

/* A kill the PM makes for the sender of PROC_IPC_KILL is judged by that
 * sender, not by the PM, which is nobody's parent (see
 * tests/test_supervisor.py, 2026-11-19-pm-kill-judged-by-the-pm). */
static void s_a_kill_on_behalf_is_judged_by_its_requester(void) {
    uint32_t parent = 0;
    uint32_t other = 0;
    uint32_t child = 0;
    uint32_t saved = 0;
    int32_t status = 0;
    uint32_t reason = 0;

    be_cpu(0);
    if (process_spawn("kill-parent", idle_main, 0, &parent) != 0 ||
        process_spawn("kill-other", idle_main, 0, &other) != 0 ||
        process_spawn_as(parent, "kill-child", idle_main, 0, &child) != 0) {
        CHECK(0, "spawned the parent, a bystander and the child");
        return;
    }
    /* The current process is a third one, as the PM is when it serves the
     * request. */
    saved = cpu_local()->current_pid;
    cpu_local()->current_pid = other + 1000u;
    CHECK(process_kill_for(other, child, 3, PROC_EXIT_REASON_KILLED) == -1,
          "a bystander cannot kill the child");
    CHECK(process_kill_for(child, child, 3, PROC_EXIT_REASON_KILLED) == -1,
          "nor can the child kill itself through it");
    CHECK(process_get_exit_info(child, &status, &reason) == 1, "the child still runs");
    CHECK(process_kill_for(parent, child, 3, PROC_EXIT_REASON_KILLED) == 0,
          "its parent can, through the PM");
    cpu_local()->current_pid = saved;
    CHECK(process_get_exit_info(child, &status, &reason) == 0 && status == 3 &&
              reason == PROC_EXIT_REASON_KILLED,
          "the child ended killed");
    drop_transition_target(child);
    drop_transition_target(other);
    drop_transition_target(parent);
}

/* A parent stopping a driver whose device is gone records
 * PROC_EXIT_REASON_DEVICE_GONE through the kill; a reason a kill may not
 * record (a trap, a clean exit) is refused and the child keeps running
 * (docs/architecture/43-device-lifecycle.md). */
static void s_a_kill_records_device_gone_and_refuses_other_reasons(void) {
    uint32_t parent = 0;
    uint32_t child = 0;
    uint32_t saved = 0;
    int32_t status = 0;
    uint32_t reason = 0;

    be_cpu(0);
    if (process_spawn("gone-parent", idle_main, 0, &parent) != 0 ||
        process_spawn_as(parent, "gone-child", idle_main, 0, &child) != 0) {
        CHECK(0, "spawned the parent and the child");
        return;
    }
    saved = cpu_local()->current_pid;
    cpu_local()->current_pid = parent + child + 1000u;
    CHECK(process_kill_for(parent, child, 5, PROC_EXIT_REASON_TRAPPED) == -1,
          "a kill cannot record a trap");
    CHECK(process_kill_for(parent, child, 5, PROC_EXIT_REASON_EXITED) == -1, "nor a clean exit");
    CHECK(process_get_exit_info(child, &status, &reason) == 1, "the child still runs");
    CHECK(process_kill_for(parent, child, 5, PROC_EXIT_REASON_DEVICE_GONE) == 0,
          "its parent stops it for its device");
    cpu_local()->current_pid = saved;
    CHECK(process_get_exit_info(child, &status, &reason) == 0 && status == 5 &&
              reason == PROC_EXIT_REASON_DEVICE_GONE,
          "the child ended device gone");
    drop_transition_target(child);
    drop_transition_target(parent);
}

/* The reasons a process may record ending itself are EXITED and DEVICE_GONE,
 * and START_FAILED only before it announced readiness; the others are
 * recorded only by whoever caused them. */
static void s_a_self_exit_may_record_exited_or_device_gone_only(void) {
    static process_t starting;
    static process_t ready;
    starting.ready = 0;
    ready.ready = 1;
    CHECK(process_exit_reason_self_ok(&ready, PROC_EXIT_REASON_EXITED), "EXITED");
    CHECK(process_exit_reason_self_ok(&ready, PROC_EXIT_REASON_DEVICE_GONE), "DEVICE_GONE");
    CHECK(!process_exit_reason_self_ok(&ready, PROC_EXIT_REASON_NONE), "not NONE");
    CHECK(!process_exit_reason_self_ok(&ready, PROC_EXIT_REASON_TRAPPED), "not TRAPPED");
    CHECK(!process_exit_reason_self_ok(&ready, PROC_EXIT_REASON_FAULTED), "not FAULTED");
    CHECK(!process_exit_reason_self_ok(&ready, PROC_EXIT_REASON_KILLED), "not KILLED");
    CHECK(!process_exit_reason_self_ok(&ready, PROC_EXIT_REASON_START_FAILED),
          "not START_FAILED once ready");
    CHECK(process_exit_reason_self_ok(&starting, PROC_EXIT_REASON_START_FAILED),
          "START_FAILED before ready");
    CHECK(!process_exit_reason_self_ok(NULL, PROC_EXIT_REASON_START_FAILED),
          "not START_FAILED without a process");
    CHECK(!process_exit_reason_self_ok(&ready, PROC_EXIT_REASON_DEVICE_GONE + 1u),
          "not an unknown one");
}

/* process_enter_user refuses, and returns, before anything is entered: with
 * no calling process or a thread not its own (NO_CALLER), a zero pc or sp
 * (INVAL), a kernel stack below the shared kernel half, and a root whose low
 * slot cannot be stripped or verified or that cannot be switched to
 * (ADDRESS_SPACE). A refused entry leaves the thread's root and the process's
 * user-mode bit as they were. The stub arch_user_enter aborts, so an entry
 * that is not refused ends the test. */
static void s_a_refused_user_entry_returns_its_reason(void) {
    uint32_t pid = 0;
    uint32_t other_pid = 0;
    be_cpu(0);
    if (process_spawn("enter-user", idle_main, 0, &pid) != 0 ||
        process_spawn("enter-other", idle_main, 0, &other_pid) != 0) {
        CHECK(0, "spawned the entering process and another");
        return;
    }
    process_t* proc = process_get(pid);
    thread_t* thread = thread_get(proc->main_tid);
    thread_t* other = thread_get(process_get(other_pid)->main_tid);
    cpu_local_t* cpu = cpu_local();
    process_t* saved_process = cpu->current_process;
    thread_t* saved_thread = cpu->current_thread;
    const uint64_t pc = 0x8800001000ull;
    const uint64_t sp = 0x8700010000ull;

    cpu->current_process = proc;
    cpu->current_thread = 0;
    CHECK(process_enter_user(pc, sp, 0) == WASMOS_ERR_KERNEL_NO_CALLER, "no thread is NO_CALLER");
    CHECK(native_driver_enter_ring3(pc, sp) == WASMOS_ERR_APP_ENTRY_START_FUNCTION,
          "the native entry call maps NO_CALLER to app_entry START_FUNCTION");
    cpu->current_thread = other;
    CHECK(process_enter_user(pc, sp, 0) == WASMOS_ERR_KERNEL_NO_CALLER,
          "another process's thread is NO_CALLER");
    cpu->current_thread = thread;
    CHECK(process_enter_user(0, sp, 0) == WASMOS_INVAL, "a zero pc is INVAL");
    CHECK(native_driver_enter_ring3(0, sp) == WASMOS_ERR_APP_ENTRY_START_FUNCTION,
          "the native entry call maps INVAL to app_entry START_FUNCTION");
    CHECK(process_enter_user(pc, 0, 0) == WASMOS_INVAL, "a zero sp is INVAL");

    /* Host stacks lie below the kernel half. */
    CHECK(process_enter_user(pc, sp, 0) == WASMOS_ERR_PROCESS_ADDRESS_SPACE,
          "a kernel stack below the shared kernel half is ADDRESS_SPACE");

    const uintptr_t saved_kstack_top = thread->kstack_top;
    const uintptr_t saved_stack_base = proc->stack_base;
    thread->kstack_top = (uintptr_t)KERNEL_SHARED_VA_MIN + 0x10000u;
    proc->stack_base = (uintptr_t)KERNEL_SHARED_VA_MIN;
    /* A root other than the process's, so a refusal that left the
     * process's root recorded is seen. */
    const uint64_t saved_root = thread->ctx.root_table;
    const uint64_t kernel_root = 0x7000u;
    thread->ctx.root_table = kernel_root;
    uint32_t* const steps[] = {
        &g_stub_fail_strip_low_slot, &g_stub_fail_verify_low_slot, &g_stub_fail_switch_root};
    for (uint32_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        *steps[i] = 1;
        CHECK(process_enter_user(pc, sp, 0) == WASMOS_ERR_PROCESS_ADDRESS_SPACE,
              "a failed address-space step is ADDRESS_SPACE");
        CHECK(native_driver_enter_ring3(pc, sp) == WASMOS_ERR_APP_ENTRY_START_FUNCTION,
              "which the native entry call maps to app_entry START_FUNCTION");
        *steps[i] = 0;
        CHECK(thread->ctx.root_table == kernel_root, "and leaves the thread's root");
        CHECK(proc->user_mode == 0u, "and the process not in user mode");
    }
    thread->ctx.root_table = saved_root;
    thread->kstack_top = saved_kstack_top;
    proc->stack_base = saved_stack_base;
    cpu->current_process = saved_process;
    cpu->current_thread = saved_thread;
    drop_transition_target(pid);
    drop_transition_target(other_pid);
}

static uint32_t g_wait_window_victim;

static void kill_inside_the_wait_window(uint32_t target_pid) {
    if (target_pid == g_wait_window_victim) {
        (void)process_kill(target_pid, 7);
    }
}

/* Regression: 2026-11-25-process-wait-lost-wakeup -- process_wait tested
 * "is the child a zombie yet", then parked the caller and only afterwards named
 * the child it waits for. A child that ended between the test and that store
 * ran process_wake_waiters while the parent was not yet BLOCKED on it, found no
 * waiter, and woke nobody; the parent then parked on a zombie for good. A
 * syscall WAIT (the CLI collecting a foreground child on another CPU) hung
 * forever on SMP. The kill is injected at exactly that point through
 * process_test_wait_window. */
static void s_a_child_ending_inside_the_wait_still_wakes_its_parent(void) {
    uint32_t parent = 0;
    uint32_t child = 0;
    int32_t status = 0;

    be_cpu(0);
    if (process_spawn("wait-parent", idle_main, 0, &parent) != 0 ||
        process_spawn_as(parent, "wait-child", idle_main, 0, &child) != 0) {
        CHECK(0, "spawned a parent and its child");
        return;
    }
    process_t* proc = process_get(parent);
    thread_t* waiter = proc ? thread_get(proc->main_tid) : 0;
    CHECK(waiter != 0, "the parent has a main thread");
    if (!waiter) {
        drop_transition_target(child);
        drop_transition_target(parent);
        return;
    }

    g_wait_window_victim = child;
    process_test_wait_window = kill_inside_the_wait_window;
    int rc = process_wait(proc, child, &status);
    process_test_wait_window = 0;
    g_wait_window_victim = 0;

    process_t* ended = process_get(child);
    CHECK(rc == 1, "the parent was parked to retry");
    CHECK(ended && ended->state == PROCESS_STATE_ZOMBIE, "the child ended inside the window");
    CHECK(waiter->state != THREAD_STATE_BLOCKED,
          "the parent is runnable, not parked on a child that already ended");

    rc = process_wait(proc, child, &status);
    CHECK(rc == 0 && status == 7, "the retry collects the child's exit");
    drop_transition_target(parent);
}

/* Regression: #727 -- the WAIT and THREAD_CREATE syscalls hand the results of
 * process_wait and process_thread_spawn_user_internal to ring 3 unchanged, so
 * each refusal of theirs is a distinct packed code a ring-3 caller can tell
 * apart: INVAL for a bad argument, NO_SUCH_PROCESS, NOT_PARENT, NO_CALLER. */
static void s_wait_and_user_thread_spawn_refusals_are_distinct(void) {
    uint32_t parent = 0;
    uint32_t child = 0;
    uint32_t stranger = 0;
    uint32_t tid = 0;
    int32_t status = 0;

    be_cpu(0);
    if (process_spawn("refuse-parent", idle_main, 0, &parent) != 0 ||
        process_spawn_as(parent, "refuse-child", idle_main, 0, &child) != 0 ||
        process_spawn("refuse-stranger", idle_main, 0, &stranger) != 0) {
        CHECK(0, "spawned a parent, its child and an unrelated process");
        return;
    }
    process_t* proc = process_get(parent);
    CHECK(process_wait(proc, 0, &status) == WASMOS_INVAL, "waiting on pid 0 is INVAL");
    CHECK(process_wait(proc, parent, &status) == WASMOS_INVAL, "waiting on itself is INVAL");
    CHECK(process_wait(proc, 0x7FFFFFF0u, &status) == WASMOS_ERR_KERNEL_NO_SUCH_PROCESS,
          "waiting on an unknown pid is NO_SUCH_PROCESS");
    CHECK(process_wait(proc, stranger, &status) == WASMOS_ERR_KERNEL_NOT_PARENT,
          "waiting on another's process is NOT_PARENT");

    CHECK(process_thread_spawn_user_internal(parent, "t", 0, 0x1000u, &tid) == WASMOS_INVAL,
          "a user thread with no entry is INVAL");
    CHECK(process_thread_spawn_user_internal(parent, "t", 0x1000u, 0, &tid) == WASMOS_INVAL,
          "a user thread with no stack is INVAL");
    CHECK(process_thread_spawn_user_internal(0x7FFFFFF0u, "t", 0x1000u, 0x2000u, &tid) ==
              WASMOS_ERR_KERNEL_NO_CALLER,
          "a user thread for an unknown owner is NO_CALLER");
    drop_transition_target(stranger);
    drop_transition_target(child);
    drop_transition_target(parent);
}

static process_run_result_t retire_at_once_worker(process_t* process, uint32_t tid, void* arg) {
    (void)process;
    (void)tid;
    (void)arg;
    return PROCESS_RUN_THREAD_EXITED;
}

static uint32_t g_join_window_victim;
static uint32_t g_retire_go;           /* start barrier: set by the hook */
static uint32_t g_join_window_reached; /* the hook ran inside the window */

/* CPU 1, on its own pthread: held at the start barrier until the joiner is
 * inside its window, then dispatches until the joined thread has retired. CPU 0
 * is never touched -- the joiner is its current thread. */
/* The CPU whose ready queue holds `t`, when that is not CPU 0 (the joiner's);
 * otherwise CPU 1, which takes it by work-stealing. Which CPU a new thread is
 * queued on follows the spawns before it, so the retirer cannot assume one.
 * Regression: #736 -- a retirer fixed to CPU 1 never dispatched a target queued
 * elsewhere, and the join parked on a live thread. */
static uint32_t retirer_cpu_for(const thread_t* t) {
    const cpu_sched_t* rq = __atomic_load_n(&t->rq, __ATOMIC_ACQUIRE);
    for (uint32_t i = 1; i < WASMOS_MAX_CPUS; ++i) {
        if (rq == &g_cpus[i].sched) {
            return i;
        }
    }
    return 1u;
}

static void* retirer_cpu(void* arg) {
    uint32_t target_tid = (uint32_t)(uintptr_t)arg;
    be_cpu(1);
    while (!__atomic_load_n(&g_retire_go, __ATOMIC_ACQUIRE)) {
    }
    for (uint32_t round = 0; round < 4096u; ++round) {
        thread_t* t = thread_get(target_tid);
        if (!t || t->state == THREAD_STATE_ZOMBIE) {
            break;
        }
        be_cpu(retirer_cpu_for(t));
        (void)process_schedule_once();
    }
    return NULL;
}

/* Runs inside process_thread_join's window, with its join lock held. Releases
 * the retirer and gives it ample time (~20 ms) to retire the target: with the
 * hand-off serialised the retirement waits for the join to register and this
 * simply times out; without it the target retires right here, before the
 * joiner is registered. */
static void let_the_target_retire_inside_the_join(uint32_t target_tid) {
    const struct timespec tick = {0, 1000}; /* 1 us */
    if (target_tid != g_join_window_victim) {
        return;
    }
    __atomic_store_n(&g_join_window_reached, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_retire_go, 1u, __ATOMIC_RELEASE);
    for (uint32_t spin = 0; spin < 20000u; ++spin) {
        thread_t* t = thread_get(target_tid);
        if (!t || t->state == THREAD_STATE_ZOMBIE) {
            break;
        }
        nanosleep(&tick, NULL);
    }
}

/* Regression: 2026-11-25-thread-join-lost-wakeup -- process_thread_join tested
 * "has the target exited", then registered itself as the target's joiner and
 * parked. A target that exited between the two found no joiner to wake, and the
 * joiner parked on a zombie for good: a guest thread_join hung forever on SMP.
 * Another CPU (a second pthread) retires the target while the joiner is inside
 * that interval (process_test_join_window); the case fails if the interval is
 * not protected against a concurrent exit. */
static void s_a_thread_exiting_inside_the_join_still_wakes_its_joiner(void) {
    uint32_t pid = 0;
    uint32_t caller_tid = 0;
    uint32_t target_tid = 0;
    int32_t status = 0;

    be_cpu(0);
    if (process_spawn("join-owner", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned the owner");
        return;
    }
    if (process_thread_spawn_worker_internal(pid, "joiner", sibling_worker, 0, &caller_tid) != 0 ||
        process_thread_spawn_worker_internal(
            pid, "joined", retire_at_once_worker, 0, &target_tid) != 0) {
        CHECK(0, "spawned the joiner and the joined thread");
        drop_transition_target(pid);
        return;
    }
    thread_t* caller = thread_get(caller_tid);
    cpu_sched_remove_thread(caller);
    cpu_local()->current_thread = caller;

    pthread_t retirer;
    g_retire_go = 0;
    g_join_window_reached = 0;
    g_join_window_victim = target_tid;
    process_test_join_window = let_the_target_retire_inside_the_join;
    if (pthread_create(&retirer, NULL, retirer_cpu, (void*)(uintptr_t)target_tid) != 0) {
        CHECK(0, "started the retiring CPU");
        process_test_join_window = 0;
        cpu_local()->current_thread = 0;
        drop_transition_target(pid);
        return;
    }
    int rc = process_thread_join(process_get(pid), target_tid, &status);
    process_test_join_window = 0;
    /* Released here too, so a join that never reached the window cannot leave
     * the retirer waiting forever; the check below fails that run. */
    __atomic_store_n(&g_retire_go, 1u, __ATOMIC_RELEASE);
    pthread_join(retirer, NULL);
    g_join_window_victim = 0;
    CHECK(g_join_window_reached, "the join reached its window before the target retired");

    /* Either the join saw the exit and collected it at once, or it parked and
     * was woken; what must never happen is a joiner parked on a thread that
     * already exited. */
    if (rc == 1) {
        CHECK(caller->state != THREAD_STATE_BLOCKED,
              "the joiner is runnable, not parked on a thread that already exited");
        rc = process_thread_join(process_get(pid), target_tid, &status);
    }
    CHECK(rc == 0, "the join collects the exit");
    CHECK(thread_get(target_tid) == 0, "and releases the thread's slot");
    cpu_local()->current_thread = 0;
    drop_transition_target(pid);
}

/* The child dies before it ever latches READY: the spawner hears only of the
 * exit, and the READY record is given back rather than leaked. */
static void s_a_child_that_dies_first_reports_only_its_exit(void) {
    uint32_t pid = spawn_watched("watch-dies");
    CHECK(pid != 0, "spawned a watched child");
    if (!pid) {
        return;
    }
    process_set_exit(process_get(pid), -11, PROC_EXIT_REASON_FAULTED);
    g_stub_exit_on_dispatch_pid = pid;
    CHECK(dispatch_until_zombie(pid), "the child exited");
    g_stub_exit_on_dispatch_pid = 0;
    /* A READY that arrives once the process is dying is not earned. */
    process_notify_ready(process_get(pid));
    CHECK(g_stub_owed_count == 0, "nothing is posted before the reap");

    drop_transition_target(pid);
    CHECK(g_stub_owed_count == 2, "the reap settled both records");
    CHECK(g_stub_owed_log[0].owed == TOK_READY && !g_stub_owed_log[0].posted,
          "the unearned READY was cancelled");
    CHECK(g_stub_owed_log[1].owed == TOK_EXIT && g_stub_owed_log[1].posted &&
              g_stub_owed_log[1].arg1 == (uint32_t)-11 &&
              g_stub_owed_log[1].arg2 == PROC_EXIT_REASON_FAULTED,
          "EXITED carries the fault");
}

/* An unwatched process posts and cancels nothing. */
static void s_an_unwatched_process_owes_nothing(void) {
    uint32_t pid = 0;
    be_cpu(0);
    if (process_spawn("watch-none", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned an unwatched process");
        return;
    }
    g_stub_owed_count = 0;
    process_notify_ready(process_get(pid));
    drop_transition_target(pid);
    CHECK(g_stub_owed_count == 0, "an unwatched process owes no message");
}

/* Regression: 2026-11-26-spawn-slot-leak -- a spawn that failed after claiming
 * its process slot returned without putting the slot back. The claim moves the
 * slot to NEW, find_slot reclaims only UNUSED and DEAD, and nothing moved a
 * failed NEW slot on, so each failure stranded one slot for the life of the
 * kernel -- with its mm context on the paths that had created one. Enough
 * failures, from a spawner retrying under memory pressure, left no slot for
 * any later spawn.
 *
 * Fails a spawn at each point after the claim, FAILED_SPAWNS times while the
 * table cannot grow (more than it has slots), then expects a spawn to succeed,
 * and every context and every frame the failed spawns took to have been given
 * back. Growth is held off because a growable table would otherwise absorb a
 * leaked slot by adding a chunk. A failed guard-page unmap is
 * one of those points: the stack it was cutting guards into is not yet the
 * slot's, so only the allocator can give it back. */
#define FAILED_SPAWNS 1024u

static void s_a_failed_spawn_gives_its_slot_back(void) {
    struct {
        const char* where;
        uint32_t* knob;
    } points[] = {
        {"creating the mm context", &g_stub_fail_mm_create},
        {"cloning the low slot", &g_stub_fail_clone_low_slot},
        {"allocating the stack", &g_stub_fail_pfa_alloc},
        {"unmapping a stack guard page", &g_stub_fail_guard_unmap},
    };
    be_cpu(0);
    for (uint32_t p = 0; p < sizeof(points) / sizeof(points[0]); ++p) {
        uint32_t failed = 0;
        uint32_t created = g_stub_mm_created;
        uint32_t destroyed = g_stub_mm_destroyed;
        uint64_t frames_allocated = g_stub_pfa_pages_allocated;
        uint64_t frames_freed = g_stub_pfa_pages_freed;
        *points[p].knob = 1;
        g_ktable_test_fail_alloc = 1;
        for (uint32_t i = 0; i < FAILED_SPAWNS; ++i) {
            uint32_t pid = 0;
            if (process_spawn("spawn-fails", idle_main, 0, &pid) != 0) {
                failed++;
            }
        }
        *points[p].knob = 0;
        uint64_t frames_held = (g_stub_pfa_pages_allocated - frames_allocated) -
                               (g_stub_pfa_pages_freed - frames_freed);
        uint32_t pid = 0;
        int rc = process_spawn("spawn-after", idle_main, 0, &pid);
        g_ktable_test_fail_alloc = 0;
        printf("  spawn failing at %s: %u failed, then rc=%d, contexts %u created %u destroyed\n",
               points[p].where,
               failed,
               rc,
               g_stub_mm_created - created,
               g_stub_mm_destroyed - destroyed);
        CHECK(failed == FAILED_SPAWNS, "every injected failure failed the spawn");
        CHECK(rc == 0, "a spawn after the failures still finds a slot");
        CHECK(g_stub_mm_created - created == g_stub_mm_destroyed - destroyed + (rc == 0 ? 1u : 0u),
              "every context a failed spawn created was destroyed");
        if (frames_held != 0) {
            printf("  ... and %llu frames the failed spawns took were not freed\n",
                   (unsigned long long)frames_held);
        }
        CHECK(frames_held == 0, "every frame a failed spawn allocated was freed");
        if (rc == 0) {
            drop_transition_target(pid);
        }
    }
}

/* Regression: #617 -- every failed step of a spawn returned -1, so the process
 * manager could only answer proc_spawn.SPAWN_FAILED and a requester could not
 * tell a full process table from a failed stack allocation. Each step returns
 * its own WASMOS_ERR_PROCESS_* code (process.h, "Spawn family"), which the
 * process manager carries as the cause under SPAWN_FAILED.
 *
 * Drives each injected failure, a name past PROCESS_NAME_MAX, a process table
 * and a thread table that cannot grow (g_ktable_test_fail_alloc: no memory for
 * another chunk), and expects a spawn after each to succeed. */
static void s_a_failed_spawn_names_the_step_it_failed_at(void) {
    struct {
        const char* where;
        uint32_t* knob;
        int32_t code;
    } points[] = {
        {"creating the mm context", &g_stub_fail_mm_create, WASMOS_ERR_PROCESS_ADDRESS_SPACE},
        {"cloning the low slot", &g_stub_fail_clone_low_slot, WASMOS_ERR_PROCESS_ADDRESS_SPACE},
        {"allocating the stack", &g_stub_fail_pfa_alloc, WASMOS_ERR_PROCESS_KERNEL_STACK},
        {"unmapping a stack guard page", &g_stub_fail_guard_unmap, WASMOS_ERR_PROCESS_KERNEL_STACK},
    };
    char long_name[PROCESS_NAME_MAX + 1];
    static uint32_t pids[4096];
    uint32_t spawned = 0;
    uint32_t pid = 0;
    int rc = 0;

    be_cpu(0);
    for (uint32_t p = 0; p < sizeof(points) / sizeof(points[0]); ++p) {
        *points[p].knob = 1;
        rc = process_spawn("spawn-fails", idle_main, 0, &pid);
        *points[p].knob = 0;
        printf(
            "  spawn failing at %s: rc=%d (%s)\n", points[p].where, rc, wasmos_error_code_name(rc));
        CHECK(rc == points[p].code, "a failed step answers with its own code");
    }

    memset(long_name, 'n', sizeof(long_name) - 1u);
    long_name[sizeof(long_name) - 1u] = '\0';
    rc = process_spawn(long_name, idle_main, 0, &pid);
    CHECK(rc == WASMOS_ERR_PROCESS_NAME_TOO_LONG, "a name past PROCESS_NAME_MAX is NAME_TOO_LONG");

    /* Fill the process table while it cannot grow. */
    rc = 0;
    g_ktable_test_fail_alloc = 1;
    while (rc == 0 && spawned < sizeof(pids) / sizeof(pids[0])) {
        rc = process_spawn_as_parked(0, "fill", idle_main, 0, &pids[spawned]);
        if (rc == 0) {
            spawned++;
        }
    }
    g_ktable_test_fail_alloc = 0;
    printf("  table full after %u spawns: rc=%d (%s)\n", spawned, rc, wasmos_error_code_name(rc));
    CHECK(rc == WASMOS_ERR_PROCESS_TABLE_FULL,
          "a spawn into a full process table that cannot grow is TABLE_FULL");
    for (uint32_t i = 0; i < spawned; ++i) {
        drop_transition_target(pids[i]);
    }

    /* Fill the thread table with threads of one process while it cannot grow. */
    uint32_t owner = 0;
    if (process_spawn_as_parked(0, "thread-owner", idle_main, 0, &owner) != 0) {
        CHECK(0, "spawned the thread owner");
        return;
    }
    int thread_rc = 0;
    uint32_t threads = 0;
    g_ktable_test_fail_alloc = 1;
    while (thread_rc == 0 && threads < 4096u) {
        uint32_t tid = 0;
        thread_rc =
            thread_spawn_in_owner(owner, "fill", THREAD_STATE_BLOCKED, THREAD_BLOCK_NONE, &tid);
        if (thread_rc == 0) {
            threads++;
        }
    }
    CHECK(thread_rc == WASMOS_ERR_PROCESS_THREAD_TABLE_FULL,
          "a thread into a full thread table that cannot grow is THREAD_TABLE_FULL");
    rc = process_spawn("no-thread", idle_main, 0, &pid);
    g_ktable_test_fail_alloc = 0;
    printf("  thread table full after %u threads: spawn rc=%d (%s)\n",
           threads,
           rc,
           wasmos_error_code_name(rc));
    CHECK(rc == WASMOS_ERR_PROCESS_THREAD_TABLE_FULL,
          "a spawn whose main thread finds the thread table full is THREAD_TABLE_FULL");
    drop_transition_target(owner);

    rc = process_spawn("spawn-after", idle_main, 0, &pid);
    CHECK(rc == 0, "a spawn after the failures succeeds");
    if (rc == 0) {
        drop_transition_target(pid);
    }
}

/* Regression: #183 -- the process table was a fixed array of 64 slots and the
 * thread table one of 128, so the 64th live process and the 128th live thread
 * were refused (process.TABLE_FULL, process.THREAD_TABLE_FULL) on a machine
 * with memory to spare: a desktop with a few apps open ran out, and the
 * Terminal could not start its shell.
 *
 * Spawns several times the old process count and, in one owner, several times
 * the old thread count, and expects every one to succeed. While the tables
 * grow, a second host thread reads them without a lock, as the dispatch path
 * and sched_timeout_check do: it resolves the first pid and the newest one
 * spawned through process_get, and walks thread_table_at to the first NULL
 * looking for the newest thread. The newest of each sits in the chunk grown
 * last, so the walk crosses every published chunk and directory; every process
 * and thread must be found, at the address it had when spawned (process.h: a
 * process_t* stays valid while the process lives; cpu_local caches one). */
#define GROW_PROCESSES 200u
#define GROW_THREADS 400u

static uint32_t g_grow_pids[GROW_PROCESSES];
static process_t* g_grow_procs[GROW_PROCESSES];
static uint32_t g_grow_tids[GROW_THREADS];
static thread_t* g_grow_threads[GROW_THREADS];
/* Count of entries of g_grow_procs / g_grow_threads the watcher may read;
 * stored with release after the entry is written. */
static uint32_t g_grow_procs_published;
static uint32_t g_grow_threads_published;
static volatile int g_grow_done;
static uint32_t g_grow_moves;
static uint32_t g_grow_thread_misses;
static uint64_t g_grow_lookups;
static uint64_t g_grow_walk_slots;

static void* grow_watcher(void* arg) {
    (void)arg;
    while (!__atomic_load_n(&g_grow_done, __ATOMIC_ACQUIRE)) {
        uint32_t np = __atomic_load_n(&g_grow_procs_published, __ATOMIC_ACQUIRE);
        if (np > 0) {
            if (process_get(g_grow_pids[0]) != g_grow_procs[0]) {
                g_grow_moves++;
            }
            if (process_get(g_grow_pids[np - 1u]) != g_grow_procs[np - 1u]) {
                g_grow_moves++;
            }
            g_grow_lookups += 2u;
        }
        uint32_t nt = __atomic_load_n(&g_grow_threads_published, __ATOMIC_ACQUIRE);
        if (nt > 0) {
            thread_t* newest = g_grow_threads[nt - 1u];
            int found = 0;
            thread_t* t = 0;
            for (uint32_t i = 0; (t = thread_table_at(i)) != 0; ++i) {
                g_grow_walk_slots++;
                if (t == newest) {
                    found = 1;
                }
            }
            if (!found) {
                g_grow_thread_misses++;
            }
        }
    }
    return 0;
}

static void s_the_tables_grow_past_their_first_chunks(void) {
    uint32_t* pids = g_grow_pids;
    process_t** procs = g_grow_procs;
    uint32_t* tids = g_grow_tids;
    thread_t** threads = g_grow_threads;
    uint32_t spawned = 0;
    uint32_t spawned_threads = 0;
    int rc = 0;
    pthread_t watcher;

    be_cpu(0);
    rc = process_spawn_as_parked(0, "grow", idle_main, 0, &pids[0]);
    CHECK(rc == 0, "the first process spawns");
    if (rc != 0) {
        return;
    }
    procs[0] = process_get(pids[0]);
    spawned = 1;
    g_grow_done = 0;
    g_grow_moves = 0;
    g_grow_thread_misses = 0;
    g_grow_lookups = 0;
    g_grow_walk_slots = 0;
    g_grow_threads_published = 0;
    __atomic_store_n(&g_grow_procs_published, 1u, __ATOMIC_RELEASE);
    pthread_create(&watcher, 0, grow_watcher, 0);

    while (spawned < GROW_PROCESSES) {
        rc = process_spawn_as_parked(0, "grow", idle_main, 0, &pids[spawned]);
        if (rc != 0) {
            break;
        }
        procs[spawned] = process_get(pids[spawned]);
        spawned++;
        __atomic_store_n(&g_grow_procs_published, spawned, __ATOMIC_RELEASE);
    }
    printf("  %u of %u processes spawned (last rc=%d %s)\n",
           spawned,
           GROW_PROCESSES,
           rc,
           wasmos_error_code_name(rc));
    CHECK(spawned == GROW_PROCESSES, "every process past the first chunk spawns");

    uint32_t owner = spawned > 0 ? pids[0] : 0;
    int thread_rc = 0;
    while (spawned_threads < GROW_THREADS) {
        thread_rc = thread_spawn_in_owner(
            owner, "grow", THREAD_STATE_BLOCKED, THREAD_BLOCK_NONE, &tids[spawned_threads]);
        if (thread_rc != 0) {
            break;
        }
        threads[spawned_threads] = thread_get(tids[spawned_threads]);
        spawned_threads++;
        __atomic_store_n(&g_grow_threads_published, spawned_threads, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_grow_done, 1, __ATOMIC_RELEASE);
    pthread_join(watcher, 0);
    printf("  %u of %u threads spawned (last rc=%d %s); %llu lock-free pid lookups, %u moved; "
           "%llu thread slots walked, newest missed %u times\n",
           spawned_threads,
           GROW_THREADS,
           thread_rc,
           wasmos_error_code_name(thread_rc),
           (unsigned long long)g_grow_lookups,
           g_grow_moves,
           (unsigned long long)g_grow_walk_slots,
           g_grow_thread_misses);
    CHECK(spawned_threads == GROW_THREADS, "every thread past the first chunk spawns");
    CHECK(g_grow_moves == 0,
          "the first and the newest process resolve to their own address while the table grows");
    CHECK(g_grow_walk_slots > 0 && g_grow_thread_misses == 0,
          "a lock-free walk of the thread table finds the newest thread while the table grows");

    uint32_t moved = 0;
    for (uint32_t i = 0; i < spawned; ++i) {
        if (process_get(pids[i]) != procs[i] || !procs[i] || procs[i]->pid != pids[i]) {
            moved++;
        }
    }
    for (uint32_t i = 0; i < spawned_threads; ++i) {
        if (thread_get(tids[i]) != threads[i] || !threads[i] || threads[i]->tid != tids[i]) {
            moved++;
        }
    }
    CHECK(moved == 0, "every process and thread keeps its address and id after the growth");

    for (uint32_t i = 0; i < spawned; ++i) {
        drop_transition_target(pids[i]);
    }
    uint32_t pid = 0;
    rc = process_spawn("grow-after", idle_main, 0, &pid);
    CHECK(rc == 0, "a spawn after the drop succeeds");
    if (rc == 0) {
        drop_transition_target(pid);
    }
}

/* What the switch hook saw from inside the dispatch of the user-mode thread. */
static uint32_t g_r3_hook_pid;
static uint32_t g_r3_hook_hits;
static uint64_t g_r3_resume_kernel_sp;
static uint64_t g_r3_entry_stack;
static uint8_t* g_r3_fp_area;
static int g_r3_preempted;
static uint64_t g_r3_preempt_sp;

/* A timer interrupt taken from the dispatched thread's user code, the moment it
 * is resumed: the frame a ring-3 tick hands process_preempt_from_irq. */
static void r3_entry_hook(process_context_t* in) {
    if (cpu_local()->current_pid != g_r3_hook_pid) {
        return;
    }
    g_r3_hook_hits++;
    g_r3_resume_kernel_sp = arch_context_kernel_sp(in);
    g_r3_entry_stack = g_stub_kernel_stack;
    g_r3_fp_area = g_stub_user_fp_area;

    irq_frame_t frame;
    memset(&frame, 0, sizeof(frame));
#if defined(WASMOS_ARCH_AARCH64)
    frame.spsr = AARCH64_SPSR_EL0T;
    frame.elr = 0x401000u;
    frame.sp = 0x7ff000u;
#else
    frame.cs = X86_SEL_USER_CS;
    frame.rip = 0x401000u;
    frame.user_ss = X86_SEL_USER_DS;
    frame.user_rsp = 0x7ff000u;
#endif
    process_set_need_resched();
    g_r3_preempted = process_preempt_from_irq(&frame);
    process_clear_resched();
#if defined(WASMOS_ARCH_AARCH64)
    g_r3_preempt_sp = frame.sp;
#else
    g_r3_preempt_sp = frame.user_rsp;
#endif
}

/* Regression: 2026-11-30-ring3-resume-on-stale-kernel-sp -- a user-mode
 * context was resumed on the kernel sp its thread last saved in RING 0 (or its
 * initial one), not on the entry stack dispatch installs for traps from user
 * mode. A ring-3 save (the timer preemption) records only the user state, so
 * that sp goes stale: for a thread inside a WARP ring-3 call it lies ABOVE the
 * call's entry frame, in the live frames of process_trampoline and pm_app_entry.
 * The x86_64 resume builds its iret frame there, and an NMI (a TLB shootdown)
 * taken in that window pushed its frame and handler over pm_app_entry's locals;
 * the next guest trap then called wasmos_app_stop on a garbage instance (#GP,
 * test_supervisor under globally invalidating unmaps). The timer preemption had
 * the same defect from the other side: it redirected into the scheduler
 * trampoline on proc->stack_top, the main thread's stack, whatever thread it
 * interrupted.
 *
 * The contract pinned: a ring-3 context resumes with its kernel sp on the entry
 * stack installed for it, and a ring-3 preemption runs the trampoline on that
 * same stack. */
static void s_a_ring3_resume_and_preemption_use_the_entry_stack(void) {
    uint32_t pid = 0;

    be_cpu(0);
    CHECK(process_spawn("r3-target", idle_main, 0, &pid) == 0, "spawned a ring-3 target");
    process_t* proc = process_get(pid);
    thread_t* thread = proc ? thread_get(proc->main_tid) : 0;
    CHECK(thread != 0, "the target has a main thread");
    if (!thread) {
        return;
    }
    /* Resumes in user mode. Its kernel sp stays the initial ring-0 one, which
     * no ring-3 save ever updates. */
    arch_context_set_user_entry(&thread->ctx, 0x401000u, 0x7ff000u);
    uint64_t entry_top = proc->stack_top;
    /* Inside a WARP ring-3 call: user-mode traps enter below the call's frame,
     * which sits deeper than the thread's first ring-0 frame. */
    entry_top = proc->stack_top - 0x780u;
    thread->warp_r3_entry_sp = (uintptr_t)entry_top;

    g_r3_hook_pid = pid;
    g_r3_hook_hits = 0;
    g_r3_preempted = 0;
    g_stub_switch_hook = r3_entry_hook;
    /* Dispatch as each CPU in turn: the spawn may have queued the thread on any
     * of them. */
    for (uint32_t i = 0; i < 64u * NCPU && g_r3_hook_hits == 0; ++i) {
        be_cpu(i % NCPU);
        (void)process_schedule_once();
    }
    be_cpu(0);
    g_stub_switch_hook = 0;

    CHECK(g_r3_hook_hits > 0, "the ring-3 target was dispatched");
    CHECK(g_r3_entry_stack != 0 && g_r3_entry_stack < entry_top,
          "dispatch installed an entry stack below the thread's entry top");
    if (g_r3_resume_kernel_sp != g_r3_entry_stack) {
        printf("  ... resumed with kernel sp %llx, entry stack %llx\n",
               (unsigned long long)g_r3_resume_kernel_sp,
               (unsigned long long)g_r3_entry_stack);
    }
    CHECK(g_r3_resume_kernel_sp == g_r3_entry_stack,
          "a ring-3 context resumes on its entry stack, not a stale ring-0 sp");
    CHECK(g_r3_preempted == 1, "a tick from ring 3 preempted the thread");
    if (g_r3_preempt_sp != g_r3_entry_stack) {
        printf("  ... preempt trampoline sp %llx, entry stack %llx\n",
               (unsigned long long)g_r3_preempt_sp,
               (unsigned long long)g_r3_entry_stack);
    }
    CHECK(g_r3_preempt_sp == g_r3_entry_stack,
          "the preemption trampoline runs on the interrupted thread's entry stack");
    /* Regression: #769 -- the x86_64 timer stub saves a ring-3 thread's x87/SSE
     * state into the area dispatch names, and the context switch restores the
     * preempted thread from its own ctx.fp_state: the two must be the same. */
    CHECK(g_r3_fp_area == thread->ctx.fp_state,
          "dispatch names the dispatched thread's own FP/SIMD save area");

    thread->warp_r3_entry_sp = 0;
    drop_transition_target(pid);
}

/* What the switch hook saw while the dispatched thread ran out its quantum. */
static uint32_t g_quantum_pid;
static uint32_t g_quantum_hits;
static uint64_t g_quantum_ticks_charged;
static int g_quantum_resched;
static int g_quantum_preempted;

/* The resumed thread runs and the timer keeps ticking: as many ticks as its
 * quantum holds, then one taken from its user code. Nothing here touches the
 * CPU's scheduler flags -- the hook sees them exactly as dispatch left them. */
static void quantum_hook(process_context_t* in) {
    (void)in;
    if (cpu_local()->current_pid != g_quantum_pid) {
        return;
    }
    g_quantum_hits++;
    thread_t* self = cpu_local()->current_thread;
    uint64_t before = self ? self->ticks_total : 0u;
    process_clear_resched();
    for (uint32_t i = 0; i < 4096u && !process_should_resched(); ++i) {
        process_tick();
    }
    g_quantum_ticks_charged = self ? self->ticks_total - before : 0u;
    g_quantum_resched = process_should_resched();

    irq_frame_t frame;
    memset(&frame, 0, sizeof(frame));
#if defined(WASMOS_ARCH_AARCH64)
    frame.spsr = AARCH64_SPSR_EL0T;
    frame.elr = 0x401000u;
    frame.sp = 0x7ff000u;
#else
    frame.cs = X86_SEL_USER_CS;
    frame.rip = 0x401000u;
    frame.user_ss = X86_SEL_USER_DS;
    frame.user_rsp = 0x7ff000u;
#endif
    g_quantum_preempted = process_preempt_from_irq(&frame);
    process_clear_resched();
}

/* Regression: #764 -- a thread resumed into a saved context ran with the CPU's
 * in_scheduler flag still set from the dispatch. Only process_trampoline, a
 * thread's first entry, cleared it, so once a WARP guest had blocked in a host
 * call and been resumed (and once a ring-3 thread had been preempted and
 * resumed), process_tick charged it nothing and process_preempt_from_irq
 * refused it: its quantum never ran out. Under a console flood the vt kept its
 * CPU for the whole flood, and the process manager, queued on that CPU, did not
 * run -- the shell's next exec and the supervisor's driver restart waited for
 * the flood to end (test_serial_takeover_tx). The contract pinned
 * (07-scheduling-and-preemption.md, "Preemption Path"): a dispatched thread is
 * charged every tick, its quantum ends in a reschedule request, and a tick from
 * its user code then preempts it. */
static void s_a_resumed_thread_runs_out_its_quantum(void) {
    uint32_t pid = 0;

    be_cpu(0);
    CHECK(process_spawn("quantum-target", idle_main, 0, &pid) == 0, "spawned a target");
    process_t* proc = process_get(pid);
    thread_t* thread = proc ? thread_get(proc->main_tid) : 0;
    CHECK(thread != 0, "the target has a main thread");
    if (!thread) {
        return;
    }
    /* A context saved in user mode: what a preempted ring-3 thread resumes. */
    arch_context_set_user_entry(&thread->ctx, 0x401000u, 0x7ff000u);

    g_quantum_pid = pid;
    g_quantum_hits = 0;
    g_quantum_ticks_charged = 0;
    g_quantum_resched = 0;
    g_quantum_preempted = 0;
    g_stub_switch_hook = quantum_hook;
    for (uint32_t i = 0; i < 64u * NCPU && g_quantum_hits == 0; ++i) {
        be_cpu(i % NCPU);
        (void)process_schedule_once();
    }
    be_cpu(0);
    g_stub_switch_hook = 0;

    CHECK(g_quantum_hits > 0, "the target was dispatched");
    if (!g_quantum_resched) {
        printf("  ... ticks charged to the running thread: %llu\n",
               (unsigned long long)g_quantum_ticks_charged);
    }
    CHECK(g_quantum_ticks_charged > 0, "the timer charged ticks to the running thread");
    CHECK(g_quantum_resched, "the thread's quantum ran out and requested a reschedule");
    CHECK(g_quantum_preempted == 1, "a tick from its user code then preempted it");

    drop_transition_target(pid);
}

/* The CPU's preemption depth at the moment the trampoline's hand-back switched
 * to the scheduler context. */
static uint32_t g_handback_depth;
static uint32_t g_handback_switches;

static void handback_hook(process_context_t* in) {
    (void)in;
    g_handback_switches++;
    g_handback_depth = preempt_disable_depth();
}

/* Regression: #764 -- process_trampoline entered a critical section after a
 * native entry function returned and switched to the scheduler inside it. The
 * section was left only when that same thread next came back through the
 * trampoline, so the scheduler resumed every other thread on the CPU at depth
 * 1: process_preempt_from_irq refused it even in user code, and the tick
 * watchdog reported the vt as a resched stall while it ran ring-3 code. The
 * process manager and init return through the trampoline on every run, so the
 * vt, resumed after them, kept its CPU through a whole console flood. The
 * contract pinned (07-scheduling-and-preemption.md, "Preemption Path"): a
 * thread's run hands its CPU back at depth 0, whatever the entry left raised,
 * and the thread resumed next is preemptible from its user code. */
static void s_the_trampoline_hands_its_cpu_back_preemptible(void) {
    uint32_t native_pid = 0;
    uint32_t resumed_pid = 0;

    be_cpu(0);
    CHECK(process_spawn("handback-native", idle_main, 0, &native_pid) == 0,
          "spawned a native process");
    CHECK(process_spawn("handback-resumed", idle_main, 0, &resumed_pid) == 0,
          "spawned the thread resumed after it");
    process_t* native = process_get(native_pid);
    process_t* resumed = process_get(resumed_pid);
    thread_t* native_thread = native ? thread_get(native->main_tid) : 0;
    thread_t* resumed_thread = resumed ? thread_get(resumed->main_tid) : 0;
    CHECK(native_thread != 0 && resumed_thread != 0, "both have a main thread");
    if (!native_thread || !resumed_thread) {
        return;
    }
    arch_context_set_user_entry(&resumed_thread->ctx, 0x401000u, 0x7ff000u);
    /* Both on this CPU's queue: the depth under test is this CPU's, and
     * sched_spawn_thread placed each thread on the least-loaded CPU. */
    cpu_sched_remove_thread(native_thread);
    cpu_sched_remove_thread(resumed_thread);
    cpu_sched_enqueue(&g_cpus[0].sched, resumed_thread);

    /* The native entry returned with a level of its own still raised. */
    cpu_local()->current_process = native;
    cpu_local()->current_thread = native_thread;
    cpu_local()->current_pid = native_pid;
    preempt_disable();
    g_handback_switches = 0;
    g_handback_depth = 0xFFFFFFFFu;
    g_stub_switch_hook = handback_hook;
    process_test_trampoline_hand_back();
    g_stub_switch_hook = 0;
    cpu_local()->current_process = 0;
    cpu_local()->current_thread = 0;
    cpu_local()->current_pid = 0;

    CHECK(g_handback_switches == 1u, "the hand-back switched to the scheduler");
    CHECK(g_handback_depth == 0u, "and did so at preemption depth 0");

    /* The scheduler resumes the other thread on this CPU next. */
    g_quantum_pid = resumed_pid;
    g_quantum_hits = 0;
    g_quantum_preempted = 0;
    g_stub_switch_hook = quantum_hook;
    for (uint32_t i = 0; i < 64u && g_quantum_hits == 0; ++i) {
        (void)process_schedule_once();
    }
    g_stub_switch_hook = 0;
    CHECK(g_quantum_hits > 0, "the resumed thread was dispatched on the same CPU");
    CHECK(g_quantum_preempted == 1, "and a tick from its user code preempted it");

    while (preempt_disable_depth() > 0) {
        preempt_enable();
    }
    drop_transition_target(resumed_pid);
    drop_transition_target(native_pid);
}

/* Regression: 2026-11-30-app-not-torn-down-on-exit -- an app's runtime instance
 * was torn down only when its entry function returned to pm_app_entry. Every app
 * ends through proc_exit, which never returns there, and the process manager's
 * fallback skipped auto-reaped and CLI-parented children, so the instance -- under
 * WARP its module, code, ring-3 address space and that root's publication state --
 * and the image PM copied for it stayed for the life of the kernel. The reap, which
 * every ended process goes through, must release the process's app. */
static void s_a_reaped_process_releases_its_app(void) {
    uint32_t pid = 0;

    be_cpu(0);
    CHECK(process_spawn("app-release", idle_main, 0, &pid) == 0, "spawned a target");
    uint32_t released_before = g_stub_released_apps;
    drop_transition_target(pid);
    CHECK(g_stub_released_apps == released_before + 1u, "the reap released the process's app once");
    CHECK(g_stub_last_released_app_pid == pid && pid != 0, "and released the app of that pid");
}

/* The process_info_at_stats row for `pid`: 0 with *out filled, -1 when no
 * enumerable process has that pid. */
static int stats_for_pid(uint32_t pid, process_stats_t* out) {
    for (uint32_t i = 0;; ++i) {
        uint32_t row_pid = 0;
        uint32_t row_parent = 0;
        const char* row_name = 0;
        if (process_info_at_stats(i, &row_pid, &row_parent, &row_name, out) != 0) {
            return -1;
        }
        if (row_pid == pid) {
            return 0;
        }
    }
}

/* Regression: #508 -- `ps` listed every process as running. An IPC receive, a
 * select or a futex parks the THREAD (sched_event_wait sets THREAD_STATE_BLOCKED
 * with THREAD_BLOCK_EVENT) and leaves the process-level state at RUNNING from its
 * last dispatch, and process_info_at_stats reported that process-level word. A
 * system of 49 services idling in their receive loops therefore read as 49
 * running processes, and a process stuck in a wait was indistinguishable from one
 * spinning. The reported state has to describe what the process's threads are
 * doing. */
static void s_stats_report_a_process_parked_in_a_wait_as_blocked(void) {
    uint32_t pid = 0;
    process_stats_t stats;

    be_cpu(0);
    if (process_spawn("ps-parked", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a target");
        return;
    }
    process_t* proc = process_get(pid);
    thread_t* main_thread = proc ? thread_get(proc->main_tid) : 0;
    if (!main_thread) {
        CHECK(0, "the target has a main thread");
        drop_transition_target(pid);
        return;
    }
    cpu_sched_remove_thread(main_thread);
    CHECK(process_test_set_running(proc, main_thread) == 1, "the target was dispatched");

    /* What sched_event_wait publishes for a thread parked in a receive. */
    thread_set_state(main_thread->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_EVENT);
    CHECK(stats_for_pid(pid, &stats) == 0, "the parked process is enumerated");
    CHECK(stats.state == PROCESS_STATE_BLOCKED,
          "a process whose only thread waits on an event is reported blocked");
    CHECK(stats.block_reason == PROCESS_BLOCK_EVENT, "with the event wait as its reason");

    /* Woken, not yet dispatched. */
    thread_set_state(main_thread->tid, THREAD_STATE_READY, THREAD_BLOCK_NONE);
    CHECK(stats_for_pid(pid, &stats) == 0, "the woken process is enumerated");
    CHECK(stats.state == PROCESS_STATE_READY,
          "a process whose only thread is runnable is reported ready");
    CHECK(stats.block_reason == PROCESS_BLOCK_NONE, "and carries no block reason");

    /* Several threads: one runnable beside a blocked one is ready, one
     * dispatched beside either is running. */
    uint32_t worker_tid = 0;
    if (process_thread_spawn_worker_internal(pid, "ps-worker", sibling_worker, 0, &worker_tid) !=
        0) {
        CHECK(0, "spawned a second thread");
    } else {
        thread_t* worker = thread_get(worker_tid);
        cpu_sched_remove_thread(worker);
        thread_set_state(main_thread->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_EVENT);
        thread_set_state(worker_tid, THREAD_STATE_READY, THREAD_BLOCK_NONE);
        CHECK(stats_for_pid(pid, &stats) == 0 && stats.state == PROCESS_STATE_READY,
              "a runnable thread beside a blocked one makes the process ready");
        thread_set_state(worker_tid, THREAD_STATE_RUNNING, THREAD_BLOCK_NONE);
        CHECK(stats_for_pid(pid, &stats) == 0 && stats.state == PROCESS_STATE_RUNNING,
              "a dispatched thread makes the process running");
        thread_set_state(main_thread->tid, THREAD_STATE_READY, THREAD_BLOCK_NONE);
        CHECK(stats_for_pid(pid, &stats) == 0 && stats.state == PROCESS_STATE_RUNNING,
              "running wins over a runnable sibling");
        thread_set_state(worker_tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_NONE);
    }

    thread_set_state(main_thread->tid, THREAD_STATE_BLOCKED, THREAD_BLOCK_NONE);
    drop_transition_target(pid);
}

/* Regression: #508 -- `ps` reported no memory for a WARP process. The figures
 * came from the mm context's placeholder regions (the same 88 KiB for every
 * process) and from wasm3's arena, which a WARP build stubs to 0, so the midi
 * service loading a 32 MB SoundFont into its linear memory moved no column at
 * all, and WARP's kernel allocations for a module (compiled code, module state)
 * were charged to nobody. The record has to carry what the linked runtime holds
 * for the pid -- committed linear memory and its kernel allocations -- and a total
 * that adds the kernel stacks. */
static void s_stats_report_what_the_runtime_holds_for_the_process(void) {
    uint32_t pid = 0;
    process_stats_t stats;
    const uint64_t linmem = 3ull * 1024ull * 1024ull;
    const uint64_t runtime = 1ull * 1024ull * 1024ull + 4096ull;

    be_cpu(0);
    if (process_spawn("ps-memory", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a target");
        return;
    }
    g_stub_runtime_mem_pid = pid;
    g_stub_runtime_linmem_bytes = linmem;
    g_stub_runtime_kernel_bytes = runtime;

    CHECK(stats_for_pid(pid, &stats) == 0, "the target is enumerated");
    CHECK(stats.linmem_bytes == linmem,
          "the linear-memory figure is what the runtime committed for the pid");
    CHECK(stats.runtime_bytes == runtime,
          "the runtime figure is what the runtime allocated for the pid");
    CHECK(stats.thread_kstack_total_bytes != 0, "the kernel stacks are counted");
    CHECK(stats.mem_total_bytes == linmem + runtime + stats.thread_kstack_total_bytes,
          "the total is linear memory, runtime allocations and kernel stacks");

    g_stub_runtime_mem_pid = 0;
    drop_transition_target(pid);
}

/* The ring a process_info_at_stats row reports (`ps`, /sys/proc/<pid>/ring):
 * 0 while the process has only run kernel code, 3 from the moment
 * process_note_user_mode -- which every entry into CPL 3 / EL0 calls -- marks
 * it, and still 3 afterwards. */
static void s_stats_report_the_ring_the_process_runs_in(void) {
    uint32_t pid = 0;
    process_stats_t stats;

    be_cpu(0);
    if (process_spawn("ps-ring", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a target");
        return;
    }
    CHECK(stats_for_pid(pid, &stats) == 0, "the target is enumerated");
    CHECK(stats.ring == 0u, "a process that only ran kernel code reports ring 0");

    process_note_user_mode(pid);
    CHECK(stats_for_pid(pid, &stats) == 0, "the user-mode target is enumerated");
    CHECK(stats.ring == 3u, "a process marked as running at CPL 3 / EL0 reports ring 3");
    CHECK(stats_for_pid(pid, &stats) == 0 && stats.ring == 3u, "and keeps reporting it");

    drop_transition_target(pid);
}

/* The process whose main thread counter_tick_hook charges. Written before the
 * dispatchers start and after they are joined, so the dispatchers only read
 * it. */
static uint32_t g_counter_pid;
static uint32_t g_counter_workers_retired;

/* The dispatched main thread runs for one timer tick, as process_tick charges
 * a thread that the timer interrupts in its own code. */
static void counter_tick_hook(process_context_t* in) {
    (void)in;
    if (cpu_local()->current_pid != g_counter_pid) {
        return;
    }
    process_tick();
    process_clear_resched();
}

/* A worker that detaches itself and retires the first time it runs: the
 * dispatching CPU releases its slot at the end of that dispatch, and the next
 * spawn reuses it. */
static process_run_result_t counter_exiting_worker(process_t* process, uint32_t tid, void* arg) {
    (void)arg;
    if (process_thread_detach(process, tid) == 0) {
        __atomic_fetch_add(&g_counter_workers_retired, 1u, __ATOMIC_RELAXED);
    }
    return PROCESS_RUN_THREAD_EXITED;
}

/* Spawn-and-snapshot rounds of the counter race. */
#define COUNTER_ROUNDS 4000u

/* Regression: #1345 -- the scheduler's diagnostic counters were plain fields
 * shared across CPUs. A dispatcher bumped the CPU's and the thread's
 * dispatch_count with ++ after every switch and process_tick bumped the
 * running thread's ticks_total, while `ps`, /sys/proc and the panic dump read
 * them from another CPU (process_sum_thread_counts); the slot teardown and
 * every spawn path zeroed them with plain stores while that reader, which
 * drops the thread-table lock before it reads and includes BLOCKED threads,
 * could still hold the slot. Each of those is a C data race: the compiler may
 * split, cache or reorder the accesses. Built with -fsanitize=thread, this case
 * reports the dispatch_count and ticks_total races against
 * process_sum_thread_counts on the unfixed tree. The contract pinned here:
 * dispatchers dispatch and tick a process's threads, workers retire and their
 * slots are reused, and a concurrent stats snapshot sees the counters move and
 * the main thread's tick count only grow.
 * TODO(#1356): the process/thread layer has other cross-CPU races that TSan
 * reports on every run of this suite, so no ThreadSanitizer arm gates this
 * case and a counter race that returns goes unreported. */
static void s_counters_are_read_while_dispatchers_write_them(void) {
    uint32_t pid = 0;
    uint32_t spawned = 0;
    uint32_t snapshots = 0;
    uint64_t last_ticks = 0;
    uint64_t max_dispatches = 0;
    int ticks_went_back = 0;
    process_stats_t stats;

    be_cpu(0);
    if (process_spawn("counter-target", idle_main, 0, &pid) != 0) {
        CHECK(0, "spawned a target");
        return;
    }
    __atomic_store_n(&g_counter_workers_retired, 0u, __ATOMIC_RELAXED);
    g_counter_pid = pid;
    g_stub_switch_hook = counter_tick_hook;
    start_dispatchers(NCPU);

    for (uint32_t round = 0; round < COUNTER_ROUNDS; ++round) {
        uint32_t tid = 0;
        if (process_thread_spawn_worker_internal(
                pid, "counter-exiter", counter_exiting_worker, 0, &tid) == 0) {
            spawned++;
        }
        if (stats_for_pid(pid, &stats) == 0) {
            snapshots++;
            /* Only the main thread is charged ticks (a kernel worker runs with
             * in_scheduler set), and it lives for the whole case, so the sum
             * never loses a thread's ticks. */
            if (stats.cpu_ticks < last_ticks) {
                ticks_went_back = 1;
            }
            last_ticks = stats.cpu_ticks;
            if (stats.dispatches > max_dispatches) {
                max_dispatches = stats.dispatches;
            }
        }
        (void)process_schedule_once();
    }

    stop_dispatchers();
    g_stub_switch_hook = 0;
    g_counter_pid = 0;

    printf("  ... cpus=%u spawned=%u retired=%u snapshots=%u ticks=%llu max_dispatches=%llu\n",
           (unsigned)NCPU,
           spawned,
           __atomic_load_n(&g_counter_workers_retired, __ATOMIC_RELAXED),
           snapshots,
           (unsigned long long)last_ticks,
           (unsigned long long)max_dispatches);
    CHECK(snapshots == COUNTER_ROUNDS, "every round took a stats snapshot of the target");
    CHECK(__atomic_load_n(&g_counter_workers_retired, __ATOMIC_RELAXED) >= 100u,
          "workers retired and gave their slots back in quantity");
    CHECK(last_ticks > 0u, "the snapshot saw the ticks charged to the running thread");
    CHECK(max_dispatches > 0u, "the snapshot saw the target's dispatches");
    CHECK(!ticks_went_back, "the main thread's tick count only grew between snapshots");

    drop_transition_target(pid);
}

int main(void) {
    harness_init();

    /* Deterministic contract cases first: they need no dispatchers, and a
     * failure in one of them explains a soak failure below. */
    s_promotion_never_destroys_a_dispatch_claim();
    s_promotion_wakes_a_blocked_target_and_clears_its_reason();
    s_promotion_of_a_ready_target_is_permitted_and_inert();
    s_exiting_owner_refuses_both_transitions();
    s_aborted_dispatch_leaves_its_thread_reachable();
    s_a_lost_slot_claim_leaves_the_thread_reachable();
    s_the_tripwire_ignores_a_reaping_owner();
    s_a_refused_reset_does_not_leak_a_frozen_slot();
    s_a_wake_that_defers_leaves_something_actionable();
    s_a_consumer_that_declines_keeps_the_claim();
    s_entry_pointer_guard_rejects_what_is_not_in_the_image();
    s_a_child_takes_its_parents_slot_at_spawn();
    s_a_reused_slot_does_not_keep_the_ready_gate();
    s_a_process_reports_its_subsystem_and_its_host_apart();
    s_an_exit_publishes_the_reason_it_staged();
    s_an_exit_with_nothing_staged_is_exited();
    s_a_kill_overrides_a_staged_exit_but_not_a_finished_one();
    s_a_frame_violation_ends_its_process_off_cpu();
    s_a_watched_child_reports_ready_once_then_its_exit();
    s_a_child_that_dies_first_reports_only_its_exit();
    s_ready_carries_the_liveness_endpoint();
    s_a_kill_on_behalf_is_judged_by_its_requester();
    s_a_kill_records_device_gone_and_refuses_other_reasons();
    s_a_self_exit_may_record_exited_or_device_gone_only();
    s_a_refused_user_entry_returns_its_reason();
    s_a_child_ending_inside_the_wait_still_wakes_its_parent();
    s_a_reap_on_a_processs_behalf_is_kernel_work();
    s_a_reap_frees_dma_frames_only_after_a_quiesce();
    s_wait_and_user_thread_spawn_refusals_are_distinct();
    s_a_thread_exiting_inside_the_join_still_wakes_its_joiner();
    s_an_unwatched_process_owes_nothing();
    s_a_failed_spawn_gives_its_slot_back();
    s_a_failed_spawn_names_the_step_it_failed_at();
    s_the_tables_grow_past_their_first_chunks();
    s_a_ring3_resume_and_preemption_use_the_entry_stack();
    s_a_resumed_thread_runs_out_its_quantum();
    s_the_trampoline_hands_its_cpu_back_preemptible();
    s_a_reaped_process_releases_its_app();
    s_stats_report_a_process_parked_in_a_wait_as_blocked();
    s_stats_report_what_the_runtime_holds_for_the_process();
    s_stats_report_the_ring_the_process_runs_in();

    s_healthy_owner_still_runs_and_requeues();
    s_counters_are_read_while_dispatchers_write_them();
    s_kill_races_the_lifecycle_transitions();

    printf("test_process_lifecycle: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
