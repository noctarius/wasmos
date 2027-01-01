/* cpu_aarch64.c - aarch64 per-CPU setup and exception reporting. Implements
 * cpu.h and the per-CPU array of cpu_local.h. */
#include <stddef.h>
#include <stdint.h>

#include "arch/arch_context.h"
#include "arch/arch_cpu.h"
#include "cpu.h"
#include "cpu_features.h"
#include "cpu_local.h"
#include "gic_aarch64.h"
#include "irq.h"
#include "klog.h"
#include "kpanic.h"
#include "memory.h"
#include "process.h"
#include "serror_aarch64.h"
#include "syscall.h"
#include "serial.h"
#include "string.h"
#include "paging.h"

void aarch64_irq(irq_frame_t* frame);
/* SPSR_EL1.I: IRQs were masked in the interrupted context (ARM ARM C5.2.18). */
#define SPSR_I (1u << 7)
/* Handles interrupt `intid`, which the FIQ path acknowledged, as an IRQ:
 * dispatched and ended by the IRQ path's code (irq_aarch64.c). */
void aarch64_irq_from_fiq(irq_frame_t* frame, uint32_t intid);
/* The diagnosis doorbell (diag_doorbell_aarch64.c): whether `intid` is its
 * SPI, and draining its UART so the level interrupt drops before its end. */
int aarch64_diag_doorbell_is(uint32_t intid);
void aarch64_diag_doorbell_drain(void);
/* The diagnosis doorbell's presence probe (diag_doorbell_aarch64.c): 1 when a
 * same-EL data abort with syndrome `esr` is the probe's external abort, which
 * it resolves by stepping *elr past the load. */
int aarch64_mmio_probe_fault(uint64_t esr, uint64_t* elr);

/* g_cpus[0] is the boot CPU. Only one CPU runs until PSCI CPU_ON bring-up
 * exists. */
cpu_local_t g_cpus[WASMOS_MAX_CPUS];
uint32_t g_cpu_count = 1;

/* Exception level _start was entered at (1 or 2), stored by entry.S. It
 * selects the PSCI conduit when the FADT declares none (platform_aarch64.c):
 * firmware below an EL2 entry answers SMC, a hypervisor below an EL1 entry
 * answers HVC. */
uint32_t aarch64_boot_el;

/* Fill in the boot CPU's slot and set up the interrupt layer's bookkeeping
 * (irq_init); the GIC itself comes up in irq_late_init, once the ACPI MADT can
 * be read. entry.S installed the exception vectors and pointed TPIDR_EL1 at
 * this slot before kmain. */
void cpu_init(void) {
    cpu_local_t* bsp = &g_cpus[0];
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    bsp->self = bsp;
    bsp->cpu_id = 0;
    bsp->started = 1;
    bsp->arch.mpidr = mpidr & 0xFF00FFFFFFULL;
    (void)aarch64_cpu_isa_features_join();
    irq_init();
}

/* The system's ISA feature set (cpu_features.h): every CPU joins it in
 * aarch64_cpu_isa_features_join, cpu_isa_features freezes it. */
static uint32_t g_isa_features = CPU_FEATURES_INIT;

int aarch64_cpu_isa_features_join(void) {
    uint64_t isar0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    return cpu_features_join(&g_isa_features, cpu_features_from_aa64isar0(isar0));
}

uint32_t cpu_isa_features(void) {
    int first = 0;
    uint32_t features = cpu_features_freeze(&g_isa_features, &first);
    if (first) {
        klog_printf("[cpu] ISA features of every CPU: %s\n",
                    (features & WASMOS_APP_CPU_AARCH64_LSE) != 0u ? "lse" : "none");
    }
    return features;
}

/* The kernel runs at its higher-half addresses from entry.S on, and the vector
 * table and per-CPU pointer already hold higher-half addresses: nothing to
 * relocate. */
void cpu_relocate_tables_high(void) {}

