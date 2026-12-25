/* stubs_process_platform.c — the platform surface process.c calls but no
 * lifecycle test exercises.
 *
 * process.c owns two separable things: the process/thread LIFECYCLE state
 * machine (states, exit, reap, wait/join, the scheduler's per-dispatch
 * bookkeeping), and the machinery that gives a process an address space and a
 * stack. A host test can drive the first for real; the second has no host
 * analogue at all — there is no CR3 to load, no physical frame allocator, and
 * no higher-half alias.
 *
 * These stubs make the second group succeed cheaply and inertly so the first
 * group can be driven. Every one of them is a deliberate "not under test":
 *
 *   - Paging/mm/pfa: report success and hand back plausible non-zero values, so
 *     a spawn does not fail for want of an address space. Nothing here records
 *     mappings, so no test may assert on them.
 *   - Runtime teardown hooks (warp/xfer_buffer/msi/irq/subsystem/the
 *     console ring): a reap calls all of them; none has state a lifecycle test
 *     observes.
 *   - The owed-message calls (ipc_owed_post / _cancel) and a pid the inert
 *     context switch reports as exited are recorded instead; see
 *     stubs_process_platform.h.
 *   - context_switch: never reached. The WASMOS_PROCESS_TEST_SEAMS arm of
 *     process_run_worker_on_stack calls a worker entry directly instead of
 *     switching stacks, so a test drives worker threads without a context
 *     switch ever happening. Reaching it means the seam was bypassed, which
 *     aborts rather than corrupting the host's stack.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

#include "frame_violation.h"
#include "memory.h"
#include "physmap.h"
#include "process.h"
#include "ipc.h"
#include "cpu_local.h"
#include "arch/user_enter.h"
#include "stubs_process_platform.h"

/* process.c and its neighbours each define this locally; there is no header to
 * take it from. Only the alignment of the stub allocator depends on it. */
#define STUB_PAGE_SIZE 4096u

/* A fake higher half that is a no-op alias: process.c adds this base to a
 * pointer below it and expects the result to be a valid alias of the same
 * object. Zero is the only value for which "add the base" is the identity, so
 * the host's real pointers survive every rebase in the file. */
uint64_t paging_get_higher_half_base(void) {
    return 0;
}

/* Non-zero and stable: a spawn treats 0 as "no address space". The value is
 * never dereferenced because nothing here walks a page table. */
#define FAKE_ROOT_TABLE 0x1000u

uint64_t paging_get_root_table(void) {
    return FAKE_ROOT_TABLE;
}
/* While g_stub_fail_switch_root is set, no CPU runs on FAKE_ROOT_TABLE, so a
 * user entry has to switch -- and the switch fails. */
uint64_t paging_get_current_root_table(void) {
    return g_stub_fail_switch_root ? 0u : FAKE_ROOT_TABLE;
}
/* The x86_64 identity: a root value here carries no ASID. */
uint64_t paging_root_frame(uint64_t root_table) {
    return root_table;
}
int paging_map_4k(uint64_t virt, uint64_t phys, uint64_t flags) {
    (void)virt;
    (void)phys;
    (void)flags;
    return 0;
}
/* process.c unmaps nothing but stack guard pages through this. */
int paging_unmap_4k(uint64_t virt) {
    (void)virt;
    return g_stub_fail_guard_unmap ? -1 : 0;
}
uint32_t g_stub_fail_mm_create;
uint32_t g_stub_fail_clone_low_slot;
uint32_t g_stub_fail_pfa_alloc;
uint32_t g_stub_fail_guard_unmap;
uint32_t g_stub_fail_strip_low_slot;
uint32_t g_stub_fail_verify_low_slot;
uint32_t g_stub_fail_switch_root;
uint64_t g_stub_pfa_pages_allocated;
uint64_t g_stub_pfa_pages_freed;
uint32_t g_stub_mm_created;
uint32_t g_stub_mm_destroyed;
uint32_t g_stub_culprit_at_destroy;

