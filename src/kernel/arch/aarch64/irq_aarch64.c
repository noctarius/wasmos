/* irq_aarch64.c - interrupt-controller bring-up and IRQ dispatch for aarch64.
 * Implements irq_init / irq_late_init of irq.h and the IRQ half of the
 * exception path.
 *
 * MSIs arrive as LPIs through a GICv3's ITS, or as SPIs of a GICv2m frame on
 * a GICv2 or a GICv3 without an ITS (msi_aarch64.c); those SPIs are the MSI
 * layer's, never an irq_line. Line interrupts are GIC SPIs, and the irq_line of irq.h is the
 * SPI's INTID (32..1019). The SPIs
 * a driver holds occupy slots of a small table, and the slot index is the line
 * the arch-neutral sharing layer (irq_sharing.h) keys its bookkeeping on; the
 * ops below translate it back to the INTID for the distributor and for the
 * IRQ event a sharer receives. */
#include "acpi_aarch64.h"
#include "arch/arch_context.h"
#include "gic_aarch64.h"
#include "gicv2m_aarch64.h"
#include "its_aarch64.h"
#include "ipc.h"
#include "irq.h"
#include "kernel_boot_runtime.h"
#include "klog.h"
#include "kpanic.h"
#include "msi.h"
#include "policy.h"
#include "process.h"
#include "sync/spinlock.h"
#include "timer.h"
#include "wasmos_status.h"
#include "cpu_local.h"
#include "diag_doorbell.h"

/* SPIs routed at once. Slot 0 is never used: the sharing layer treats line 0
 * as the timer line and never masks it. */
#define IRQ_SPI_SLOTS 16u

/* g_spi_intid[slot] is the INTID a slot holds, 0 for a free slot. A slot is
 * claimed by the first route to its SPI and freed when the last sharer leaves.
 * Both tables are mutated from interrupt context (dispatch, tick) and from host
 * calls, under g_spi_lock. */
static uint32_t g_spi_intid[IRQ_SPI_SLOTS];
static irq_line_t g_spi_lines[IRQ_SPI_SLOTS];
static ksync_spinlock_t g_spi_lock;

void aarch64_timer_rearm(void);
int aarch64_timer_is_tick(uint32_t intid);
void aarch64_msi_late_init(void);
void aarch64_msi_dispatch(uint32_t intid);
int aarch64_msi_dispatch_spi(uint32_t intid);
int aarch64_msi_owns_spi(uint32_t intid);

void aarch64_psci_set_conduit(int hvc);
void aarch64_platform_report(void);
void aarch64_timer_enable_ppi(void);
void aarch64_diag_doorbell_init(void);
int aarch64_diag_doorbell_is(uint32_t intid);
void aarch64_diag_doorbell_drain(void);

/* The interrupt layer's bookkeeping only. The GIC is brought up by
 * irq_late_init: its addresses come from the ACPI MADT, which is not reachable
 * until the memory manager has built the direct map, and nothing takes an
 * interrupt before then (interrupts are enabled after irq_late_init). */
void irq_init(void) {
    ksync_spinlock_init(&g_spi_lock);
    irq_sharing_init(g_spi_lines, IRQ_SPI_SLOTS);
    msi_init();
}

/* Read the platform from the firmware's ACPI tables and bring the interrupt
 * controller up: the GIC, the ITS and the GICv2m MSI frame from the MADT (each
 * CPU's GICv3 redistributor is looked up in it by gic_cpu_init), the PSCI
 * conduit from the FADT, then the GIC, the boot CPU's tick PPI (timer_init has
 * already started the timer) and the MSI controller -- the ITS, whose tables
 * need the frame allocator, or the GICv2m frame. A MADT that
 * names no GIC leaves QEMU virt's addresses; a distributor outside the direct
 * map's device GiB cannot be reached at all. */
