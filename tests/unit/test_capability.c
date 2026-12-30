/* Host unit test for the per-context capability records
 * (src/kernel/capability.c): what a reaped context leaves behind, and how a
 * spawn profile's register windows resolve a driver's (region, offset).
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include "capability.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "stubs_device_window.h"
#include "test_shuffle.h"

/* capability.c matches manifest names with this; the kernel's definition lives
 * in libc.c, which a host binary cannot link. 1 only when the lengths match. */
int str_eq_bytes(const uint8_t* bytes, size_t bytes_len, const char* lit) {
    size_t i = 0;
    if (!bytes || !lit) {
        return 0;
    }
    while (lit[i]) {
        if (i >= bytes_len || bytes[i] != (uint8_t)lit[i]) {
            return 0;
        }
        i++;
    }
    return i == bytes_len;
}

static int grant(uint32_t context_id, const char* name) {
    return capability_grant_name(context_id, (const uint8_t*)name, (uint32_t)strlen(name), 0);
}

/* Regression: 2026-11-20-capability-records-outlive-processes -- a context's
 * record was never dropped when its process was reaped, so every process that
 * ever held a capability (each `svc` run, which holds svc.control) left one
 * behind: kernel memory grew with use and every authorization check scanned
 * records of the dead. */
static int test_a_released_context_holds_nothing(void) {
    capability_init();
    if (grant(41, "svc.control") != 0 || !capability_has(41, CAP_SVC_CONTROL)) {
        return __LINE__;
    }
    capability_release_context(41);
    if (capability_has(41, CAP_SVC_CONTROL) || capability_context_configured(41)) {
        return __LINE__;
    }
    return 0;
}

static int test_releasing_one_context_leaves_the_others(void) {
    capability_init();
    if (grant(42, "spawn.grant") != 0 || grant(43, "svc.control") != 0) {
        return __LINE__;
    }
    capability_release_context(42);
    capability_release_context(99); /* never had a record */
    if (capability_has(42, CAP_SPAWN_GRANT) || !capability_has(43, CAP_SVC_CONTROL)) {
        return __LINE__;
    }
    if (!capability_has(0, CAP_SVC_CONTROL)) {
        return __LINE__; /* the kernel context keeps everything */
    }
    return 0;
}

#define DRIVER 60u
#define MMIO_KVA 0xFFFFFFFF60000000ull

/* An I/O window, then a memory-mapped one, then a second I/O window: the
 * profile resolves each by its position, whatever the kinds around it. */
static int install_mixed_profile(void) {
    const capability_region_t regions[3] = {
        {WASMOS_REGION_GRANT_IO, 8, 0x1F0, 0},
        {WASMOS_REGION_GRANT_MMIO, 0x4000, 0xFEB00000u, MMIO_KVA},
        {WASMOS_REGION_GRANT_IO, 1, 0x3F6, 0},
    };
    capability_init();
    return capability_set_spawn_profile(
        DRIVER, DEVMGR_CAP_IO_PORT | DEVMGR_CAP_MMIO_MAP, 3, regions, 0, 0, 0, 0, 0, 0);
}

static int test_regions_resolve_by_position_and_kind(void) {
    capability_region_access_t a;
    if (install_mixed_profile() != 0) {
        return __LINE__;
    }
    if (capability_region_resolve(DRIVER, 0, 7, 1, &a) != 0 || a.kind != WASMOS_REGION_GRANT_IO ||
        a.where != 0x1F7) {
        return __LINE__;
    }
    if (capability_region_resolve(DRIVER, 1, 0x3FFC, 4, &a) != 0 ||
        a.kind != WASMOS_REGION_GRANT_MMIO || a.where != MMIO_KVA + 0x3FFC) {
        return __LINE__;
    }
    if (capability_region_resolve(DRIVER, 2, 0, 1, &a) != 0 || a.kind != WASMOS_REGION_GRANT_IO ||
        a.where != 0x3F6) {
        return __LINE__;
    }
    /* Only an I/O window answers the raw-port question. */
    if (!capability_io_port_allowed(DRIVER, 0x1F0) || !capability_io_port_allowed(DRIVER, 0x3F6) ||
        capability_io_port_allowed(DRIVER, 0x1F8)) {
        return __LINE__;
    }
    return 0;
}

