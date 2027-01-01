/* ioapic.c - I/O APIC driver.
 * MMIO-maps the I/O APIC registers (IOREGSEL/IOWIN) and programs the ISA
 * GSI→vector redirection entries.  The 8259 it replaces is masked off earlier,
 * by lapic_init(). */
#include "arch/x86_64/ioapic.h"
#include "irq.h"
#include "paging.h"
#include "firmware_table.h"
#include "memory.h"
#include "serial.h"
#include "sync/spinlock.h"
#if WASMOS_SMP
#include "cpu_local.h"
#include "arch/x86_64/lapic.h"
#endif

#include <stdint.h>

/*
 * I/O APIC driver (xAPIC mode).  Parses the ACPI MADT to discover the I/O APIC
 * physical base, the ISA IRQ source overrides and (under WASMOS_SMP) the AP
 * APIC IDs; maps one 4 KB MMIO page into kernel virtual space; then programs all
 * 16 ISA Redirection Table Entries to deliver IRQs at vectors IRQ_VECTOR_BASE+0
 * through IRQ_VECTOR_BASE+15 (32–47) to LAPIC 0 (the BSP) as level-triggered,
 * active-high and initially masked.  Every line targets the BSP: nothing steers
 * interrupts at other CPUs, and msi_x86_64.c makes the same choice.
 *
 * Trigger mode is level rather than the ISA-default edge on purpose; see the
 * IOAPIC_RTE_LEVEL comment below.  pci-bus reconfigures INTx lines to
 * level/active-low through ioapic_configure_irq().
 *
 * EOI path: a LAPIC EOI is the only acknowledgement the kernel writes.  For a
 * level-triggered RTE the LAPIC broadcasts an EOI message back to the I/O APIC,
 * which clears Remote IRR, so no separate I/O APIC EOI-register write is needed.
 *
 * This driver is compiled for all IRQ modes but only called (from
 * x86_irq_late_init) when WASMOS_IRQ_MODE == 2.
 */

/* I/O APIC default physical base (QEMU).  Overridden from MADT type-1. */
#define IOAPIC_PHYS_DEFAULT 0xFEC00000ULL

/* The I/O APIC register page is mapped at KERNEL_MMIO_IOAPIC_VA (vm_layout.h). */

/* Indirect MMIO register access. */
#define IOAPIC_REG_SELECT 0x00u
#define IOAPIC_REG_WINDOW 0x10u

/* Redirection Table Entry (RTE) register indices: 2 × 32-bit words per IRQ. */
#define IOAPIC_RTE_LO(n) ((uint8_t)(0x10u + 2u * (n)))
#define IOAPIC_RTE_HI(n) ((uint8_t)(0x11u + 2u * (n)))

/* RTE low-word field masks. */
#define IOAPIC_RTE_MASK_BIT (1u << 16)
/*
 * ISA IRQs use level-triggered mode here even though the ISA bus default is
 * edge-triggered.  The reason is the mask-based dispatch model: after delivery
 * the kernel masks the RTE, dispatches an IPC to the driver, and unmasks only
 * after the driver reads the hardware register (irq_ack).  In edge-triggered
 * mode the IOAPIC silently discards any rising edge that arrives while the RTE
 * is masked — a new edge is required to re-arm delivery.  For PS/2 devices
 * (i8042 IRQ 1 / IRQ 12) the IRQ line stays asserted while OBF is set; when
 * the driver reads OBF the i8042 immediately loads the next queued byte back
 * into OBF, so the line never deasserts long enough for a new edge.  With
 * level-triggered mode, unmasking the RTE while the line is still HIGH causes
 * an immediate re-delivery, correctly draining back-to-back bytes.  The LAPIC
 * EOI also broadcasts an EOI signal (EOIS) back to the IOAPIC for
 * level-triggered vectors, clearing the Remote IRR automatically.
 */
#define IOAPIC_RTE_LEVEL (1u << 15)
#define IOAPIC_RTE_ACTHI (0u << 13)
#define IOAPIC_RTE_ACTLO (1u << 13)
#define IOAPIC_RTE_FIXED (0u << 8)

