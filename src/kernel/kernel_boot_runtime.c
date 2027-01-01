/* kernel_boot_runtime.c - Boot-time helpers that outlive early bring-up.
 *
 * Three unrelated pieces the kernel entry path needs:
 *   - kernel_boot_build_bootinfo_shadow: re-homes the firmware's boot_info and
 *     its blobs into kernel-owned memory addressed through the physmap, so
 *     nothing kernel-side depends on the low identity map.
 *   - kernel_boot_run_low_slot_sweep_diagnostic: strips and verifies the low
 *     slot of every live process root, logging (not panicking) on failure.
 *   - kernel_boot_run_scheduler_loop: the BSP's terminal scheduler loop, which
 *     panics only when not even the idle thread is dispatchable.
 *   - kernel_boot_kpanic_stop_test: the debug.kpanic_stop_test boot option,
 *     which panics with a CPU spinning where it takes no ordinary interrupt,
 *     so a test can see whether kpanic's stop reached it.
 *   - kernel_boot_diag_spin_test: the debug.diag_spin_test boot option, which
 *     spins a CPU with interrupts masked until a diagnosis dump captures it.
 *   - kernel_boot_exception_test: the debug.exception_test boot option, which
 *     raises a CPU exception in ring 0 from a known rip and rsp, so a test can
 *     check what the exception dump reports for them.
 *   - kernel_boot_protection_test: the debug.protection_test boot option, which
 *     writes to the kernel's .text or fetches from an allocated frame through
 *     a kernel alias, so a test can see the access fault.
 *   - kernel_boot_el0_fault_test: the debug.el0_fault_test boot option, which
 *     spawns EL0 probes that raise each non-abort exception class on aarch64,
 *     so a test can see each one end its process rather than the kernel.
 *   - kernel_boot_leak_test: the debug.leak_test boot option, which builds and
 *     tears down address spaces (and WARP ring-3 setups) repeatedly and logs
 *     free physical memory before and after, so a test can see a leak. */
#include "kernel_boot_runtime.h"

#include "arch/arch_cpu.h"
#include "arch/vm_layout.h"
#include "firmware_table.h"
#include "paging.h"
#include "physmap.h"
#include "physmem.h"
#include "process.h"
#include "memory.h"
#include "klog.h"
#include "kernel_ring3_probe_runtime.h"
#include "kpanic.h"
#include "serial.h"
#include "string.h"
#include "timer.h"
#include "sched.h"
#include "sched_event.h"
#include "thread.h"
#include "cpu_local.h"
#include "diag_cpus.h"
#include "kenv.h"
#include "wasmos_status.h"
#if !defined(WASMOS_ARCH_AARCH64)
#include "arch/x86_64/cpu_x86_64.h"
#endif
#ifndef WASMOS_ARCH_AARCH64
#include "warp_ring3.h"
#endif

/* debug.kpanic_stop_test: the boot CPU arms the test with a mode, CPU 1 starts
 * spinning and announces it, and the boot CPU then panics. kpanic's stop has
 * to reach a CPU that takes no ordinary interrupt for its frame to appear in
 * the dump:
 *   1  CPU 1 spins with interrupts masked, from its scheduler loop;
 *   2  CPU 1 spins inside its timer interrupt, before ending it, so the
 *      interrupt controller holds it at that interrupt's priority;
 *   3  CPU 1 masks what it can, from its scheduler loop, and once the boot CPU
 *      has entered kpanic raises a diagnosis request at it
 *      (arch_diag_test_request_during_panic): the panicking CPU must ignore the
 *      request and print its dump. */
#define KPANIC_STOP_TEST_MASKED 1u
#define KPANIC_STOP_TEST_IN_IRQ 2u
#define KPANIC_STOP_TEST_DIAG 3u

#if WASMOS_SMP
static uint32_t g_kpanic_stop_test_armed;
static uint32_t g_kpanic_stop_test_spinning;

static __attribute__((noreturn)) void kpanic_stop_test_spin(void) {
    arch_irq_disable();
    __atomic_store_n(&g_kpanic_stop_test_spinning, 1u, __ATOMIC_RELEASE);
    for (;;) {
        arch_cpu_relax();
    }
}
#endif

void kernel_boot_kpanic_stop_test_tick(void) {
#if WASMOS_SMP
    if (__atomic_load_n(&g_kpanic_stop_test_armed, __ATOMIC_RELAXED) == KPANIC_STOP_TEST_IN_IRQ &&
        cpu_local()->cpu_id == 1u) {
        kpanic_stop_test_spin();
    }
#endif
}