/* Each refusal names its reason. */
static int test_region_refusals_name_their_reason(void) {
    capability_region_access_t a;
    if (install_mixed_profile() != 0) {
        return __LINE__;
    }
    if (capability_region_resolve(DRIVER, 3, 0, 1, &a) != WASMOS_ERR_IO_BAD_REGION) {
        return __LINE__;
    }
    /* The whole access must fit, not only its first byte. */
    if (capability_region_resolve(DRIVER, 0, 6, 4, &a) != WASMOS_ERR_IO_OUT_OF_WINDOW ||
        capability_region_resolve(DRIVER, 1, 0x4000, 1, &a) != WASMOS_ERR_IO_OUT_OF_WINDOW ||
        capability_region_resolve(DRIVER, 1, 0, 3, &a) != WASMOS_ERR_IO_OUT_OF_WINDOW) {
        return __LINE__;
    }
    /* A device register is accessed at its natural alignment; a port is not. */
    if (capability_region_resolve(DRIVER, 1, 2, 4, &a) != WASMOS_ERR_IO_MISALIGNED ||
        capability_region_resolve(DRIVER, 0, 1, 2, &a) != 0) {
        return __LINE__;
    }
    if (capability_region_resolve(DRIVER + 1u, 0, 0, 1, &a) != WASMOS_ERR_IO_NOT_AUTHORIZED) {
        return __LINE__;
    }
    return 0;
}

/* A profile the kernel could not honour exactly is refused whole. */
static int test_a_region_the_kernel_cannot_honour_refuses_the_profile(void) {
    const capability_region_t unmapped[1] = {{WASMOS_REGION_GRANT_MMIO, 0x1000, 0xFEB00000u, 0}};
    const capability_region_t mmio[1] = {{WASMOS_REGION_GRANT_MMIO, 0x1000, 0xFEB00000u, MMIO_KVA}};
    const capability_region_t io[1] = {{WASMOS_REGION_GRANT_IO, 0x20, 0xFFF0, 0}};
    capability_init();
    if (capability_set_spawn_profile(DRIVER, DEVMGR_CAP_MMIO_MAP, 1, unmapped, 0, 0, 0, 0, 0, 0) ==
            0 ||
        capability_set_spawn_profile(DRIVER, DEVMGR_CAP_IO_PORT, 1, mmio, 0, 0, 0, 0, 0, 0) == 0 ||
        capability_set_spawn_profile(DRIVER, DEVMGR_CAP_IO_PORT, 1, io, 0, 0, 0, 0, 0, 0) == 0 ||
        capability_set_spawn_profile(
            DRIVER, DEVMGR_CAP_IO_PORT, CAPABILITY_REGION_LIMIT + 1u, io, 0, 0, 0, 0, 0, 0) == 0) {
        return __LINE__;
    }
    return 0;
}

/* A profile's memory-mapped window holds a device-window reference until the
 * context is released, and the release drops exactly that one. */
static int test_a_released_profile_drops_its_window_references(void) {
    if (install_mixed_profile() != 0) {
        return __LINE__;
    }
    g_stub_window_release_count = 0;
    capability_release_context(DRIVER);
    if (g_stub_window_release_count != 1u || g_stub_window_released[0] != MMIO_KVA) {
        return __LINE__;
    }
    capability_release_context(DRIVER);
    return g_stub_window_release_count == 1u ? 0 : __LINE__;
}

/* A refused profile drops the references it was handed at once and keeps no
 * region, so the context's release has nothing left to drop. */
static int test_a_refused_profile_drops_its_window_references(void) {
    const capability_region_t regions[2] = {
        {WASMOS_REGION_GRANT_MMIO, 0x1000, 0xFEB00000u, MMIO_KVA},
        {WASMOS_REGION_GRANT_IO, 0x20, 0xFFF0, 0},
    };
    capability_init();
    g_stub_window_release_count = 0;
    if (capability_set_spawn_profile(
            DRIVER, DEVMGR_CAP_IO_PORT | DEVMGR_CAP_MMIO_MAP, 2, regions, 0, 0, 0, 0, 0, 0) == 0) {
        return __LINE__;
    }
    if (g_stub_window_release_count != 1u || g_stub_window_released[0] != MMIO_KVA) {
        return __LINE__;
    }
    capability_release_context(DRIVER);
    return g_stub_window_release_count == 1u ? 0 : __LINE__;
}

