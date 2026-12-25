#include "arch/x86_64/lapic.h"
#include "arch/x86_64/msr.h"
#include "irq.h"
#include "paging.h"
#include "memory.h"
#include "serial.h"

#include <stdint.h>

/*
 * Local APIC (xAPIC mode) driver.  Reads the LAPIC physical base from the
 * IA32_APIC_BASE MSR, maps one 4 KB MMIO page into kernel virtual space, enables
 * the LAPIC, and programmes its periodic timer as the scheduler tick source at
 * the rate timer_init() passes down (250 Hz).  In IOAPIC mode (WASMOS_IRQ_MODE
 * == 2) it also masks the 8259 PIC off; in mode 1 the PIC stays live behind
 * LINT0.
 *
 * The timer LVT is aimed at IRQ_VECTOR_BASE (32) — the vector the isr_irq_0 stub
 * serves — so a LAPIC tick reaches the scheduler through the same
 * x86_timer_irq_handler → process_preempt_from_irq path as a PIT IRQ 0.
 */

/* IA32_APIC_BASE MSR (0x1B): bits [51:12] hold the physical base, bit 11 is
 * the global APIC enable flag, bit 8 marks the bootstrap processor. */
#define IA32_APIC_BASE_MSR 0x1Bu
#define IA32_APIC_BASE_EN (1ULL << 11)
#define IA32_APIC_BASE_MASK 0x000FFFFFFFFFF000ULL

/* LAPIC MMIO register offsets (each register is 32-bit wide, 16-byte aligned). */
#define LAPIC_REG_ID 0x020u
#define LAPIC_REG_EOI 0x0B0u
#define LAPIC_REG_SVR 0x0F0u       /* Spurious Interrupt Vector Register */
#define LAPIC_REG_LVT_LINT0 0x350u /* LVT LINT0 — wired to 8259 INTR in virtual wire mode */
#define LAPIC_REG_LVT_TIMER 0x320u
#define LAPIC_REG_TIMER_ICR 0x380u /* Initial Count */
#define LAPIC_REG_TIMER_CCR 0x390u /* Current Count */
#define LAPIC_REG_TIMER_DCR 0x3E0u /* Divide Configuration */

/* SVR bit 8: software-enable; low 8 bits: spurious vector. */
#define LAPIC_SVR_ENABLE (1u << 8)
#define LAPIC_SPURIOUS_VECTOR 0xFFu

/* LVT timer bits [18:17] — 00=one-shot, 01=periodic, 10=TSC-deadline. */
#define LAPIC_TIMER_PERIODIC (1u << 17)

/* Divide-by-16: DCR value 0x3. */
#define LAPIC_TIMER_DIVIDE_16 0x3u

/*
 * Reserved kernel virtual address for the LAPIC MMIO page.
 * Index 0xFE (254) into PT_A — corresponds to physical 0xFE000, which lies
 * in the x86 BIOS ROM region (0xC0000–0xFFFFF).  UEFI marks this region as
 * reserved (not EfiConventionalMemory or BootServicesData), so the PFA never
 * allocates physical 0xFE000 as a page-table frame.  Using a VA whose PT_A
 * index is in this region prevents the higher-half alias for that physical
 * address from being clobbered by the MMIO mapping.
 */
#define LAPIC_VIRT_BASE 0xFFFFFFFF800FE000ULL

/* PIT channel 2 registers — used as a reference clock for calibration only. */
#define PIT_CMD_PORT 0x43u
#define PIT_CH2_PORT 0x42u
#define PIT_GATE_PORT 0x61u
#define PIT_BASE_HZ 1193182u

static uintptr_t g_lapic_base; /* kernel virtual address of LAPIC MMIO */

/* ------------------------------------------------------------------ helpers */

