/* kpanic.c - Unified kernel panic with cross-CPU NMI stop + full dump.
 * See kpanic.h for the flow. */

#include "kpanic.h"
#include "kallsyms.h"
#include "serial.h"
#include "paging.h"
#include "physmap.h"
#include "ipc.h"
#include "process.h"
#include "process_manager_internal.h"
#include "thread.h"
#include "sched.h"
#include "arch/arch_cpu.h"
#include "cpu_local.h"
#include "arch/arch_context.h"
#include "diag_cpus.h"
#include "backtrace.h"

extern char __kernel_start[];
extern char __kernel_end[];
extern char __kernel_text_end[];

/* One CPU's captured state: program counter, stack pointer, frame pointer,
 * link register (backtrace_regs_t), flags word and mode word (the arch's
 * privilege/segment word; 0 for kpanic's own call site). The dump prints pc,
 * sp, fp and flags under the x86_64 register names (rip/rsp/rbp/rflags), which
 * scripts/qemu_test_framework.py parses; lr only feeds the backtrace. */
typedef struct {
    volatile uint32_t captured;
    uint64_t pc, sp, fp, lr, flags, mode;
    uint32_t pid, tid;
} panic_cpu_ctx_t;

static panic_cpu_ctx_t g_panic_ctx[WASMOS_MAX_CPUS];
/* 0 until the first CPU wins the panic, then that CPU's id + 1. */
static volatile uint32_t g_panicking;
/* Diagnosis requests that reached the panicking CPU and were ignored
 * (kpanic_diag_request, kpanic_nmi); the dump reports them. */
static uint32_t g_diag_ignored;

/* Names an address, or says why it has no name.  Only kernel-image addresses are
 * looked up: kallsyms answers with the nearest preceding symbol whatever it is
 * handed, so a guest RIP would come back wearing the name of whichever kernel
 * symbol sorts below it -- a wrong answer that reads exactly like a right one.
 * A physmap address (JIT code a start function runs in ring 0) is named as one. */
static void panic_print_symbol(uint64_t addr) {
    if (virt_is_physmap(addr)) {
        serial_printf_unlocked(" (physmap)");
        return;
    }
    if (addr < paging_get_higher_half_base()) {
        serial_printf_unlocked(" (user/guest)");
        return;
    }
    const char* name = 0;
    uint64_t sym_addr = 0;
    if (kpanic_symbolize(addr, &name, &sym_addr) != 0 && name && *name) {
        serial_printf_unlocked(" (%s)", name);
    }
}

/* Conservative "could this plausibly be a kernel stack pointer?" screen for the
 * frame-pointer walk: a nested fault mid-panic would be fatal, so obviously bad
 * frame pointers are rejected before dereferencing.  A kernel stack lies in the
 * physmap (a thread's stack frames) or in the kernel image (the boot stack,
 * static per-CPU stacks), so only an aligned address in one of those two
 * passes; the device, EFI runtime and MMIO spans, whose reads can have side
 * effects, never do.  A bogus address inside them still gets through. */
static int panic_ptr_ok(uint64_t p) {
    if (p == 0 || (p & 0x7u) != 0u) {
        return 0; /* null or misaligned                            */
    }
    if (!virt_is_physmap(p) &&
        (p < addr_cast(uint64_t, __kernel_start) || p >= addr_cast(uint64_t, __kernel_end))) {
        return 0; /* not in the physmap or the kernel image         */
    }
    return 1;
}

/* The kernel side of backtrace.h's screens. A stack word: panic_ptr_ok, and
 * mapped in this CPU's live root. A diagnosis runs while the machine goes on: a
 * blocked thread can exit and have its stack unmapped while its saved frame
 * pointer is being followed. paging_virt_to_phys takes no lock, so an unmap
 * between this check and the read can still fault; the window is the read's.
 * An 8-byte-aligned word never straddles a page, so one lookup covers it. */
int backtrace_stack_ok(uint64_t addr) {
    return panic_ptr_ok(addr) && paging_virt_to_phys(addr) != 0u;
}

/* Whether `addr` lies in the kernel's code, [__kernel_start, __kernel_text_end)
 * (linker.ld): .text, not the image's data, stack or bss. */
static int kernel_text_contains(uint64_t addr) {
    return addr >= addr_cast(uint64_t, __kernel_start) &&
           addr < addr_cast(uint64_t, __kernel_text_end);
}

/* A code byte: inside the kernel's .text and mapped in this CPU's live root, so
 * a candidate return address that points into data is refused, and one whose
 * bytes lie in an unmapped page is refused rather than read. */
int backtrace_code_ok(uint64_t addr) {
    return kernel_text_contains(addr) && paging_virt_to_phys(addr) != 0u;
}