void irq_late_init(const boot_info_t* boot_info) {
    acpi_init(boot_info);
    acpi_gic_t gic;
    if (acpi_madt_gic(&gic) == 0) {
        if (gic_set_platform(&gic, acpi_madt()) != 0) {
            klog_printf("[irq] MADT GIC distributor %016llx outside the direct map\n",
                        (unsigned long long)gic.gicd);
            kpanic("aarch64_gic_unreachable", gic.gicd, 0);
        }
        if (its_set_base(gic.its) != 0) {
            klog_printf("[irq] MADT ITS %016llx outside the direct map: MSIs unavailable\n",
                        (unsigned long long)gic.its);
        }
        if (gicv2m_set_frame(gic.msi_frame, gic.msi_spi_base, gic.msi_spi_count) != 0) {
            klog_printf("[irq] MADT MSI frame %016llx outside the direct map: MSIs unavailable\n",
                        (unsigned long long)gic.msi_frame);
        }
        klog_printf("[irq] MADT gicd=%016llx version=%u gicc=%016llx gicr ranges=%u"
                    " gicc redistributors=%u its=%016llx msi frame=%016llx\n",
                    (unsigned long long)gic.gicd,
                    (unsigned int)gic.gic_version,
                    (unsigned long long)gic.gicc,
                    (unsigned int)gic.gicr_ranges,
                    (unsigned int)gic.gicc_redistributors,
                    (unsigned long long)gic.its,
                    (unsigned long long)gic.msi_frame);
    } else {
        klog_write("[irq] no MADT GIC: using QEMU virt's addresses\n");
    }
    int conduit = acpi_fadt_psci_conduit();
    if (conduit >= 0) {
        aarch64_psci_set_conduit(conduit == ACPI_PSCI_HVC);
    }
    klog_printf("[platform] psci conduit=%s\n",
                conduit == ACPI_PSCI_HVC   ? "hvc (FADT)"
                : conduit == ACPI_PSCI_SMC ? "smc (FADT)"
                                           : "from the boot exception level");
    aarch64_platform_report();
    gic_init();
    aarch64_timer_enable_ppi();
    aarch64_msi_late_init();
    aarch64_diag_doorbell_init();
}

/* The slot holding `intid`, or 0 when no route holds it. */
static uint32_t spi_slot_find(uint32_t intid) {
    for (uint32_t slot = 1; slot < IRQ_SPI_SLOTS; ++slot) {
        if (g_spi_intid[slot] == intid) {
            return slot;
        }
    }
    return 0;
}

/* Free every slot whose last sharer has left. The sharing layer has already
 * masked the SPI when the last sharer went. */
static void spi_slots_reclaim(void) {
    for (uint32_t slot = 1; slot < IRQ_SPI_SLOTS; ++slot) {
        if (g_spi_intid[slot] != 0 && !irq_sharing_has_sharers(g_spi_lines, IRQ_SPI_SLOTS, slot)) {
            g_spi_intid[slot] = 0;
        }
    }
}

static void irq_ops_mask(uint32_t slot) {
    gic_spi_disable(g_spi_intid[slot]);
}

static void irq_ops_unmask(uint32_t slot) {
    gic_spi_enable(g_spi_intid[slot]);
}

static int irq_ops_deliver(uint32_t endpoint, uint32_t slot) {
    uint32_t intid = g_spi_intid[slot];
    ipc_message_t irq_msg;
    irq_msg.type = WASMOS_IPC_IRQ_EVENT_TYPE;
    irq_msg.request_id = (int32_t)intid;
    irq_msg.source = IPC_ENDPOINT_NONE;
    irq_msg.destination = endpoint;
    irq_msg.arg0 = (int32_t)intid;
    irq_msg.arg1 = 0;
    irq_msg.arg2 = 0;
    irq_msg.arg3 = 0;
    return ipc_send_from(IPC_CONTEXT_KERNEL, endpoint, &irq_msg) == IPC_OK ? 0 : -1;
}

static void irq_ops_log_throttle(uint32_t slot) {
    klog_printf("[irq] dispatch budget exhausted (unclaimed assertion or runaway device),"
                " throttling intid=%u\n",
                (unsigned int)g_spi_intid[slot]);
}

static const irq_sharing_ops_t g_spi_ops = {
    irq_ops_mask,
    irq_ops_unmask,
    irq_ops_deliver,
    timer_ticks,
    irq_ops_log_throttle,
};

/* Route SPI `irq_line` to `endpoint`. The first route to an SPI claims a slot
 * and programs the distributor (level-sensitive, routed to the boot CPU) before
 * the sharing layer enables it. Returns 0 or a packed WASMOS_ERR_IRQ_* code:
 * BAD_LINE for an INTID that is not an implemented SPI or is a GICv2m MSI's,
 * KERNEL_OWNED for the diagnosis doorbell's SPI (diag_doorbell.h),
 * BAD_ENDPOINT, NOT_AUTHORIZED, and LINE_FULL when the line has no free sharer or no slot is
 * free for a new SPI. */
