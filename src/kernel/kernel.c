#include "boot.h"
#include "arch/arch_platform.h"
#include "cpu.h"
#include "ipc.h"
#include "memory.h"
#include "memory_service.h"
#include "process.h"
#include "xfer_buffer.h"
#include "native_driver.h"
#include "process_manager.h"
#include "serial.h"
#include "klog.h"
#include "irq.h"
#include "timer.h"
#include "arch/arch_cpu.h"
#include "cpu_local.h"
#include "smp.h"
#include "wasmos_app.h"
#if WASMOS_WASM_RUNTIME == 1
#include "warp/link.h"
#else
#include "wasm3/link.h"
#endif
#include "framebuffer.h"
#include "capability.h"
#include "kenv.h"
#include "linmem_slots.h"
#include "slab.h"
#include "system_control.h"
#include "wasm_driver.h"
#include "kernel_init_runtime.h"
#include "kernel_boot_runtime.h"
#include "kernel_selftest_runtime.h"
#include "kernel_sched_selftest_runtime.h"
#include "kernel_threading_selftest_runtime.h"
#include "kernel_sched_smp_stress_runtime.h"
#include "kernel_ring3_smoke_runtime.h"
#include "kernel_ring3_suite_runtime.h"
#include "kpanic.h"
#include "efi_rtc.h"
#include "../../abi/generated/c/wasmos_constants.h"

#include <stdint.h>
#include <string.h>

/*
 * kernel.c owns the high-level bootstrap choreography after the architecture
 * entry path has established a stack and cleared BSS. The file intentionally
 * keeps policy limited to early bring-up and the kernel-owned init task.
 */

static const boot_info_t* g_boot_info;
static boot_info_t g_boot_info_shadow;

/* Publish the boot partition into the kernel environment, where any guest reads
 * it with the `env_get` host call.
 *
 * kenv rather than a host call of its own: this is one string read once, by one
 * service, and a dedicated call would add an ABI surface across five languages
 * to carry it. The device manager compares the value against the LBA range each
 * published partition reports and marks the volume on the match, which is how
 * `SUBSYSTEM=="volume", ATTR{boot}=="1"` selects /boot without naming a disk.
 *
 * `<start>:<count>`, both hexadecimal without a prefix, LBAs on the whole disk.
 * Nothing is published when the bootloader found no MEDIA/HARDDRIVE node -- a
 * network boot, or a whole disk with no table -- and the absent variable is what
 * tells a consumer the question has no answer, as distinct from an answer that
 * matches nothing. */
static void kernel_publish_boot_partition(const boot_info_t* boot_info) {
    static const char hex[] = "0123456789abcdef";
    char value[40];
    uint32_t n = 0;
    int started = 0;

    if (!boot_info || (boot_info->flags & BOOT_INFO_FLAG_BOOT_PARTITION_PRESENT) == 0u) {
        return;
    }
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint8_t nibble = (uint8_t)((boot_info->boot_partition_start >> shift) & 0xFu);
        if (nibble == 0u && !started && shift != 0) {
            continue;
        }
        started = 1;
        value[n++] = hex[nibble];
    }
    value[n++] = ':';
    started = 0;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint8_t nibble = (uint8_t)((boot_info->boot_partition_size >> shift) & 0xFu);
        if (nibble == 0u && !started && shift != 0) {
            continue;
        }
        started = 1;
        value[n++] = hex[nibble];
    }
    value[n] = '\0';
    if (kenv_set("boot.partition", value) != WASMOS_OK) {
        klog_write("[kernel] boot.partition not published; /boot falls back to a device rule\n");
        return;
    }
    klog_printf("[kernel] boot.partition %s\n", value);
}

/* Publishes the boot command line (\kernel.cmdline on the ESP) into kenv and acts on
 * the options the kernel itself consumes.  Runs first thing in kmain, so an option
 * such as the kernel-log port covers nearly the whole boot.
 *
 *   log.serial=com2   transmit the kernel log on COM2 as well (serial_log_port_enable);
 *                     COM1 is unchanged.  A port with no UART behind it is reported
 *                     and ignored.
 *   linmem.slots=N    hand out at most N linear-memory slots (linmem_slot_set_limit),
 *                     so a test can run the pool out.  A value that is not a decimal
 *                     number is reported and ignored.
 *   debug.kpanic_stop_test=1
 *                     panic on purpose once the CPUs are up, with CPU 1 spinning
 *                     interrupts-masked (kernel_boot_kpanic_stop_test). */
static void kernel_apply_log_serial(void);
static void kernel_apply_linmem_slots(void);