/* Per-CPU kernel stack an exception from EL0 enters on, indexed by
 * cpu_local_t.cpu_id. context_switch.S loads it into SP_EL1 whenever it
 * resumes an EL0 context, which is the role TSS.rsp0 plays on x86_64. */
uint64_t aarch64_kernel_entry_sp[WASMOS_MAX_CPUS];

/* context_switch.S reads cpu_id at this offset through TPIDR_EL1. */
_Static_assert(offsetof(cpu_local_t, cpu_id) == 8, "cpu_local_t cpu_id offset changed");

void cpu_set_kernel_stack(uint64_t rsp0) {
    uint32_t cpu = cpu_local()->cpu_id;
    if (cpu < WASMOS_MAX_CPUS) {
        aarch64_kernel_entry_sp[cpu] = rsp0 & ~0xFULL;
    }
}

void cpu_set_user_fp_area(uint8_t* fp_state) {
    (void)fp_state;
}

void arch_irq_frame_log(const irq_frame_t* frame) {
    klog_printf("[irq] frame elr=%016llx spsr=%016llx sp=%016llx x0=%016llx x30=%016llx\n",
                (unsigned long long)frame->elr,
                (unsigned long long)frame->spsr,
                (unsigned long long)frame->sp,
                (unsigned long long)frame->x[0],
                (unsigned long long)frame->x[30]);
}

/* Vector indices (vectors.S): synchronous, IRQ and FIQ, taken from EL1 on
 * SP_EL1 and from EL0. */
#define VECTOR_EL1_SYNC 4u
#define VECTOR_EL1_IRQ 5u
#define VECTOR_EL1_FIQ 6u
#define VECTOR_EL0_SYNC 8u
#define VECTOR_EL0_IRQ 9u
#define VECTOR_EL0_FIQ 10u
/* The low two bits of a vector index are its type; 3 is SError. */
#define VECTOR_TYPE_MASK 3u
#define VECTOR_TYPE_SERROR 3u

/* Whether the PE implements FEAT_RAS: ID_AA64PFR0_EL1.RAS, bits [31:28], is
 * non-zero (ARM ARM D17.2.67). */
static int aarch64_ras_implemented(void) {
    uint64_t pfr0;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    return ((pfr0 >> 28) & 0xFu) != 0u;
}

/* RNDR draws attempted per 64-bit word before the fill is refused. RNDR reports
 * a transient failure with PSTATE.NZCV = 0b0100, and success with 0b0000 (Arm
 * ARM, "RNDR, Random Number"). */
#define RNDR_TRIES 10u

/* Whether the PE implements FEAT_RNG: ID_AA64ISAR0_EL1.RNDR, bits [63:60], is
 * non-zero (ARM ARM D17.2.61). */
static int aarch64_rng_implemented(void) {
    uint64_t isar0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    return ((isar0 >> 60) & 0xFu) != 0u;
}

int cpu_random_fill(uint8_t* buf, uint64_t len) {
    if (!aarch64_rng_implemented()) {
        return -1;
    }
    for (uint64_t at = 0; at < len;) {
        uint64_t word = 0;
        uint32_t ok = 0;
        for (uint32_t tries = 0; tries < RNDR_TRIES && !ok; ++tries) {
            /* RNDR is s3_3_c2_c4_0; NZCV is 0b0000 on success. */
            __asm__ volatile("mrs %0, s3_3_c2_c4_0\n\tcset %w1, ne"
                             : "=r"(word), "=r"(ok)
                             :
                             : "cc");
        }
        if (!ok) {
            return -1;
        }
        for (uint32_t i = 0; i < 8u && at < len; ++i, ++at) {
            buf[at] = (uint8_t)(word >> (i * 8u));
        }
    }
    return 0;
}