/* Replacing a profile drops the references of the one it replaces. */
static int test_a_replaced_profile_drops_the_old_references(void) {
    if (install_mixed_profile() != 0) {
        return __LINE__;
    }
    const capability_region_t io[1] = {{WASMOS_REGION_GRANT_IO, 8, 0x1F0, 0}};
    g_stub_window_release_count = 0;
    if (capability_set_spawn_profile(DRIVER, DEVMGR_CAP_IO_PORT, 1, io, 0, 0, 0, 0, 0, 0) != 0 ||
        g_stub_window_release_count != 1u || g_stub_window_released[0] != MMIO_KVA) {
        return __LINE__;
    }
    capability_release_context(DRIVER);
    return g_stub_window_release_count == 1u ? 0 : __LINE__;
}

/* The standalone release applies the same rule as a profile: only a
 * memory-mapped region with a kernel mapping holds a reference. */
static int test_region_windows_release_by_the_profile_rule(void) {
    const capability_region_t regions[4] = {
        {WASMOS_REGION_GRANT_IO, 8, 0x1F0, 0},
        {WASMOS_REGION_GRANT_MMIO, 0x1000, 0xFEB00000u, MMIO_KVA},
        {WASMOS_REGION_GRANT_MMIO, 0x1000, 0xFEC00000u, 0},
        {WASMOS_REGION_GRANT_IO, 1, 0x3F6, MMIO_KVA + 0x1000u},
    };
    g_stub_window_release_count = 0;
    capability_release_region_windows(regions, 4);
    if (g_stub_window_release_count != 1u || g_stub_window_released[0] != MMIO_KVA) {
        return __LINE__;
    }
    capability_release_region_windows(regions, 1);
    capability_release_region_windows(0, 4);
    return g_stub_window_release_count == 1u ? 0 : __LINE__;
}

#define SOAK_THREADS 4u
#define SOAK_ROUNDS 20000u

static uint32_t g_soak_lost;

/* One "CPU": grants a context of its own, checks it, and releases it, over and
 * over. Context ids are disjoint between threads, so any answer other than
 * "granted" while the context is live means another CPU's record took or
 * clobbered this one's slot. */
static void* soak_cpu(void* arg) {
    uint32_t base = 0x1000u + (uint32_t)(uintptr_t)arg * 0x100000u;
    for (uint32_t i = 0; i < SOAK_ROUNDS; ++i) {
        uint32_t ctx = base + i;
        if (grant(ctx, "irq.route") != 0 || !capability_has(ctx, CAP_IRQ_ROUTE)) {
            __atomic_fetch_add(&g_soak_lost, 1u, __ATOMIC_RELAXED);
        }
        capability_release_context(ctx);
    }
    return NULL;
}

/* Regression: 2026-11-25-capability-table-unlocked -- the capability table had
 * no lock, while grants and releases (spawn and reap, from the process manager
 * and the reaping CPU) and checks (every hardware host call) run on any CPU.
 * Two concurrent grants could claim the same free slot (list_alloc's
 * test-then-set), and a release zeroed a record another CPU was reading, so a
 * driver's own grant could vanish or answer for a different context. */
static int test_concurrent_grants_keep_their_own_records(void) {
    pthread_t cpus[SOAK_THREADS];
    capability_init();
    g_soak_lost = 0;
    for (uint32_t i = 0; i < SOAK_THREADS; ++i) {
        if (pthread_create(&cpus[i], NULL, soak_cpu, (void*)(uintptr_t)i) != 0) {
            return __LINE__;
        }
    }
    for (uint32_t i = 0; i < SOAK_THREADS; ++i) {
        pthread_join(cpus[i], NULL);
    }
    if (g_soak_lost != 0) {
        printf("  %u grants lost or misattributed\n", (unsigned)g_soak_lost);
        return __LINE__;
    }
    return 0;
}

/* Regression: 2026-11-26-manifest-grants-itself-privilege -- a package was granted
 * whatever its manifest named. Any process could write a .wap declaring
 * spawn.grant or svc.control to a writable volume and spawn it, or spawn a
 * privileged utility (svc) as a deputy and steer it with arguments.
 *
 * The image policy: an unsigned package gets no capability at all, and a kind
 * that acts on requests follows the requester -- it holds the kind or holds
 * spawn.grant -- while a hardware kind is bounded by the signed manifest and a
 * spawn profile and needs only the signature. */