static uintptr_t g_ioapic_base;
static uint8_t g_gsi_map[16]; /* g_gsi_map[isa_irq] = gsi; default identity */

/*
 * Serialises access to the indirect IOREGSEL/IOWIN register pair.  Every RTE
 * update is a read-modify-write across two MMIO steps (write IOREGSEL, then
 * read/write IOWIN) against a single global selector register.  Under SMP an
 * IRQ handler masking one line on one CPU and a driver's irq_ack unmasking a
 * different line on another CPU would otherwise clobber IOREGSEL mid-sequence,
 * writing one line's value into another line's RTE and permanently masking or
 * misrouting an IRQ (observed as the mouse IRQ 12 wedging under load).  The
 * lock is the IRQ-safe variant (holds IF=0) so a mask from interrupt context
 * cannot deadlock against an unmask on the same CPU. */
static ksync_spinlock_t g_ioapic_lock;

/* ------------------------------------------------------------------ MMIO I/O */

static inline void ioapic_write_sel(uint8_t reg) {
    *(volatile uint32_t*)(g_ioapic_base + IOAPIC_REG_SELECT) = reg;
}

static inline uint32_t ioapic_read_win(void) {
    return *(volatile uint32_t*)(g_ioapic_base + IOAPIC_REG_WINDOW);
}

static inline void ioapic_write_win(uint32_t val) {
    *(volatile uint32_t*)(g_ioapic_base + IOAPIC_REG_WINDOW) = val;
}

static inline uint32_t ioapic_read_reg(uint8_t reg) {
    ioapic_write_sel(reg);
    return ioapic_read_win();
}

static inline void ioapic_write_reg(uint8_t reg, uint32_t val) {
    ioapic_write_sel(reg);
    ioapic_write_win(val);
}

/* ---------------------------------------------------------- ACPI MADT structs */

typedef struct {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed)) acpi_sdt_hdr_t;

typedef struct {
    acpi_sdt_hdr_t hdr;
    uint32_t lapic_phys;
    uint32_t flags;
} __attribute__((packed)) acpi_madt_t;

typedef struct {
    uint8_t type;
    uint8_t len;
} __attribute__((packed)) acpi_madt_entry_t;

typedef struct { /* MADT entry type 1 — I/O APIC */
    acpi_madt_entry_t hdr;
    uint8_t ioapic_id;
    uint8_t reserved;
    uint32_t ioapic_addr;
    uint32_t gsi_base;
} __attribute__((packed)) acpi_madt_ioapic_t;

typedef struct { /* MADT entry type 2 — IRQ source override */
    acpi_madt_entry_t hdr;
    uint8_t bus;
    uint8_t irq_src;
    uint32_t gsi;
    uint16_t flags;
} __attribute__((packed)) acpi_madt_irq_override_t;

typedef struct { /* MADT entry type 0 — Processor Local APIC */
    acpi_madt_entry_t hdr;
    uint8_t processor_uid;
    uint8_t apic_id;
    uint32_t flags; /* bit 0: LAPIC enabled; bit 1: online capable */
} __attribute__((packed)) acpi_madt_processor_t;

#define MADT_PROC_FLAG_ENABLED 0x1u

/* ---------------------------------------------------------------- MADT parser */

static uint64_t find_xsdt_phys(const boot_info_t* boot_info) {
    /* ACPI 6.5, 5.2.5.3: a revision-2 RSDP is 36 bytes and carries XsdtAddress
     * at offset 24, 8 bytes. Without such an RSDP the result is 0. */
    const uint8_t* rsdp = (const uint8_t*)boot_info->rsdp;
    if (!rsdp || boot_info->rsdp_length < 36u || rsdp[15] < 2u) {
        return 0;
    }
    uint64_t xsdt;
    __builtin_memcpy(&xsdt, rsdp + 24, 8);
    return xsdt;
}

