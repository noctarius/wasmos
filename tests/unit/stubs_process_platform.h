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
 *     mm_context_destroy took back; g_stub_pfa_pages_allocated /
 *     g_stub_pfa_pages_freed count frames the same way.
 *   - the kernel entry stack: g_stub_kernel_stack holds the last value passed to
 *     cpu_set_kernel_stack (the stack a trap from user mode lands on: TSS.rsp0 /
 *     the aarch64 entry sp).
 *   - the switch hook: while g_stub_switch_hook is set, the inert context_switch
 *     calls it with the context it was asked to resume, from inside the
 *     dispatch -- current_process / current_thread name the dispatched thread
 *     and it is RUNNING, as it is while that thread executes on target.
 *   - WARP builds only: g_stub_released_roots counts warp_mem_ring3_release_root
 *     calls and g_stub_last_released_root holds the last root released.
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
extern uint64_t g_stub_pfa_pages_allocated;
extern uint64_t g_stub_pfa_pages_freed;
extern uint32_t g_stub_mm_created;
extern uint32_t g_stub_mm_destroyed;

extern uint64_t g_stub_kernel_stack;
extern void (*g_stub_switch_hook)(process_context_t* in);
#ifdef WASMOS_WASM_RUNTIME_WARP
extern uint32_t g_stub_released_roots;
extern uint64_t g_stub_last_released_root;
#endif

#endif