/* An FIQ is one of the kernel's Group 0 interrupts, told apart by INTID:
 *   GIC_SGI_STOP  kpanic's stop request (gic_send_stop_others): capture the
 *                 interrupted state and halt, the interrupt ended first, since
 *                 a panicking capture does not return;
 *   GIC_SGI_DIAG  a diagnosis round asks this CPU for its state
 *                 (gic_send_diag_others): record it and return;
 *   the doorbell  the diagnosis doorbell UART received a byte (boot CPU only):
 *                 drain it and answer the request (kpanic_diag_request).
 * The last two end the interrupt before the work, which takes no lock and
 * returns, and runs with FIQs masked, so neither nests.
 *
 * A GICv2 with both groups enabled acknowledges either group here
 * (GICC_CTLR.AckCtl): the IRQ path can take a Group 0 interrupt first, and the
 * FIQ it latched then acknowledges a pending Group 1 interrupt instead. That
 * one is not lost: it goes to the IRQ dispatch where the interrupted context
 * had IRQs unmasked, and is made pending again for the IRQ path where it had
 * them masked (SPSR_EL1.I), since IRQ handlers take locks that context may
 * hold. With nothing pending the acknowledge reads a special INTID. */
static void aarch64_fiq(irq_frame_t* frame) {
    uint32_t intid = gic_fiq_ack();
    if (intid >= GIC_INTID_SPECIAL_FIRST) {
        return;
    }
    if (intid == GIC_SGI_STOP) {
        gic_fiq_eoi(intid);
        kpanic_nmi(frame->elr, frame->sp, frame->x[29], frame->x[30], frame->spsr, 0);
        return;
    }
    if (intid == GIC_SGI_DIAG) {
        gic_fiq_eoi(intid);
        (void)kpanic_diag_answer(frame->elr, frame->sp, frame->x[29], frame->x[30], frame->spsr, 0);
        return;
    }
    if (aarch64_diag_doorbell_is(intid)) {
        aarch64_diag_doorbell_drain();
        gic_fiq_eoi(intid);
        kpanic_diag_request(
            "diag doorbell", frame->elr, frame->sp, frame->x[29], frame->x[30], frame->spsr, 0);
        return;
    }
    if (frame->spsr & SPSR_I) {
        gic_fiq_repend(intid);
    } else {
        aarch64_irq_from_fiq(frame, intid);
    }
}

/* ESR_EL1 exception classes and abort fields (ARM ARM D17.2.37). */
#define ESR_EC(esr) (((esr) >> 26) & 0x3Fu)
#define ESR_EC_IABT_LOWER 0x20u
#define ESR_EC_IABT_SAME 0x21u
#define ESR_EC_DABT_LOWER 0x24u
#define ESR_EC_DABT_SAME 0x25u
#define ESR_EC_SVC64 0x15u
#define ESR_ISS_WNR (1u << 6)
#define ESR_ISS_FSC(esr) ((esr) & 0x3Fu)
/* Fault status codes 0b0010LL (access flag) and 0b0011LL (permission): a
 * translation existed. 0b0001LL (translation) means none did. */
#define FSC_IS_ACCESS_FLAG(fsc) (((fsc) & 0x3Cu) == 0x08u)
#define FSC_IS_PERMISSION(fsc) (((fsc) & 0x3Cu) == 0x0Cu)
/* 0b0001LL: no valid translation at that level. */
#define FSC_IS_TRANSLATION(fsc) (((fsc) & 0x3Cu) == 0x04u)

/* An instruction or data abort as an MM_FAULT_* mask. */
static uint32_t abort_access(uint64_t esr) {
    uint32_t ec = (uint32_t)ESR_EC(esr);
    uint32_t fsc = (uint32_t)ESR_ISS_FSC(esr);
    uint32_t access = 0;
    if (FSC_IS_ACCESS_FLAG(fsc) || FSC_IS_PERMISSION(fsc)) {
        access |= MM_FAULT_PRESENT;
    }
    if (ec == ESR_EC_IABT_LOWER || ec == ESR_EC_DABT_LOWER) {
        access |= MM_FAULT_USER;
    }
    if (ec == ESR_EC_IABT_LOWER || ec == ESR_EC_IABT_SAME) {
        access |= MM_FAULT_EXEC;
    } else if (esr & ESR_ISS_WNR) {
        access |= MM_FAULT_WRITE;
    }
    return access;
}