/* The kernel side of backtrace_function_start: the kallsyms symbol at or below
 * `addr`, asked only for an address in the kernel's .text (kallsyms answers any
 * address with the nearest symbol below it). kallsyms holds the text symbols
 * (t, T, w, W; scripts/gen_kernel_kallsyms.py), so the symbol is the
 * function's, or an assembly label inside assembly code. */
int backtrace_function_start(uint64_t addr, uint64_t* start) {
    if (!kernel_text_contains(addr)) {
        return 0;
    }
    return kpanic_symbolize(addr, 0, start);
}

/* The interrupted code's return addresses (backtrace_interrupted), up to
 * DIAG_CPU_FRAMES, one per line. */
static void panic_backtrace(const panic_cpu_ctx_t* c) {
    uint64_t ret[DIAG_CPU_FRAMES];
    backtrace_regs_t regs = {.pc = c->pc, .sp = c->sp, .fp = c->fp, .lr = c->lr};
    uint32_t frames = backtrace_interrupted(&regs, ret, DIAG_CPU_FRAMES);
    for (uint32_t i = 0; i < frames; ++i) {
        serial_printf_unlocked("    [%u] ret=%016llx", (unsigned)i, (unsigned long long)ret[i]);
        /* A return address points past its call, which in a function ending
         * with a call to a noreturn function is the first byte of the next
         * function; the byte before it is still inside the caller. */
        panic_print_symbol(ret[i] - 1u);
        serial_printf_unlocked("\n");
    }
}

/* Records the faulting register state for the CALLING CPU so a later kpanic
 * prints the exception's own frame instead of kpanic's.  Meant to be called from
 * an exception entry path, before it decides to panic.
 *
 * The capture is published with a release store to a per-CPU slot, so it is the
 * last write and a reader that sees `captured` sees the whole frame.  It
 * overwrites any earlier capture for this CPU, so the most recent one wins.  A
 * CPU id at or above WASMOS_MAX_CPUS is ignored. */
void kpanic_capture_origin(uint64_t pc, uint64_t sp, uint64_t fp, uint64_t lr, uint64_t flags,
                           uint64_t mode) {
    uint32_t self = cpu_local()->cpu_id;
    if (self >= WASMOS_MAX_CPUS) {
        return;
    }

    panic_cpu_ctx_t* c = &g_panic_ctx[self];
    c->pc = pc;
    c->sp = sp;
    c->fp = fp;
    c->lr = lr;
    c->flags = flags;
    c->mode = mode;
    c->pid = cpu_local()->current_process ? cpu_local()->current_process->pid : 0u;
    c->tid = cpu_local()->current_thread ? cpu_local()->current_thread->tid : 0u;
    __atomic_store_n(&c->captured, 1u, __ATOMIC_RELEASE);
}

static const char* diag_thread_state_name(thread_state_t state) {
    switch (state) {
    case THREAD_STATE_UNUSED:
        return "unused";
    case THREAD_STATE_READY:
        return "ready";
    case THREAD_STATE_RUNNING:
        return "running";
    case THREAD_STATE_BLOCKED:
        return "blocked";
    case THREAD_STATE_ZOMBIE:
        return "zombie";
    case THREAD_STATE_NEW:
        return "new";
    default:
        return "?";
    }
}

static const char* diag_block_reason_name(thread_block_reason_t reason) {
    switch (reason) {
    case THREAD_BLOCK_NONE:
        return "-";
    case THREAD_BLOCK_IPC:
        return "ipc";
    case THREAD_BLOCK_WAIT_PROCESS:
        return "wait-proc";
    case THREAD_BLOCK_WAIT_THREAD:
        return "join";
    case THREAD_BLOCK_EVENT:
        return "event";
    default:
        return "?";
    }
}

/* Both words of the frame record at `fp` pass backtrace_stack_ok. */
static int diag_frame_ok(uint64_t fp) {
    return backtrace_stack_ok(fp) && backtrace_stack_ok(fp + sizeof(uint64_t));
}

/* Up to `frames` return addresses from a saved frame pointer, on one line.
 * Screened by diag_frame_ok: a wedged machine is exactly where a bad frame
 * pointer would turn a diagnostic into a second fault. */
static void diag_print_backtrace(uint64_t fp, int frames) {
    for (int i = 0; i < frames; ++i) {
        if (!diag_frame_ok(fp)) {
            return;
        }
        const uint64_t* frame = ptr_cast(uint64_t, fp);
        uint64_t next = frame[0];
        uint64_t ret = frame[1];
        serial_printf_unlocked(" [%d] %016llx", i, (unsigned long long)ret);
        panic_print_symbol(ret);
        if (next <= fp) {
            return;
        }
        fp = next;
    }
}