static void madt_parse(uint64_t xsdt_phys, uint64_t* out_ioapic_phys) {
    *out_ioapic_phys = IOAPIC_PHYS_DEFAULT;
    for (uint32_t i = 0; i < 16u; i++) {
        g_gsi_map[i] = (uint8_t)i;
    }

    const acpi_sdt_hdr_t* xsdt = (const acpi_sdt_hdr_t*)firmware_table_map(xsdt_phys);
    if (!xsdt) {
        return;
    }
    uint32_t entry_count = (xsdt->length - 36u) / 8u;
    const uint8_t* entries = (const uint8_t*)xsdt + 36;

    for (uint32_t i = 0; i < entry_count; i++) {
        uint64_t tbl_phys;
        __builtin_memcpy(&tbl_phys, entries + i * 8u, 8);
        const acpi_sdt_hdr_t* head = (const acpi_sdt_hdr_t*)firmware_map(tbl_phys, sizeof(*head));
        if (!head || __builtin_memcmp(head->signature, "APIC", 4) != 0) {
            continue;
        }
        const acpi_sdt_hdr_t* tbl = (const acpi_sdt_hdr_t*)firmware_table_map(tbl_phys);
        if (!tbl) {
            continue;
        }

        const uint8_t* p = (const uint8_t*)tbl + sizeof(acpi_madt_t);
        const uint8_t* end = (const uint8_t*)tbl + tbl->length;

#if WASMOS_SMP
        uint32_t bsp_apic_id = lapic_read_id();
#endif

        while (p < end) {
            const acpi_madt_entry_t* e = (const acpi_madt_entry_t*)p;
            if (e->len == 0) {
                break;
            }
            if (e->type == 0u) {
#if WASMOS_SMP
                const acpi_madt_processor_t* proc = (const acpi_madt_processor_t*)p;
                if ((proc->flags & MADT_PROC_FLAG_ENABLED) &&
                    proc->apic_id != (uint8_t)bsp_apic_id && g_cpu_count < WASMOS_MAX_CPUS) {
                    g_cpus[g_cpu_count].arch.apic_id = proc->apic_id;
                    g_cpus[g_cpu_count].cpu_id = g_cpu_count;
                    g_cpu_count++;
                }
#endif
            } else if (e->type == 1u) {
                const acpi_madt_ioapic_t* io = (const acpi_madt_ioapic_t*)p;
                *out_ioapic_phys = io->ioapic_addr;
            } else if (e->type == 2u) {
                const acpi_madt_irq_override_t* ov = (const acpi_madt_irq_override_t*)p;
                if (ov->irq_src < 16u) {
                    g_gsi_map[ov->irq_src] = (uint8_t)ov->gsi;
                }
            }
            p += e->len;
        }
        break;
    }
}

/* -------------------------------------------------------------- MMIO mapping */

static void ioapic_map(uint64_t phys) {
    uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_DEVICE;
    int rc = paging_map_4k(KERNEL_MMIO_IOAPIC_VA, phys, flags);
    if (rc != 0) {
        serial_write("[ioapic] mmio map failed\n");
        return;
    }
    g_ioapic_base = (uintptr_t)KERNEL_MMIO_IOAPIC_VA;
}

/* --------------------------------------------------------- RTE initialisation */

static void ioapic_program_rtes(void) {
    for (uint32_t irq = 0; irq < 16u; irq++) {
        uint32_t vec = IRQ_VECTOR_BASE + irq;
        /* Start masked; drivers unmask via irq_unmask() after registration. */
        uint32_t lo =
            IOAPIC_RTE_MASK_BIT | IOAPIC_RTE_LEVEL | IOAPIC_RTE_ACTHI | IOAPIC_RTE_FIXED | vec;
        uint32_t hi = 0u; /* physical dest, LAPIC ID = 0 (BSP) */
        uint32_t gsi = g_gsi_map[irq];
        ioapic_write_reg(IOAPIC_RTE_HI(gsi), hi);
        ioapic_write_reg(IOAPIC_RTE_LO(gsi), lo);
    }
}

/* ----------------------------------------------------------------------- API */