static inline void outb(uint16_t port, uint8_t value) {
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline uint32_t lapic_read(uint32_t reg) {
    volatile uint32_t* addr = (volatile uint32_t*)(g_lapic_base + reg);
    return *addr;
}

static inline void lapic_write(uint32_t reg, uint32_t val) {
    volatile uint32_t* addr = (volatile uint32_t*)(g_lapic_base + reg);
    *addr = val;
}

/* ---------------------------------------------------------------- map/enable */

static void lapic_map(void) {
    uint64_t apic_base_msr = x86_read_msr(IA32_APIC_BASE_MSR);
    uint64_t lapic_phys = apic_base_msr & IA32_APIC_BASE_MASK;
    uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_DEVICE;

    int rc = paging_map_4k(LAPIC_VIRT_BASE, lapic_phys, flags);
    if (rc != 0) {
        serial_write("[lapic] mmio map failed\n");
        return;
    }
    g_lapic_base = (uintptr_t)LAPIC_VIRT_BASE;
}

static void lapic_enable(void) {
    uint32_t svr = lapic_read(LAPIC_REG_SVR);
    svr &= ~0xFFu;
    svr |= LAPIC_SPURIOUS_VECTOR;
    svr |= LAPIC_SVR_ENABLE;
    lapic_write(LAPIC_REG_SVR, svr);

    /* Ensure the global enable bit in the MSR is set (may already be set). */
    uint64_t apic_base_msr = x86_read_msr(IA32_APIC_BASE_MSR);
    if (!(apic_base_msr & IA32_APIC_BASE_EN)) {
        x86_write_msr(IA32_APIC_BASE_MSR, apic_base_msr | IA32_APIC_BASE_EN);
    }
}

/* --------------------------------------------------------- 8259 PIC disable */

#if WASMOS_IRQ_MODE == 2
static void pic_disable(void) {
    /* Mask every line on both PICs so no legacy interrupt reaches the CPU. */
    outb(0x21u, 0xFFu);
    outb(0xA1u, 0xFFu);
}
#endif

/* --------------------------------- PIT channel 2 calibration (one-shot 10 ms) */

static uint32_t lapic_calibrate_ticks_per_ms(void) {
    /*
     * Use PIT channel 2 in mode 0 (interrupt-on-terminal-count / one-shot)
     * as a ~10 ms reference.  Channel 2 output is readable from bit 5 of
     * port 0x61 without requiring an IRQ, so it does not disturb the PIC or
     * the existing timer ISR path.
     *
     * 10 ms at 1193182 Hz ≈ 11932 (0x2E9C) PIT ticks.
     */
    uint8_t gate = inb(PIT_GATE_PORT);
    outb(PIT_GATE_PORT, (gate & ~0x02u) | 0x01u); /* gate on, speaker off */
    outb(PIT_CMD_PORT, 0xB0u);                    /* ch2, mode 0, binary, LSB+MSB */
    outb(PIT_CH2_PORT, 0x9Cu);                    /* low byte:  11932 & 0xFF */
    outb(PIT_CH2_PORT, 0x2Eu);                    /* high byte: 11932 >> 8  */

    /* Start the LAPIC counter at maximum so elapsed ticks are measurable. */
    lapic_write(LAPIC_REG_TIMER_DCR, LAPIC_TIMER_DIVIDE_16);
    lapic_write(LAPIC_REG_TIMER_ICR, 0xFFFFFFFFu);

    /* Busy-wait: bit 5 of port 0x61 goes high when channel 2 output fires. */
    while ((inb(PIT_GATE_PORT) & 0x20u) == 0u)
        ;

    uint32_t remaining = lapic_read(LAPIC_REG_TIMER_CCR);
    uint32_t elapsed = 0xFFFFFFFFu - remaining;

    /* Disable channel 2 gate. */
    outb(PIT_GATE_PORT, inb(PIT_GATE_PORT) & ~0x01u);

    return elapsed / 10u; /* ticks per millisecond */
}

/* ---------------------------------------------------------- timer configure */

static void lapic_timer_set_hz(uint32_t hz) {
    if (hz == 0u) {
        hz = 250u;
    }

    uint32_t ticks_per_ms = lapic_calibrate_ticks_per_ms();
    uint32_t initial_count = (ticks_per_ms * 1000u) / hz;

    /* Mask the timer entry while reconfiguring. */
    lapic_write(LAPIC_REG_LVT_TIMER, (1u << 16));

    lapic_write(LAPIC_REG_TIMER_DCR, LAPIC_TIMER_DIVIDE_16);
    /* Periodic mode (bit 17), vector = IRQ_VECTOR_BASE (32 = 0x20).
     * This reuses the existing isr_irq_0 → x86_timer_irq_handler path. */
    lapic_write(LAPIC_REG_LVT_TIMER, LAPIC_TIMER_PERIODIC | IRQ_VECTOR_BASE);
    lapic_write(LAPIC_REG_TIMER_ICR, initial_count);
}

/* --------------------------------------------------------------------- API */

/* Bring this CPU's LAPIC up and start its periodic timer. hz is the requested
 * tick rate; 0 is treated as 250 Hz. Maps the MMIO page (a mapping failure is
 * logged and leaves g_lapic_base zero, after which every register access here
 * dereferences a null base), software-enables the LAPIC, configures LINT0 or
 * masks the 8259 depending on WASMOS_IRQ_MODE, and programs LVT_TIMER at
 * IRQ_VECTOR_BASE. BSP only; an AP calls lapic_ap_enable() instead, because the
 * MMIO page is already mapped and shared.
 *
 * Calibration busy-waits ~10 ms on PIT channel 2 with interrupts in whatever
 * state the caller left them, so this must not be called from a latency-critical
 * path. The resulting tick rate is only as accurate as that one-shot sample. */
void lapic_init(uint32_t hz) {
    lapic_map();
    lapic_enable();

#if WASMOS_IRQ_MODE == 1
    /*
     * Virtual wire mode: the 8259 PIC remains active and delivers device IRQs
     * (lines 1–15) to the CPU via the LAPIC LINT0 pin.  Configure LINT0 as
     * ExtINT (delivery mode 7, bits [10:8] = 111) so the LAPIC passes the
     * 8259's interrupt vector directly to the CPU without setting any LAPIC ISR
     * bit (Intel SDM Vol 3A, Local APIC chapter, "Signaling Interrupt Servicing
     * Completion" — an ExtINT-delivered interrupt takes no LAPIC EOI).  IRQ 0
     * (timer) is driven by the LAPIC LVT_TIMER entry and therefore does NOT go
     * through LINT0.
     */
    lapic_write(LAPIC_REG_LVT_LINT0, 0x700u); /* ExtINT, unmasked */
#elif WASMOS_IRQ_MODE == 2
    /* IOAPIC mode: the 8259 is entirely bypassed; mask all its lines. */
    pic_disable();
#endif

    lapic_timer_set_hz(hz);
    serial_write("[lapic] init ok\n");
}

/* Clear the highest-priority in-service bit on the calling CPU's LAPIC. Applies
 * to whatever that CPU is currently servicing, so it must be issued exactly once
 * per LAPIC-delivered interrupt and never for one delivered through LINT0 in
 * ExtINT mode, which sets no ISR bit. For a level-triggered IOAPIC vector the
 * write also broadcasts an EOI back to the IOAPIC, clearing its Remote IRR. */
void lapic_eoi(void) {
    lapic_write(LAPIC_REG_EOI, 0u);
}

/* ----------------------------------------------------------------- SMP IPIs */

#if WASMOS_SMP

/* ICR registers and field definitions. */
#define LAPIC_REG_ICR_LO 0x300u
#define LAPIC_REG_ICR_HI 0x310u

#define LAPIC_ICR_SEND_PENDING (1u << 12)
#define LAPIC_ICR_LEVEL_ASSERT (1u << 14)
#define LAPIC_ICR_DELIVERY_INIT (0x5u << 8)
#define LAPIC_ICR_DELIVERY_SIPI (0x6u << 8)

/* Busy delay built from writes to the POST-code port 0x80, the traditional
 * ~1 µs-per-outb stall.  The count is an approximation, which is acceptable
 * because the INIT-SIPI-SIPI delays it serves are minimum waits. */
static void io_delay_us(uint32_t us) {
    for (uint32_t i = 0; i < us; i++) {
        __asm__ volatile("outb %%al, $0x80" : : "a"((uint8_t)0) : "memory");
    }
}

/* Hardware APIC ID of the calling CPU, taken from the top byte of the xAPIC ID
 * register. This is the destination value the IPI senders below expect, and it
 * is unrelated to the logical cpu_id used to index g_cpus[]. */
uint32_t lapic_read_id(void) {
    return lapic_read(LAPIC_REG_ID) >> 24;
}

/* INIT-SIPI-SIPI sender half, addressed by hardware apic_id in physical
 * destination mode.
 *
 * Both spin until the ICR delivery-status bit clears and then busy-wait the
 * minimum the Intel SDM's "MP Initialization Protocol Algorithm for MP Systems"
 * requires — 10 ms after INIT, 200 us after each SIPI — using an outb-to-0x80
 * delay whose duration is approximate. Neither reports whether the target
 * accepted anything; the caller detects success by polling the AP's own started
 * flag. lapic_send_sipi's vector selects the AP's real-mode entry point at
 * vector << 12, so it must be page-aligned below 1 MB. The ICR is per-CPU state,
 * so these must not run concurrently on the same CPU. */
void lapic_send_init_ipi(uint32_t apic_id) {
    lapic_write(LAPIC_REG_ICR_HI, apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO, LAPIC_ICR_LEVEL_ASSERT | LAPIC_ICR_DELIVERY_INIT);
    while (lapic_read(LAPIC_REG_ICR_LO) & LAPIC_ICR_SEND_PENDING)
        ;
    io_delay_us(10000u); /* 10 ms */
}

void lapic_send_sipi(uint32_t apic_id, uint8_t vector) {
    lapic_write(LAPIC_REG_ICR_HI, apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO,
                LAPIC_ICR_LEVEL_ASSERT | LAPIC_ICR_DELIVERY_SIPI | (uint32_t)vector);
    while (lapic_read(LAPIC_REG_ICR_LO) & LAPIC_ICR_SEND_PENDING)
        ;
    io_delay_us(200u); /* 200 µs */
}

#define LAPIC_ICR_DELIVERY_NMI (0x4u << 8)
#define LAPIC_ICR_DEST_ALL_BUT_SELF (0x3u << 18) /* destination shorthand */

/* Send an NMI to the CPU with physical APIC ID `apic_id`. Used by the TLB
 * shootdown (tlb_shootdown.h), which signals only the CPUs it waits for. */
void lapic_send_nmi(uint32_t apic_id) {
    lapic_write(LAPIC_REG_ICR_HI, apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO, LAPIC_ICR_LEVEL_ASSERT | LAPIC_ICR_DELIVERY_NMI);
    while (lapic_read(LAPIC_REG_ICR_LO) & LAPIC_ICR_SEND_PENDING)
        ;
}

/* The ICR is two registers and a send is two writes, destination first; an NMI
 * handler sending between them would leave the interrupted send its own
 * destination. Waiting for idle covers a send interrupted after its command
 * write, restoring ICR_HI one interrupted between the two. */
void lapic_send_nmi_reentrant(uint32_t apic_id) {
    while (lapic_read(LAPIC_REG_ICR_LO) & LAPIC_ICR_SEND_PENDING)
        ;
    uint32_t saved_hi = lapic_read(LAPIC_REG_ICR_HI);
    lapic_write(LAPIC_REG_ICR_HI, apic_id << 24);
    lapic_write(LAPIC_REG_ICR_LO, LAPIC_ICR_LEVEL_ASSERT | LAPIC_ICR_DELIVERY_NMI);
    while (lapic_read(LAPIC_REG_ICR_LO) & LAPIC_ICR_SEND_PENDING)
        ;
    lapic_write(LAPIC_REG_ICR_HI, saved_hi);
}

/* Send an NMI to every CPU except this one. Used by kpanic() to stop the world;
 * NMI is chosen because it is delivered even to CPUs running with interrupts
 * disabled (cli). No-op in practice on a single-CPU machine. */
void lapic_send_nmi_allbutself(void) {
    lapic_write(LAPIC_REG_ICR_HI, 0u);
    lapic_write(LAPIC_REG_ICR_LO,
                LAPIC_ICR_DEST_ALL_BUT_SELF | LAPIC_ICR_LEVEL_ASSERT | LAPIC_ICR_DELIVERY_NMI);
    while (lapic_read(LAPIC_REG_ICR_LO) & LAPIC_ICR_SEND_PENDING)
        ;
}

/* AP-side counterpart of lapic_init(): software-enables the calling AP's own
 * LAPIC and starts its periodic timer at hz (0 means 250 Hz). Skips the MMIO
 * mapping and the PIC work, both of which the BSP already did and which are
 * machine-wide rather than per-CPU. Must run on the AP itself, after
 * x86_ap_cpu_init() has installed an IDT, since the first tick can arrive as soon
 * as interrupts are enabled. Calibrates against PIT channel 2 exactly as the BSP
 * path does, so it must not run concurrently with another CPU's calibration. */
void lapic_ap_enable(uint32_t hz) {
    lapic_enable();
    /* BSP already masked the PIC; pic_disable() here would be a no-op. */
    lapic_timer_set_hz(hz);
    serial_write("[lapic] ap ok\n");
}

#endif /* WASMOS_SMP */
