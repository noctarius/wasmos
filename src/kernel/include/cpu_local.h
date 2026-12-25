/* cpu_local.h - per-CPU state and the cpu_local() accessor. */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "arch/arch_cpu.h"
#include "arch/cpu_local_arch.h"
#include "sync/spinlock.h"
#include "process.h"
#include "thread.h"
#include "sched.h"

/*
 * Per-CPU data structure and accessor.
 *
 * g_cpus[0] is the BSP; g_cpus[1..g_cpu_count-1] are APs (when WASMOS_SMP).
 * cpu_local() returns a pointer to the calling CPU's slot. On a non-SMP build
 * it always returns &g_cpus[0]; on an SMP build it reads the architecture's
 * per-CPU register (arch_cpu_local_self()). On x86_64 that is the self-pointer
 * at %gs:0; on aarch64 TPIDR_EL1 holds the slot's address directly. Each
 * arch's entry.S _start_high loads the register for the BSP before kmain;
 * x86_ap_cpu_init / smp_ap_c_entry load it for each AP.
 *
 * sched_ctx is stored here; process_preempt_trampoline uses the C helper
 * cpu_local_sched_ctx() to obtain its address without needing an asm offset.
 */

#define WASMOS_MAX_CPUS 16

typedef struct cpu_local {
    /* Self-pointer at offset 0 — what the per-CPU register resolves to. */
    struct cpu_local* self;

    /* Logical CPU index 0..N-1. The hardware identity lives in `arch`. */
    uint32_t cpu_id;

    /* Startup synchronisation: AP sets to 1 after full per-CPU init. */
    volatile uint8_t started;

    /* Set to 1 while context_switch / context_switch_to are executing on this
     * CPU.  Used by process_preempt_from_irq to suppress timer preemption
     * while register state is mid-save/restore.  Its offset is encoded in the
     * architecture's context-switch assembly; see the assert below. */
    volatile uint8_t in_context_switch;

    /* Architecture-private per-CPU state (descriptor tables, hardware CPU ID).
     * Only code under arch/ reads or writes it. */
    arch_cpu_t arch;

    /* Scheduler state, per CPU. */
    process_t* current_process;
    thread_t* current_thread;
    uint32_t preempt_disable_count;
    uint32_t pm_preempt_safe_depth;
    volatile uint8_t in_scheduler;

    /* Per-CPU IRQ-disable nesting (moved from spinlock.c globals for SMP safety). */
    volatile uint32_t irq_disable_depth;
    /* Nesting of hardware interrupt handlers running on this CPU: non-zero
     * while an IRQ, MSI or NMI handler body runs, whatever process it
     * interrupted. Incremented and decremented by the architecture's handler
     * entry points only (cpu_local_irq_handler_enter/_leave); read by
     * process_frame_violation_culprit, for which work done inside a handler is
     * the kernel's own. */
    volatile uint32_t irq_handler_depth;
    /* Nesting of kernel bookkeeping this CPU does inside a process's call but
     * not on that process's behalf -- tearing down another process it reaps
     * (process_reap). Read by process_frame_violation_culprit like
     * irq_handler_depth. */
    uint32_t kernel_teardown_depth;
    arch_irq_flags_t irq_saved_flags;

    /* Per-CPU ready queues (one FIFO per priority level).
     * Threads are enqueued on the waking CPU's sched, giving IPC callers and
     * their receivers cache-local scheduling without cross-CPU queue traffic. */
    cpu_sched_t sched;

    /* Cumulative count of threads successfully stolen from other CPUs. */
    uint32_t steal_count;

    /* Cumulative count of threads dispatched by this CPU (context switches
     * out of the scheduler).  Monotonically increasing; never reset. */
    uint32_t dispatch_count;

    /* PID of the last process dispatched by this CPU.  Set on dispatch and
     * never cleared, so it remains visible when the CPU is between threads. */
    uint32_t last_dispatched_pid;

    /* Scheduler context — saved here on every context switch so concurrent CPUs
     * cannot clobber each other's return frame; a shared global cannot do this. */
    process_context_t sched_ctx;

    /* Per-CPU reschedule flag and watchdog state. */
    volatile uint8_t need_resched;
    uint32_t current_pid;
    uint64_t resched_pending_since_tick;
    uint64_t resched_stall_reports;

    /* TODO: last_index is written on dispatch and read nowhere; the scheduler
     * picks by priority band, not by a round-robin cursor. Drop it or start
     * using it. last_run_result records how the last dispatch on this CPU
     * ended. */
    uint32_t last_index;
    process_run_result_t last_run_result;

    /* Per-CPU WARP allocator pid binding.  warp_heap_bind_pid() sets this so
     * that WARP module loading and execution (which allocate through the
     * module allocator, warp/shim.cpp) charge a specific process regardless of
     * which process is currently scheduled.  Making it per-CPU prevents an AP
     * loading a module from diverting another CPU's allocations to the wrong
     * pid. */
    uint32_t heap_bound_pid;

    /* Resolutions in a row of the abort at abort_repeat_elr/abort_repeat_far. */
    uint32_t abort_repeat_count;

    /* Per-CPU idle thread: dispatched only when the ready queue is empty.
     * Set by process_spawn_idle (BSP) and process_spawn_idle_ap (APs).
     * Never placed in the global ready queue; always dispatched via the
     * cpu_sched_pick_next fallback path. */
    thread_t* idle_thread;

    /* The last abort this CPU reported resolved (its ELR and FAR); how many
     * times in a row it did is abort_repeat_count. An abort resolved again and
     * again at the same place is a fault loop, which the exception path
     * reports once (aarch64 handle_abort). */
    uint64_t abort_repeat_elr;
    uint64_t abort_repeat_far;
} cpu_local_t;