static void kernel_apply_cmdline(const boot_info_t* boot_info) {
    if ((boot_info->flags & BOOT_INFO_FLAG_CMDLINE_PRESENT) == 0u) {
        return;
    }
    uint32_t published = kenv_load_cmdline(boot_info->cmdline);
    klog_printf("[kernel] cmdline: %s (%u option(s))\n", boot_info->cmdline, (unsigned)published);
    kernel_apply_log_serial();
    kernel_apply_linmem_slots();
}

static void kernel_apply_linmem_slots(void) {
    char value[16];
    uint32_t written = 0;
    if (kenv_get("linmem.slots", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    uint32_t limit = 0;
    uint32_t i = 0;
    for (; value[i] >= '0' && value[i] <= '9' && limit < 1000u; ++i) {
        limit = limit * 10u + (uint32_t)(value[i] - '0');
    }
    if (i == 0 || value[i] != '\0') {
        klog_printf("[kernel] linmem.slots=%s: not a decimal slot count, ignored\n", value);
        return;
    }
    klog_printf("[kernel] linmem.slots: at most %u linear-memory slot(s)\n",
                (unsigned)linmem_slot_set_limit(limit));
}

static void kernel_apply_log_serial(void) {
    char port[16];
    uint32_t written = 0;
    if (kenv_get("log.serial", port, sizeof(port), &written) != WASMOS_OK) {
        return;
    }
    if (strcmp(port, "com2") != 0) {
        klog_printf("[kernel] log.serial=%s: unsupported port, only com2 is\n", port);
        return;
    }
    if (serial_log_port_enable() != 0) {
        klog_write("[kernel] log.serial=com2: no UART answers, kernel log stays on COM1 only\n");
        return;
    }
    klog_write("[kernel] log.serial=com2: kernel log also on COM2\n");
}

#if WASMOS_BOOT_SELFTESTS
static const uint8_t g_preempt_test_enabled = 0;
#endif
#ifndef WASMOS_RING3_SMOKE_DEFAULT
#define WASMOS_RING3_SMOKE_DEFAULT 0
#endif
#ifndef WASMOS_RING3_THREAD_LIFECYCLE_SMOKE_DEFAULT
#define WASMOS_RING3_THREAD_LIFECYCLE_SMOKE_DEFAULT 0
#endif
/* Keep adversarial smoke probes opt-in for dedicated ring3 test targets; they
 * add noise to normal boot/CLI workflows and are not required for baseline
 * ring3 policy mode. */
static const uint8_t g_ring3_smoke_enabled = WASMOS_RING3_SMOKE_DEFAULT;
static const uint8_t g_ring3_thread_lifecycle_smoke_enabled =
    WASMOS_RING3_THREAD_LIFECYCLE_SMOKE_DEFAULT;

/* Whether the adversarial ring-3 smoke probes run during boot.  Fixed at compile
 * time by WASMOS_RING3_SMOKE_DEFAULT (0 unless a ring3 test target overrides it),
 * so this is a build-configuration read, not runtime state. */
uint8_t kernel_ring3_smoke_enabled(void) {
    return g_ring3_smoke_enabled;
}

static const uint8_t g_ring3_fault_churn_rounds = 6;

static init_state_t g_init_state;

/* The process manager's granter for a package's manifest capabilities.
 * ipc.basic is everyone's; every other capability passes the image policy
 * (capability_manifest_grant_check) first, and a refusal is logged with the
 * package, the capability and the reason, since the spawn itself reports only
 * that the start failed. */
static int wasmos_capability_grant(uint32_t owner_context_id, const uint8_t* name,
                                   uint32_t name_len, uint32_t flags,
                                   const wasmos_app_grant_ctx_t* ctx) {
    if (str_eq_bytes(name, name_len, "ipc.basic")) {
        return 0;
    }
    capability_kind_t kind;
    if (!ctx || capability_kind_from_name(name, name_len, &kind) != 0) {
        return -1;
    }
    int check = capability_manifest_grant_check(kind, ctx->image_trust, ctx->requester_cap_mask);
    if (check != CAPABILITY_GRANT_OK) {
        char cap[32] = "?";
        char image[64] = "?";
        (void)str_copy_bytes(cap, sizeof(cap), name, name_len);
        (void)str_copy_bytes(image, sizeof(image), ctx->image_name, ctx->image_name_len);
        klog_printf("[pm] refused %s to %s: %s\n",
                    cap,
                    image,
                    check == CAPABILITY_GRANT_UNSIGNED
                        ? "the image is not signed with this build's key"
                    : check == CAPABILITY_GRANT_SYSTEM_ONLY
                        ? "only the system key grants it, and the image is a publisher's"
                        : "the requester holds neither it nor spawn.grant");
        return -1;
    }
    return capability_grant_name(owner_context_id, name, name_len, flags) == 0 ? 0 : -1;
}

static process_run_result_t idle_entry(process_t* process, void* arg) {
    for (;;) {
        /* Unmask interrupts and wait ATOMICALLY (arch_wait_for_interrupt).
         * A wait with interrupts left as found is a liveness bug — if this
         * thread is ever entered with interrupts masked (e.g. flags restored by
         * the context switch, or entry from an IRQ path), the CPU halts forever:
         * maskable interrupts, including the periodic timer that drives the
         * scheduler and all timed waits, never wake it, so the whole
         * (single-CPU) system wedges once it goes fully idle. The atomic
         * unmask-and-wait guarantees interrupts are on at the wait and closes
         * the classic set-idle/became-runnable lost-wakeup race. */
        arch_wait_for_interrupt();
        /* Yield after each wait so the scheduler can run on this CPU again
         * and pick up any threads that became ready during the halt. */
        process_yield(PROCESS_RUN_YIELDED);
    }
}

/* The kernel's C entry point, reached from the architecture start-up stub once a
 * stack exists and BSS is cleared.  Never returns: it ends inside the scheduler
 * loop, or in kpanic.
 *
 * boot_info is the bootloader's structure, initially living in firmware-owned
 * memory reachable only through the identity map.  It is validated by version
 * and size and rejected with a panic if either disagrees, then copied into a
 * kernel-owned shadow (kernel_boot_build_bootinfo_shadow) as soon as the memory
 * subsystem is up.  Everything after that point uses the shadow, because the
 * original becomes unreachable once the low identity mapping goes away.
 *
 * The ordering is load-bearing throughout, notably: framebuffer_init before
 * mm_init records the GOP aperture while it is still identity-mapped;
 * serial_enable_high_alias(1) only after framebuffer_map_high and mm_init have
 * established the higher-half alias; the memory-service endpoints only after its
 * process exists; and the APs are started last, since each installs its own idle
 * thread and the BSP must not do it for them.
 *
 * Any failure in the bring-up chain panics rather than degrading — there is no
 * caller left to report to. */
/* The xfer_buffer revoke hook: CPU windows that lost their authority are
 * detached wherever they live -- in WASM guests and in native services. */
static void kernel_xfer_windows_revoked(uint32_t buffer_id) {
    wasm_xfer_windows_revoked(buffer_id);
    native_driver_xfer_windows_revoked(buffer_id);
}

void kmain(boot_info_t* boot_info) {
    uint32_t mem_service_pid = 0;
    process_t* mem_service_proc = 0;
    uint32_t mem_service_endpoint = IPC_ENDPOINT_NONE;
    uint32_t mem_reply_endpoint = IPC_ENDPOINT_NONE;
    uint32_t idle_pid = 0;
    uint32_t init_pid = 0;

    arch_platform_early_init(boot_info);
    serial_init();
    klog_write("[kernel] kmain\n");
    if (!boot_info || boot_info->version != BOOT_INFO_VERSION ||
        boot_info->size < sizeof(boot_info_t)) {
        klog_write("[kernel] invalid boot_info\n");
        kpanic("invalid_boot_info", 0ULL, 0ULL);
    }
    klog_printf("[kernel] boot_info version=%016llx\n[kernel] boot_info size=%016llx\n",
                (unsigned long long)boot_info->version,
                (unsigned long long)boot_info->size);
    kernel_apply_cmdline(boot_info);
    g_boot_info = boot_info;
    framebuffer_init(boot_info);
    cpu_init();

    mm_init(boot_info);
    framebuffer_map_high();
    serial_enable_high_alias(1);
    cpu_relocate_tables_high();
    capability_init();
    slab_init();
    wasm_driver_init();
    if (wasmos_app_init_subsystems() != 0) {
        klog_write("[kernel] subsystem registry init failed\n");
        kpanic("subsystem_registry_init_failed", 0ULL, 0ULL);
    }
    if (kernel_boot_build_bootinfo_shadow(boot_info, &g_boot_info_shadow) != 0) {
        klog_write("[kernel] boot_info shadow copy failed\n");
        kpanic("boot_info_shadow_copy_failed", 0ULL, 0ULL);
    }
    boot_info = &g_boot_info_shadow;
    g_boot_info = boot_info;
    efi_rtc_init(boot_info);
    ipc_init();
    process_init();
#if WASMOS_WASM_RUNTIME == 1
    warp_link_init(boot_info);
    klog_write("[kernel] warp runtime init\n");
#else
    wasm3_link_init(boot_info);
    klog_write("[kernel] wasm3 init on-demand\n");
#endif
    /* Before any process can map a transfer buffer: a release, unborrow or
     * teardown must reach the runtime that holds the guest windows. */
    xfer_buffer_set_revoke_hook(kernel_xfer_windows_revoked);
    klog_write("[kernel] boot_info shadow active\n");
    kernel_publish_boot_partition(boot_info);

    if (process_spawn_idle("idle", idle_entry, 0, &idle_pid) != 0) {
        klog_write("[kernel] idle spawn failed\n");
        kpanic("idle_process_spawn_failed", 0ULL, 0ULL);
    }

    kernel_init_state_reset(&g_init_state, boot_info);
    if (process_spawn("init", kernel_init_entry, &g_init_state, &init_pid) != 0) {
        klog_write("[kernel] init spawn failed\n");
        kpanic("init_process_spawn_failed", 0ULL, 0ULL);
    }

    klog_printf("[kernel] init pid=%016llx\n", (unsigned long long)init_pid);

    if (process_spawn_as(init_pid, "mem-service", memory_service_entry, 0, &mem_service_pid) != 0) {
        klog_write("[kernel] mem service spawn failed\n");
        kpanic("mem_service_spawn_failed", 0ULL, 0ULL);
    }

    mem_service_proc = process_get(mem_service_pid);
    if (!mem_service_proc) {
        klog_write("[kernel] mem service lookup failed\n");
        kpanic("mem_service_lookup_failed", 0ULL, 0ULL);
    }

    if (ipc_endpoint_create(mem_service_proc->context_id, &mem_service_endpoint) != IPC_OK ||
        ipc_endpoint_create(IPC_CONTEXT_KERNEL, &mem_reply_endpoint) != IPC_OK) {
        klog_write("[kernel] mem service endpoint create failed\n");
        kpanic("mem_service_endpoint_create_failed", 0ULL, 0ULL);
    }

    memory_service_register(mem_service_proc->context_id, mem_service_endpoint, mem_reply_endpoint);
    klog_write("[kernel] mem service ready\n");

    wasmos_app_set_policy_hooks(wasmos_capability_grant);

#if WASMOS_BOOT_SELFTESTS
    if (kernel_sched_selftest_run() != 0) {
        kpanic("kernel_sched_selftest_run_failed", 0ULL, 0ULL);
    }

    if (kernel_selftest_spawn_baseline(init_pid, g_preempt_test_enabled) != 0) {
        kpanic("kernel_selftest_spawn_baseline_failed", 0ULL, 0ULL);
    }

    if (kernel_threading_selftest_spawn(init_pid, g_ring3_thread_lifecycle_smoke_enabled) != 0) {
        kpanic("kernel_threading_selftest_spawn_failed", 0ULL, 0ULL);
    }
#endif

    /* Not gated with the self-tests: it is what starts the wamos-script broker. */
    if (kernel_selftest_spawn_script_broker(init_pid) != 0) {
        kpanic("kernel_selftest_spawn_script_broker_failed", 0ULL, 0ULL);
    }

    if (g_ring3_smoke_enabled) {
        if (kernel_ring3_spawn_suite(init_pid,
                                     g_ring3_thread_lifecycle_smoke_enabled,
                                     g_ring3_fault_churn_rounds) != 0) {
            kpanic("ring3_spawn_suite_failed", 0ULL, 0ULL);
        }
    }
    kernel_boot_el0_fault_test(init_pid);
    kernel_boot_run_low_slot_sweep_diagnostic();

    /* The rate is ABI: guests convert milliseconds to sched_ticks with it. */
    timer_init(WASMOS_SCHED_TICK_HZ);
    irq_late_init(boot_info);
    smp_init();
    klog_write("[kernel] interrupts on\n");
    arch_irq_enable();
    kernel_boot_leak_test();
    kernel_boot_asid_test();
    smp_cpus_up();
    kernel_boot_kpanic_stop_test();
    kernel_boot_exception_test();
    kernel_boot_tlb_shootdown_test(init_pid);

    /* Each AP installs its own per-CPU idle thread in smp_ap_c_entry BEFORE it
     * joins the scheduler loop; the BSP must not take that on after
     * smp_cpus_up(), because an already-running AP would then schedule with a
     * NULL idle and panic ("no runnable thread (idle not dispatchable)"). */

#ifdef WASMOS_SCHED_SMP_STRESS
    /* Standalone SMP scheduler stress test, compiled in only for the dedicated
     * stress build. Runs once the scheduler loop below brings the APs into full
     * cross-CPU scheduling. */
    if (kernel_sched_smp_stress_spawn(init_pid) != 0) {
        klog_write("[kernel] smp stress spawn failed\n");
    }
#endif

    klog_write("[kernel] scheduler loop\n");
    kernel_boot_run_scheduler_loop();
}