/* One line per live thread: what it is, what state it is in, and the three
 * facts that separate the ways a system can stop making progress.
 *
 *   rq=0 on a READY thread   -- runnable but on no run queue: a wake that
 *                               promoted the thread and never enqueued it, and
 *                               nothing will ever pick it up.
 *   wake=1 on a BLOCKED one  -- a waker deferred the enqueue to the blocking
 *                               thread's own completion path, which then did
 *                               not run it.
 *   blocked with a reason    -- ordinary waiting; a whole system of these and
 *                               no runnable thread is a deadlock between
 *                               processes, not a scheduler defect.
 *
 * Takes NO locks and loads nothing atomically, deliberately: it runs from the
 * NMI path on a machine that may be wedged holding any lock, where blocking to
 * read consistent state would mean printing nothing at all. A torn field is an
 * acceptable price for a snapshot that always arrives; treat a single
 * implausible line as a race rather than evidence.
 *
 * Everything goes through the UNLOCKED serial writer, for the same reason. */
void diag_dump_threads(const char* reason) {
    serial_printf_unlocked("[diag] thread table (%s)\n", reason ? reason : "-");
    /* Which thread each CPU believes it is running, so a thread that says
     * RUNNING can be checked against the CPUs rather than believed.  A thread
     * left RUNNING that no CPU executes is orphaned -- it is on no run queue
     * either, since an enqueue requires READY, so nothing dispatches it again;
     * that is the condition process.c's PROCESS_RUN_BLOCKED handler exists to
     * prevent for legacy blockers, and a boot hang under SMP the last time it
     * occurred.  Note this field is the last thread the CPU DISPATCHED, which
     * stays set while the CPU idles, so it narrows the question rather than
     * answering it. */
    uint32_t current_tids[WASMOS_MAX_CPUS];
    uint32_t cpu_count = g_cpu_count > WASMOS_MAX_CPUS ? WASMOS_MAX_CPUS : g_cpu_count;
    for (uint32_t c = 0; c < cpu_count; ++c) {
        cpu_local_t* cpu = &g_cpus[c];
        thread_t* cur = cpu->current_thread;
        thread_t* idle = cpu->idle_thread;
        current_tids[c] = cur ? cur->tid : 0u;
        /* Read once: a CPU this dump did not stop may switch away meanwhile. */
        process_t* cur_proc = __atomic_load_n(&cpu->current_process, __ATOMIC_ACQUIRE);
        serial_printf_unlocked(
            "[diag] cpu=%u cur_tid=%u cur_pid=%u idle_tid=%u in_sched=%u in_ctxsw=%u "
            "irq_depth=%u preempt=%u dispatches=%u\n",
            (unsigned)c,
            (unsigned)current_tids[c],
            (unsigned)(cur_proc ? cur_proc->pid : 0u),
            (unsigned)(idle ? idle->tid : 0u),
            (unsigned)cpu->in_scheduler,
            (unsigned)cpu->in_context_switch,
            (unsigned)cpu->irq_disable_depth,
            (unsigned)cpu->preempt_disable_count,
            (unsigned)__atomic_load_n(&cpu->dispatch_count, __ATOMIC_RELAXED));
    }
    uint32_t live = 0;
    uint32_t ready = 0;
    uint32_t blocked = 0;
    uint32_t stranded = 0;
    uint32_t unclaimed = 0;
    thread_t* t = 0;
    for (uint32_t i = 0; (t = thread_table_at(i)) != 0; ++i) {
        if (t->tid == 0 || t->state == THREAD_STATE_UNUSED) {
            continue;
        }
        live++;
        process_t* proc = process_get(t->owner_pid);
        /* An idle thread is READY and never queued by design: it lives in the
         * per-CPU fallback path, so counting it as stranded would report the
         * anomaly on every healthy dump. */
        uint8_t is_idle = (proc && proc->is_idle) ? 1u : 0u;
        uint8_t anomaly = 0;
        if (t->state == THREAD_STATE_READY) {
            ready++;
            if (!t->on_rq && !is_idle) {
                /* READY on no run queue. `owed` on the line below is what splits
                 * this into its two causes, which have different fixes and are
                 * otherwise indistinguishable in a dump: owed=1 means a waker
                 * published the debt and the holder's settle never performed it,
                 * so the hand-off exists and was dropped; owed=0 with wake=0
                 * means nothing ever took responsibility for the enqueue -- a
                 * site marked the thread READY and returned, which is the "a mark
                 * is not a message" failure the claim protocol exists to prevent. */
                stranded++;
                anomaly = 1;
            }
        } else if (t->state == THREAD_STATE_RUNNING) {
            uint8_t current_somewhere = 0;
            for (uint32_t c = 0; c < cpu_count; ++c) {
                if (current_tids[c] == t->tid) {
                    current_somewhere = 1;
                    break;
                }
            }
            if (!current_somewhere) {
                /* Counted, NOT flagged. A CPU's current_thread is the last one
                 * it dispatched and the table is read while other CPUs run, so
                 * a thread genuinely executing elsewhere can appear unclaimed
                 * for the length of one snapshot -- measured on a healthy guest.
                 * Whether it is really stuck is a question about two snapshots:
                 * a thread that is RUNNING in both with its tick count
                 * unchanged is not executing anywhere. The caller compares. */
                unclaimed++;
            }
        } else if (t->state == THREAD_STATE_BLOCKED) {
            blocked++;
            if (t->wake_pending) {
                anomaly = 1; /* a wake was deferred to a completion path that never ran */
            }
        }
        serial_printf_unlocked(
            "[diag]%s tid=%u pid=%u %s st=%s rsn=%s rq=%u owed=%u wake=%u btrans=%u ev=%u "
            "cpu=%u ticks=%llu disp=%llu\n",
            anomaly ? "!" : "",
            (unsigned)t->tid,
            (unsigned)t->owner_pid,
            (proc && proc->name) ? proc->name : "?",
            diag_thread_state_name(t->state),
            diag_block_reason_name(t->block_reason),
            (unsigned)t->on_rq,
            (unsigned)t->enqueue_owed,
            (unsigned)t->wake_pending,
            (unsigned)t->blocking_transition,
            (unsigned)(t->wait_event ? 1u : 0u),
            (unsigned)t->last_cpu,
            (unsigned long long)__atomic_load_n(&t->ticks_total, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&t->dispatch_count, __ATOMIC_RELAXED));
        /* Where the thread stopped. ctx is the context the scheduler saved when
         * it last switched away, so for a BLOCKED thread this is the blocking
         * call site and the frames above it -- the difference between "26
         * threads are waiting" and "fs-manager is waiting inside a query it
         * made to device-manager". It is stale for a RUNNING thread, which is
         * executing past it on some CPU; the state field says which. */
        serial_printf_unlocked("[diag]   rip=%016llx",
                               (unsigned long long)arch_context_pc(&t->ctx));
        panic_print_symbol(arch_context_pc(&t->ctx));
        if (t->state == THREAD_STATE_BLOCKED) {
            /* Deep enough to reach the caller, not just the mechanism. Four
             * frames stop at the host-call wrapper, which is the same
             * `warp_ipc_select_one` for every waiting guest and says nothing
             * about which request is outstanding. For a native service the
             * chain continues into the service's own code, since that runs in
             * the kernel address space -- which is exactly where the useful
             * name is. A WASM guest's walk ends on its own when the frame
             * pointer leaves the higher half. */
            diag_print_backtrace(arch_context_fp(&t->ctx), 10);
        }
        serial_printf_unlocked("\n");
        /* For a strand, WHO made it runnable.  A READY thread on no run queue was
         * promoted by someone who then did not enqueue it, and that promotion site
         * is the defect; every other field in this dump describes the aftermath.
         * Printed only for the anomaly, so a healthy dump does not grow. */
        if (anomaly && t->state == THREAD_STATE_READY) {
            uint64_t by = __atomic_load_n(&t->ready_by, __ATOMIC_RELAXED);
            serial_printf_unlocked("[diag]   ready_by=%016llx", (unsigned long long)by);
            panic_print_symbol(by);
            serial_printf_unlocked("\n");
            /* And WHY it is on no run queue, which ready_by cannot say.  The
             * promoter is only half the question: a thread READY and unqueued
             * either never made it into a queue (enq= names the skip) or was
             * taken out of one and dropped (unlink= names who took it, links>0
             * proves it was ever in one).  Those have different fixes, and every
             * other field in this dump is identical between them.
             *
             * enq= and links= are read racily like every other field here, so a
             * slot recycled between an enqueue and this read reports the scrubbed
             * zeros rather than the history; treat one implausible line as a torn
             * read, as with the rest of the dump. */
            serial_printf_unlocked("[diag]   enq=%s links=%u unlink=%s enq_by=%016llx",
                                   sched_enq_result_name(t->rq_enq_result),
                                   (unsigned)t->rq_link_count,
                                   sched_unlink_site_name(t->rq_unlink_site),
                                   (unsigned long long)t->rq_enq_by);
            panic_print_symbol(t->rq_enq_by);
            serial_printf_unlocked("\n");
        }
        /* What the thread is waiting ON, and whether anything is already there
         * for it.  A blocked owner whose endpoint holds a queued message is a
         * lost wake: the send happened and the receiver was never made
         * runnable. Empty queues everywhere means nobody sent -- a deadlock. */
        if (t->state == THREAD_STATE_BLOCKED && t->wait_event) {
            uint32_t wait_id = 0;
            uint32_t wait_count = 0;
            uint32_t wait_owner = 0;
            uint32_t watch_ids[4] = {0};
            uint32_t watch_counts[4] = {0};
            uint32_t watched = 0;
            int kind = ipc_diag_wait_info(t->wait_event,
                                          &wait_id,
                                          &wait_count,
                                          &wait_owner,
                                          4u,
                                          watch_ids,
                                          watch_counts,
                                          &watched);
            if (kind == IPC_DIAG_WAIT_ENDPOINT) {
                /* Named endpoint = the service's published one, so it is idle
                 * waiting for work. Unnamed = private (a reply endpoint), so it
                 * is mid-request waiting for an answer -- which is the half of
                 * the chain that has actually stalled. */
                const char* svc = pm_service_name_for_endpoint(wait_id);
                serial_printf_unlocked("[diag]   wait=endpoint:%u (%s) queued=%u owner_ctx=%u\n",
                                       (unsigned)wait_id,
                                       svc ? svc : "private",
                                       (unsigned)wait_count,
                                       (unsigned)wait_owner);
                ipc_diag_dump_endpoint_history(wait_id, 2u);
                /* A private endpoint is a reply address, so an empty history
                 * there says only that the answer never came. Who owes it is on
                 * the other side: the peers that received this endpoint's last
                 * requests. A service endpoint needs no such search -- it is
                 * idle waiting for work, not waiting on anyone. */
                if (!svc) {
                    ipc_diag_dump_requests_from(wait_id, pm_service_name_for_endpoint);
                }
            } else if (kind == IPC_DIAG_WAIT_SELECT) {
                serial_printf_unlocked("[diag]   wait=select:%u owner_ctx=%u watching",
                                       (unsigned)wait_id,
                                       (unsigned)wait_owner);
                for (uint32_t w = 0; w < watched; ++w) {
                    serial_printf_unlocked(
                        " ep:%u(q=%u)", (unsigned)watch_ids[w], (unsigned)watch_counts[w]);
                }
                serial_printf_unlocked("\n");
                /* What each watched endpoint last saw: for a service waiting on
                 * a select set, that is the last traffic it handled before
                 * everything went quiet. */
                for (uint32_t w = 0; w < watched; ++w) {
                    ipc_diag_dump_endpoint_history(watch_ids[w], 2u);
                }
            }
        }
    }
    /* A line marked `[diag]!` is a scheduler anomaly one snapshot can establish:
     * a READY thread on no run queue, or a BLOCKED one with an unconsumed wake.
     * `running-unclaimed` is NOT one of those -- it needs a second snapshot to
     * mean anything, which the caller takes. A dump with no `!`, nothing
     * runnable and every thread in an IPC wait is a deadlock between processes
     * rather than a lost wake. */
    serial_printf_unlocked(
        "[diag] live=%u ready=%u blocked=%u stranded(ready,no-rq)=%u running-unclaimed=%u\n",
        (unsigned)live,
        (unsigned)ready,
        (unsigned)blocked,
        (unsigned)stranded,
        (unsigned)unclaimed);
    diag_dump_sched_counters();
}

