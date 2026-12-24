/* cpu_local_arch.h - x86_64 part of the per-CPU block: descriptor tables, the
 * hardware CPU identity, and the GS-relative self-pointer read behind
 * cpu_local(). Included only through arch/cpu_local_arch.h. */
#pragma once

#include <stdint.h>
#include "arch/x86_64/cpu_x86_64.h"

struct cpu_local;

/* Embedded in cpu_local_t as `arch`. Only code under arch/x86_64/ touches these
 * fields.
 * Interrupt stacks (IST1 / RSP0) are separate per-CPU allocations whose top
 * addresses are stored in tss.ist1 / tss.rsp0. For the BSP these are static
 * arrays in cpu_x86_64.c; for APs they are allocated at SMP bring-up time. */
typedef struct {
    /* The FXSAVE64 image (process_context_t.fp_state, 16-byte aligned) that the
     * timer stub (isr_irq_0) saves ring-3 x87/SSE state into on entry from
     * ring 3 and restores it from on return to ring 3: the one of the thread last
     * dispatched on this CPU (cpu_set_user_fp_area), 0 before the first
     * dispatch. It must stay the first member: cpu_isr.S reads it at
     * %gs:CPU_LOCAL_USER_FP_OFFSET (16). */
    uint8_t* user_fp_state;
    uint32_t apic_id; /* hardware LAPIC ID from MADT */
    uint64_t gdt[GDT_ENTRY_COUNT];
    tss_t tss;
} arch_cpu_t;

/* The calling CPU's cpu_local_t, read from GS:0. Valid once entry.S's
 * _start_high (BSP, before kmain) or x86_ap_cpu_init() (AP) has loaded the GS
 * base; the self-pointer at offset 0 of cpu_local_t is what GS:0 resolves to. */
static inline struct cpu_local* arch_cpu_local_self(void) {
    struct cpu_local* p;
    __asm__ volatile("mov %%gs:0, %0" : "=r"(p));
    return p;
}