/* Resolutions of one abort in a row (same ELR and FAR, on one CPU) after which
 * it is reported as a fault loop. A demand fault resolves once and a remap's
 * break-before-make window a few times; this many is neither. */
#define ABORT_REPEAT_REPORT 256u

/* Record that the abort at `elr` on `far` was resolved by `by`, and log it once
 * when the same abort has been resolved ABORT_REPEAT_REPORT times in a row on
 * this CPU: the access faults again after every resolution, so the context
 * never makes progress (#701). */
static void abort_note_resolved(uint64_t esr, uint64_t far, uint64_t elr, const char* by) {
    cpu_local_t* cpu = cpu_local();
    if (cpu->abort_repeat_elr != elr || cpu->abort_repeat_far != far) {
        cpu->abort_repeat_elr = elr;
        cpu->abort_repeat_far = far;
        cpu->abort_repeat_count = 1u;
        return;
    }
    if (++cpu->abort_repeat_count == ABORT_REPEAT_REPORT) {
        klog_printf("[cpu] abort loop pid=%u esr=%016llx far=%016llx elr=%016llx resolved %u "
                    "times by %s\n",
                    (unsigned int)process_current_pid(),
                    (unsigned long long)esr,
                    (unsigned long long)far,
                    (unsigned long long)elr,
                    (unsigned int)ABORT_REPEAT_REPORT,
                    by);
    }
}

/* Service an instruction or data abort through mm_handle_page_fault, the
 * neutral fault path (memory.h MM_FAULT_*). Returns 0 when the fault was
 * resolved, -1 when it was not; the caller decides what an unresolved abort
 * costs (terminate_el0 for EL0, a panic for EL1). Unlike x86_64 there is no
 * stale-TLB retry: every invalidation here is broadcast (paging.c). The one
 * retry is for a remap's break-before-make window. A resolved abort at `elr`
 * is recorded by abort_note_resolved. */
static int handle_abort(uint64_t esr, uint64_t far, uint64_t elr) {
    /* A translation fault on a page another CPU is remapping right now: the
     * entry is invalid only between its break and its make, and the access
     * succeeds once retried (paging_fault_retry_after_remap). */
    if (FSC_IS_TRANSLATION((uint32_t)ESR_ISS_FSC(esr)) && paging_fault_retry_after_remap(far)) {
        abort_note_resolved(esr, far, elr, "remap retry");
        return 0;
    }
    process_t* proc = process_get(process_current_pid());
    if (!proc) {
        return -1;
    }
    if (mm_handle_page_fault(proc->context_id, far, abort_access(esr), 0) != 0) {
        return -1;
    }
    abort_note_resolved(esr, far, elr, "demand paging");
    return 0;
}

/* Exception classes the ring-3 suite's fault probes raise, beside the aborts
 * above (ARM ARM D17.2.37). */
#define ESR_EC_UNKNOWN 0x00u
#define ESR_EC_MSR_MRS 0x18u
#define ESR_EC_PC_ALIGN 0x22u
#define ESR_EC_BRK64 0x3Cu

/* The ring-3 suite's verdict on a fault probe's class, the aarch64 side of the
 * "[test] ring3 fault <name> reason ok" markers x86_64 emits from its exception
 * handlers: a probe (kernel_ring3_probe_runtime.c) is recognised by its process
 * name and must have died of the class it was written to raise. A probe never
 * runs outside a WASMOS_RING3_SMOKE kernel, so nothing else matches. */