int irq_register(uint32_t context_id, uint32_t irq_line, uint32_t endpoint) {
    if (!gic_spi_valid(irq_line) || aarch64_msi_owns_spi(irq_line)) {
        return WASMOS_ERR_IRQ_BAD_LINE;
    }
    if (diag_doorbell_owns_irq(irq_line)) {
        return WASMOS_ERR_IRQ_KERNEL_OWNED;
    }
    if (endpoint == IPC_ENDPOINT_NONE) {
        return WASMOS_ERR_IRQ_BAD_ENDPOINT;
    }
    if (policy_authorize(context_id, POLICY_ACTION_IRQ_ROUTE, irq_line) != 0) {
        return WASMOS_ERR_IRQ_NOT_AUTHORIZED;
    }
    uint32_t owner_context_id = 0;
    if (ipc_endpoint_owner(endpoint, &owner_context_id) != IPC_OK ||
        owner_context_id != context_id) {
        return WASMOS_ERR_IRQ_BAD_ENDPOINT;
    }
    ksync_spinlock_lock(&g_spi_lock);
    uint32_t slot = spi_slot_find(irq_line);
    if (slot == 0) {
        slot = spi_slot_find(0);
        if (slot == 0) {
            ksync_spinlock_unlock(&g_spi_lock);
            return WASMOS_ERR_IRQ_LINE_FULL;
        }
        g_spi_intid[slot] = irq_line;
        gic_spi_configure(irq_line, 1);
    }
    int rc =
        irq_sharing_register(g_spi_lines, IRQ_SPI_SLOTS, slot, context_id, endpoint, &g_spi_ops);
    spi_slots_reclaim();
    ksync_spinlock_unlock(&g_spi_lock);
    return rc;
}

/* Report that a driver has serviced its device for one delivery of SPI
 * irq_line; the SPI is re-enabled once every notified sharer has acked.
 * Returns 0, WASMOS_ERR_IRQ_BAD_LINE for an INTID no route holds, or
 * WASMOS_ERR_IRQ_NOT_A_SHARER. */
int irq_ack(uint32_t context_id, uint32_t irq_line) {
    ksync_spinlock_lock(&g_spi_lock);
    uint32_t slot = gic_spi_valid(irq_line) ? spi_slot_find(irq_line) : 0;
    int rc = slot == 0 ? WASMOS_ERR_IRQ_BAD_LINE
                       : irq_sharing_ack(g_spi_lines, IRQ_SPI_SLOTS, slot, context_id, &g_spi_ops);
    ksync_spinlock_unlock(&g_spi_lock);
    return rc;
}

/* Drop context_id's route on SPI irq_line, or every route on it for
 * IPC_CONTEXT_KERNEL. The SPI is disabled and its slot freed once no sharer
 * is left. Returns 0, WASMOS_ERR_IRQ_BAD_LINE for an INTID no route holds, or
 * WASMOS_ERR_IRQ_NOT_A_SHARER. */
int irq_unregister(uint32_t context_id, uint32_t irq_line) {
    ksync_spinlock_lock(&g_spi_lock);
    uint32_t slot = gic_spi_valid(irq_line) ? spi_slot_find(irq_line) : 0;
    int rc = WASMOS_ERR_IRQ_BAD_LINE;
    if (slot != 0) {
        rc = (context_id == IPC_CONTEXT_KERNEL)
                 ? irq_sharing_unregister_all(g_spi_lines, IRQ_SPI_SLOTS, slot, &g_spi_ops)
                 : irq_sharing_unregister(g_spi_lines, IRQ_SPI_SLOTS, slot, context_id, &g_spi_ops);
        spi_slots_reclaim();
    }
    ksync_spinlock_unlock(&g_spi_lock);
    return rc;
}

/* Drop every SPI route a dying context holds and free the slots it leaves
 * empty. Idempotent. */
void irq_release_context(uint32_t context_id) {
    ksync_spinlock_lock(&g_spi_lock);
    irq_sharing_release_context(g_spi_lines, IRQ_SPI_SLOTS, context_id, &g_spi_ops);
    spi_slots_reclaim();
    ksync_spinlock_unlock(&g_spi_lock);
}

/* Set the trigger of SPI irq_line: flags bit 0 selects level-sensitive, clear
 * selects edge-triggered. Bit 1 (active-low) has no GIC counterpart, because
 * an SPI is active-high or rising-edge at the distributor and an inverted
 * wire is the platform's concern, so it is ignored. The SPI is disabled
 * across the change (GICv3 12.9.9 leaves a trigger change on an enabled SPI
 * UNPREDICTABLE) and re-enabled when it was enabled. Returns 0, or
 * WASMOS_ERR_IRQ_BAD_LINE for an INTID that is not an implemented SPI or is a
 * GICv2m MSI's. */
int irq_configure(uint32_t irq_line, uint32_t flags) {
    if (!gic_spi_valid(irq_line) || aarch64_msi_owns_spi(irq_line)) {
        return WASMOS_ERR_IRQ_BAD_LINE;
    }
    if (diag_doorbell_owns_irq(irq_line)) {
        return WASMOS_ERR_IRQ_KERNEL_OWNED;
    }
    ksync_spinlock_lock(&g_spi_lock);
    int enabled = gic_spi_enabled(irq_line);
    gic_spi_disable(irq_line);
    gic_spi_configure(irq_line, (flags & 1u) != 0);
    if (enabled) {
        gic_spi_enable(irq_line);
    }
    ksync_spinlock_unlock(&g_spi_lock);
    return 0;
}