void kernel_boot_kpanic_stop_test(void) {
    char value[4];
    uint32_t written = 0;
    if (kenv_get("debug.kpanic_stop_test", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    uint32_t mode = 0;
    if (strcmp(value, "1") == 0) {
        mode = KPANIC_STOP_TEST_MASKED;
    } else if (strcmp(value, "2") == 0) {
        mode = KPANIC_STOP_TEST_IN_IRQ;
    } else if (strcmp(value, "3") == 0) {
        mode = KPANIC_STOP_TEST_DIAG;
    } else {
        klog_printf("[kpanic-stop-test] mode %s unknown; not run\n", value);
        return;
    }
#if WASMOS_SMP
    if (g_cpu_count < 2u || !__atomic_load_n(&g_cpus[1].started, __ATOMIC_ACQUIRE)) {
        klog_write("[kpanic-stop-test] needs a second online CPU; not run\n");
        return;
    }
    if (mode == KPANIC_STOP_TEST_DIAG && !arch_diag_test_request_possible()) {
        klog_write("[kpanic-stop-test] needs a diagnosis request that reaches a CPU with IRQs "
                   "masked (aarch64: a doorbell taken as an FIQ); not run\n");
        return;
    }
    __atomic_store_n(&g_kpanic_stop_test_armed, mode, __ATOMIC_RELEASE);
    /* CPU 1 reaches its scheduler loop within a tick; the bound only keeps a
     * CPU that never does from hanging the boot, and the panic then reports it
     * as it is. */
    for (uint64_t spin = 0; spin < 2000000000ULL; ++spin) {
        if (__atomic_load_n(&g_kpanic_stop_test_spinning, __ATOMIC_ACQUIRE)) {
            break;
        }
        arch_cpu_relax();
    }
    klog_printf("[kpanic-stop-test] cpu 1 spinning (mode %u): %u\n",
                (unsigned)mode,
                (unsigned)__atomic_load_n(&g_kpanic_stop_test_spinning, __ATOMIC_ACQUIRE));
    kpanic("kpanic stop test", 1, 0);
#else
    (void)mode;
    klog_write("[kpanic-stop-test] needs an SMP kernel; not run\n");
#endif
}

/* debug.diag_spin_test: armed by the boot CPU, run by CPU 1's idle thread once
 * CPU 1 has answered a first diagnosis round, so the spin starts after boot,
 * when a test asks for it, and lasts only until the next round: a CPU that
 * takes no interrupt also runs none of its per-CPU timers. The idle thread
 * holds no other thread's state. The spin services TLB shootdown requests
 * (arch_spin_masked_poll), as a spinlock wait does, so it holds no other CPU up
 * while it waits. */
#if WASMOS_SMP
static uint32_t g_diag_spin_test_armed;

static void diag_spin_test_spin(void) {
    __atomic_store_n(&g_diag_spin_test_armed, 0u, __ATOMIC_RELAXED);
    uint32_t before = diag_cpus_answered_round(1u);
    klog_write("[diag-spin-test] cpu 1 spinning masked\n");
    arch_irq_disable();
    while (diag_cpus_answered_round(1u) == before) {
        arch_spin_masked_poll();
        arch_cpu_relax();
    }
    /* The receiver is still printing on the console UART the vt shares; a log
     * line now would make the vt repaint over the block. */
    while (diag_cpus_round_open()) {
        arch_spin_masked_poll();
        arch_cpu_relax();
    }
    klog_printf("[diag-spin-test] cpu 1 answered round %u while masked; resuming\n",
                (unsigned)diag_cpus_answered_round(1u));
}
#endif

void kernel_boot_diag_spin_test_idle(void) {
#if WASMOS_SMP
    if (__atomic_load_n(&g_diag_spin_test_armed, __ATOMIC_RELAXED) && cpu_local()->cpu_id == 1u &&
        diag_cpus_answered_round(1u) != 0u) {
        diag_spin_test_spin();
    }
#endif
}

void kernel_boot_diag_spin_test(void) {
    char value[4];
    uint32_t written = 0;
    if (kenv_get("debug.diag_spin_test", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    if (strcmp(value, "1") != 0) {
        klog_printf("[diag-spin-test] mode %s unknown; not run\n", value);
        return;
    }
#if WASMOS_SMP
    if (g_cpu_count < 2u || !__atomic_load_n(&g_cpus[1].started, __ATOMIC_ACQUIRE)) {
        klog_write("[diag-spin-test] needs a second online CPU; not run\n");
        return;
    }
    __atomic_store_n(&g_diag_spin_test_armed, 1u, __ATOMIC_RELEASE);
#else
    klog_write("[diag-spin-test] needs an SMP kernel; not run\n");
#endif
}

/* The longest debug.exception_test value accepted, in digits. */
#define EXCEPTION_TEST_VALUE_DIGITS 3u

void kernel_boot_exception_test(void) {
    /* One byte more than the longest value accepted, plus the NUL: kenv_get
     * truncates a value to fit and still succeeds, so a value that fills the
     * buffer is one too long, and is refused rather than read cut short. */
    char value[EXCEPTION_TEST_VALUE_DIGITS + 2u];
    uint32_t written = 0;
    if (kenv_get("debug.exception_test", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    uint32_t vector = 0;
    if (value[0] == '\0') {
        klog_write("[exception-test] no vector given; not run\n");
        return;
    }
    if (written > EXCEPTION_TEST_VALUE_DIGITS) {
        klog_printf("[exception-test] vector %s... too long; not run\n", value);
        return;
    }
    for (const char* c = value; *c; ++c) {
        if (*c < '0' || *c > '9') {
            klog_printf("[exception-test] vector %s unknown; not run\n", value);
            return;
        }
        vector = vector * 10u + (uint32_t)(*c - '0');
    }
#if defined(WASMOS_ARCH_AARCH64)
    aarch64_exception_test_raise(vector);
#else
    x86_exception_test_raise(vector);
#endif
}

extern uint8_t __kernel_end[];

/* debug.protection_test image-exec: how far above the kernel image its frame
 * may lie. The bound keeps the frame near the image, where a mapping at
 * KERNEL_HIGHER_HALF_BASE broader than the image would most likely reach. */
#define PROTECTION_TEST_IMAGE_REACH (256ULL * 1024ULL * 1024ULL)

/* debug.protection_test: a return instruction, the one instruction the
 * exec probes place in a frame and call. */
#if defined(WASMOS_ARCH_AARCH64)
static const uint8_t k_protection_test_ret[] = {0xc0, 0x03, 0x5f, 0xd6}; /* ret */
#else
static const uint8_t k_protection_test_ret[] = {0xc3}; /* ret */
#endif

/* Writes the return instruction into the frame `frame` through the physmap,
 * makes it visible to instruction fetch, logs `kind` and `target`, and calls
 * `target`, a kernel alias of the frame. Returns only when the fetch did not
 * fault. */
static void protection_test_call_frame(const char* kind, uint64_t frame, uint64_t target) {
    uint8_t* bytes = (uint8_t*)phys_to_virt(frame);
    memcpy(bytes, k_protection_test_ret, sizeof(k_protection_test_ret));
    paging_sync_instruction_cache(bytes, sizeof(k_protection_test_ret));
    serial_printf("[protection-test] %s addr=%016llx\n", kind, (unsigned long long)target);
    ((void (*)(void))(uintptr_t)target)();
}

void kernel_boot_protection_test(void) {
    /* The longest kind plus one byte, so a longer value never truncates
     * (kenv_get) into a kind it merely starts with. */
    char value[sizeof("physmap-exec") + 1u];
    uint32_t written = 0;
    if (kenv_get("debug.protection_test", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    if (strcmp(value, "text-write") == 0) {
        /* The first byte of this function, rewritten with its own value: a
         * store the image mapping must refuse, harmless where it does not. */
        volatile uint8_t* target = (volatile uint8_t*)(uintptr_t)&kernel_boot_protection_test;
        serial_printf("[protection-test] text-write addr=%016llx\n",
                      (unsigned long long)(uintptr_t)target);
        *target = *target;
    } else if (strcmp(value, "physmap-exec") == 0 || strcmp(value, "image-exec") == 0) {
        /* An ordinary allocated frame, reached through the physmap, which is
         * never executable. image-exec takes a frame from just above the
         * kernel image and calls its alias at KERNEL_HIGHER_HALF_BASE + phys,
         * where only the image is mapped. */
        int image = strcmp(value, "image-exec") == 0;
        uint64_t image_end =
            (kernel_virt_to_phys(addr_cast(uint64_t, __kernel_end)) + 0xFFFULL) & ~0xFFFULL;
        uint64_t frame =
            image ? pfa_alloc_pages_between(1, image_end, image_end + PROTECTION_TEST_IMAGE_REACH)
                  : pfa_alloc_pages(1);
        if (frame == 0) {
            klog_printf("[protection-test] %s: no frame; not run\n", value);
            return;
        }
        protection_test_call_frame(value,
                                   frame,
                                   image ? KERNEL_HIGHER_HALF_BASE + frame
                                         : (uint64_t)(uintptr_t)phys_to_virt(frame));
        pfa_free_pages(frame, 1);
    } else {
        klog_printf("[protection-test] value %s unknown; not run\n", value);
        return;
    }
    serial_printf("[protection-test] %s did not fault\n", value);
}

void kernel_boot_el0_fault_test(uint32_t init_pid) {
    static const char* const classes[] = {"udf", "brk", "pc"};
    char value[8];
    uint32_t written = 0;
    if (kenv_get("debug.el0_fault_test", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    if (strcmp(value, "all") != 0) {
        klog_printf("[el0-fault-test] value %s unknown; not run\n", value);
        return;
    }
#if defined(WASMOS_ARCH_AARCH64)
    for (uint32_t i = 0; i < sizeof(classes) / sizeof(classes[0]); ++i) {
        uint32_t pid = 0;
        if (kernel_ring3_spawn_el0_fault_probe(init_pid, classes[i], &pid) != 0) {
            klog_printf("[el0-fault-test] %s spawn failed\n", classes[i]);
            continue;
        }
        /* Nothing waits for a probe's exit status: the test reads the
         * terminate line. Auto-reap frees the slot as soon as it faults. */
        (void)process_set_auto_reap(pid, 1);
        klog_printf("[el0-fault-test] %s pid=%u\n", classes[i], (unsigned)pid);
    }
#else
    (void)init_pid;
    (void)classes;
    klog_write("[el0-fault-test] needs aarch64; not run\n");
#endif
}

/* debug.leak_test: each cycle builds one object and releases it, so free physical
 * memory must come back to the same byte count however many cycles run.  One
 * cycle runs first, unmeasured, so any one-time growth it triggers is not counted
 * against the rest. */
#define LEAK_TEST_CYCLES 16u

/* An address space with a private copy of the low slot, as every process root
 * starts; `strip` also removes the slot again first, as process roots then do. */
static int leak_test_address_space(int strip) {
    uint64_t root = 0;
    if (paging_create_address_space(&root) != 0) {
        return -1;
    }
    if (paging_clone_low_slot_in_root(root) != 0) {
        paging_destroy_address_space(root);
        return -1;
    }
    if (strip) {
        (void)paging_strip_low_slot_in_root(root);
    }
    paging_destroy_address_space(root);
    return 0;
}

static int leak_test_cloned(void) {
    return leak_test_address_space(0);
}

static int leak_test_stripped(void) {
    return leak_test_address_space(1);
}

#ifndef WASMOS_ARCH_AARCH64
static int leak_test_warp_r3(void) {
    uint64_t root = 0;
    uint64_t stack = 0;
    if (warp_r3_setup(&root, &stack) != 0) {
        return -1;
    }
    warp_r3_teardown(root, stack);
    return 0;
}
#endif

static void leak_test_run(const char* what, int (*cycle)(void)) {
    if (cycle() != 0) {
        klog_printf("[leak-test] %s: setup failed\n", what);
        return;
    }
    uint64_t before = pfa_free_bytes();
    for (uint32_t i = 0; i < LEAK_TEST_CYCLES; ++i) {
        if (cycle() != 0) {
            klog_printf("[leak-test] %s: setup failed\n", what);
            return;
        }
    }
    uint64_t after = pfa_free_bytes();
    klog_printf("[leak-test] %s: cycles=%u before=%llu after=%llu\n",
                what,
                (unsigned)LEAK_TEST_CYCLES,
                (unsigned long long)before,
                (unsigned long long)after);
}

void kernel_boot_leak_test(void) {
    char value[4];
    uint32_t written = 0;
    if (kenv_get("debug.leak_test", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    leak_test_run("address space with a cloned low slot", leak_test_cloned);
    leak_test_run("address space with the low slot stripped", leak_test_stripped);
#ifndef WASMOS_ARCH_AARCH64
    leak_test_run("warp ring-3 setup", leak_test_warp_r3);
#else
    klog_write("[leak-test] warp ring-3 setup: needs an x86_64 WARP kernel; not run\n");
#endif
    klog_write("[leak-test] done\n");
}

/* Zeroed frames for `size_bytes`, as their physmap pointer, or 0. */
static void* boot_shadow_alloc(uint64_t size_bytes) {
    const uint64_t page_size = 0x1000ULL;
    if (size_bytes == 0) {
        return 0;
    }
    uint64_t pages = (size_bytes + page_size - 1ULL) / page_size;
    if (pages == 0) {
        return 0;
    }
    uint64_t phys = pfa_alloc_pages(pages);
    if (!phys) {
        return 0;
    }
    void* buf = phys_to_virt(phys);
    memset(buf, 0, (size_t)(pages * page_size));
    return buf;
}

/* The physmap pointer of a loader pointer, which is a physical address: the
 * loader runs on the firmware's identity map. 0 stays 0. */
static const void* boot_loader_ptr(const void* loader_ptr) {
    return loader_ptr ? phys_to_virt((uint64_t)(uintptr_t)loader_ptr) : 0;
}

/* The longest RSDP the kernel copies: one page. The revision-2 RSDP is 36
 * bytes (ACPI 6.5, 5.2.5.3) and its 32-bit length field is firmware-supplied,
 * so the kernel bounds it rather than trust the loader's copy of it. */
#define BOOT_RSDP_MAX_BYTES 4096u

/* Copies `size_bytes` at the loader pointer `src_ptr` into fresh frames and
 * stores their physmap pointer in *dst_ptr (0 for an absent or empty blob).
 * The source is read through firmware_map: the RSDP lies in firmware memory
 * that need not be in the physmap. */
static int boot_shadow_copy_blob(void** dst_ptr, const void* src_ptr, uint64_t size_bytes) {
    if (!dst_ptr) {
        return -1;
    }
    *dst_ptr = 0;
    if (!src_ptr || size_bytes == 0) {
        return 0;
    }
    const void* src = firmware_map((uint64_t)(uintptr_t)src_ptr, size_bytes);
    void* dst = src ? boot_shadow_alloc(size_bytes) : 0;
    if (!dst) {
        return -1;
    }
    memcpy(dst, src, (size_t)size_bytes);
    *dst_ptr = dst;
    return 0;
}

/* Builds a kernel-owned copy of boot_info in *dst, with each referenced blob
 * (RSDP, boot config, initfs modules) re-homed into freshly allocated frames and
 * every pointer in *dst rewritten to a physmap pointer: the blob's copy, or for
 * the initfs and the memory map, the loader's own pages, which stay reserved.
 *
 * src is the loader's pointer, a physical address, like every pointer inside
 * it; the structure and the blobs are read through the physmap, wherever the
 * firmware placed them, so this runs after paging_init.  src is borrowed and
 * can be discarded afterwards; dst must outlive the kernel, since nothing
 * copies it again.
 *
 * Returns 0 on success and -1 for a NULL argument or when any blob's frames
 * cannot be allocated.  A partial failure leaves *dst half-rewritten and the
 * frames already taken are not released, so a -1 is not recoverable and the
 * caller panics. */
/* Written once, by kernel_boot_build_bootinfo_shadow on the boot CPU before any other
 * CPU or process runs; read-only afterwards. */
static uint64_t g_boot_rsdp_phys;

uint64_t kernel_boot_rsdp_phys(void) {
    return g_boot_rsdp_phys;
}

int kernel_boot_build_bootinfo_shadow(const boot_info_t* loader_src, boot_info_t* dst) {
    if (!loader_src || !dst) {
        return -1;
    }
    const boot_info_t* src = (const boot_info_t*)boot_loader_ptr(loader_src);
    memcpy(dst, src, sizeof(*dst));
    dst->memory_map = (void*)boot_loader_ptr(src->memory_map);
    /* The loader hands the RSDP over by its firmware address, which the low identity
     * map makes a physical one. */
    const void* rsdp = src->rsdp;
    uint32_t rsdp_length = src->rsdp_length;
    if (rsdp_length > BOOT_RSDP_MAX_BYTES) {
        /* An RSDP longer than BOOT_RSDP_MAX_BYTES is treated as absent: the
         * boot continues without ACPI. */
        rsdp = 0;
        rsdp_length = 0;
        dst->rsdp_length = 0;
    }
    g_boot_rsdp_phys = rsdp && rsdp_length ? (uint64_t)(uintptr_t)rsdp : 0;
    if (boot_shadow_copy_blob(&dst->rsdp, rsdp, (uint64_t)rsdp_length) != 0) {
        return -1;
    }
    if (boot_shadow_copy_blob(
            &dst->boot_config, src->boot_config, (uint64_t)src->boot_config_size) != 0) {
        return -1;
    }
    /* The initfs stays in the loader's pages, which are RAM and so in the
     * physmap: a pointer fixup is enough, no data copy. */
    if ((src->flags & BOOT_INFO_FLAG_INITFS_PRESENT) && src->initfs && src->initfs_size > 0) {
        dst->initfs = (void*)boot_loader_ptr(src->initfs);
    }
    if (!(src->flags & BOOT_INFO_FLAG_MODULES_PRESENT) || !src->modules || src->module_count == 0 ||
        src->module_entry_size < sizeof(boot_module_t)) {
        return 0;
    }

    uint64_t table_size = (uint64_t)src->module_count * (uint64_t)src->module_entry_size;
    if (table_size == 0 || table_size > 0xFFFFFFFFULL) {
        return -1;
    }

    uint8_t* table = (uint8_t*)boot_shadow_alloc(table_size);
    if (!table) {
        return -1;
    }
    memcpy(table, boot_loader_ptr(src->modules), (size_t)table_size);
    dst->modules = table;

    for (uint32_t i = 0; i < src->module_count; ++i) {
        boot_module_t* mod =
            (boot_module_t*)(table + (uint64_t)i * (uint64_t)src->module_entry_size);
        if (!mod || mod->base == 0 || mod->size == 0) {
            continue;
        }
        if (mod->size > 0xFFFFFFFFULL) {
            return -1;
        }
        void* shadow_blob_high = 0;
        const void* blob_src = ptr_cast(void, mod->base);
        if (boot_shadow_copy_blob(&shadow_blob_high, blob_src, mod->size) != 0) {
            return -1;
        }
        mod->base = addr_cast(uint64_t, shadow_blob_high);
    }
    return 0;
}

/* Strips the low identity slot from every live, non-idle process root and
 * verifies the result, as a one-shot boot-time check that no process is left
 * with a mapping into low memory.
 *
 * It MUTATES the roots it visits — this is not a read-only diagnostic — but
 * reports only through klog and returns nothing, so a caller cannot tell success
 * from failure.  The sweep stops at the first failure rather than continuing, so
 * processes after it keep their low slot.  Idle processes and context 0 are
 * skipped by design; the kernel root keeps its low slot. */
void kernel_boot_run_low_slot_sweep_diagnostic(void) {
    uint32_t active = process_count_active();
    uint32_t pid = 0;
    uint32_t parent_pid = 0;
    const char* name = 0;
    uint8_t failed = 0;

    klog_write("[diag] low-slot sweep start\n");
    for (uint32_t i = 0; i < active; ++i) {
        if (process_info_at_ex(i, &pid, &parent_pid, &name) != 0) {
            continue;
        }
        process_t* proc = process_get(pid);
        if (!proc || proc->is_idle || proc->context_id == 0) {
            continue;
        }
        uint64_t root = mm_context_root_table(proc->context_id);
        if (root == 0) {
            continue;
        }
        if (paging_strip_low_slot_in_root(root) != 0) {
            klog_printf("[diag] low-slot sweep fail: strip pid=%u name=%s ctx=%u root=%016llx\n",
                        pid,
                        name ? name : "(null)",
                        proc->context_id,
                        (unsigned long long)root);
            failed = 1;
            break;
        }
        if (paging_verify_user_root_no_low_slot(root, 1) != 0) {
            klog_printf("[diag] low-slot sweep fail: verify pid=%u name=%s ctx=%u root=%016llx\n",
                        pid,
                        name ? name : "(null)",
                        proc->context_id,
                        (unsigned long long)root);
            failed = 1;
            break;
        }
    }
    if (!failed) {
        klog_write("[diag] low-slot sweep ok\n");
    }
}

/* The BSP's terminal loop: it never returns, and the only exit is the panic
 * below.
 *
 * Each iteration masks interrupts, dispatches one thread, then services the
 * reschedule flag and the timer.  It does NOT idle: a CPU with nothing to run
 * dispatches the idle thread, which is what executes sti;hlt, so the loop itself
 * spins only between dispatches.
 *
 * Transient scheduler results — including SCHED_R_STALE, a thread reaped from
 * under the picker — simply re-loop.  SCHED_R_PICK, SCHED_R_CTX and SCHED_R_ROOT
 * mean the invariant "idle is always dispatchable" has been
 * broken, and panic. */
void kernel_boot_run_scheduler_loop(void) {
    for (;;) {
        arch_irq_disable();
#if WASMOS_SMP
        if (__atomic_load_n(&g_kpanic_stop_test_armed, __ATOMIC_RELAXED) ==
                KPANIC_STOP_TEST_MASKED &&
            cpu_local()->cpu_id == 1u) {
            kpanic_stop_test_spin();
        }
        if (__atomic_load_n(&g_kpanic_stop_test_armed, __ATOMIC_RELAXED) == KPANIC_STOP_TEST_DIAG &&
            cpu_local()->cpu_id == 1u) {
            arch_diag_test_request_during_panic(&g_kpanic_stop_test_spinning);
        }
#endif
        int rc = process_schedule_once();
        /* SCHED_OK, or a thread that just blocked/exited/zombied/raced
         * (including SCHED_R_STALE, a thread reaped out from under the picker),
         * re-loops immediately — the idle thread does the actual (sti;hlt)
         * idling.  SCHED_R_PICK means "not even idle was dispatchable", a real
         * invariant violation, which is what the panic below reports. */
        if (rc == SCHED_R_PICK || rc == SCHED_R_CTX || rc == SCHED_R_ROOT)
            kpanic("scheduler: no runnable thread (idle not dispatchable)", (uint64_t)rc, 0);
        if (process_should_resched())
            process_clear_resched();
        timer_poll();
        /* Enqueue anything a wake could not link because the thread was still
         * executing.  Here rather than in the picker, which runs under the
         * queue lock this would take, and here rather than only at dispatch,
         * because the ordering it exists to cover is a claim published just
         * after the dispatching CPU looked for one.  One load when nothing is
         * owed. */
        sched_sweep_owed_enqueues();
        /* Deferred klog doorbell: the logging path only raises a flag, because it
         * can run under the serial lock, in interrupt context and during a panic.
         * This is the first point after a dispatch where sending IPC is safe. */
        klog_poll();
        kmsg_poll();
    }
}

/* debug.tlb_shootdown_test: a reader process pinned to each started CPU other
 * than CPU 0 caches a translation of a kernel-half test page while the page maps
 * frame A; the coordinator, on CPU 0, then remaps the page to frame B with
 * paging_unmap_4k and paging_map_4k -- whose contract is that the old
 * translation is gone from every CPU -- and lets the readers read it once more.
 * A reader that still sees A used a translation the unmap left behind.
 *
 * The page is the last one of the device-window span, which device_window_map
 * fills from the bottom and never reaches in a test boot.
 *
 * Every wait blocks on g_tlb_test.event except one: between its two reads a
 * reader spins with preemption disabled. Blocking or being preempted there
 * would switch its CPU to another thread and root, and the root switch drops
 * the very translation under test, so the second read would pass whatever the
 * unmap did. That window lasts from the reader's first read to the
 * coordinator's remap, which follows as soon as every reader has read. */
#define TLB_TEST_VA (KERNEL_MMIO_DEVICE_VA + KERNEL_MMIO_DEVICE_BYTES - 0x1000ULL)
#define TLB_TEST_MARK_A 0x7A7A00A1u
#define TLB_TEST_MARK_B 0x7A7A00B2u
#define TLB_TEST_TIMEOUT_MS 10000u

enum {
    TLB_TEST_PHASE_SETUP = 0,
    TLB_TEST_PHASE_A = 1,
    TLB_TEST_PHASE_B = 2,
    TLB_TEST_PHASE_ABORT = 3,
};

/* phase, warmed and finished change under event.lock, and every change wakes
 * all waiters, so a wait that re-tests them under the lock misses none. */
typedef struct {
    sched_event_t event;
    uint32_t readers;
    uint32_t phase;
    uint32_t warmed;
    uint32_t finished;
    uint32_t seen[WASMOS_MAX_CPUS];
    uint32_t cpu_mismatch[WASMOS_MAX_CPUS];
    uint64_t phys_a;
    uint64_t phys_b;
} tlb_test_state_t;

static tlb_test_state_t g_tlb_test;

static uint32_t tlb_test_read(void) {
    return *(volatile uint32_t*)(uintptr_t)TLB_TEST_VA;
}

/* Add one to *counter, or set the phase to `phase` when counter is NULL, and
 * wake every waiter. */
static void tlb_test_publish(uint32_t* counter, uint32_t phase) {
    ksync_spinlock_lock(&g_tlb_test.event.lock);
    if (counter) {
        __atomic_fetch_add(counter, 1u, __ATOMIC_ACQ_REL);
    } else {
        __atomic_store_n(&g_tlb_test.phase, phase, __ATOMIC_RELEASE);
    }
    (void)sched_event_wake_all(&g_tlb_test.event, 0, SCHED_PEND_OK);
    ksync_spinlock_unlock(&g_tlb_test.event.lock);
}

/* Block until *value >= want (or, with at_least 0, the phase is `want` or
 * ABORT), or TLB_TEST_TIMEOUT_MS pass. Returns 0 when the condition holds. */
static int tlb_test_wait(const uint32_t* value, uint32_t want, uint8_t at_least) {
    uint64_t deadline = timer_ticks() + timer_ms_to_ticks(TLB_TEST_TIMEOUT_MS);
    for (;;) {
        ksync_spinlock_lock(&g_tlb_test.event.lock);
        uint32_t v = __atomic_load_n(value, __ATOMIC_ACQUIRE);
        if (at_least ? v >= want : (v == want || v == TLB_TEST_PHASE_ABORT)) {
            ksync_spinlock_unlock(&g_tlb_test.event.lock);
            return 0;
        }
        if (timer_ticks() >= deadline) {
            ksync_spinlock_unlock(&g_tlb_test.event.lock);
            return -1;
        }
        /* Releases the lock; re-tested above whatever woke it. */
        sched_event_wait(&g_tlb_test.event, TLB_TEST_TIMEOUT_MS);
    }
}

/* arg is the CPU the reader is pinned to. */
static process_run_result_t tlb_test_reader_entry(process_t* process, void* arg) {
    uint32_t cpu = (uint32_t)(uintptr_t)arg;
    if (tlb_test_wait(&g_tlb_test.phase, TLB_TEST_PHASE_A, 0) != 0 ||
        __atomic_load_n(&g_tlb_test.phase, __ATOMIC_ACQUIRE) != TLB_TEST_PHASE_A) {
        goto out;
    }
    /* The one spin: see the comment above TLB_TEST_VA. Preemption goes off
     * before the read that caches the translation and stays off until the
     * second read, so no root switch can fall between them. Reading on while
     * CPU 0 remaps would fault between its unmap and map, so the spin reads
     * only the phase. */
    preempt_disable();
    if (tlb_test_read() != TLB_TEST_MARK_A) {
        preempt_enable();
        goto out;
    }
    tlb_test_publish(&g_tlb_test.warmed, 0);
    for (;;) {
        uint32_t phase = __atomic_load_n(&g_tlb_test.phase, __ATOMIC_ACQUIRE);
        if (phase == TLB_TEST_PHASE_ABORT) {
            preempt_enable();
            goto out;
        }
        if (phase == TLB_TEST_PHASE_B) {
            break;
        }
        arch_cpu_relax();
    }
    g_tlb_test.seen[cpu] = tlb_test_read();
    g_tlb_test.cpu_mismatch[cpu] = cpu_local()->cpu_id != cpu ? 1u : 0u;
    preempt_enable();
    tlb_test_publish(&g_tlb_test.finished, 0);
out:
    process_set_exit_status(process, 0);
    return PROCESS_RUN_EXITED;
}

static void tlb_test_free_frames(void) {
    if (g_tlb_test.phys_a != 0u) {
        pfa_free_pages(g_tlb_test.phys_a, 1);
        g_tlb_test.phys_a = 0;
    }
    if (g_tlb_test.phys_b != 0u) {
        pfa_free_pages(g_tlb_test.phys_b, 1);
        g_tlb_test.phys_b = 0;
    }
}

static void tlb_test_abort(const char* why) {
    tlb_test_publish(0, TLB_TEST_PHASE_ABORT);
    klog_printf("[tlb-test] aborted: %s\n", why);
}

static process_run_result_t tlb_test_coordinator_entry(process_t* process, void* arg) {
    (void)arg;
    tlb_test_state_t* s = &g_tlb_test;
    const uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    if (paging_map_4k(TLB_TEST_VA, s->phys_a, flags) != 0) {
        tlb_test_abort("map A");
        goto done;
    }
    paging_invalidate(TLB_TEST_VA);
    tlb_test_publish(0, TLB_TEST_PHASE_A);
    if (tlb_test_wait(&s->warmed, s->readers, 1) != 0) {
        tlb_test_abort("readers never saw A");
        goto done;
    }
    if (paging_unmap_4k(TLB_TEST_VA) != 0 || paging_map_4k(TLB_TEST_VA, s->phys_b, flags) != 0) {
        tlb_test_abort("remap B");
        goto done;
    }
    tlb_test_publish(0, TLB_TEST_PHASE_B);
    if (tlb_test_wait(&s->finished, s->readers, 1) != 0) {
        tlb_test_abort("readers never read B");
        goto done;
    }
    uint32_t stale = 0;
    for (uint32_t cpu = 0; cpu < WASMOS_MAX_CPUS; ++cpu) {
        if (s->seen[cpu] == 0u) {
            continue;
        }
        const char* what = s->seen[cpu] == TLB_TEST_MARK_B   ? "new"
                           : s->seen[cpu] == TLB_TEST_MARK_A ? "stale"
                                                             : "other";
        if (s->seen[cpu] != TLB_TEST_MARK_B) {
            stale++;
        }
        klog_printf("[tlb-test] cpu=%u read=%08x %s%s\n",
                    (unsigned)cpu,
                    (unsigned)s->seen[cpu],
                    what,
                    s->cpu_mismatch[cpu] ? " (migrated)" : "");
    }
    klog_printf("[tlb-test] done readers=%u stale=%u\n", (unsigned)s->readers, (unsigned)stale);
done:
    /* Every reader has finished or seen the abort, and the unmap drops the page
     * from every CPU, so no translation reaches either frame any more. */
    (void)paging_unmap_4k(TLB_TEST_VA);
    tlb_test_free_frames();
    process_set_exit_status(process, 0);
    return PROCESS_RUN_EXITED;
}

void kernel_boot_tlb_shootdown_test(uint32_t init_pid) {
    char value[4];
    uint32_t written = 0;
    if (kenv_get("debug.tlb_shootdown_test", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
    tlb_test_state_t* s = &g_tlb_test;
    sched_event_init(&s->event, SCHED_EVENT_TYPE_PROCESS);
    s->phys_a = pfa_alloc_pages(1);
    s->phys_b = pfa_alloc_pages(1);
    if (s->phys_a == 0u || s->phys_b == 0u) {
        tlb_test_free_frames();
        klog_write("[tlb-test] no frames; not run\n");
        return;
    }
    *(volatile uint32_t*)phys_to_virt(s->phys_a) = TLB_TEST_MARK_A;
    *(volatile uint32_t*)phys_to_virt(s->phys_b) = TLB_TEST_MARK_B;

    /* CPU 0 runs the coordinator; every other started CPU gets a reader. */
    for (uint32_t cpu = 1; cpu < g_cpu_count && cpu < WASMOS_MAX_CPUS; ++cpu) {
        if (!__atomic_load_n(&g_cpus[cpu].started, __ATOMIC_ACQUIRE)) {
            continue;
        }
        uint32_t pid = 0;
        if (process_spawn_as_parked(
                init_pid, "tlb-reader", tlb_test_reader_entry, (void*)(uintptr_t)cpu, &pid) != 0) {
            klog_printf("[tlb-test] reader spawn failed cpu=%u\n", (unsigned)cpu);
            continue;
        }
        process_t* p = process_get(pid);
        thread_t* t = p ? thread_get(p->main_tid) : 0;
        if (t) {
            t->cpu_affinity = 1u << cpu;
        }
        (void)process_set_auto_reap(pid, 1);
        s->readers++;
        (void)process_unpark_pid(pid);
    }
    if (s->readers == 0u) {
        tlb_test_free_frames();
        klog_write("[tlb-test] needs a second CPU; not run\n");
        return;
    }
    uint32_t pid = 0;
    if (process_spawn_as_parked(init_pid, "tlb-coord", tlb_test_coordinator_entry, 0, &pid) != 0) {
        /* The readers see the abort and exit without touching the page, which
         * was never mapped. */
        tlb_test_abort("coordinator spawn");
        tlb_test_free_frames();
        return;
    }
    process_t* p = process_get(pid);
    thread_t* t = p ? thread_get(p->main_tid) : 0;
    if (t) {
        t->cpu_affinity = 1u;
    }
    (void)process_set_auto_reap(pid, 1);
    klog_printf("[tlb-test] readers=%u\n", (unsigned)s->readers);
    (void)process_unpark_pid(pid);
}

/* debug.asid_test: two address spaces map one supervisor-only VA in their low
 * slot (above the identity map, which a fresh root does not have) to different
 * frames; the boot CPU switches between them and reads the VA in each, several
 * times over, with interrupts masked so nothing else switches roots. Every read
 * must return the frame of the root it was made in: a root switch keeps the
 * other roots' entries cached under their ASIDs, and none of them may answer
 * in this root. aarch64 only: an x86_64 root switch
 * reloads CR3, which drops every entry. */
#define ASID_TEST_VA 0x0000004000000000ULL
#define ASID_TEST_ROUNDS 8u

void kernel_boot_asid_test(void) {
    char value[4];
    uint32_t written = 0;
    if (kenv_get("debug.asid_test", value, sizeof(value), &written) != WASMOS_OK) {
        return;
    }
#if !defined(WASMOS_ARCH_AARCH64)
    klog_write("[asid-test] needs aarch64; not run\n");
    return;
#endif
    const uint64_t flags = MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE;
    uint64_t roots[2] = {0, 0};
    uint64_t frames[2] = {0, 0};
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < 2u; ++i) {
        frames[i] = pfa_alloc_pages(1);
        if (frames[i] == 0u || paging_create_address_space(&roots[i]) != 0 ||
            paging_map_4k_in_root(roots[i], ASID_TEST_VA, frames[i], flags) != 0) {
            klog_write("[asid-test] setup failed; not run\n");
            goto out;
        }
        *(volatile uint32_t*)phys_to_virt(frames[i]) = 0xA5100000u + i;
    }
    uint64_t home = paging_get_current_root_table();
    arch_irq_flags_t irq = arch_irq_save();
    for (uint32_t round = 0; round < ASID_TEST_ROUNDS; ++round) {
        for (uint32_t i = 0; i < 2u; ++i) {
            (void)paging_switch_root(roots[i]);
            if (*(volatile uint32_t*)(uintptr_t)ASID_TEST_VA != 0xA5100000u + i) {
                wrong++;
            }
        }
    }
    (void)paging_switch_root(home);
    arch_irq_restore(irq);
    klog_printf(
        "[asid-test] done reads=%u wrong=%u\n", (unsigned)(2u * ASID_TEST_ROUNDS), (unsigned)wrong);
out:
    for (uint32_t i = 0; i < 2u; ++i) {
        if (roots[i] != 0u) {
            (void)paging_unmap_4k_in_root(roots[i], ASID_TEST_VA);
            paging_destroy_address_space(roots[i]);
        }
        if (frames[i] != 0u) {
            pfa_free_pages(frames[i], 1);
        }
    }
}