int paging_clone_low_slot_in_root(uint64_t root_table) {
    (void)root_table;
    return g_stub_fail_clone_low_slot ? -1 : 0;
}
int paging_strip_low_slot_in_root(uint64_t root_table) {
    (void)root_table;
    return g_stub_fail_strip_low_slot ? -1 : 0;
}
int paging_verify_user_root_no_low_slot(uint64_t root_table, int log_failures) {
    (void)root_table;
    (void)log_failures;
    return g_stub_fail_verify_low_slot ? -1 : 0;
}

/* Frames come from the host heap, page-aligned so the callers' masking and
 * guard-page arithmetic behave, and are handed out as the "physical" address
 * phys_to_virt maps back onto the host buffer. pfa_free_pages cannot free them:
 * process.c frees sub-ranges of an allocation (guard pages separately from the
 * stack), which free() cannot express. A lifecycle test leaks its stacks by
 * design; the alternative is a real allocator, which is a different test's
 * subject. */
uint64_t pfa_alloc_pages(uint64_t pages) {
    if (pages == 0 || g_stub_fail_pfa_alloc) {
        return 0;
    }
    /* aligned_alloc, not posix_memalign: the latter is POSIX and glibc hides it
     * behind _POSIX_C_SOURCE, which -std=c11 does not set, so it compiles on
     * macOS (where stdlib.h declares it unconditionally) and fails on Linux.
     * aligned_alloc is C11 itself, and its requirement that the size be a
     * multiple of the alignment is satisfied by construction here. */
    void* p = aligned_alloc(STUB_PAGE_SIZE, (size_t)(pages * STUB_PAGE_SIZE));
    if (!p) {
        return 0;
    }
    g_stub_pfa_pages_allocated += pages;
    return (uint64_t)(uintptr_t)p - KERNEL_PHYSMAP_BASE;
}
void pfa_free_pages(uint64_t base, uint64_t pages) {
    (void)base;
    g_stub_pfa_pages_freed += pages;
}

/* One shared context record, enough that mm_context_get() returns non-NULL for
 * any id. Region lookups report "no such region", which is what makes the
 * region-walking paths skip rather than fabricate a mapping. */
static mm_context_t g_stub_ctx;

mm_context_t* mm_context_create(uint32_t id) {
    if (g_stub_fail_mm_create) {
        return 0;
    }
    g_stub_mm_created++;
    /* The real allocator returns a context whose id is the one asked for; a
     * zero id would make the reap skip mm_context_destroy. */
    g_stub_ctx.id = id;
    return &g_stub_ctx;
}
mm_context_t* mm_context_get(uint32_t id) {
    (void)id;
    return &g_stub_ctx;
}
int mm_context_destroy(uint32_t id) {
    (void)id;
    g_stub_mm_destroyed++;
    g_stub_culprit_at_destroy = process_frame_violation_culprit();
    return 0;
}
int mm_context_region_at(mm_context_t* ctx, uint32_t index, mem_region_t* out_region) {
    (void)ctx;
    (void)index;
    (void)out_region;
    return -1;
}
uint64_t mm_context_root_table(uint32_t id) {
    (void)id;
    return FAKE_ROOT_TABLE;
}

/* Only the user entry switches roots, and nothing here walks a table. */
int paging_switch_root(uint64_t root_table) {
    (void)root_table;
    return g_stub_fail_switch_root ? -1 : 0;
}

/* No host test enters user mode: reaching it is a test error. */
void arch_user_enter(uint64_t pc, uint64_t sp, uint64_t arg0, uint64_t kernel_sp) {
    (void)kernel_sp;
    fprintf(stderr,
            "stub arch_user_enter(%llx, %llx, %llx) reached\n",
            (unsigned long long)pc,
            (unsigned long long)sp,
            (unsigned long long)arg0);
    abort();
}

uint64_t g_stub_kernel_stack;

void cpu_set_kernel_stack(uint64_t rsp0) {
    g_stub_kernel_stack = rsp0;
}