/* Every scheduler tripwire's total, unconditionally.
 *
 * This exists because the tripwires' own log lines cannot be read as evidence:
 * sched_debug_note rate-limits each event to powers of two, so with a couple of
 * dozen hits per boot roughly six print, and "no line names this thread" is
 * consistent with the event having fired every time. Four conclusions in this
 * investigation were drawn from absent log lines and all four were void. The
 * counters are exact, so a zero here is a real negative.
 *
 * Every event is named and printed on a single line, zeros included: the zeros
 * are the whole point, and one line keeps the dump greppable. */
void diag_dump_sched_counters(void) {
    static const char* const names[SCHED_DEBUG_EVENT_COUNT] = {
        [SCHED_DEBUG_GHOST_HEAD] = "ghost-head",
        [SCHED_DEBUG_ENQUEUE_IDLE] = "enqueue-idle",
        [SCHED_DEBUG_BAD_PRIO] = "bad-prio",
        [SCHED_DEBUG_ENQUEUE_NON_READY] = "enqueue-non-ready",
        [SCHED_DEBUG_DOUBLE_LINK] = "double-link",
        [SCHED_DEBUG_ENQUEUE_FROM_NON_READY] = "enqueue-from-non-ready",
        [SCHED_DEBUG_INIT_ON_QUEUED] = "init-on-queued",
        [SCHED_DEBUG_REMOVE_GAVE_UP] = "remove-gave-up",
        [SCHED_DEBUG_SET_PRIO_QUEUED] = "set-prio-queued",
        [SCHED_DEBUG_ENQUEUE_CURRENT] = "enqueue-current",
        [SCHED_DEBUG_SET_READY_EXITING] = "set-ready-exiting",
        [SCHED_DEBUG_SET_RUNNING_EXITING] = "set-running-exiting",
        [SCHED_DEBUG_DISPATCH_LEFT_STRANDED] = "dispatch-left-stranded",
        [SCHED_DEBUG_DISPATCH_DROPPED_SLOT_LOST] = "dispatch-dropped-slot-lost",
        [SCHED_DEBUG_DISPATCH_DROPPED_STEAL_REAPED] = "dispatch-dropped-steal-reaped",
        [SCHED_DEBUG_THREAD_REAP_REFUSED] = "thread-reap-refused",
        [SCHED_DEBUG_OWNER_REAP_LEFTOVER] = "owner-reap-leftover",
    };
    serial_printf_unlocked("[diag] sched counters:");
    for (uint32_t i = 0; i < (uint32_t)SCHED_DEBUG_EVENT_COUNT; ++i) {
        serial_printf_unlocked(" %s=%u",
                               names[i] ? names[i] : "?",
                               (unsigned)sched_debug_count((sched_debug_event_t)i));
    }
    serial_printf_unlocked("\n");
}