static int test_the_image_policy_decides_each_kind(void) {
    const uint32_t none = 0u;
    const uint32_t svc_control = 1u << CAP_SVC_CONTROL;
    const uint32_t spawn_grant = 1u << CAP_SPAWN_GRANT;
    if (capability_manifest_grant_check(CAP_SVC_CONTROL, WASMOS_APP_TRUST_UNSIGNED, ~0u) !=
            CAPABILITY_GRANT_UNSIGNED ||
        capability_manifest_grant_check(CAP_DMA_BUFFER, WASMOS_APP_TRUST_UNSIGNED, ~0u) !=
            CAPABILITY_GRANT_UNSIGNED) {
        return __LINE__; /* no signature, no capability, whoever asks */
    }
    if (capability_manifest_grant_check(CAP_SVC_CONTROL, WASMOS_APP_TRUST_SYSTEM, none) !=
        CAPABILITY_GRANT_REQUESTER) {
        return __LINE__; /* a requester without it cannot hand it out */
    }
    if (capability_manifest_grant_check(CAP_SVC_CONTROL, WASMOS_APP_TRUST_SYSTEM, svc_control) !=
            CAPABILITY_GRANT_OK ||
        capability_manifest_grant_check(CAP_SVC_CONTROL, WASMOS_APP_TRUST_SYSTEM, spawn_grant) !=
            CAPABILITY_GRANT_OK) {
        return __LINE__; /* a holder, or a spawn.grant holder, can */
    }
    if (capability_manifest_grant_check(CAP_SYSTEM_CONTROL, WASMOS_APP_TRUST_SYSTEM, svc_control) !=
        CAPABILITY_GRANT_REQUESTER) {
        return __LINE__; /* holding one kind does not hand out another */
    }
    const capability_kind_t acting[] = {CAP_SYSTEM_CONTROL,
                                        CAP_SUBSYSTEM_REGISTER,
                                        CAP_SVC_CLASS_REGISTER,
                                        CAP_CONSOLE_OWNER,
                                        CAP_SPAWN_GRANT,
                                        CAP_SVC_CONTROL,
                                        CAP_PCI_CONFIG,
                                        CAP_RTC_EFI,
                                        CAP_INVENTORY_DEVICE,
                                        CAP_INVENTORY_STORAGE,
                                        CAP_KEYRING_REGISTER,
                                        CAP_KEYRING_ADMIN,
                                        CAP_FS_INSPECT,
                                        CAP_APPS_INSTALL,
                                        CAP_SYSFS_REGISTER,
                                        CAP_KEYMAP_SET};
    for (uint32_t i = 0; i < sizeof(acting) / sizeof(acting[0]); ++i) {
        if (capability_manifest_grant_check(acting[i], WASMOS_APP_TRUST_SYSTEM, none) !=
            CAPABILITY_GRANT_REQUESTER) {
            printf("  kind %u is handed out by a requester without it\n", (unsigned)acting[i]);
            return __LINE__;
        }
    }
    const capability_kind_t hardware[] = {CAP_IO_PORT, CAP_IRQ_ROUTE, CAP_MMIO_MAP, CAP_DMA_BUFFER};
    for (uint32_t i = 0; i < sizeof(hardware) / sizeof(hardware[0]); ++i) {
        if (capability_manifest_grant_check(hardware[i], WASMOS_APP_TRUST_SYSTEM, none) !=
            CAPABILITY_GRANT_OK) {
            printf("  hardware kind %u needs more than a signature\n", (unsigned)hardware[i]);
            return __LINE__;
        }
    }
    return 0;
}

/* A package signed by a publisher's key (the build's app key, or one the keyring
 * registered) is granted the app kinds only; the critical kinds -- hardware,
 * system control, other processes, system roles -- stay with the system key,
 * whatever the requester holds.
 * Regression: 2026-11-28-publisher-grants -- any signature the kernel trusted
 * granted every capability its manifest declared. */
