/* timer_x86_64.c - x86_64 scheduler tick source: the i8253 PIT channel 0 in
 * WASMOS_IRQ_MODE 0, the LAPIC periodic timer in modes 1 and 2. The tick reaches
 * timer_handle_irq() through the IRQ 0 handler (PIT) or the LAPIC timer vector.
 *
 * The clock counter (arch_clock_init) is the TSC when CPUID reports it
 * invariant: it then runs at a constant rate in every P-, C- and T-state
 * (Intel SDM Vol. 3B, 18.17.1 "Invariant TSC"), and the TSCs of all CPUs,
 * started together at reset and never written by this kernel, read the same.
 * Its rate is measured once against PIT channel 2. Without an invariant TSC
 * there is no clock counter, and timer_now_ns counts scheduler ticks. */
#include "arch/arch_timer.h"
#include "arch/x86_64/io.h"
#include "klog.h"
#if WASMOS_IRQ_MODE == 0
#include "irq.h"
#else
#include "arch/x86_64/lapic.h"
#endif

#define PIT_CMD_PORT 0x43
#define PIT_BASE_HZ 1193182u
#if WASMOS_IRQ_MODE == 0
#define PIT_CH0_PORT 0x40
#define PIT_CMD_SQUARE_WAVE 0x36
#endif
#define PIT_CH2_PORT 0x42
#define PIT_GATE_PORT 0x61
/* Channel 2, lobyte/hibyte access, mode 0 (interrupt on terminal count),
 * binary. */
#define PIT_CMD_CH2_ONESHOT 0xB0
/* Port 0x61: bit 0 gates channel 2, bit 1 drives the speaker from it, bit 5
 * reads channel 2's output. */
#define PIT_GATE_CH2 0x01u
#define PIT_GATE_SPEAKER 0x02u
#define PIT_GATE_CH2_OUT 0x20u
/* The calibration window: 23864 PIT clocks, 20.000 ms. */
#define TSC_CAL_PIT_COUNT 23864u

/* In PIT mode the divisor is clamped to 1..0xFFFF, so the achieved rate
 * saturates at roughly 18.2 Hz (divisor 0xFFFF) and PIT_BASE_HZ (divisor 1);
 * timer.c keeps the REQUESTED rate, so tick conversions drift if the clamp
 * engages. In LAPIC modes this maps the LAPIC MMIO, disables the 8259 PIC and
 * starts the calibrated periodic timer, which needs paging_map_4k and therefore
 * runs after mm_init(). */
void arch_timer_start(uint32_t hz) {
#if WASMOS_IRQ_MODE == 0
    uint32_t divisor = PIT_BASE_HZ / hz;
    if (divisor == 0) {
        divisor = 1;
    }
    if (divisor > 0xFFFFu) {
        divisor = 0xFFFFu;
    }

    outb(PIT_CMD_PORT, PIT_CMD_SQUARE_WAVE);
    outb(PIT_CH0_PORT, (uint8_t)(divisor & 0xFFu));
    outb(PIT_CH0_PORT, (uint8_t)((divisor >> 8) & 0xFFu));

    irq_unmask(0);
    klog_write("[timer] pit init\n");
#else
    lapic_init(hz);
    klog_write("[timer] lapic timer active\n");
#endif
}

static void cpuid(uint32_t leaf, uint32_t* eax, uint32_t* ebx, uint32_t* ecx, uint32_t* edx) {
    uint32_t a = leaf, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    *eax = a;
    *ebx = b;
    *ecx = c;
    *edx = d;
}

/* CPUID.80000007H:EDX bit 8, "Invariant TSC" (Intel SDM Vol. 2A, CPUID). */
static int tsc_invariant(void) {
    uint32_t a, b, c, d;
    cpuid(0x80000000u, &a, &b, &c, &d);
    if (a < 0x80000007u) {
        return 0;
    }
    cpuid(0x80000007u, &a, &b, &c, &d);
    return (int)((d >> 8) & 1u);
}

/* The LFENCE keeps RDTSC from executing before the instructions ahead of it
 * have completed (Intel SDM Vol. 2B, RDTSC). */
static uint64_t tsc_read(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence\n"
                     "rdtsc"
                     : "=a"(lo), "=d"(hi)
                     :
                     : "memory");
    return ((uint64_t)hi << 32) | lo;
}

/* The TSC's rate in Hz, measured over a TSC_CAL_PIT_COUNT one-shot of PIT
 * channel 2, whose output is polled on port 0x61 without an interrupt, so it
 * disturbs neither the tick nor the 8259. The count starts once its high byte
 * is written; the error is the latency of one port read at either end (a few
 * microseconds against 20 ms). */
static uint64_t tsc_calibrate(void) {
    uint8_t gate = inb(PIT_GATE_PORT);
    outb(PIT_GATE_PORT, (uint8_t)((gate & ~PIT_GATE_SPEAKER) | PIT_GATE_CH2));
    outb(PIT_CMD_PORT, PIT_CMD_CH2_ONESHOT);
    outb(PIT_CH2_PORT, (uint8_t)(TSC_CAL_PIT_COUNT & 0xFFu));
    outb(PIT_CH2_PORT, (uint8_t)(TSC_CAL_PIT_COUNT >> 8));
    const uint64_t start = tsc_read();
    while ((inb(PIT_GATE_PORT) & PIT_GATE_CH2_OUT) == 0u) {
    }
    const uint64_t end = tsc_read();
    outb(PIT_GATE_PORT, (uint8_t)(inb(PIT_GATE_PORT) & ~PIT_GATE_CH2));
    return (end - start) * PIT_BASE_HZ / TSC_CAL_PIT_COUNT;
}

uint64_t arch_clock_init(void) {
    if (!tsc_invariant()) {
        /* TODO: a CPU without an invariant TSC has no clock counter here, so
         * timer_now_ns has the scheduler tick's resolution (4 ms); the HPET
         * main counter or the ACPI PM timer would give it a fine one. */
        klog_write("[timer] clock: no invariant TSC, nanoseconds count scheduler ticks\n");
        return 0;
    }
    const uint64_t freq = tsc_calibrate();
    klog_printf("[timer] clock: invariant TSC freq=%llu\n", (unsigned long long)freq);
    return freq;
}

uint64_t arch_clock_read(void) {
    return tsc_read();
}
