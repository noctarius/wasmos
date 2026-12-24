/* syscall_native.h - native ring-3 syscall ABI: syscall numbers, result
 * records and the per-call wrappers. The numbers and most wrappers are
 * generated from abi/syscalls.yaml. For non-WASM userland code paths; it stays
 * separate from the WASM host imports in wasmos/api.h. The wrappers are built
 * on three trap stubs each architecture provides (wasmos_syscall0,
 * wasmos_syscall1, wasmos_syscall6_ret2): wasmos/syscall_x86_64.h (int 0x80)
 * and wasmos/syscall_aarch64.h (svc #0). */
#ifndef WASMOS_LIBC_WASMOS_SYSCALL_NATIVE_H
#define WASMOS_LIBC_WASMOS_SYSCALL_NATIVE_H

#include <stdint.h>

#if (defined(__x86_64__) || defined(__aarch64__)) && !defined(__wasm__)

/* The call numbers (wasmos_syscall_id_t) and WASMOS_NATIVE_SYSCALL_ABI_TAG,
 * generated from abi/syscalls.yaml (scripts/gen_abi_syscalls.py) and shared
 * with the kernel's dispatcher. */
#include "../../../../abi/generated/c/wasmos_syscall_ids.h"

/* Raw two-register return of a syscall that reports a secondary value: `r0`
 * (RAX on x86_64, x0 on aarch64) carries the outcome and `r1` (RDX / x1) the
 * extra word. For the calls that define r1 (`result2:` in abi/syscalls.yaml)
 * the kernel zeroes it on every error path, so a stale register is never
 * mistaken for a payload; after any other call r1 is unspecified. */
typedef struct {
    int64_t r0;
    int64_t r1;
} wasmos_sysret2_t;

/* Decoded IPC_CALL result: `status` is 0 or a negative IPC error, and
 * `reply_arg0` is the reply's first payload word, valid only when status == 0. */
typedef struct {
    int64_t status;
    uint32_t reply_arg0;
} wasmos_ipc_call_result_t;

typedef struct {
    int64_t status;      /* 0, or a negative packed WASMOS_ERR_* code */
    int32_t exit_status; /* the joined thread's status; valid only when status == 0 */
} wasmos_thread_join_result_t;

typedef struct {
    int64_t status;      /* 0, or a negative WASMOS_INVAL / packed WASMOS_ERR_* code */
    int32_t exit_status; /* the reaped child's status; valid only when status == 0 */
} wasmos_wait_result_t;

#if defined(WASMOS_SYSCALL_NATIVE_HOST_TEST)
/* A host unit test supplies the three trap stubs and routes them to the
 * kernel's syscall_dispatch, so the wrappers below run against the real
 * dispatcher (tests/unit/test_syscall_native.c). */
int64_t wasmos_syscall0(uint64_t id);
int64_t wasmos_syscall1(uint64_t id, uint64_t arg0);
wasmos_sysret2_t wasmos_syscall6_ret2(uint64_t id, uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                      uint64_t arg3, uint64_t arg4, uint64_t arg5);
#elif defined(__x86_64__)
#include "wasmos/syscall_x86_64.h"
#else
#include "wasmos/syscall_aarch64.h"
#endif

/* The per-call wrappers generated from abi/syscalls.yaml, each documented with
 * its call's contract. The wrappers below them are the ones the IDL marks
 * `wrapper: manual`: calls that do not return, and calls whose second result
 * is decoded into a typed record. A call that acts on its caller answers
 * WASMOS_ERR_KERNEL_NO_CALLER when the kernel cannot resolve the calling
 * process; a call the IDL marks `caller: false` (sched_ticks, early_log_size,
 * ipc_endpoint_has_cap) resolves none and never answers it. Every call answers
 * WASMOS_INVAL for an argument that is not 32-bit clean. */
#include "../../../../abi/generated/c/wasmos_syscall_wrappers.h"

/* Join returns two things, so it uses the two-register form: r0 carries the
 * outcome and r1 the joined thread's exit status. The status is chosen by the
 * guest and may be any 32-bit value, negative ones included, so it cannot
 * share a register with the error codes -- a thread exiting -1 would be
 * indistinguishable from a failed join.
 * BLOCKS until the target thread exits. `.status` is 0 on success or a negative
 * packed code (invalid argument, self-join, detached or unknown tid), and
 * `.exit_status` is meaningful only when `.status` is 0. */
static inline wasmos_thread_join_result_t wasmos_sys_thread_join(uint32_t tid) {
    wasmos_sysret2_t raw = wasmos_syscall6_ret2(WASMOS_SYSCALL_THREAD_JOIN, tid, 0, 0, 0, 0, 0);
    wasmos_thread_join_result_t out;
    out.status = raw.r0;
    out.exit_status = (int32_t)raw.r1;
    return out;
}
/* BLOCK until child process `pid` exits and reap it. Uses the two-register
 * form for the reason wasmos_sys_thread_join gives: r0 carries the outcome and
 * r1 the child's exit status, which may be any 32-bit value. `.status` is 0 on
 * success or a negative code -- WASMOS_INVAL (pid 0 or the caller's own),
 * WASMOS_ERR_KERNEL_NO_SUCH_PROCESS, WASMOS_ERR_KERNEL_NOT_PARENT -- and
 * `.exit_status` is meaningful only when `.status` is 0. */
static inline wasmos_wait_result_t wasmos_sys_wait(uint32_t pid) {
    wasmos_sysret2_t raw = wasmos_syscall6_ret2(WASMOS_SYSCALL_WAIT, pid, 0, 0, 0, 0, 0);
    wasmos_wait_result_t out;
    out.status = raw.r0;
    out.exit_status = (int32_t)raw.r1;
    return out;
}

/* IPC_CALL contract:
 * - status == 0: reply_arg0 is valid
 * - status < 0: reply_arg0 is undefined by caller contract (the kernel zeroes
 *   r1 on error, so a stale register is never read as a reply) */
static inline wasmos_ipc_call_result_t wasmos_sys_ipc_call_result(uint32_t endpoint, uint32_t type,
                                                                  uint32_t arg0, uint32_t arg1,
                                                                  uint32_t arg2, uint32_t arg3) {
    wasmos_sysret2_t raw = wasmos_sys_ipc_call(endpoint, type, arg0, arg1, arg2, arg3);
    wasmos_ipc_call_result_t out;
    out.status = raw.r0;
    out.reply_arg0 = (uint32_t)raw.r1;
    return out;
}

/* Does not return when the syscall path succeeds. This is userland (ring 3 /
 * EL0): it cannot kpanic (a kernel symbol) or halt (privileged). If the exit
 * syscall ever fails to take effect, just keep re-issuing it so the thread/
 * process never falls through into caller code.
 *
 * `status` is passed sign-extended to 64 bits: the kernel accepts an i32
 * argument only in that form and refuses a zero-extended negative value with
 * WASMOS_INVAL (abi/syscalls.yaml, `type: i32`). */
__attribute__((noreturn)) static inline void wasmos_sys_exit(int32_t status) {
    for (;;) {
        (void)wasmos_syscall1(WASMOS_SYSCALL_EXIT, (uint64_t)(int64_t)status);
    }
}

__attribute__((noreturn)) static inline void wasmos_sys_thread_exit(int32_t status) {
    for (;;) {
        (void)wasmos_syscall1(WASMOS_SYSCALL_THREAD_EXIT, (uint64_t)(int64_t)status);
    }
}

#endif /* (__x86_64__ || __aarch64__) && !__wasm__ */
#endif /* WASMOS_LIBC_WASMOS_SYSCALL_NATIVE_H */
