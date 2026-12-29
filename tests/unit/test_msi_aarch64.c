/* Host unit test for the aarch64 MSI controller selection and message
 * composition (src/kernel/arch/aarch64/msi_aarch64.c).
 *
 * The property under test is which MSI controller aarch64_msi_late_init brings
 * up for a platform, observed through the msi_alloc contract a driver sees: the
 * doorbell address and data it is handed, or WASMOS_ERR_MSI_UNSUPPORTED. The
 * GIC version and the MSI controller are independent: QEMU virt builds a GICv3
 * with an ITS under TCG or KVM, a GICv3 with a GICv2m frame and no ITS under
 * HVF (QEMU 11.2, msi=auto), and a GICv2 with a GICv2m frame. See
 * docs/architecture/38-aarch64-platform.md §Interrupts.
 *
 * msi_aarch64.c and msi_vectors.c are linked in; the GIC, the ITS, the GICv2m
 * frame, IPC and the PCI function lookup are this file's stubs, configured per
 * case by set_platform(). On QEMU virt the registers of a controller the
 * platform does not describe are unmapped, and a read of them is a synchronous
 * external abort. The stubs count an init call for such a controller in
 * g_absent_controller_inits; where the other controller is present, a case
 * asserts there is none. With neither present, gicv2m_init is called and
 * returns before any read, as the real one does when the MADT names no frame. */
#include <stdio.h>

#include "test_shuffle.h"

#include "gic_aarch64.h"
#include "gicv2m_aarch64.h"
#include "ipc.h"
#include "its_aarch64.h"
#include "msi.h"
#include "pci_config.h"

/* Defined in msi_aarch64.c; called by irq_late_init, which declares it. */
void aarch64_msi_late_init(void);

static int g_failures;
static int g_checks;

/* Record one assertion: counts and continues, so a failing case runs to its
 * end. main() reports g_failures as the exit status. */
static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* ---- the platform the stubs model ---------------------------------------- */

/* QEMU virt's addresses (hw/arm/virt.c, base_memmap) and its GICv2m frame's
 * SPI range (64 SPIs from INTID 80, hw/arm/virt-acpi-build.c). */
#define TEST_ITS_TRANSLATER 0x08090040ULL
#define TEST_V2M_SETSPI 0x08020040ULL
#define TEST_V2M_SPI_FIRST 80u
#define TEST_V2M_SPI_COUNT 64u

#define TEST_CONTEXT 7u
#define TEST_ENDPOINT 21u
#define TEST_BDF 0x0018u

typedef struct {
    uint32_t gic_version;
    int has_its;
    int has_v2m_frame;
} test_platform_t;

static test_platform_t g_platform;
/* Initialisations of a controller the platform does not describe. */
static int g_absent_controller_inits;
static uint32_t g_its_mapped_events;
static uint32_t g_spi_configured;
static int g_spi_configured_level;
static uint32_t g_spi_enabled;

static void set_platform(uint32_t gic_version, int has_its, int has_v2m_frame) {
    g_platform.gic_version = gic_version;
    g_platform.has_its = has_its;
    g_platform.has_v2m_frame = has_v2m_frame;
    g_absent_controller_inits = 0;
    g_its_mapped_events = 0;
    g_spi_configured = 0;
    g_spi_configured_level = -1;
    g_spi_enabled = 0;
    msi_init();
    aarch64_msi_late_init();
}

/* ---- GIC ---------------------------------------------------------------- */

uint32_t gic_version(void) {
    return g_platform.gic_version;
}

void gic_spi_configure(uint32_t intid, int level) {
    g_spi_configured = intid;
    g_spi_configured_level = level;
}

void gic_spi_enable(uint32_t intid) {
    g_spi_enabled = intid;
}

void gic_spi_disable(uint32_t intid) {
    (void)intid;
}

/* ---- ITS ---------------------------------------------------------------- */

int its_present(void) {
    return g_platform.has_its;
}

int its_init(void) {
    if (!g_platform.has_its) {
        g_absent_controller_inits++;
        return -1;
    }
    return 0;
}

int its_map_event(uint16_t bdf, uint32_t event, uint32_t lpi) {
    (void)bdf;
    (void)event;
    (void)lpi;
    g_its_mapped_events++;
    return 0;
}

void its_unmap_event(uint16_t bdf, uint32_t event, uint32_t lpi) {
    (void)bdf;
    (void)event;
    (void)lpi;
}

uint64_t its_translater_phys(void) {
    return TEST_ITS_TRANSLATER;
}

/* ---- GICv2m ------------------------------------------------------------- */

int gicv2m_init(void) {
    if (!g_platform.has_v2m_frame) {
        g_absent_controller_inits++;
        return -1;
    }
    return 0;
}

uint32_t gicv2m_spi_first(void) {
    return TEST_V2M_SPI_FIRST;
}

uint32_t gicv2m_spi_count(void) {
    return TEST_V2M_SPI_COUNT;
}

uint64_t gicv2m_setspi_phys(void) {
    return TEST_V2M_SETSPI;
}

