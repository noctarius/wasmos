/* ring3_native_probe.c - Minimal ring-3 native binary for smoke-testing.
 * Linked as a flat binary (ring3_native_probe.bin, ring3_native.ld) and loaded
 * directly into a ring-3 process by kernel_ring3_probe_runtime.c.
 *
 * Drives one call of every non-destructive int 0x80 syscall the gate exposes --
 * user mutex, ipc_notify, yield, gettid, thread create/yield/join/detach --
 * and ignores every result. What is under test is the gate: each number must
 * return to ring 3, and arguments no real caller would pass (an invalid
 * endpoint, a null thread entry, tid 0, joining the calling thread) must be
 * refused rather than taking the kernel down. The getpid loop keeps the process
 * crossing the gate long enough to be timer-preempted inside it. For those
 * calls the probe asserts nothing; reaching thread_exit without a fault is the
 * result.
 *
 * The native driver API calls (abi/syscalls.yaml 19..55) are checked: the probe
 * runs the ones that need no capability against the real kernel -- endpoints,
 * send/wait/receive, a select set, anonymous memory, a transfer buffer, the
 * early log, the startup record -- and writes
 * "[test] ring3 native api syscalls ok" through console_write only when every
 * result is the one the IDL documents; otherwise it writes the number of the
 * first step that was not. */
#include <stdint.h>
#include "../../abi/generated/c/wasmos_status.h"
#include "wasmos/mutex.h"
#include "wasmos/syscall_native.h"

/* An address in the kernel half: no user region covers it. */
#define PROBE_KERNEL_ADDRESS 0xFFFFFFFF80000000ull

/* The 32-byte IPC message of ipc_send / ipc_recv (nd_ipc_message_t). */
typedef struct {
    uint32_t type;
    uint32_t source;
    uint32_t destination;
    uint32_t request_id;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
} probe_ipc_message_t;

/* 0 when every native driver API call below answered as documented, else the
 * number of the first step that did not. A context-id argument is written as
 * 0xFFFFFFFF throughout: the kernel does not read it. */