/* The calling CPU's interrupted state as a diagnosis answer: the values of
 * kpanic_capture_origin but lr, the pid and tid it runs, and up to
 * DIAG_CPU_FRAMES return addresses of the interrupted code
 * (backtrace_interrupted, which screens every word it reads, so a bad frame
 * pointer ends the walk rather than faulting inside an FIQ or NMI). */
static void diag_fill_state(diag_cpu_state_t* st, uint64_t pc, uint64_t sp, uint64_t fp,
                            uint64_t lr, uint64_t flags, uint64_t mode) {
    st->pc = pc;
    st->sp = sp;
    st->fp = fp;
    st->flags = flags;
    st->mode = mode;
    process_t* proc = __atomic_load_n(&cpu_local()->current_process, __ATOMIC_ACQUIRE);
    thread_t* thread = cpu_local()->current_thread;
    st->pid = proc ? proc->pid : 0u;
    st->tid = thread ? thread->tid : 0u;
    backtrace_regs_t regs = {.pc = pc, .sp = sp, .fp = fp, .lr = lr};
    st->frames = backtrace_interrupted(&regs, st->ret, DIAG_CPU_FRAMES);
}

int kpanic_diag_answer(uint64_t pc, uint64_t sp, uint64_t fp, uint64_t lr, uint64_t flags,
                       uint64_t mode) {
    uint32_t self = cpu_local()->cpu_id;
    if (!diag_cpus_owed(self)) {
        return 0;
    }
    diag_cpu_state_t st;
    diag_fill_state(&st, pc, sp, fp, lr, flags, mode);
    return diag_cpus_answer(self, &st);
}

