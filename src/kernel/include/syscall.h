/* syscall.h - Ring-3 to kernel syscall ABI.
 *
 * The architecture's syscall entry (int 0x80 on x86_64: isr_syscall_128) saves
 * the register frame as a syscall_frame_t and calls syscall_dispatch().
 * All pointer and numeric arguments from user space are validated before use.
 * The calls are defined in abi/syscalls.yaml. */
#ifndef WASMOS_SYSCALL_H
#define WASMOS_SYSCALL_H

#include <stdint.h>
#include "arch/arch_context.h"

/* The call numbers (wasmos_syscall_id_t) and WASMOS_NATIVE_SYSCALL_ABI_TAG,
 * generated from abi/syscalls.yaml (scripts/gen_abi_syscalls.py) and shared
 * with libc's wasmos/syscall_native.h. */
#include "wasmos_syscall_ids.h"

/* Syscall ABI, in architecture-neutral slots. The architecture maps them onto
 * registers (x86_64 int 0x80: see include/arch/x86_64/arch_context.h) and the
 * handler reads them through arch_syscall_number / arch_syscall_arg /
 * arch_syscall_set_result / arch_syscall_set_result2.
 * - number: the syscall id (wasmos_syscall_id_t)
 * - arg0..arg5: syscall-specific arguments
 * - return:
 *   - result: primary return value: 0 or a non-negative success value, or a
 *     negative code from abi/errors.yaml (a transport value such as WASMOS_INVAL,
 *     or a packed WASMOS_ERR_*), sign-extended to 64 bits.  Every call answers
 *     WASMOS_ERR_KERNEL_NO_CALLER when the calling process cannot be resolved
 *     and WASMOS_INVAL for an argument that is not 32-bit clean; a number
 *     outside the enum, including one with any bit above 31 set, answers
 *     WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL.
 *   - result2: secondary value for the calls that declare one (`result2:` in
 *     abi/syscalls.yaml), because a full-range 32-bit result cannot share
 *     result with a negative error code. Cleared before every such call, so an
 *     error return never leaves a stale value there. Unspecified after every
 *     other call.
 *
 * The per-call contract (arguments, results, refusals) is the `doc:` of each
 * entry in abi/syscalls.yaml, rendered in abi/generated/docs/syscalls.md. A
 * call marked `dispatch: manual` there has its case in syscall.c; every other
 * call is decoded by the generated dispatch (wasmos_syscall_dispatch.inc),
 * which checks the arguments and calls the body in syscall_native.c.
 *
 * TODO(#740): MUTEX_TRY_LOCK and MUTEX_UNLOCK pass the user-mutex layer's bare
 * -1 through, so ring 3 cannot tell a bad address from a non-owner unlock or a
 * depth overflow.
 *
 * In a WARP kernel WARP_MEMORY_HELPER and the host-call range
 * [WARP_HC_SYSCALL_BASE, +WARP_HC_MAX) are served only for a thread with a
 * ring-3 WARP call in flight, whose JIT trampolines set the registers; for any
 * other caller result=WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL.
 */
/* Dispatch one syscall. Returns the value the arch entry stub hands back as
 * `result` (the per-syscall contract above), or WASMOS_ERR_KERNEL_NO_CALLER for a NULL frame.
 * Blocks for as long as the requested operation does -- WAIT, IPC_CALL and THREAD_JOIN all park the
 * calling thread -- and EXIT/THREAD_EXIT may not return through the caller's path at all. On entry
 * from ring 3 it first snapshots the frame into the current thread's saved context so a blocking
 * syscall resumes at the right post-syscall instruction, possibly on another CPU. */
uint64_t syscall_dispatch(syscall_frame_t* frame);
/* Test-only wiring for the ring-3 syscall suites, honoured by the IPC_CALL and
 * IPC_NOTIFY paths and unset (IPC_ENDPOINT_NONE) in a normal boot.
 *
 * The echo endpoint makes IPC_CALL answer certain message types from inside the
 * kernel instead of forwarding them, so a ring-3 probe can exercise the call
 * path with no peer process. The two deny endpoints name an endpoint whose
 * refusal should emit the one-shot "control deny ok" marker, which is how the
 * suite observes that an ownership check fired. Global, not per-process. */
void syscall_set_ipc_call_echo_endpoint(uint32_t endpoint);
uint32_t syscall_ipc_call_echo_endpoint(void);
void syscall_set_ipc_call_control_deny_endpoint(uint32_t endpoint);
void syscall_set_ipc_notify_control_deny_endpoint(uint32_t endpoint);

#ifdef WASMOS_SYSCALL_TEST_SEAMS
/* The per-process pending reply ring, so a test can exercise its retention
 * directly; see the definitions in syscall.c for why that is not reachable
 * through syscall_dispatch alone. */
#include "ipc.h"
/* Park a reply in pid's ring. Returns 0, or -1 when no slot could be obtained
 * or msg->request_id has not been issued yet -- the ring deliberately refuses
 * to hold a reply to a call that does not exist. Overflow drops the oldest. */
int syscall_test_pending_enqueue(uint32_t pid, const ipc_message_t* msg);
/* Remove the reply matching request_id. Returns 0 with *out filled, or -1 if
 * the ring holds no such reply. */
int syscall_test_pending_take(uint32_t pid, uint32_t request_id, ipc_message_t* out);
/* The next request id to be issued, so a test can construct ids that are and
 * are not yet valid. */
uint32_t syscall_test_next_request_id(void);
/* Issue one request id through the path IPC_CALL uses. Never 0. */
uint32_t syscall_test_issue_request_id(void);
#endif

#endif