static void ring3_fault_reason(const process_t* proc, uint64_t esr, uint64_t far) {
    const char* name = proc ? proc->name : 0;
    uint32_t ec = (uint32_t)ESR_EC(esr);
    if (!name || strncmp(name, "ring3-fault", 11) != 0) {
        return;
    }
    if (strcmp(name, "ring3-fault") == 0 && ec == ESR_EC_DABT_LOWER && (far >> 63) != 0u) {
        /* The read reached for the kernel half (TTBR1) and was refused. */
        klog_write("[test] ring3 fault isolate ok\n");
    } else if (strcmp(name, "ring3-fault-write") == 0 && ec == ESR_EC_DABT_LOWER &&
               (esr & ESR_ISS_WNR) != 0u && FSC_IS_PERMISSION(ESR_ISS_FSC(esr))) {
        klog_write("[test] ring3 fault write reason ok\n");
    } else if (strcmp(name, "ring3-fault-exec") == 0 && ec == ESR_EC_IABT_LOWER) {
        klog_write("[test] ring3 fault exec reason ok\n");
    } else if (strcmp(name, "ring3-fault-ud") == 0 && ec == ESR_EC_UNKNOWN) {
        klog_write("[test] ring3 fault ud reason ok\n");
    } else if (strcmp(name, "ring3-fault-gp") == 0 && ec == ESR_EC_MSR_MRS) {
        klog_write("[test] ring3 fault gp reason ok\n");
    } else if (strcmp(name, "ring3-fault-bp") == 0 && ec == ESR_EC_BRK64) {
        klog_write("[test] ring3 fault bp reason ok\n");
    } else if (strcmp(name, "ring3-fault-ac") == 0 && ec == ESR_EC_PC_ALIGN) {
        klog_write("[test] ring3 fault ac reason ok\n");
    }
}

/* End the current process for a synchronous exception taken from EL0 that
 * neither the syscall path nor mm_handle_page_fault consumed: an unresolved
 * instruction or data abort, an undefined instruction, BRK, a PC or SP
 * alignment fault, or any other EL0 class. The one place that sets the exit
 * status (-11) and reason (PROC_EXIT_REASON_FAULTED) for an EL0 fault, matching
 * every CPL3 exception on x86_64. `what` names the class in the log line
 * ("page fault" for an abort, "exception" otherwise). Does not return to the
 * faulting context. */
static void terminate_el0(const char* what, uint64_t esr, uint64_t far, const irq_frame_t* frame) {
    uint32_t pid = process_current_pid();
    process_t* proc = process_get(pid);
    if (!proc) {
        kpanic("aarch64_el0_exception_without_process", esr, frame->elr);
    }
    klog_printf("[cpu] user %s terminate pid=%u ec=%02x esr=%016llx far=%016llx elr=%016llx\n",
                what,
                (unsigned int)pid,
                (unsigned int)ESR_EC(esr),
                (unsigned long long)esr,
                (unsigned long long)far,
                (unsigned long long)frame->elr);
    ring3_fault_reason(proc, esr, far);
    process_set_exit(proc, -11, PROC_EXIT_REASON_FAULTED);
    process_yield(PROCESS_RUN_EXITED);
}

/* Called from vectors.S for every exception. `kind` is the vector index. IRQs
 * go to the GIC dispatch, and an SVC from EL0 to syscall_dispatch, whose result
 * returns in x0 (ELR already points past the SVC). Instruction and data aborts
 * go to mm_handle_page_fault. Every SYNCHRONOUS exception from EL0 that is not an
 * SVC or a resolved abort ends the process (terminate_el0). An SError from
 * either level is decided by its RAS syndrome (aarch64_serror_classify): a
 * corrected error is logged and the interrupted context resumes. Anything else
 * is fatal: an EL1 exception that is not a resolvable abort, and every other
 * SError.
 * TODO: an uncorrected SError taken from EL0 (an asynchronous external abort,
 * for example on a device or DMA window the process was granted) still panics
 * the kernel rather than ending the process that caused it. It is
 * asynchronous, so the process current when it is taken need not be that one;
 * attributing it needs error synchronization (IESB / an ESB at exception
 * entry) or the error record's address (#283). */