/* One `[diag] cpu backtraces` block: every CPU `round` asked, in CPU order. A
 * return address is named at ret - 1 for the reason panic_backtrace gives. */
static void diag_print_cpus(uint32_t round, uint32_t asked, uint32_t missing, uint32_t self) {
    uint32_t total = 0;
    for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
        total += (asked >> cpu) & 1u;
    }
    uint32_t answered = total;
    for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
        answered -= (missing >> cpu) & 1u;
    }
    serial_printf_unlocked("[diag] cpu backtraces round=%u receiver=%u cpus=%u answered=%u\n",
                           (unsigned)round,
                           (unsigned)self,
                           (unsigned)total,
                           (unsigned)answered);
    for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
        if (((asked >> cpu) & 1u) == 0u) {
            continue;
        }
        const diag_cpu_state_t* st = diag_cpus_answer_of(cpu, round);
        if (!st) {
            serial_printf_unlocked("[diag] bt cpu=%u no answer (offline, the diagnosis signal "
                                   "masked or held back)\n",
                                   (unsigned)cpu);
            continue;
        }
        serial_printf_unlocked("[diag] bt cpu=%u pid=%u tid=%u pc=%016llx",
                               (unsigned)cpu,
                               (unsigned)st->pid,
                               (unsigned)st->tid,
                               (unsigned long long)st->pc);
        panic_print_symbol(st->pc);
        serial_printf_unlocked(" sp=%016llx fp=%016llx flags=%016llx mode=%llx\n",
                               (unsigned long long)st->sp,
                               (unsigned long long)st->fp,
                               (unsigned long long)st->flags,
                               (unsigned long long)st->mode);
        for (uint32_t i = 0; i < st->frames; ++i) {
            serial_printf_unlocked(
                "[diag] bt   [%u] %016llx", (unsigned)i, (unsigned long long)st->ret[i]);
            panic_print_symbol(st->ret[i] - 1u);
            serial_printf_unlocked("\n");
        }
    }
    serial_printf_unlocked("[diag] cpu backtraces end\n");
}

