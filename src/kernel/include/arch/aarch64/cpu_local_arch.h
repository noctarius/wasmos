/* cpu_local_arch.h - aarch64 part of the per-CPU block and the TPIDR_EL1
 * self-pointer read behind cpu_local(). Included only through
 * arch/cpu_local_arch.h. */
#pragma once

#include <stdint.h>

struct cpu_local;

/* Embedded in cpu_local_t as `arch`. Only code under arch/aarch64/ touches
 * these fields. */
typedef struct {
    uint64_t mpidr;      /* MPIDR_EL1 affinity of this CPU (Aff3..Aff0) */
    uintptr_t gicr_base; /* this CPU's GICv3 redistributor (RD_base), kernel VA;
                          * 0 until gic_cpu_init has found it */
    /* GICv2 (gicv2_aarch64.c): this CPU's interface bit in GICD_ITARGETSR and
     * GICD_SGIR, set by gic_cpu_init, and the acknowledge value of the IRQ and of
     * the FIQ being handled, which the end-of-interrupt write takes back. */
    uint32_t gicc_irq_iar;
    uint32_t gicc_fiq_iar;
    uint8_t gic_cpu_target;
    /* Set to 1, with release ordering, by a secondary that read its boot block
     * and then parks without coming online (smp_ap_c_entry), so smp_cpus_up
     * starts the next CPU instead of waiting out the timeout. `started` stays
     * 0: the CPU is offline to the scheduler and kpanic. */
    volatile uint8_t refused;
} arch_cpu_t;

/* The calling CPU's cpu_local_t, read from TPIDR_EL1. The boot CPU's is valid
 * from kmain's first instruction (entry.S _start_high writes it), a
 * secondary's from smp_ap_c_entry on; EL0 cannot read or write it. */
static inline struct cpu_local* arch_cpu_local_self(void) {
    struct cpu_local* p;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(p));
    return p;
}