uint8_t* g_stub_user_fp_area;

void cpu_set_user_fp_area(uint8_t* fp_state) {
    g_stub_user_fp_area = fp_state;
}

/* No ring-3 linear-memory window to publish: nothing here maps anything. */
int warp_sync_linmem_for_pid(uint32_t pid, uint64_t user_root) {
    (void)pid;
    (void)user_root;
    return 0;
}

uint32_t g_stub_released_apps;
uint32_t g_stub_last_released_app_pid;

void pm_app_release_pid(uint32_t pid) {
    g_stub_released_apps++;
    g_stub_last_released_app_pid = pid;
}

/* No region table here (mm_context_region_at reports none either), so every
 * typed lookup misses. That is what makes the region-walking paths skip. */
int mm_context_region_for_type(mm_context_t* ctx, mem_region_type_t type,
                               mem_region_t* out_region) {
    (void)ctx;
    (void)type;
    (void)out_region;
    return -1;
}

/* A frozen clock. Nothing in a lifecycle test measures elapsed time, and a
 * monotonic host clock would make deadline arithmetic vary run to run; the
 * scheduler's timeout sweep is driven from the scheduler, which these tests do
 * not run, so an armed deadline never fires. */
uint64_t timer_ticks(void) {
    return 0;
}
uint64_t timer_ms_to_ticks(uint32_t ms) {
    return (uint64_t)ms;
}

/* The kernel log, discarded. A lifecycle test asserts on counters and state,
 * never on log text, and process.c logs on paths these tests take by design
 * (the refusal report among them) -- printing them would bury the results. */
void klog_write(const char* s) {
    (void)s;
}
void klog_printf(const char* fmt, ...) {
    (void)fmt;
}
void serial_write_hex64(uint64_t v) {
    (void)v;
}
/* The invalid-trap-frame report's register lines (cpu_x86_64.c on target),
 * discarded with the rest of the log. */
void arch_irq_frame_log(const irq_frame_t* frame) {
    (void)frame;
}

/* Per-context teardown hooks a reap fans out to. */
void irq_release_context(uint32_t context_id) {
    (void)context_id;
}
void msi_release_context(uint32_t context_id) {
    (void)context_id;
}
void capability_release_context(uint32_t context_id) {
    (void)context_id;
}
/* stubs_process_platform.h: the reap's DMA teardown, logged in call order. */
int g_stub_quiesce_answer;
stub_dma_teardown_event_t g_stub_dma_teardown_log[STUB_DMA_TEARDOWN_LOG_MAX];
uint32_t g_stub_dma_teardown_count;

static void stub_dma_teardown_record(stub_dma_teardown_step_t step, uint32_t context_id) {
    if (g_stub_dma_teardown_count < STUB_DMA_TEARDOWN_LOG_MAX) {
        g_stub_dma_teardown_log[g_stub_dma_teardown_count].step = step;
        g_stub_dma_teardown_log[g_stub_dma_teardown_count].context_id = context_id;
    }
    g_stub_dma_teardown_count++;
}
int pci_quiesce_context(uint32_t context_id, uint32_t pid) {
    (void)pid;
    stub_dma_teardown_record(STUB_DMA_TEARDOWN_QUIESCE, context_id);
    return g_stub_quiesce_answer;
}
void xfer_buffer_dma_release_context(uint32_t context_id) {
    stub_dma_teardown_record(STUB_DMA_TEARDOWN_RELEASE, context_id);
}
void xfer_buffer_drop_context(uint32_t context_id) {
    stub_dma_teardown_record(STUB_DMA_TEARDOWN_DROP, context_id);
}
void native_driver_release_owner(uint32_t context_id) {
    (void)context_id;
}
void klog_release_ring(uint32_t owner_context_id) {
    (void)owner_context_id;
}
void wasmos_subsystem_registry_drop_owner(uint32_t context_id) {
    (void)context_id;
}
void ipc_endpoints_release_owner(uint32_t context_id) {
    (void)context_id;
}