void kpanic_diag_request(const char* source, uint64_t pc, uint64_t sp, uint64_t fp, uint64_t lr,
                         uint64_t flags, uint64_t mode) {
    /* During a panic the request is ignored: a round would wait on CPUs the
     * panic stops and print its block into the panic dump. The caller has
     * already drained and ended the request's interrupt. */
    if (kpanic_in_progress()) {
        __atomic_fetch_add(&g_diag_ignored, 1u, __ATOMIC_RELAXED);
        return;
    }
    uint32_t self = cpu_local()->cpu_id;
    serial_printf_unlocked("[nmi] %s cpu=%u rip=%016llx\n",
                           source ? source : "diagnosis request",
                           (unsigned)self,
                           (unsigned long long)pc);
    uint32_t asked = 0;
    uint32_t cpu_count = g_cpu_count > WASMOS_MAX_CPUS ? WASMOS_MAX_CPUS : g_cpu_count;
    for (uint32_t cpu = 0; cpu < cpu_count; ++cpu) {
        if (cpu == self || __atomic_load_n(&g_cpus[cpu].started, __ATOMIC_ACQUIRE)) {
            asked |= 1u << cpu;
        }
    }
    /* One block at a time: a second request, on this CPU or another, would
     * interleave its block with the first. */
    uint32_t round = diag_cpus_begin(asked);
    if (round == 0u) {
        return;
    }
    diag_cpu_state_t st;
    diag_fill_state(&st, pc, sp, fp, lr, flags, mode);
    (void)diag_cpus_answer(self, &st);
#if WASMOS_SMP
    if ((asked & ~(1u << self)) != 0u) {
        arch_diag_signal_others(asked & ~(1u << self));
    }
#endif
    uint32_t missing = diag_cpus_wait(round, asked, DIAG_CPUS_WAIT_SPINS);
    diag_print_cpus(round, asked, missing, self);
    diag_dump_threads(source);
    diag_cpus_end();
}

/* NMI vector, with two entirely different behaviours depending on whether a
 * panic is in progress.
 *
 * Outside a panic the NMI is a diagnosis request (kpanic_diag_request): logged
 * and answered through the UNLOCKED serial writer (an NMI can interrupt a CPU
 * holding the serial lock), and the handler RETURNS, resuming the interrupted
 * code.
 *
 * During a panic the NMI is the panicking CPU's stop signal.  This CPU publishes
 * its register frame into its per-CPU panic slot so the dump can include it, and
 * then HALTS FOREVER with interrupts masked — this path does not return.  The
 * exception is the panicking CPU itself, which kpanic never signals: an NMI
 * that reaches it (a diagnosis request, a round's signal, a shootdown's) is no
 * stop, and it returns to its dump, counted as an ignored request.
 *
 * The arch NMI entry (x86_nmi_handler on x86_64) decodes the interrupted
 * register state and passes it here. */
int kpanic_in_progress(void) {
    return __atomic_load_n(&g_panicking, __ATOMIC_ACQUIRE) != 0u;
}

void kpanic_nmi(uint64_t pc, uint64_t sp, uint64_t fp, uint64_t lr, uint64_t flags, uint64_t mode) {
    if (!__atomic_load_n(&g_panicking, __ATOMIC_ACQUIRE)) {
        /* Not a panic stop -- an NMI the kernel did not initiate, which is how a
         * diagnosis is requested from outside on x86_64: the test framework
         * injects one over the QEMU monitor when a command stalls, and QEMU
         * delivers it through LINT1, which only the boot CPU has set up as NMI
         * (by the firmware; lapic.c programs LINT0 only), so it reaches CPU 0.
         * The request asks the other CPUs itself. */
        kpanic_diag_request("unexpected NMI", pc, sp, fp, lr, flags, mode);
        return;
    }

    uint32_t id = cpu_local()->cpu_id;
    if (__atomic_load_n(&g_panicking, __ATOMIC_ACQUIRE) == id + 1u) {
        __atomic_fetch_add(&g_diag_ignored, 1u, __ATOMIC_RELAXED);
        return;
    }
    if (id < WASMOS_MAX_CPUS) {
        panic_cpu_ctx_t* c = &g_panic_ctx[id];
        c->pc = pc;
        c->mode = mode;
        c->flags = flags;
        c->sp = sp;
        c->fp = fp;
        c->lr = lr;
        c->pid = cpu_local()->current_process ? cpu_local()->current_process->pid : 0u;
        c->tid = cpu_local()->current_thread ? cpu_local()->current_thread->tid : 0u;
        __atomic_store_n(&c->captured, 1u, __ATOMIC_RELEASE);
    }
    arch_halt_forever();
}