void aarch64_exception(irq_frame_t* frame, uint64_t kind) {
    if (kind == VECTOR_EL1_FIQ || kind == VECTOR_EL0_FIQ) {
        aarch64_fiq(frame);
        return;
    }
    /* Taking the exception masked FIQs along with everything else. An FIQ is
     * the stop request, which never returns; a diagnosis request or answer,
     * which takes no lock and returns; or a Group 1 interrupt that runs IRQ code
     * only where the interrupted context had IRQs unmasked (aarch64_fiq). So
     * unmasking here is safe at any depth -- and it is what lets the stop and
     * the diagnosis reach a CPU spinning inside a handler, a syscall or the
     * kernel code they call. */
    if (kind == VECTOR_EL1_SYNC || kind == VECTOR_EL0_SYNC || kind == VECTOR_EL1_IRQ ||
        kind == VECTOR_EL0_IRQ) {
        __asm__ volatile("msr daifclr, #1" ::: "memory");
    }
    if (kind == VECTOR_EL1_IRQ || kind == VECTOR_EL0_IRQ) {
        aarch64_irq(frame);
        return;
    }
    uint64_t esr;
    uint64_t far;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    if (kind == VECTOR_EL0_SYNC && ESR_EC(esr) == ESR_EC_SVC64) {
        arch_syscall_set_result(frame, syscall_dispatch(frame));
        return;
    }
    if (kind == VECTOR_EL0_SYNC) {
        uint32_t ec = (uint32_t)ESR_EC(esr);
        int is_abort = ec == ESR_EC_IABT_LOWER || ec == ESR_EC_DABT_LOWER;
        if (is_abort && handle_abort(esr, far, frame->elr) == 0) {
            return;
        }
        terminate_el0(is_abort ? "page fault" : "exception", esr, far, frame);
        return;
    }
    if ((kind & VECTOR_TYPE_MASK) == VECTOR_TYPE_SERROR &&
        aarch64_serror_classify(esr, aarch64_ras_implemented()) == AARCH64_SERROR_CONTINUE) {
        klog_printf("[cpu] SError survived kind=%llu esr=%016llx elr=%016llx\n",
                    (unsigned long long)kind,
                    (unsigned long long)esr,
                    (unsigned long long)frame->elr);
        return;
    }
    if (kind == VECTOR_EL1_SYNC) {
        uint32_t ec = (uint32_t)ESR_EC(esr);
        if (ec == ESR_EC_DABT_SAME && aarch64_mmio_probe_fault(esr, &frame->elr)) {
            return;
        }
        if (ec == ESR_EC_IABT_SAME || ec == ESR_EC_DABT_SAME) {
            if (handle_abort(esr, far, frame->elr) == 0) {
                return;
            }
            klog_write("[cpu] page fault not handled\n");
        }
    }
    klog_printf("[cpu] unhandled exception kind=%llu esr=%016llx far=%016llx\n",
                (unsigned long long)kind,
                (unsigned long long)esr,
                (unsigned long long)far);
    arch_irq_frame_log(frame);
    /* The interrupted context becomes this CPU's panic-dump entry: its pc,
     * stack and frame pointer, and LR for the caller of a function that links
     * no frame record (backtrace.h). For a synchronous exception ELR is the
     * faulting instruction; for an SError, which is asynchronous, it is where
     * the error was taken, and from EL0 a user pc with an empty backtrace.
     * a=ESR; b=ELR. */
    kpanic_capture_origin(frame->elr, frame->sp, frame->x[29], frame->x[30], frame->spsr, 0);
    kpanic("aarch64_unhandled_exception", esr, frame->elr);
}