stub_owed_event_t g_stub_owed_log[STUB_OWED_LOG_MAX];
uint32_t g_stub_owed_count;

static void stub_owed_note(const ipc_owed_t* owed, uint32_t posted, uint32_t arg0, uint32_t arg1,
                           uint32_t arg2) {
    if (!owed || g_stub_owed_count >= STUB_OWED_LOG_MAX) {
        return;
    }
    g_stub_owed_log[g_stub_owed_count++] = (stub_owed_event_t){owed, posted, arg0, arg1, arg2};
}
void ipc_owed_post(ipc_owed_t* owed, uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    (void)arg3;
    stub_owed_note(owed, 1u, arg0, arg1, arg2);
}
void ipc_owed_cancel(ipc_owed_t* owed) {
    stub_owed_note(owed, 0u, 0u, 0u, 0u);
}
void warp_release_pid(uint32_t pid) {
    (void)pid;
}
void wasm_xfer_windows_release_pid(uint32_t pid) {
    (void)pid;
}
void native_driver_heap_release(uint32_t pid) {
    (void)pid;
}
uint64_t native_driver_heap_committed_bytes(uint32_t pid) {
    (void)pid;
    return 0;
}
uint64_t pm_app_image_bytes(uint32_t pid) {
    (void)pid;
    return 0;
}
uint32_t g_stub_runtime_mem_pid;
uint64_t g_stub_runtime_linmem_bytes;
uint64_t g_stub_runtime_kernel_bytes;
void wasm_runtime_mem_usage(uint32_t pid, uint64_t* out_linmem_bytes, uint64_t* out_runtime_bytes) {
    int match = pid != 0 && pid == g_stub_runtime_mem_pid;
    *out_linmem_bytes = match ? g_stub_runtime_linmem_bytes : 0;
    *out_runtime_bytes = match ? g_stub_runtime_kernel_bytes : 0;
}

/* Kernel image bounds, used only by the alias/range checks. A range that
 * contains nothing makes every "is this pointer inside the kernel image"
 * question answer no, which is true of host pointers. */
/* NOLINTNEXTLINE(bugprone-reserved-identifier) — matches the linker symbol name
 * process.c resolves, which is not ours to rename. */
char __kernel_start[1];
/* NOLINTNEXTLINE(bugprone-reserved-identifier) */
char __kernel_end[1];

void process_preempt_trampoline(void) {}

/* An inert switch: a dispatched non-worker thread makes no progress and reports
 * back as having yielded.
 *
 * A real context_switch saves the scheduler's registers and resumes the
 * thread's, and there is no host equivalent -- the target context was never
 * populated by anything (the seam in process_run_worker_on_stack calls worker
 * entries directly instead of switching). Returning immediately models "the
 * thread was dispatched and yielded without running", which is exactly what a
 * lifecycle test wants from a main thread: it must be schedulable, so its
 * process is dispatchable and its worker threads get picked up, but it must not
 * need to execute.
 *
 * last_run_result MUST be set here. The dispatcher reads it after the switch
 * returns to decide what happened to the thread, and a stale value from a
 * previous dispatch -- THREAD_EXITED, say -- would drive a transition the
 * thread never asked for. */
uint32_t g_stub_exit_on_dispatch_pid;

static process_run_result_t stub_switch_result(void) {
    uint32_t pid = g_stub_exit_on_dispatch_pid;
    return (pid != 0u && cpu_local()->current_pid == pid) ? PROCESS_RUN_EXITED
                                                          : PROCESS_RUN_YIELDED;
}

void (*g_stub_switch_hook)(process_context_t* in);

void context_switch(process_context_t* out, process_context_t* in) {
    (void)out;
    if (g_stub_switch_hook) {
        g_stub_switch_hook(in);
    }
    cpu_local()->last_run_result = stub_switch_result();
}
void context_switch_to(process_context_t* in) {
    (void)in;
    cpu_local()->last_run_result = stub_switch_result();
}