/* Discover and program the I/O APIC. boot_info is borrowed. Without a usable
 * RSDP (absent, shorter than 36 bytes or revision below 2) the MADT is not
 * parsed and the I/O APIC defaults apply: base 0xFEC00000 and an identity
 * ISA IRQ to GSI map.
 *
 * Parses the MADT for the I/O APIC base (defaulting to 0xFEC00000), the ISA IRQ
 * source overrides and, under WASMOS_SMP, the AP APIC IDs — which is why this
 * runs before smp_cpus_up() and why g_cpu_count is only meaningful afterwards.
 * Then maps the MMIO page and programs all 16 ISA redirection entries to the BSP
 * as masked, level-triggered, active-high fixed deliveries at vectors
 * IRQ_VECTOR_BASE + line. Every line comes up masked; drivers unmask via
 * irq_unmask() after registering.
 *
 * A failed MMIO mapping is logged and leaves the driver inert: g_ioapic_base
 * stays zero and every later mask/unmask/configure call returns without effect,
 * so no interrupt is ever delivered. */
void ioapic_init(const boot_info_t* boot_info) {
    ksync_spinlock_init(&g_ioapic_lock);
    uint64_t ioapic_phys;
    madt_parse(find_xsdt_phys(boot_info), &ioapic_phys);
    ioapic_map(ioapic_phys);
    if (!g_ioapic_base) {
        return;
    }
    ioapic_program_rtes();
    serial_write("[ioapic] init ok\n");
}

/* Set/clear the mask bit of one ISA line's redirection entry. irq_line is an ISA
 * IRQ number (0..15), translated to a GSI through the MADT override map; a line
 * >= 16 or an uninitialised driver is silently ignored, so neither reports
 * failure. Both are read-modify-write pairs over the shared IOREGSEL/IOWIN
 * selector and take the IRQ-safe IOAPIC lock, which makes them callable from
 * interrupt context. Unmasking a level-triggered line whose input is still
 * asserted causes an immediate re-delivery — that is what drains back-to-back
 * PS/2 bytes. */
void ioapic_mask_irq(uint32_t irq_line) {
    if (irq_line >= 16u || !g_ioapic_base) {
        return;
    }
    uint32_t gsi = g_gsi_map[irq_line];
    ksync_spinlock_lock(&g_ioapic_lock);
    uint32_t lo = ioapic_read_reg(IOAPIC_RTE_LO(gsi));
    ioapic_write_reg(IOAPIC_RTE_LO(gsi), lo | IOAPIC_RTE_MASK_BIT);
    ksync_spinlock_unlock(&g_ioapic_lock);
}

void ioapic_unmask_irq(uint32_t irq_line) {
    if (irq_line >= 16u || !g_ioapic_base) {
        return;
    }
    uint32_t gsi = g_gsi_map[irq_line];
    ksync_spinlock_lock(&g_ioapic_lock);
    uint32_t lo = ioapic_read_reg(IOAPIC_RTE_LO(gsi));
    ioapic_write_reg(IOAPIC_RTE_LO(gsi), lo & ~IOAPIC_RTE_MASK_BIT);
    ksync_spinlock_unlock(&g_ioapic_lock);
}

/* Reprogram an IRQ line's trigger mode and polarity, preserving its
 * vector/destination/mask.  PCI INTx lines are level-triggered active-low and
 * must be reconfigured from the ISA boot default (active-high) by pci-bus.
 *
 * irq_line is an ISA IRQ number resolved through the same GSI map; level and
 * active_low are treated as booleans, and passing zero for both restores the
 * edge-triggered active-high ISA form. Out-of-range lines and an uninitialised
 * driver are ignored without any report. Takes the IOAPIC lock. */
void ioapic_configure_irq(uint32_t irq_line, int level, int active_low) {
    if (irq_line >= 16u || !g_ioapic_base) {
        return;
    }
    uint32_t gsi = g_gsi_map[irq_line];
    ksync_spinlock_lock(&g_ioapic_lock);
    uint32_t lo = ioapic_read_reg(IOAPIC_RTE_LO(gsi));
    lo &= ~(IOAPIC_RTE_LEVEL | IOAPIC_RTE_ACTLO);
    if (level) {
        lo |= IOAPIC_RTE_LEVEL;
    }
    if (active_low) {
        lo |= IOAPIC_RTE_ACTLO;
    }
    ioapic_write_reg(IOAPIC_RTE_LO(gsi), lo);
    ksync_spinlock_unlock(&g_ioapic_lock);
}
