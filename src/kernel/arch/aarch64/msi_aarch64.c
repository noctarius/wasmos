/* msi_aarch64.c - message-signalled interrupts through the GICv3 ITS or a
 * GICv2m MSI frame, whichever MSI controller the platform describes. The GIC
 * version does not decide it: QEMU virt builds a GICv3 with an ITS under TCG
 * or KVM, a GICv3 with a GICv2m frame and no ITS under HVF (QEMU 11.2), and a
 * GICv2 with a GICv2m frame. Implements msi.h on the neutral vector table
 * (msi_vectors.h).
 *
 * ITS: slot `index` of the vector table is EventID `index` of the caller's PCI
 * function and LPI GIC_LPI_BASE + index. The device identity the ITS needs
 * comes from the kernel's record of which function the calling context drives
 * (pci_function_of_context, from its spawn profile), so the host call carries
 * no device argument.
 *
 * GICv2m: slot `index` is the frame's SPI gicv2m_spi_first() + index, edge
 * triggered and routed to the boot CPU; the message is that SPI's INTID
 * written to MSI_SETSPI_NS, whatever the device. A slot past the frame's SPI
 * count is not handed out. The caller must still drive a PCI function, as with
 * the ITS, so msi_alloc refuses the same callers with either controller.
 *
 * The vector number handed back keeps the msi.h numbering (MSI_VECTOR_BASE +
 * index): drivers see the index in an event's arg0 on every architecture.
 *
 * g_msi_lock serialises the vector table, every ITS command and every change
 * to a GICv2m SPI. */
#include "msi.h"

#include "gic_aarch64.h"
#include "gicv2m_aarch64.h"
#include "ipc.h"
#include "its_aarch64.h"
#include "pci_config.h"
#include "sync/spinlock.h"
#include "wasmos_status.h"

static msi_vector_t g_msi_vectors[MSI_VECTOR_COUNT];
/* DeviceID (requester id) each allocated slot was mapped for. */
static uint16_t g_msi_bdf[MSI_VECTOR_COUNT];
static ksync_spinlock_t g_msi_lock;

/* The MSI controller aarch64_msi_late_init brought up; written once. */
typedef enum {
    MSI_BACKEND_NONE = 0,
    MSI_BACKEND_ITS,
    MSI_BACKEND_GICV2M,
} msi_backend_t;
static msi_backend_t g_msi_backend;

static int msi_ops_deliver(uint32_t endpoint, uint32_t index) {
    ipc_message_t msg;
    msg.type = WASMOS_IPC_MSI_EVENT_TYPE;
    msg.request_id = (int32_t)index;
    msg.source = IPC_ENDPOINT_NONE;
    msg.destination = endpoint;
    msg.arg0 = (int32_t)index;
    msg.arg1 = 0;
    msg.arg2 = 0;
    msg.arg3 = 0;
    return ipc_send_from(IPC_CONTEXT_KERNEL, endpoint, &msg) == IPC_OK ? 0 : -1;
}

static const msi_vector_ops_t g_msi_ops = {msi_ops_deliver};

void msi_init(void) {
    ksync_spinlock_init(&g_msi_lock);
    msi_vectors_init(g_msi_vectors, MSI_VECTOR_COUNT);
}

/* Bring up the platform's MSI controller: the ITS on a GICv3 that has one (an
 * ITS is a GICv3 component, IHI 0069 chapter 5), else the GICv2m frame. An
 * ITS is chosen over a frame the platform also names, since LPIs are not
 * bounded by the frame's SPI count; an ITS that fails to initialise leaves
 * MSIs unsupported rather than falling back to the frame, whose address is
 * QEMU virt's default when no MADT names one. The registers of a controller
 * the platform does not describe are never read, since they may be unmapped
 * and a read is a synchronous external abort: no GICv2 is probed for an ITS,
 * no GICv3 with an ITS for a frame, and gicv2m_init returns before any read
 * when the MADT names no frame. Called from irq_late_init after
 * gic_init, once the frame allocator can provide the ITS's tables. Until it
 * succeeds msi_alloc reports UNSUPPORTED. */
void aarch64_msi_late_init(void) {
    if (gic_version() == 3u && its_present()) {
        g_msi_backend = its_init() == 0 ? MSI_BACKEND_ITS : MSI_BACKEND_NONE;
    } else {
        g_msi_backend = gicv2m_init() == 0 ? MSI_BACKEND_GICV2M : MSI_BACKEND_NONE;
    }
}

/* Route slot `index` for the function `bdf`. Returns 0, or -1 when the
 * controller has no room for it. */
static int msi_map(uint16_t bdf, uint32_t index) {
    if (g_msi_backend == MSI_BACKEND_ITS) {
        return its_map_event(bdf, index, GIC_LPI_BASE + index);
    }
    if (index >= gicv2m_spi_count()) {
        return -1;
    }
    uint32_t spi = gicv2m_spi_first() + index;
    gic_spi_configure(spi, 0);
    gic_spi_enable(spi);
    return 0;
}

/* Undo msi_map: a message the device still sends afterwards is discarded (ITS)
 * or raises a disabled SPI (GICv2m). */