/* Stops the machine and dumps every CPU's state.  Does not return under any
 * circumstances.
 *
 * reason is a short tag printed verbatim; NULL prints "(none)".  a and b are two
 * free-form 64-bit values printed in hex, by convention the identifiers that
 * make the failure diagnosable.
 *
 * Only the FIRST CPU to arrive produces the dump; a second panicking CPU halts
 * immediately so the output is not interleaved.  The winner NMIs every other CPU
 * to make it snapshot itself, waits a bounded spin for those snapshots, then
 * prints the reason and, per CPU, its frame and a backtrace.  Its own frame is
 * captured here only if kpanic_capture_origin has not already filled the slot,
 * so an exception's frame takes precedence over kpanic's own call site.
 *
 * Everything is written with the UNLOCKED serial writers: the serial lock may be
 * held by an interrupted CPU that will never release it.  A CPU that never
 * answers the NMI is reported as uncaptured rather than waited for
 * indefinitely. */
__attribute__((noreturn)) void kpanic(const char* reason, uint64_t a, uint64_t b) {
    arch_irq_disable();

    uint32_t self = cpu_local()->cpu_id;

    /* First CPU to panic wins and records itself; any later panicker
     * (including an NMI'd CPU that then also called kpanic) just halts so the
     * dump isn't interleaved. */
    if (__atomic_exchange_n(&g_panicking, self + 1u, __ATOMIC_ACQ_REL) != 0u) {
        arch_halt_forever();
    }

    /* Capture this CPU's own context directly. */
    if (self < WASMOS_MAX_CPUS) {
        panic_cpu_ctx_t* c = &g_panic_ctx[self];
        if (!__atomic_load_n(&c->captured, __ATOMIC_ACQUIRE)) {
            c->pc = addr_cast(uint64_t, __builtin_return_address(0));
            c->fp = arch_read_fp();
            c->sp = arch_read_sp();
            c->lr = 0; /* kpanic's own record is linked: the walk starts there */
            c->flags = arch_read_flags();
            c->mode = 0;
            c->pid = cpu_local()->current_process ? cpu_local()->current_process->pid : 0u;
            c->tid = cpu_local()->current_thread ? cpu_local()->current_thread->tid : 0u;
            __atomic_store_n(&c->captured, 1u, __ATOMIC_RELEASE);
        }
    }

#if WASMOS_SMP
    /* Stop every other CPU, including one spinning with interrupts masked. */
    arch_stop_other_cpus();
#endif

    /* Wait (bounded) for the others to snapshot themselves. */
    for (volatile uint64_t spin = 0; spin < 200000000ULL; ++spin) {
        int all = 1;
        for (uint32_t i = 0; i < g_cpu_count && i < WASMOS_MAX_CPUS; ++i) {
            if (i == self) {
                continue;
            }
            if (__atomic_load_n(&g_cpus[i].started, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&g_panic_ctx[i].captured, __ATOMIC_ACQUIRE)) {
                all = 0;
                break;
            }
        }
        if (all) {
            break;
        }
        arch_cpu_relax();
    }

    serial_printf_unlocked("\n================= KERNEL PANIC =================\n");
    serial_printf_unlocked("reason : %s\n", reason ? reason : "(none)");
    serial_printf_unlocked("a=%016llx b=%016llx\n", (unsigned long long)a, (unsigned long long)b);
    serial_printf_unlocked("cpus=%u  panicking_cpu=%u\n", (unsigned)g_cpu_count, (unsigned)self);
    uint32_t ignored = __atomic_load_n(&g_diag_ignored, __ATOMIC_RELAXED);
    if (ignored != 0u) {
        serial_printf_unlocked("diagnosis requests ignored during the panic: %u\n",
                               (unsigned)ignored);
    }

    for (uint32_t i = 0; i < g_cpu_count && i < WASMOS_MAX_CPUS; ++i) {
        panic_cpu_ctx_t* c = &g_panic_ctx[i];
        /* Acquire pairs with the capturing CPU's release: the frame fields read
         * below are the ones it wrote before setting `captured`. */
        uint32_t captured = __atomic_load_n(&c->captured, __ATOMIC_ACQUIRE);
        serial_printf_unlocked("--- CPU %u captured=%u pid=%u tid=%u ---\n",
                               (unsigned)i,
                               (unsigned)captured,
                               (unsigned)c->pid,
                               (unsigned)c->tid);
        if (!captured) {
            serial_printf_unlocked("    <no NMI capture (offline or stuck with NMIs masked)>\n");
            continue;
        }
        serial_printf_unlocked("    rip=%016llx rsp=%016llx rbp=%016llx rflags=%016llx\n",
                               (unsigned long long)c->pc,
                               (unsigned long long)c->sp,
                               (unsigned long long)c->fp,
                               (unsigned long long)c->flags);
        serial_printf_unlocked("    backtrace:\n");
        panic_backtrace(c);
    }
    serial_printf_unlocked("=============== END KERNEL PANIC ===============\n");

    arch_halt_forever();
}
