/* stubs_process_platform.h - what stubs_process_platform.c records for a
 * lifecycle test to assert on.
 *
 * The rest of that file is inert by design; these are the exceptions, each a
 * contract process.c owes to a neighbour it does not own:
 *
 *   - g_stub_exit_on_dispatch_pid: a pid whose non-worker dispatches report
 *     PROCESS_RUN_EXITED, so a case can end a process through the dispatcher's
 *     own exit branch. 0 matches nothing.
 *   - the owed-message log: every ipc_owed_post / ipc_owed_cancel process.c
 *     makes, in order. A record is an opaque token the test made up; the stub
 *     never dereferences or frees it.
 *   - spawn failure injection: while g_stub_fail_mm_create,
 *     g_stub_fail_clone_low_slot, g_stub_fail_pfa_alloc or
 *     g_stub_fail_guard_unmap is non-zero, that call reports failure, so a case
 *     can fail a spawn at each point after it claims a slot. g_stub_mm_created /
 *     g_stub_mm_destroyed count the contexts mm_context_create handed out and
 *     (g_stub_culprit_at_destroy: process_frame_violation_culprit() as the last
 *     mm_context_destroy saw it)
 *     mm_context_destroy took back; g_stub_pfa_pages_allocated /
 *     g_stub_pfa_pages_freed count frames the same way.
 *   - the kernel entry stack: g_stub_kernel_stack holds the last value passed to
 *     cpu_set_kernel_stack (the stack a trap from user mode lands on: TSS.rsp0 /
 *     the aarch64 entry sp).
 *   - the user FP/SIMD save area: g_stub_user_fp_area holds the last value
 *     passed to cpu_set_user_fp_area.
 *   - the switch hook: while g_stub_switch_hook is set, the inert context_switch
 *     calls it with the context it was asked to resume, from inside the
 *     dispatch -- current_process / current_thread name the dispatched thread
 *     and it is RUNNING, as it is while that thread executes on target.
 *   - the app release: g_stub_released_apps counts pm_app_release_pid calls
 *     and g_stub_last_released_app_pid holds the last pid released.
 *   - the reap's DMA teardown: pci_quiesce_context answers
 *     g_stub_quiesce_answer, and every pci_quiesce_context,
 *     xfer_buffer_dma_release_context and xfer_buffer_drop_context call is
 *     logged in order with its context id (g_stub_dma_teardown_log).
 */
#ifndef WASMOS_TEST_STUBS_PROCESS_PLATFORM_H
#define WASMOS_TEST_STUBS_PROCESS_PLATFORM_H

#include <stdint.h>

#include "process.h"

#define STUB_OWED_LOG_MAX 32u

typedef struct {
    const void* owed;
    uint32_t posted; /* 1 = ipc_owed_post, 0 = ipc_owed_cancel */
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
} stub_owed_event_t;

extern uint32_t g_stub_exit_on_dispatch_pid;
extern stub_owed_event_t g_stub_owed_log[STUB_OWED_LOG_MAX];
extern uint32_t g_stub_owed_count;

extern uint32_t g_stub_fail_mm_create;
extern uint32_t g_stub_fail_clone_low_slot;
extern uint32_t g_stub_fail_pfa_alloc;
extern uint32_t g_stub_fail_guard_unmap;
/* process_enter_user's address-space steps: stripping and verifying the low
 * slot of the process's root, and switching to that root. */
extern uint32_t g_stub_fail_strip_low_slot;
extern uint32_t g_stub_fail_verify_low_slot;
extern uint32_t g_stub_fail_switch_root;
extern uint64_t g_stub_pfa_pages_allocated;
extern uint64_t g_stub_pfa_pages_freed;
extern uint32_t g_stub_mm_created;
extern uint32_t g_stub_mm_destroyed;
extern uint32_t g_stub_culprit_at_destroy;

extern uint64_t g_stub_kernel_stack;
extern uint8_t* g_stub_user_fp_area;
extern void (*g_stub_switch_hook)(process_context_t* in);
extern uint32_t g_stub_released_apps;
extern uint32_t g_stub_last_released_app_pid;

#define STUB_DMA_TEARDOWN_LOG_MAX 8u
typedef enum {
    STUB_DMA_TEARDOWN_QUIESCE = 1,
    STUB_DMA_TEARDOWN_RELEASE = 2, /* xfer_buffer_dma_release_context */
    STUB_DMA_TEARDOWN_DROP = 3,    /* xfer_buffer_drop_context */
} stub_dma_teardown_step_t;
typedef struct {
    stub_dma_teardown_step_t step;
    uint32_t context_id;
} stub_dma_teardown_event_t;
extern int g_stub_quiesce_answer;
extern stub_dma_teardown_event_t g_stub_dma_teardown_log[STUB_DMA_TEARDOWN_LOG_MAX];
extern uint32_t g_stub_dma_teardown_count;

/* What the linked WASM runtime reports holding for one pid: wasm_runtime_mem_usage
 * answers these for g_stub_runtime_mem_pid and zero for every other pid. */
extern uint32_t g_stub_runtime_mem_pid;
extern uint64_t g_stub_runtime_linmem_bytes;
extern uint64_t g_stub_runtime_kernel_bytes;

#endif