static int test_a_publisher_image_gets_the_app_kinds_only(void) {
    const uint32_t all = ~0u;
    if (capability_manifest_grant_check(CAP_DMA_BUFFER, WASMOS_APP_TRUST_PUBLISHER, all) !=
        CAPABILITY_GRANT_OK) {
        return __LINE__;
    }
    const capability_kind_t critical[] = {CAP_IO_PORT,
                                          CAP_IRQ_ROUTE,
                                          CAP_MMIO_MAP,
                                          CAP_SYSTEM_CONTROL,
                                          CAP_SUBSYSTEM_REGISTER,
                                          CAP_SVC_CLASS_REGISTER,
                                          CAP_CONSOLE_OWNER,
                                          CAP_SPAWN_GRANT,
                                          CAP_SVC_CONTROL,
                                          CAP_PCI_CONFIG,
                                          CAP_RTC_EFI,
                                          CAP_INVENTORY_DEVICE,
                                          CAP_INVENTORY_STORAGE,
                                          CAP_KEYRING_REGISTER,
                                          CAP_KEYRING_ADMIN,
                                          CAP_FS_INSPECT,
                                          CAP_APPS_INSTALL,
                                          CAP_SYSFS_REGISTER,
                                          CAP_KEYMAP_SET};
    for (uint32_t i = 0; i < sizeof(critical) / sizeof(critical[0]); ++i) {
        if (capability_manifest_grant_check(critical[i], WASMOS_APP_TRUST_PUBLISHER, all) !=
            CAPABILITY_GRANT_SYSTEM_ONLY) {
            printf("  critical kind %u granted to a publisher image\n", (unsigned)critical[i]);
            return __LINE__;
        }
        if (capability_manifest_grant_check(critical[i], WASMOS_APP_TRUST_SYSTEM, all) !=
            CAPABILITY_GRANT_OK) {
            return __LINE__;
        }
    }
    return 0;
}

/* keyring.admin is a capability a manifest can name and a context can hold: the
 * keyring asks the kernel whether a request's sender holds it.
 * Regression: 2026-11-28-start-anyway -- nothing let an administrator change
 * what the keyring trusts while the system runs. */
static int test_keyring_admin_is_granted_by_name(void) {
    capability_init();
    capability_kind_t kind;
    if (capability_kind_from_name((const uint8_t*)"keyring.admin", 13u, &kind) != 0 ||
        kind != CAP_KEYRING_ADMIN) {
        return __LINE__;
    }
    if (grant(0x5151u, "keyring.admin") != 0 || !capability_has(0x5151u, CAP_KEYRING_ADMIN) ||
        capability_has(0x5151u, CAP_KEYRING_REGISTER)) {
        return __LINE__;
    }
    capability_release_context(0x5151u);
    return 0;
}

/* fs.inspect is a capability a manifest can name and a context can hold:
 * fs-manager asks the kernel whether a listing's requester holds it before it
 * shows another process's open files. */
static int test_fs_inspect_is_granted_by_name(void) {
    capability_init();
    capability_kind_t kind;
    if (capability_kind_from_name((const uint8_t*)"fs.inspect", 10u, &kind) != 0 ||
        kind != CAP_FS_INSPECT) {
        return __LINE__;
    }
    if (grant(0x5252u, "fs.inspect") != 0 || !capability_has(0x5252u, CAP_FS_INSPECT) ||
        capability_has(0x5252u, CAP_KEYRING_ADMIN)) {
        return __LINE__;
    }
    capability_release_context(0x5252u);
    return 0;
}

/* apps.install is a capability a manifest can name and a context can hold: the
 * app registry asks the kernel whether an INSTALL's or a REMOVE's sender holds
 * it. */
static int test_apps_install_is_granted_by_name(void) {
    capability_init();
    capability_kind_t kind;
    if (capability_kind_from_name((const uint8_t*)"apps.install", 12u, &kind) != 0 ||
        kind != CAP_APPS_INSTALL) {
        return __LINE__;
    }
    if (grant(0x5353u, "apps.install") != 0 || !capability_has(0x5353u, CAP_APPS_INSTALL) ||
        capability_has(0x5353u, CAP_KEYRING_ADMIN)) {
        return __LINE__;
    }
    capability_release_context(0x5353u);
    return 0;
}

/* sysfs.register is a capability a manifest can name and a context can hold:
 * sysfs asks the kernel whether a REGISTER's sender holds it before it consults
 * its own entitlement table (docs/architecture/40-sysfs.md, Entitlement). */