static void msi_unmap(uint32_t index) {
    if (g_msi_backend == MSI_BACKEND_ITS) {
        its_unmap_event(g_msi_bdf[index], index, GIC_LPI_BASE + index);
    } else {
        gic_spi_disable(gicv2m_spi_first() + index);
    }
}

int msi_alloc(uint32_t context_id, uint32_t endpoint, uint32_t* out_address_lo,
              uint32_t* out_address_hi, uint32_t* out_data, uint32_t* out_vector) {
    if (!out_address_lo || !out_address_hi || !out_data || !out_vector ||
        endpoint == IPC_ENDPOINT_NONE) {
        return WASMOS_ERR_MSI_BAD_ENDPOINT;
    }
    uint32_t owner_context_id = 0;
    if (ipc_endpoint_owner(endpoint, &owner_context_id) != IPC_OK ||
        owner_context_id != context_id) {
        return WASMOS_ERR_MSI_BAD_ENDPOINT;
    }
    if (g_msi_backend == MSI_BACKEND_NONE) {
        return WASMOS_ERR_MSI_UNSUPPORTED;
    }
    uint16_t bdf = 0;
    if (pci_function_of_context(context_id, &bdf) != 0) {
        return WASMOS_ERR_MSI_NO_FUNCTION;
    }
    uint32_t index = 0;
    ksync_spinlock_lock(&g_msi_lock);
    int rc = msi_vectors_alloc(g_msi_vectors, MSI_VECTOR_COUNT, context_id, endpoint, &index);
    if (rc == 0 && msi_map(bdf, index) != 0) {
        /* The ITS has no room for the device or its translation table, or the
         * slot is past the GICv2m frame's SPIs. */
        (void)msi_vectors_free(g_msi_vectors, MSI_VECTOR_COUNT, index, context_id);
        rc = WASMOS_ERR_MSI_NO_VECTORS;
    }
    if (rc == 0) {
        g_msi_bdf[index] = bdf;
    }
    ksync_spinlock_unlock(&g_msi_lock);
    if (rc != 0) {
        return rc;
    }
    uint64_t doorbell;
    if (g_msi_backend == MSI_BACKEND_ITS) {
        doorbell = its_translater_phys();
        *out_data = index;
    } else {
        doorbell = gicv2m_setspi_phys();
        *out_data = gicv2m_spi_first() + index;
    }
    *out_address_lo = (uint32_t)doorbell;
    *out_address_hi = (uint32_t)(doorbell >> 32);
    *out_vector = MSI_VECTOR_BASE + index;
    return 0;
}

int msi_free(uint32_t context_id, uint32_t vector) {
    if (vector < MSI_VECTOR_BASE || vector >= (MSI_VECTOR_BASE + MSI_VECTOR_COUNT)) {
        return WASMOS_ERR_MSI_BAD_VECTOR;
    }
    uint32_t index = vector - MSI_VECTOR_BASE;
    ksync_spinlock_lock(&g_msi_lock);
    if (msi_vectors_in_use(g_msi_vectors, MSI_VECTOR_COUNT, index) &&
        g_msi_vectors[index].owner_context_id == context_id) {
        msi_unmap(index);
    }
    int rc = msi_vectors_free(g_msi_vectors, MSI_VECTOR_COUNT, index, context_id);
    ksync_spinlock_unlock(&g_msi_lock);
    return rc;
}

void msi_release_context(uint32_t context_id) {
    ksync_spinlock_lock(&g_msi_lock);
    for (uint32_t index = 0; index < MSI_VECTOR_COUNT; ++index) {
        if (msi_vectors_in_use(g_msi_vectors, MSI_VECTOR_COUNT, index) &&
            g_msi_vectors[index].owner_context_id == context_id) {
            msi_unmap(index);
        }
    }
    msi_vectors_release_context(g_msi_vectors, MSI_VECTOR_COUNT, context_id);
    ksync_spinlock_unlock(&g_msi_lock);
}

static void msi_dispatch_index(uint32_t index) {
    ksync_spinlock_lock(&g_msi_lock);
    (void)msi_vectors_dispatch(g_msi_vectors, MSI_VECTOR_COUNT, index, &g_msi_ops);
    ksync_spinlock_unlock(&g_msi_lock);
}

/* Deliver LPI `intid` to the endpoint its slot is bound to. */
void aarch64_msi_dispatch(uint32_t intid) {
    msi_dispatch_index(intid - GIC_LPI_BASE);
}

int aarch64_msi_owns_spi(uint32_t intid) {
    return g_msi_backend == MSI_BACKEND_GICV2M && intid >= gicv2m_spi_first() &&
           intid - gicv2m_spi_first() < gicv2m_spi_count();
}

/* Deliver SPI `intid`, when it is one of the GICv2m frame's, to the endpoint
 * its slot is bound to. Returns 1 when it was, else 0. */
int aarch64_msi_dispatch_spi(uint32_t intid) {
    if (!aarch64_msi_owns_spi(intid)) {
        return 0;
    }
    msi_dispatch_index(intid - gicv2m_spi_first());
    return 1;
}