/* debug.exception_test (aarch64_exception_test_raise). Each trigger moves sp to
 * the top of g_aarch64_exception_test_stack, clears x29 so the frame-record
 * walk has nothing to read, and calls with `bl` a leaf that raises its
 * exception: the leaf links no frame record, so the faulting context's caller
 * is only in LR, which is the trigger's *_return label (backtrace.h). The
 * leaf's *_fault label is the instruction ELR_EL1 must name: for an exception
 * an instruction generates, such as UDF or BRK, the preferred return address
 * is that instruction (Arm ARM, "Preferred exception return address"). The
 * stack is the only one the panic path then runs on, so it is sized for that
 * path, not for the trigger. */
#define AARCH64_EXCEPTION_TEST_STACK_SIZE 32768u
static uint8_t g_aarch64_exception_test_stack[AARCH64_EXCEPTION_TEST_STACK_SIZE]
    __attribute__((aligned(16)));

extern void aarch64_exception_test_udf(uint64_t stack_top);
extern void aarch64_exception_test_brk(uint64_t stack_top);
extern const char aarch64_exception_test_udf_return[];
extern const char aarch64_exception_test_udf_fault[];
extern const char aarch64_exception_test_brk_return[];
extern const char aarch64_exception_test_brk_fault[];

__asm__(".text\n"
        ".global aarch64_exception_test_udf\n"
        ".type aarch64_exception_test_udf, %function\n"
        "aarch64_exception_test_udf:\n"
        "    mov sp, x0\n"
        "    mov x29, xzr\n"
        "    bl aarch64_exception_test_udf_fault\n"
        ".global aarch64_exception_test_udf_return\n"
        "aarch64_exception_test_udf_return:\n"
        "1:  wfi\n"
        "    b 1b\n"
        ".global aarch64_exception_test_udf_fault\n"
        ".type aarch64_exception_test_udf_fault, %function\n"
        "aarch64_exception_test_udf_fault:\n"
        "    udf #0\n"
        ".global aarch64_exception_test_brk\n"
        ".type aarch64_exception_test_brk, %function\n"
        "aarch64_exception_test_brk:\n"
        "    mov sp, x0\n"
        "    mov x29, xzr\n"
        "    bl aarch64_exception_test_brk_fault\n"
        ".global aarch64_exception_test_brk_return\n"
        "aarch64_exception_test_brk_return:\n"
        "1:  wfi\n"
        "    b 1b\n"
        ".global aarch64_exception_test_brk_fault\n"
        ".type aarch64_exception_test_brk_fault, %function\n"
        "aarch64_exception_test_brk_fault:\n"
        "    brk #0\n");

void aarch64_exception_test_raise(uint32_t ec) {
    uint64_t stack_top =
        addr_cast(uint64_t, &g_aarch64_exception_test_stack[0]) + AARCH64_EXCEPTION_TEST_STACK_SIZE;
    void (*trigger)(uint64_t) = 0;
    uint64_t pc = 0;
    uint64_t lr = 0;
    if (ec == ESR_EC_UNKNOWN) {
        trigger = aarch64_exception_test_udf;
        pc = addr_cast(uint64_t, aarch64_exception_test_udf_fault);
        lr = addr_cast(uint64_t, aarch64_exception_test_udf_return);
    } else if (ec == ESR_EC_BRK64) {
        trigger = aarch64_exception_test_brk;
        pc = addr_cast(uint64_t, aarch64_exception_test_brk_fault);
        lr = addr_cast(uint64_t, aarch64_exception_test_brk_return);
    } else {
        klog_printf("[exception-test] vector %u unsupported; not run\n", (unsigned)ec);
        return;
    }
    serial_printf("[exception-test] vector=%u rip=%016llx rsp=%016llx ret=%016llx\n",
                  (unsigned)ec,
                  (unsigned long long)pc,
                  (unsigned long long)stack_top,
                  (unsigned long long)lr);
    trigger(stack_top);
}