static int test_sysfs_register_is_granted_by_name(void) {
    capability_init();
    capability_kind_t kind;
    if (capability_kind_from_name((const uint8_t*)"sysfs.register", 14u, &kind) != 0 ||
        kind != CAP_SYSFS_REGISTER) {
        return __LINE__;
    }
    if (grant(0x5454u, "sysfs.register") != 0 || !capability_has(0x5454u, CAP_SYSFS_REGISTER) ||
        capability_has(0x5454u, CAP_APPS_INSTALL)) {
        return __LINE__;
    }
    capability_release_context(0x5454u);
    return 0;
}

/* keymap.set is a capability a manifest can name and a context can hold: the
 * vt asks the kernel whether a VT_IPC_SET_KEYMAP_REQ's sender holds it before
 * it reads the layout the request names. */
static int test_keymap_set_is_granted_by_name(void) {
    capability_init();
    capability_kind_t kind;
    if (capability_kind_from_name((const uint8_t*)"keymap.set", 10u, &kind) != 0 ||
        kind != CAP_KEYMAP_SET) {
        return __LINE__;
    }
    if (grant(0x5555u, "keymap.set") != 0 || !capability_has(0x5555u, CAP_KEYMAP_SET) ||
        capability_has(0x5555u, CAP_SYSFS_REGISTER)) {
        return __LINE__;
    }
    capability_release_context(0x5555u);
    return 0;
}

/* A package that declares dma.buffer twice is granted the first record's
 * budget: the later grant leaves the window and budget the first installed. A
 * spawn profile that declares no DMA window keeps them, and the budget is then
 * in force. wasmos_app_dma_budget_pages reports the same record
 * (test_wasmos_app_meta.c). Regression: #1250 */
static int test_the_first_dma_buffer_record_sets_the_budget(void) {
    capability_init();
    static const char dma[] = "dma.buffer";
    if (capability_grant_name(0x5656u, (const uint8_t*)dma, sizeof(dma) - 1u, 4u) != 0 ||
        capability_grant_name(0x5656u, (const uint8_t*)dma, sizeof(dma) - 1u, 16u) != 0 ||
        capability_set_spawn_profile(0x5656u, 0u, 0u, 0, 0u, 0, 0u, 0u, 0u, 0) != 0) {
        return __LINE__;
    }
    const uint32_t budget = capability_dma_max_bytes(0x5656u);
    capability_release_context(0x5656u);
    return budget == 4u * 4096u ? 0 : __LINE__;
}

/* What a requester is taken to hold: its grants, every kind for the kernel's
 * context, nothing for a context never granted anything. */
static int test_the_requester_mask_is_what_the_context_holds(void) {
    capability_init();
    if (capability_mask_of(0u) != (1u << CAPABILITY_KIND_COUNT) - 1u) {
        return __LINE__;
    }
    if (capability_mask_of(0x4242u) != 0u) {
        return __LINE__;
    }
    if (grant(0x4243u, "svc.control") != 0 ||
        capability_mask_of(0x4243u) != (1u << CAP_SVC_CONTROL)) {
        return __LINE__;
    }
    capability_release_context(0x4243u);
    return 0;
}

#define ACPI 9u

/* The acpi-bus context: acpi.opregion, and the spawn profile device-manager
 * gives it, which grants no usable window. */
static int install_acpi_context(void) {
    const capability_region_t none[1] = {{WASMOS_REGION_GRANT_IO, 1, 0x0000, 0}};
    if (grant(ACPI, "acpi.opregion") != 0) {
        return -1;
    }
    return capability_set_spawn_profile(ACPI, DEVMGR_CAP_IO_PORT, 1, none, 0, 0, 0, 0, 0, 0);
}

/* acpi.opregion reaches the ports AML operation regions name, outside any
 * window granted ahead of evaluation: the PM control block, a Super-I/O
 * index port. */
static int test_acpi_opregion_reaches_ports_outside_the_deny_list(void) {
    capability_init();
    if (install_acpi_context() != 0) {
        return __LINE__;
    }
    if (!capability_has(ACPI, CAP_ACPI_OPREGION)) {
        return __LINE__;
    }
    if (!capability_acpi_opregion_port_allowed(ACPI, 0xB004) ||
        !capability_acpi_opregion_port_allowed(ACPI, 0x2E) ||
        !capability_acpi_opregion_port_allowed(ACPI, 0x2F)) {
        return __LINE__;
    }
    return 0;
}

