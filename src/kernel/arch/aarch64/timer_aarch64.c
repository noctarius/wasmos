/* timer_aarch64.c - the scheduler tick from the EL1 virtual timer (ARM ARM
 * D11.2). Implements arch/arch_timer.h. The counter frequency comes from
 * CNTFRQ_EL0, so no calibration is needed. The tick is periodic by advancing
 * the compare value one interval at a time, which keeps the period from
 * drifting by however late each interrupt was taken.
 *
 * The same counter, CNTVCT_EL0, is the clock counter (arch_clock_init): the
 * system counter is common to every PE and runs at the constant CNTFRQ_EL0
 * rate (ARM ARM D11.1.2), and the virtual offset is the same on every CPU of
 * a VM, so reads on different CPUs are ordered. */
#include "arch/arch_timer.h"

#include "gic_aarch64.h"
#include "klog.h"

/* PPI of the EL1 virtual timer (ARM BSA; QEMU virt's ACPI GTDT agrees). */
#define TIMER_VIRT_PPI 27u
#define CNTV_CTL_ENABLE (1u << 0)

/* Counter ticks per scheduler tick, the same on every CPU; written once by
 * arch_timer_start on the boot CPU before any secondary starts. */
static uint64_t g_timer_interval;

/* Start the calling CPU's virtual timer one interval from now. The timer and
 * its PPI are per CPU; the PPI is enabled separately (aarch64_timer_enable_ppi),
 * because the boot CPU starts its timer in timer_init, before irq_late_init
 * brings the GIC up from the MADT. The timer's output is level-sensitive, so a
 * deadline that passes before the PPI is enabled is delivered once it is. */
static void timer_program_this_cpu(void) {
    uint64_t now;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    __asm__ volatile("msr cntv_cval_el0, %0\n"
                     "msr cntv_ctl_el0, %1\n"
                     "isb" ::"r"(now + g_timer_interval),
                     "r"((uint64_t)CNTV_CTL_ENABLE)
                     : "memory");
}

/* Enable the calling CPU's tick PPI on its redistributor. The boot CPU's comes
 * from irq_late_init, once gic_init has run. */
void aarch64_timer_enable_ppi(void) {
    gic_enable_ppi(TIMER_VIRT_PPI);
}

void arch_timer_start(uint32_t hz) {
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    g_timer_interval = freq / hz;
    timer_program_this_cpu();
    klog_printf("[timer] generic timer freq=%llu hz=%u interval=%llu\n",
                (unsigned long long)freq,
                (unsigned int)hz,
                (unsigned long long)g_timer_interval);
}

/* A secondary CPU's tick, at the rate arch_timer_start chose. Secondaries
 * start after the GIC is up, so their PPI is enabled at once. */
void aarch64_timer_start_secondary(void) {
    timer_program_this_cpu();
    aarch64_timer_enable_ppi();
}

/* Arm the next tick, one interval after the previous deadline; a deadline
 * already in the past (ticks were missed) restarts the period from now. */
void aarch64_timer_rearm(void) {
    uint64_t cval;
    uint64_t now;
    __asm__ volatile("mrs %0, cntv_cval_el0" : "=r"(cval));
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    cval += g_timer_interval;
    if (cval <= now) {
        cval = now + g_timer_interval;
    }
    __asm__ volatile("msr cntv_cval_el0, %0\n"
                     "isb" ::"r"(cval)
                     : "memory");
}

/* Whether intid is the scheduler tick. */
int aarch64_timer_is_tick(uint32_t intid) {
    return intid == TIMER_VIRT_PPI;
}

uint64_t arch_clock_init(void) {
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq;
}

/* The ISB keeps the counter read from being taken ahead of the instructions
 * before it (ARM ARM D11.2.2: reads of CNTVCT_EL0 can occur speculatively and
 * out of order). */
uint64_t arch_clock_read(void) {
    uint64_t now;
    __asm__ volatile("isb\n"
                     "mrs %0, cntvct_el0"
                     : "=r"(now)
                     :
                     : "memory");
    return now;
}