/* arch/x86_64/context_switch.S encodes this offset as
 * CPU_LOCAL_IN_CTX_SW_OFFSET. If the assert fires, update the .set there. */
_Static_assert(offsetof(cpu_local_t, in_context_switch) == 13,
               "cpu_local_t in_context_switch offset changed; update context_switch.S");

extern cpu_local_t g_cpus[WASMOS_MAX_CPUS];
extern uint32_t g_cpu_count; /* CPUs discovered in MADT; always >= 1 */

/*
 * Return a pointer to the calling CPU's cpu_local_t.
 *
 * SMP build: the architecture's per-CPU register (arch_cpu_local_self()).
 * Non-SMP build: always &g_cpus[0], no per-CPU register dependency.
 */
#if defined(WASMOS_HOST_TEST_SMP)
/* Host harness: pthreads stand in for vCPUs, so cpu_local() must be per-thread.
 * The arch-typical per-CPU register is not available to a hosted program --
 * GS/FS base on x86_64 and TPIDR_EL0 on arm64 already hold libc's thread
 * pointer, and macOS uses GS itself -- so reading it raw yields libc's TSD and
 * writing it breaks pthreads.  _Thread_local is the supported spelling of the
 * same thing: the compiler lowers it to an access off exactly that register.
 * Listed first so it wins regardless of how WASMOS_SMP is set for the build. */
extern _Thread_local cpu_local_t* g_host_cpu_local;
static inline cpu_local_t* cpu_local(void) {
    return g_host_cpu_local;
}
#elif WASMOS_SMP
static inline cpu_local_t* cpu_local(void) {
    return arch_cpu_local_self();
}
#else
static inline cpu_local_t* cpu_local(void) {
    return &g_cpus[0];
}
#endif

/* Return the calling CPU's scheduler state. */
static inline cpu_sched_t* cpu_sched(void) {
    return &cpu_local()->sched;
}

/* Bracket a hardware interrupt handler's body (irq_handler_depth). A handler
 * that preempts does so by rewriting its return frame, not by switching away,
 * so every enter is matched by a leave on the same CPU. */
static inline void cpu_local_irq_handler_enter(void) {
    cpu_local()->irq_handler_depth++;
}

static inline void cpu_local_irq_handler_leave(void) {
    cpu_local()->irq_handler_depth--;
}