/* The deny-list (docs/architecture/10, "CAP_ACPI_OPREGION"): the PCI
 * configuration mechanism, the PICs, the PIT and the ELCR, each to its last
 * byte and not one port beyond. */
static int test_acpi_opregion_never_reaches_the_kernels_hardware(void) {
    static const uint16_t denied[] = {
        0xCF8, 0xCFB, 0xCFC, 0xCFF, 0x20, 0x21, 0xA0, 0xA1, 0x40, 0x43, 0x4D0, 0x4D1};
    static const uint16_t allowed[] = {
        0xCF7, 0xD00, 0x1F, 0x22, 0x9F, 0xA2, 0x3F, 0x44, 0x4CF, 0x4D2};
    capability_init();
    if (install_acpi_context() != 0) {
        return __LINE__;
    }
    for (uint32_t i = 0; i < sizeof(denied) / sizeof(denied[0]); ++i) {
        if (capability_acpi_opregion_port_allowed(ACPI, denied[i])) {
            return __LINE__;
        }
    }
    for (uint32_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) {
        if (!capability_acpi_opregion_port_allowed(ACPI, allowed[i])) {
            return __LINE__;
        }
    }
    return 0;
}

/* A port inside a window another process has been granted is out of reach
 * while that process holds it, and back in reach once it is released: AML
 * cannot reach behind a running driver. */
static int test_acpi_opregion_never_reaches_a_drivers_window(void) {
    const capability_region_t com1[1] = {{WASMOS_REGION_GRANT_IO, 8, 0x3F8, 0}};
    capability_init();
    if (install_acpi_context() != 0 ||
        capability_set_spawn_profile(DRIVER, DEVMGR_CAP_IO_PORT, 1, com1, 0, 0, 0, 0, 0, 0) != 0) {
        return __LINE__;
    }
    if (capability_acpi_opregion_port_allowed(ACPI, 0x3F8) ||
        capability_acpi_opregion_port_allowed(ACPI, 0x3FF)) {
        return __LINE__;
    }
    if (!capability_acpi_opregion_port_allowed(ACPI, 0x3F7) ||
        !capability_acpi_opregion_port_allowed(ACPI, 0x400)) {
        return __LINE__;
    }
    capability_release_context(DRIVER);
    if (!capability_acpi_opregion_port_allowed(ACPI, 0x3F8)) {
        return __LINE__;
    }
    return 0;
}

/* Without the capability, no port is reachable this way, however unclaimed. */
static int test_acpi_opregion_needs_the_capability(void) {
    capability_init();
    if (capability_acpi_opregion_port_allowed(DRIVER, 0xB004)) {
        return __LINE__;
    }
    return 0;
}

/* A spawner that has seen what a package declares can bound the child to it
 * (cap_limit): a package that names a kind outside the limit -- one put in its
 * place after the spawner read it -- is refused rather than granted the
 * spawner's own authority (#557). */
static int test_a_spawner_limit_caps_what_a_manifest_may_name(void) {
    static const uint8_t basic[] = "ipc.basic";
    static const uint8_t svc[] = "svc.control";
    static const uint8_t dma[] = "dma.buffer";
    static const uint8_t bogus[] = "no.such.capability";
    const uint32_t dma_only = 1u << CAP_DMA_BUFFER;
    if (capability_manifest_name_limit_check(basic, sizeof(basic) - 1u, 0u) !=
        CAPABILITY_GRANT_OK) {
        return __LINE__; /* ipc.basic is within every limit, even an empty one */
    }
    if (capability_manifest_name_limit_check(dma, sizeof(dma) - 1u, dma_only) !=
        CAPABILITY_GRANT_OK) {
        return __LINE__; /* a kind inside the limit passes */
    }
    if (capability_manifest_name_limit_check(svc, sizeof(svc) - 1u, dma_only) !=
            CAPABILITY_GRANT_OVER_LIMIT ||
        capability_manifest_name_limit_check(svc, sizeof(svc) - 1u, 0u) !=
            CAPABILITY_GRANT_OVER_LIMIT) {
        return __LINE__; /* a kind outside it is refused, a hardware-free one too */
    }
    if (capability_manifest_name_limit_check(bogus, sizeof(bogus) - 1u, ~0u) !=
        CAPABILITY_GRANT_UNKNOWN) {
        return __LINE__; /* a name that is no capability is no kind of any limit */
    }
    return 0;
}