static uint32_t probe_native_api(void) {
    const uint32_t forged_ctx = 0xFFFFFFFFu;
    probe_ipc_message_t msg = {0x700u, 0, 0, 1u, 0xC0FFEEu, 0, 0, 0};
    probe_ipc_message_t got = {0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t log_bytes[8];
    uint8_t spawn_record[36];

    if (wasmos_sys_sched_ticks() < 0) {
        return 1;
    }
    const int64_t ep = wasmos_sys_ipc_create_endpoint();
    if (ep <= 0) {
        return 2;
    }
    wasmos_sysret2_t owner = wasmos_sys_ipc_endpoint_owner((uint32_t)ep);
    if (owner.r0 != 0 || owner.r1 == 0) {
        return 3;
    }
    /* A receive buffer the caller may not write is refused before anything is
     * dequeued, and an empty endpoint reads IPC_EMPTY (1). */
    if (wasmos_sys_ipc_recv(forged_ctx, (uint32_t)ep, (void*)PROBE_KERNEL_ADDRESS) !=
        WASMOS_ERR_KERNEL_BAD_POINTER) {
        return 4;
    }
    if (wasmos_sys_ipc_recv(forged_ctx, (uint32_t)ep, &got) != 1) {
        return 5;
    }
    msg.source = (uint32_t)ep;
    msg.destination = (uint32_t)ep;
    if (wasmos_sys_ipc_send(forged_ctx, (uint32_t)ep, &msg) != 0) {
        return 6;
    }
    uint32_t watch = (uint32_t)ep;
    wasmos_sysret2_t set = wasmos_sys_ipc_select_listen(forged_ctx, &watch, 1u);
    if (set.r0 != 0) {
        return 7;
    }
    wasmos_sysret2_t ready = wasmos_sys_ipc_select_wait((uint32_t)set.r1, forged_ctx, 1000u);
    if (ready.r0 != 0 || (uint32_t)ready.r1 != (uint32_t)ep) {
        return 8;
    }
    if (wasmos_sys_ipc_select_destroy((uint32_t)set.r1, forged_ctx) != 0) {
        return 9;
    }
    if (wasmos_sys_ipc_wait(forged_ctx, (uint32_t)ep, 1000u) != 0) {
        return 10;
    }
    if (wasmos_sys_ipc_recv(forged_ctx, (uint32_t)ep, &got) != 0 || got.arg0 != 0xC0FFEEu ||
        got.source != (uint32_t)ep) {
        return 11;
    }

    /* Anonymous memory: zeroed, writable across its pages, gone after unmap. */
    const int64_t mem = wasmos_sys_vm_map(2u * 4096u);
    if (mem <= 0) {
        return 12;
    }
    volatile uint8_t* bytes = (volatile uint8_t*)(uintptr_t)mem;
    if (bytes[0] != 0u || bytes[2u * 4096u - 1u] != 0u) {
        return 13;
    }
    bytes[0] = 0x5Au;
    bytes[4096] = 0xA5u;
    if (bytes[0] != 0x5Au || bytes[4096] != 0xA5u) {
        return 14;
    }
    /* A pointer into the mapping is a valid system-call argument, also when
     * the message straddles its two pages. */
    probe_ipc_message_t* straddling = (probe_ipc_message_t*)(uintptr_t)(mem + 4096 - 12);
    *straddling = msg;
    straddling->arg0 = 0xFACEu;
    if (wasmos_sys_ipc_send(forged_ctx, (uint32_t)ep, straddling) != 0 ||
        wasmos_sys_ipc_recv(forged_ctx, (uint32_t)ep, &got) != 0 || got.arg0 != 0xFACEu) {
        return 15;
    }
    if (wasmos_sys_vm_unmap((void*)(uintptr_t)mem, 2u * 4096u) != 0) {
        return 16;
    }
    if (wasmos_sys_vm_unmap((void*)(uintptr_t)mem, 2u * 4096u) != WASMOS_NOENT) {
        return 17;
    }
    if (wasmos_sys_ipc_send(forged_ctx, (uint32_t)ep, (const void*)(uintptr_t)mem) !=
        WASMOS_ERR_KERNEL_BAD_POINTER) {
        return 18;
    }

    /* A transfer buffer: mapped writable, usable as an argument, released. */
    wasmos_sysret2_t buf = wasmos_sys_xfer_buffer_acquire(1u /* BUFFER_KIND_TRANSFER */, 4096u);
    if (buf.r0 <= 0 || buf.r1 == 0) {
        return 19;
    }
    probe_ipc_message_t* shared = (probe_ipc_message_t*)(uintptr_t)buf.r0;
    *shared = msg;
    shared->arg0 = 0xB0FFu;
    if (wasmos_sys_ipc_send(forged_ctx, (uint32_t)ep, shared) != 0 ||
        wasmos_sys_ipc_recv(forged_ctx, (uint32_t)ep, &got) != 0 || got.arg0 != 0xB0FFu) {
        return 20;
    }
    if (wasmos_sys_xfer_buffer_release((uint32_t)buf.r1) != 0) {
        return 21;
    }
    if (wasmos_sys_xfer_buffer_release((uint32_t)buf.r1) != WASMOS_ERR_XFER_BUFFER_NOT_MAPPED) {
        return 22;
    }

    const int64_t log_size = wasmos_sys_early_log_size();
    if (log_size < 0) {
        return 23;
    }
    if (log_size >= (int64_t)sizeof(log_bytes) &&
        wasmos_sys_early_log_copy(log_bytes, 0, sizeof(log_bytes)) != 0) {
        return 24;
    }
    if (wasmos_sys_early_log_copy(log_bytes, (uint32_t)log_size, 1u) != WASMOS_INVAL) {
        return 25;
    }
    /* The probe is loaded by the kernel and has no startup record. */
    if (wasmos_sys_spawn_info(spawn_record, 0, 0) != WASMOS_NOENT) {
        return 26;
    }
    return 0;
}

static void probe_report_native_api(void) {
    static const char ok[] = "[test] ring3 native api syscalls ok\n";
    char fail[] = "[test] ring3 native api syscalls FAILED at step 00\n";
    const uint32_t step = probe_native_api();
    if (step == 0u) {
        (void)wasmos_sys_console_write(ok, sizeof(ok) - 1u);
        return;
    }
    fail[sizeof(fail) - 4u] = (char)('0' + (step / 10u) % 10u);
    fail[sizeof(fail) - 3u] = (char)('0' + step % 10u);
    (void)wasmos_sys_console_write(fail, sizeof(fail) - 1u);
}

/* Flat-binary entry point: the loader jumps here with no C runtime, no
 * arguments and no return address, so this must not return — it ends in
 * wasmos_sys_thread_exit(0).  There is no dynamic loader, so no relocation is
 * applied and the binary runs at whatever VA the probe loader mapped it to.
 * The loader enters at offset 0, which ring3_native.ld gives to .text.start.
 *
 * On x86_64 the loader enters with a 16-byte-aligned stack pointer and no
 * return address pushed, eight bytes off what the SysV ABI promises a function
 * at entry, so _start realigns the stack itself: the compiler stores 16-byte
 * values with aligned moves, which fault (#GP) on a stack it only assumes is
 * aligned. */
#if defined(__x86_64__)
__attribute__((force_align_arg_pointer))
#endif
__attribute__((section(".text.start"))) void _start(void) {
    /* Declare mutex on the stack so writes go to the writable stack region,
     * not the flat-binary data section which is mapped READ+EXEC. */
    wasmos_mutex_t probe_mutex = WASMOS_MUTEX_INITIALIZER;
    wasmos_mutex_init(&probe_mutex);
    (void)wasmos_mutex_try_lock(&probe_mutex);
    (void)wasmos_mutex_unlock(&probe_mutex);
    (void)wasmos_sys_ipc_notify(0xFFFFFFFFu);
    (void)wasmos_sys_yield();
    (void)wasmos_sys_gettid();
    (void)wasmos_sys_thread_yield();
    (void)wasmos_sys_thread_create(0, 0);
    (void)wasmos_sys_thread_join((uint32_t)wasmos_sys_gettid()).status;
    (void)wasmos_sys_thread_detach((uint32_t)wasmos_sys_gettid());
    (void)wasmos_sys_thread_detach(0);

    probe_report_native_api();

    for (uint32_t i = 0; i < 128u; ++i) {
        (void)wasmos_sys_getpid();
    }

    wasmos_sys_thread_exit(0);
}