/* ---- IPC and PCI -------------------------------------------------------- */

int ipc_endpoint_owner(uint32_t endpoint, uint32_t* out_owner_context_id) {
    if (endpoint != TEST_ENDPOINT) {
        return IPC_ERR_INVALID;
    }
    *out_owner_context_id = TEST_CONTEXT;
    return IPC_OK;
}

int ipc_send_from(uint32_t sender_context_id, uint32_t endpoint, const ipc_message_t* message) {
    (void)sender_context_id;
    (void)endpoint;
    (void)message;
    return IPC_OK;
}

int pci_function_of_context(uint32_t context_id, uint16_t* out_bdf) {
    if (context_id != TEST_CONTEXT) {
        return -1;
    }
    *out_bdf = TEST_BDF;
    return 0;
}

/* ---- cases -------------------------------------------------------------- */

typedef struct {
    int rc;
    uint64_t address;
    uint32_t data;
    uint32_t vector;
} test_alloc_t;

static test_alloc_t alloc_one(void) {
    test_alloc_t a;
    uint32_t lo = 0;
    uint32_t hi = 0;
    a.data = 0;
    a.vector = 0;
    a.rc = msi_alloc(TEST_CONTEXT, TEST_ENDPOINT, &lo, &hi, &a.data, &a.vector);
    a.address = ((uint64_t)hi << 32) | lo;
    return a;
}

/* Regression: #1196 -- QEMU virt under HVF is a GICv3 whose MSI controller is a
 * GICv2m frame, not an ITS. The backend was chosen by GIC version, so a GICv3
 * only ever tried the ITS, found none, and left MSIs unsupported: every virtio
 * driver fell back to shared INTx although the MADT named a usable frame. */
static void test_gicv3_without_its_uses_the_gicv2m_frame(void) {
    set_platform(3u, 0, 1);
    test_alloc_t a = alloc_one();
    expect(a.rc == 0, "a GICv3 with a GICv2m frame and no ITS allocates an MSI vector");
    expect(a.address == TEST_V2M_SETSPI, "the doorbell is the frame's MSI_SETSPI_NS");
    expect(a.data == TEST_V2M_SPI_FIRST, "the message is the slot's SPI");
    expect(a.vector == MSI_VECTOR_BASE, "the vector keeps the msi.h numbering");
    expect(g_spi_configured == TEST_V2M_SPI_FIRST && g_spi_configured_level == 0,
           "the SPI is configured edge-triggered");
    expect(g_spi_enabled == TEST_V2M_SPI_FIRST, "and enabled");
    expect(g_absent_controller_inits == 0, "the absent ITS is not initialised");
}

static void test_gicv3_with_its_uses_the_its(void) {
    set_platform(3u, 1, 0);
    test_alloc_t a = alloc_one();
    expect(a.rc == 0, "a GICv3 with an ITS allocates an MSI vector");
    expect(a.address == TEST_ITS_TRANSLATER, "the doorbell is GITS_TRANSLATER");
    expect(a.data == 0u, "the message is the slot's EventID");
    expect(g_its_mapped_events == 1u, "the event is mapped in the ITS");
    expect(g_absent_controller_inits == 0, "the absent GICv2m frame is not read");
}

/* The ITS's LPIs are not bounded by a frame's SPI count. */
static void test_gicv3_with_both_prefers_the_its(void) {
    set_platform(3u, 1, 1);
    test_alloc_t a = alloc_one();
    expect(a.rc == 0, "a GICv3 with both controllers allocates an MSI vector");
    expect(a.address == TEST_ITS_TRANSLATER, "through the ITS");
}

/* An ITS is a GICv3 component (IHI 0069); a GICv2 has none to probe. */
static void test_gicv2_uses_the_gicv2m_frame(void) {
    set_platform(2u, 0, 1);
    test_alloc_t a = alloc_one();
    expect(a.rc == 0, "a GICv2 with a GICv2m frame allocates an MSI vector");
    expect(a.address == TEST_V2M_SETSPI, "the doorbell is the frame's MSI_SETSPI_NS");
    expect(g_absent_controller_inits == 0, "no ITS is probed on a GICv2");
}

static void test_no_controller_is_unsupported(void) {
    set_platform(3u, 0, 0);
    test_alloc_t a = alloc_one();
    expect(a.rc == WASMOS_ERR_MSI_UNSUPPORTED,
           "a GIC with no MSI controller reports msi.UNSUPPORTED");
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_gicv3_without_its_uses_the_gicv2m_frame),
        WASMOS_TEST_CASE(test_gicv3_with_its_uses_the_its),
        WASMOS_TEST_CASE(test_gicv3_with_both_prefers_the_its),
        WASMOS_TEST_CASE(test_gicv2_uses_the_gicv2m_frame),
        WASMOS_TEST_CASE(test_no_controller_is_unsupported),
    };
    const uint64_t seed = wasmos_test_run_all_void(cases, (int)(sizeof(cases) / sizeof(cases[0])));
    printf("test_msi_aarch64: %d passed, %d failed\n", g_checks - g_failures, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