/* A manifest names its capabilities; the spawn (before any child exists) and the
 * start (when it grants) both decide them by name through one function, so the
 * two cannot disagree (#552). ipc.basic is everyone's, a name that is no
 * capability is refused, and a known name is decided as its kind is. */
static int test_a_manifest_name_is_decided_like_its_kind(void) {
    static const uint8_t basic[] = "ipc.basic";
    static const uint8_t svc[] = "svc.control";
    static const uint8_t bogus[] = "no.such.capability";
    const uint32_t svc_control = 1u << CAP_SVC_CONTROL;
    if (capability_manifest_name_check(basic, sizeof(basic) - 1u, WASMOS_APP_TRUST_UNSIGNED, 0u) !=
        CAPABILITY_GRANT_OK) {
        return __LINE__; /* ipc.basic needs no signature and no requester */
    }
    if (capability_manifest_name_check(bogus, sizeof(bogus) - 1u, WASMOS_APP_TRUST_SYSTEM, ~0u) !=
        CAPABILITY_GRANT_UNKNOWN) {
        return __LINE__; /* a name that is no capability is refused, whoever asks */
    }
    if (capability_manifest_name_check(svc, sizeof(svc) - 1u, WASMOS_APP_TRUST_SYSTEM, 0u) !=
            capability_manifest_grant_check(CAP_SVC_CONTROL, WASMOS_APP_TRUST_SYSTEM, 0u) ||
        capability_manifest_name_check(
            svc, sizeof(svc) - 1u, WASMOS_APP_TRUST_SYSTEM, svc_control) != CAPABILITY_GRANT_OK ||
        capability_manifest_name_check(svc, sizeof(svc) - 1u, WASMOS_APP_TRUST_PUBLISHER, ~0u) !=
            CAPABILITY_GRANT_SYSTEM_ONLY) {
        return __LINE__; /* a known name is decided exactly as its kind */
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_manifest_name_is_decided_like_its_kind),
        WASMOS_TEST_CASE(test_the_first_dma_buffer_record_sets_the_budget),
        WASMOS_TEST_CASE(test_a_spawner_limit_caps_what_a_manifest_may_name),
        WASMOS_TEST_CASE(test_acpi_opregion_reaches_ports_outside_the_deny_list),
        WASMOS_TEST_CASE(test_acpi_opregion_never_reaches_the_kernels_hardware),
        WASMOS_TEST_CASE(test_acpi_opregion_never_reaches_a_drivers_window),
        WASMOS_TEST_CASE(test_acpi_opregion_needs_the_capability),
        WASMOS_TEST_CASE(test_the_image_policy_decides_each_kind),
        WASMOS_TEST_CASE(test_a_publisher_image_gets_the_app_kinds_only),
        WASMOS_TEST_CASE(test_the_requester_mask_is_what_the_context_holds),
        WASMOS_TEST_CASE(test_a_released_context_holds_nothing),
        WASMOS_TEST_CASE(test_releasing_one_context_leaves_the_others),
        WASMOS_TEST_CASE(test_regions_resolve_by_position_and_kind),
        WASMOS_TEST_CASE(test_region_refusals_name_their_reason),
        WASMOS_TEST_CASE(test_a_region_the_kernel_cannot_honour_refuses_the_profile),
        WASMOS_TEST_CASE(test_a_released_profile_drops_its_window_references),
        WASMOS_TEST_CASE(test_a_refused_profile_drops_its_window_references),
        WASMOS_TEST_CASE(test_a_replaced_profile_drops_the_old_references),
        WASMOS_TEST_CASE(test_region_windows_release_by_the_profile_rule),
        WASMOS_TEST_CASE(test_concurrent_grants_keep_their_own_records),
        WASMOS_TEST_CASE(test_keyring_admin_is_granted_by_name),
        WASMOS_TEST_CASE(test_apps_install_is_granted_by_name),
        WASMOS_TEST_CASE(test_sysfs_register_is_granted_by_name),
        WASMOS_TEST_CASE(test_keymap_set_is_granted_by_name),
        WASMOS_TEST_CASE(test_fs_inspect_is_granted_by_name),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_capability: ok\n");
    return 0;
}