/* Handles the acknowledged interrupt `intid`, ended through gic_eoi. The tick
 * rearms the timer, runs the scheduler accounting, ends the interrupt and then
 * lets the scheduler preempt the interrupted thread through the frame, in the
 * order the x86_64 IRQ 0 path uses. */
static void aarch64_irq_dispatch(irq_frame_t* frame, uint32_t intid) {
    /* 1020-1023 are the special INTIDs (spurious, among others) and carry no
     * interrupt to end; LPIs start above them, at GIC_LPI_BASE. */
    if (intid >= 1020u && intid < GIC_LPI_BASE) {
        return;
    }
    if (intid >= GIC_LPI_BASE) {
        aarch64_msi_dispatch(intid);
        gic_eoi(intid);
        return;
    }
    if (intid == GIC_SGI_STOP) {
        /* kpanic's stop request (arch_stop_other_cpus): capture this CPU's
         * interrupted state and halt. Ended first, since a panicking capture
         * does not return. */
        gic_eoi(intid);
        kpanic_nmi(frame->elr, frame->sp, frame->x[29], frame->x[30], frame->spsr, 0);
        return;
    }
    /* The diagnosis SGI and doorbell, taken here where they are Group 1 (the
     * kernel does not own Group 0) or where a GICv2's IRQ path acknowledged
     * them as Group 0 (AckCtl): handled as aarch64_fiq handles them. */
    if (intid == GIC_SGI_DIAG) {
        gic_eoi(intid);
        /* Answered with FIQs masked, as on the FIQ path: a GICv2 IRQ path that
         * acknowledged this Group 0 SGI (AckCtl) otherwise takes the next
         * round's SGI as an FIQ inside the answer, and the inner answer's slot
         * and round would be overwritten by the outer one's (diag_cpus.h: a
         * CPU answers once per round, from one handler at a time). */
        uint64_t daif;
        __asm__ volatile("mrs %0, daif\n\tmsr daifset, #1" : "=r"(daif)::"memory");
        (void)kpanic_diag_answer(frame->elr, frame->sp, frame->x[29], frame->x[30], frame->spsr, 0);
        __asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
        return;
    }
    if (aarch64_diag_doorbell_is(intid)) {
        aarch64_diag_doorbell_drain();
        gic_eoi(intid);
        kpanic_diag_request(
            "diag doorbell", frame->elr, frame->sp, frame->x[29], frame->x[30], frame->spsr, 0);
        return;
    }
    if (aarch64_msi_dispatch_spi(intid)) {
        /* A GICv2m MSI: edge-triggered, so ended at once. */
        gic_eoi(intid);
        return;
    }
    if (aarch64_timer_is_tick(intid)) {
        kernel_boot_kpanic_stop_test_tick();
        aarch64_timer_rearm();
        /* Every CPU ticks; the sharing layer's per-tick reset runs once per
         * global tick (timer.h). */
        if (timer_handle_irq()) {
            ksync_spinlock_lock(&g_spi_lock);
            irq_sharing_tick(g_spi_lines, IRQ_SPI_SLOTS, &g_spi_ops);
            ksync_spinlock_unlock(&g_spi_lock);
        }
        gic_eoi(intid);
        process_preempt_from_irq(frame);
        return;
    }
    /* The sharing layer disables the SPI before the EOI deactivates it, so a
     * level-sensitive SPI stays quiet until its sharers have acked. An SPI no
     * route holds is disabled so it cannot fire again. */
    ksync_spinlock_lock(&g_spi_lock);
    uint32_t slot = spi_slot_find(intid);
    if (slot != 0) {
        irq_sharing_dispatch(g_spi_lines, IRQ_SPI_SLOTS, slot, &g_spi_ops);
    }
    ksync_spinlock_unlock(&g_spi_lock);
    if (slot == 0) {
        klog_printf("[irq] unrouted intid=%u\n", (unsigned int)intid);
        if (gic_spi_valid(intid)) {
            gic_spi_disable(intid);
        }
    }
    gic_eoi(intid);
}

/* Called from aarch64_exception for an IRQ from EL1 or EL0. */
void aarch64_irq(irq_frame_t* frame) {
    cpu_local_irq_handler_enter();
    aarch64_irq_dispatch(frame, gic_ack());
    cpu_local_irq_handler_leave();
}

void aarch64_irq_from_fiq(irq_frame_t* frame, uint32_t intid) {
    cpu_local_irq_handler_enter();
    uint32_t saved = gic_irq_adopt_fiq();
    aarch64_irq_dispatch(frame, intid);
    gic_irq_restore(saved);
    cpu_local_irq_handler_leave();
}
