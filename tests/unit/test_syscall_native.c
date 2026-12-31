/* test_syscall_native.c — host tests for the native driver API system calls
 * (abi/syscalls.yaml 19..55, src/kernel/syscall_native.c) and for the libc
 * wrappers that raise them (src/libc/include/wasmos/syscall_native.h).
 *
 * Every case calls the real libc wrapper. The wrapper's trap stub is supplied
 * here (WASMOS_SYSCALL_NATIVE_HOST_TEST): it loads a syscall_frame_t the way
 * the architecture's `int 0x80` / `svc #0` entry does and runs the kernel's
 * syscall_dispatch, so a case exercises the wrapper's argument encoding, the
 * generated dispatch (wasmos_syscall_dispatch.inc) and the hand-written body
 * as one path, and reads the result registers as ring 3 does.
 *
 * ipc.c is the real one, so the IPC calls are refused for the reason the
 * kernel refuses them. The other layers behind the bodies are the recording
 * stubs of stubs_syscall_native.c: what is under test is what a body checks
 * and decides itself, which context it acts for, and what it passes through.
 *
 * Built plain (x86_64 register layout) and, on an arm64 host, against
 * aarch64's registers, where the second result register is argument 1.
 *
 * Regression: #773
 */

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

#include "cpu_local.h"
#include "ipc.h"
#include "memory.h"
#include "policy.h"
#include "process.h"
#include "sched_event.h"
#include "stubs_syscall_native.h"
#include "syscall.h"
#include "thread.h"
#include "user_mutex.h"
#include "wasmos_spawn_info.h"
#include "wasmos_status.h"
#include "xfer_buffer.h"

#include "wasmos/syscall_native.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

/* ------------------------------------------------------------------ stubs */

#define CALLER_PID 1u
#define CALLER_CTX 41u
#define CALLER_TID 1u
/* A second context: the one a forged context-id argument names. */
#define OTHER_CTX 77u

static thread_t g_thread;
static process_t g_proc;
static int g_have_proc;
static cpu_local_t g_cpu;
_Thread_local cpu_local_t* g_host_cpu_local;

/* The WARP host-call dispatch and memory helper syscall_dispatch forwards to
 * (src/kernel/warp/link.cpp). No case here raises a WARP syscall number, so
 * reaching either is a test failure. */
uint32_t warp_ring3_dispatch(uint32_t hc_id, void* frame) {
    (void)hc_id;
    (void)frame;
    fprintf(stderr, "warp_ring3_dispatch reached\n");
    abort();
}
uint64_t warp_r3_memory_helper(uint64_t min_linmem_len, uint32_t basedata_len,
                               uint64_t original_linmem_user_va) {
    (void)min_linmem_len;
    (void)basedata_len;
    (void)original_linmem_user_va;
    fprintf(stderr, "warp_r3_memory_helper reached\n");
    abort();
}

/* What process_set_exit_status last recorded, and how often it ran. */
static int32_t g_exit_status;
static unsigned g_exit_status_sets;

uint64_t timer_ticks(void) {
    return 0x1234567890ull;
}
/* Above 2^32, so a wrapper or dispatch that kept only 32 bits shows. */
uint64_t timer_now_ns(void) {
    return 0x123456789ABCull;
}
uint64_t timer_ms_to_ticks(uint32_t ms) {
    return (uint64_t)ms;
}
thread_t* thread_table_at(uint32_t i) {
    return i == 0 ? &g_thread : 0;
}
thread_t* thread_get(uint32_t tid) {
    return tid == CALLER_TID ? &g_thread : 0;
}
uint32_t thread_current_tid(void) {
    return CALLER_TID;
}
void thread_set_state(uint32_t tid, thread_state_t state, thread_block_reason_t reason) {
    (void)tid;
    g_thread.state = state;
    g_thread.block_reason = reason;
}
void sched_wake_thread(thread_t* t) {
    if (t) {
        t->state = THREAD_STATE_READY;
    }
}
void process_frame_violation_kill_point(void) {}
void process_yield(process_run_result_t result) {
    (void)result;
}
uint32_t process_current_pid(void) {
    return CALLER_PID;
}
process_t* process_get(uint32_t pid) {
    return (g_have_proc && pid == CALLER_PID) ? &g_proc : 0;
}
void klog_write(const char* s) {
    (void)s;
}
uint64_t paging_get_current_root_table(void) {
    return 0;
}
void process_notify_ready(process_t* p) {
    (void)p;
}
void process_set_exit_status(process_t* p, int32_t status) {
    (void)p;
    g_exit_status = status;
    g_exit_status_sets++;
}
int process_exit_reason_self_ok(const process_t* proc, uint32_t reason) {
    (void)proc;
    (void)reason;
    return 1;
}
void process_set_exit(process_t* p, int32_t status, uint32_t reason) {
    (void)p;
    (void)status;
    (void)reason;
}
int process_thread_detach(process_t* p, uint32_t tid) {
    (void)p;
    (void)tid;
    return 0;
}
int process_thread_join(process_t* p, uint32_t tid, int32_t* out) {
    (void)p;
    (void)tid;
    (void)out;
    return WASMOS_ERR_THREAD_NOT_FOUND;
}
int process_thread_spawn_user_internal(uint32_t pid, const char* name, uint64_t rip, uint64_t rsp,
                                       uint32_t* out_tid) {
    (void)pid;
    (void)name;
    (void)rip;
    (void)rsp;
    (void)out_tid;
    return WASMOS_ERR_THREAD_SPAWN_FAILED;
}
int process_wait(process_t* p, uint32_t target, int32_t* out) {
    (void)p;
    (void)target;
    (void)out;
    return WASMOS_ERR_KERNEL_NO_SUCH_PROCESS;
}
int user_mutex_user_try_lock(uint32_t context_id, uint64_t user_addr, uint32_t tid,
                             user_mutex_state_t* out_state) {
    (void)context_id;
    (void)user_addr;
    (void)tid;
    (void)out_state;
    return 0;
}
int user_mutex_user_unlock(uint32_t context_id, uint64_t user_addr, uint32_t tid,
                           user_mutex_state_t* out_state) {
    (void)context_id;
    (void)user_addr;
    (void)tid;
    (void)out_state;
    return 0;
}

/* ------------------------------------------------------------- trap stubs */

static void set_arg(syscall_frame_t* f, unsigned index, uint64_t value) {
#if defined(WASMOS_ARCH_AARCH64)
    f->x[index] = value;
#else
    switch (index) {
    case 0:
        f->rdi = value;
        break;
    case 1:
        f->rsi = value;
        break;
    case 2:
        f->rdx = value;
        break;
    case 3:
        f->rcx = value;
        break;
    case 4:
        f->r8 = value;
        break;
    default:
        f->r9 = value;
        break;
    }
#endif
}

/* How many traps a case allows before the stub unwinds to it: the exit
 * wrappers re-issue their call for ever when the kernel returns. 0 = no
 * limit. */
static unsigned g_trap_budget;
static unsigned g_traps;
static int64_t g_last_trap_result;
static jmp_buf g_trap_unwind;

/* One trap: the number and six argument registers in, both result registers
 * out. Registers a wrapper does not load hold a marker, as they hold whatever
 * the caller left there on the real entry path. */
static wasmos_sysret2_t trap(uint64_t id, const uint64_t* args, unsigned count) {
    syscall_frame_t f;
    memset(&f, 0, sizeof(f));
#if defined(WASMOS_ARCH_AARCH64)
    f.x[8] = id;
    f.spsr = AARCH64_SPSR_EL0T;
#else
    f.rax = id;
    f.cs = 0x1Bu; /* ring 3 */
#endif
    for (unsigned i = 0; i < 6u; ++i) {
        set_arg(&f, i, i < count ? args[i] : 0xDEAD0000DEAD0000ull + i);
    }
    wasmos_sysret2_t out;
    out.r0 = (int64_t)syscall_dispatch(&f);
    out.r1 = (int64_t)arch_syscall_result2(&f);
    g_last_trap_result = out.r0;
    g_traps++;
    if (g_trap_budget != 0u && g_traps >= g_trap_budget) {
        longjmp(g_trap_unwind, 1);
    }
    return out;
}

int64_t wasmos_syscall0(uint64_t id) {
    return trap(id, 0, 0u).r0;
}

int64_t wasmos_syscall1(uint64_t id, uint64_t arg0) {
    return trap(id, &arg0, 1u).r0;
}

wasmos_sysret2_t wasmos_syscall6_ret2(uint64_t id, uint64_t arg0, uint64_t arg1, uint64_t arg2,
                                      uint64_t arg3, uint64_t arg4, uint64_t arg5) {
    const uint64_t args[6] = {arg0, arg1, arg2, arg3, arg4, arg5};
    return trap(id, args, 6u);
}

/* A raw trap with arbitrary 64-bit slots, for what no wrapper can encode. */
static wasmos_sysret2_t raw6(uint64_t id, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    const uint64_t args[6] = {a0, a1, a2, a3, 0, 0};
    return trap(id, args, 6u);
}

/* --------------------------------------------------------------- fixtures */

static void reset(void) {
    memset(&g_thread, 0, sizeof(g_thread));
    g_thread.tid = CALLER_TID;
    g_thread.state = THREAD_STATE_RUNNING;
    list_head_init(&g_thread.event_node);
    list_head_init(&g_thread.sched_node);
    memset(&g_proc, 0, sizeof(g_proc));
    g_proc.pid = CALLER_PID;
    g_proc.context_id = CALLER_CTX;
    g_proc.name = "test-caller";
    g_have_proc = 1;
    memset(&g_cpu, 0, sizeof(g_cpu));
    g_host_cpu_local = &g_cpu;
    g_exit_status = 0;
    g_exit_status_sets = 0;
    g_trap_budget = 0;
    g_traps = 0;
    g_last_trap_result = 0;
    sn_reset();
}

/* A slot value with bits above 31, which every 32-bit argument refuses. */
#define WIDE_ARG 0x100000001ull

/* ------------------------------------------------------------------ cases */

/* Regression: #773. exit(-1) reaches the kernel as a sign-extended slot, the
 * only form syscall_arg_i32 accepts; a zero-extended one is refused with
 * WASMOS_INVAL and the wrapper's re-issue loop never ends. */
static void test_exit_wrappers_deliver_a_negative_status(void) {
    reset();
    g_trap_budget = 1;
    if (setjmp(g_trap_unwind) == 0) {
        wasmos_sys_exit(-1);
    }
    CHECK(g_last_trap_result == 0, "EXIT with status -1 is accepted");
    CHECK(g_exit_status_sets == 1 && g_exit_status == -1, "the process exits with status -1");

    reset();
    g_trap_budget = 1;
    if (setjmp(g_trap_unwind) == 0) {
        wasmos_sys_thread_exit(-7);
    }
    CHECK(g_last_trap_result == 0, "THREAD_EXIT with status -7 is accepted");
    CHECK(g_exit_status_sets == 1 && g_exit_status == -7, "the thread exits with status -7");

    reset();
    g_trap_budget = 1;
    if (setjmp(g_trap_unwind) == 0) {
        wasmos_sys_exit(3);
    }
    CHECK(g_last_trap_result == 0 && g_exit_status == 3, "a positive status is unchanged");
}

/* A message endpoint owned by `context_id`, made behind the syscall layer. */
static uint32_t endpoint_of(uint32_t context_id) {
    uint32_t ep = IPC_ENDPOINT_NONE;
    CHECK(ipc_endpoint_create(context_id, &ep) == IPC_OK, "fixture endpoint");
    return ep;
}

static ipc_message_t message_from(uint32_t source, uint32_t destination, uint32_t arg0) {
    ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = 0x700u;
    m.source = source;
    m.destination = destination;
    m.request_id = 9u;
    m.arg0 = arg0;
    return m;
}

static void test_a_wide_argument_slot_is_refused(void) {
    reset();
    g_sn.policy_allowed = ~0u;
    wasmos_sysret2_t r = raw6(WASMOS_SYSCALL_IO_IN8, WIDE_ARG, 0xAAAA, 0xBBBB, 0);
    CHECK(r.r0 == WASMOS_INVAL && r.r1 == 0, "io_in8: a wide port is INVAL, result2 0");
    r = raw6(WASMOS_SYSCALL_XFER_BUFFER_ACQUIRE, WIDE_ARG, 4096, 0xCCCC, 0);
    CHECK(r.r0 == WASMOS_INVAL && r.r1 == 0, "xfer_buffer_acquire: a wide kind is INVAL");
    r = raw6(WASMOS_SYSCALL_XFER_BUFFER_ACQUIRE, BUFFER_KIND_TRANSFER, 0xFFFFFFFF00001000ull, 0, 0);
    CHECK(r.r0 == WASMOS_INVAL, "xfer_buffer_acquire: a sign-extended size is INVAL");
    r = raw6(WASMOS_SYSCALL_VM_MAP, WIDE_ARG, 0, 0, 0);
    CHECK(r.r0 == WASMOS_INVAL, "vm_map: a wide size is INVAL");
    ipc_message_t m;
    memset(&m, 0, sizeof(m));
    sn_user_range_add(CALLER_CTX, &m, sizeof(m), 1);
    r = raw6(WASMOS_SYSCALL_IPC_RECV, 0, WIDE_ARG, (uint64_t)(uintptr_t)&m, 0);
    CHECK(r.r0 == WASMOS_INVAL, "ipc_recv: a wide endpoint is INVAL");
    r = raw6(WASMOS_SYSCALL_IO_REGION_WRITE, 0, 0, 4, WIDE_ARG);
    CHECK(r.r0 == WASMOS_INVAL, "io_region_write: a wide value is INVAL");
    r = raw6(WASMOS_SYSCALL_DMA_REGION_ALLOC, WIDE_ARG, 0xDDDD, 0xEEEE, 0);
    CHECK(r.r0 == WASMOS_INVAL && r.r1 == 0, "dma_region_alloc: a wide page count is INVAL");
    CHECK(g_sn.core_calls == 0 && g_sn.pfa_allocs == 0, "no refused call reached a layer");
}

static void test_a_missing_caller_is_no_caller(void) {
    reset();
    g_have_proc = 0;
    g_sn.policy_allowed = ~0u;
    char byte = 'x';
    CHECK(wasmos_sys_console_write(&byte, 1) == WASMOS_ERR_KERNEL_NO_CALLER, "console_write");
    CHECK(wasmos_sys_vm_map(4096) == WASMOS_ERR_KERNEL_NO_CALLER, "vm_map");
    CHECK(wasmos_sys_ipc_create_endpoint() == WASMOS_ERR_KERNEL_NO_CALLER, "ipc_create_endpoint");
    wasmos_sysret2_t r = wasmos_sys_io_in8(0x60);
    CHECK(r.r0 == WASMOS_ERR_KERNEL_NO_CALLER && r.r1 == 0, "io_in8, result2 0");
    r = wasmos_sys_xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 4096);
    CHECK(r.r0 == WASMOS_ERR_KERNEL_NO_CALLER && r.r1 == 0, "xfer_buffer_acquire, result2 0");
    CHECK(g_sn.core_calls == 0 && g_sn.console_len == 0, "no layer ran without a caller");
    CHECK(wasmos_sys_sched_ticks() == 0x34567890, "sched_ticks needs no caller: low 32 tick bits");
    CHECK(wasmos_sys_clock_monotonic_ns() == 0x123456789ABCll,
          "clock_monotonic_ns needs no caller: all 64 bits of timer_now_ns");
}

/* Decision 3 of #175: the context-id parameters of the native API are not
 * read. A caller naming another context there acts as itself. */
static void test_a_forged_context_id_has_no_effect(void) {
    reset();
    const uint32_t theirs = endpoint_of(OTHER_CTX);
    const int64_t mine_rc = wasmos_sys_ipc_create_endpoint();
    CHECK(mine_rc > 0, "the caller creates an endpoint");
    const uint32_t mine = (uint32_t)mine_rc;
    uint32_t owner = 0;
    CHECK(ipc_endpoint_owner(mine, &owner) == IPC_OK && owner == CALLER_CTX,
          "the endpoint belongs to the calling context");

    ipc_message_t queued = message_from(theirs, theirs, 0x5EC2E7u);
    CHECK(ipc_send_from(OTHER_CTX, theirs, &queued) == IPC_OK, "fixture: a message for the peer");

    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    sn_user_range_add(CALLER_CTX, &got, sizeof(got), 1);
    CHECK(wasmos_sys_ipc_recv(OTHER_CTX, theirs, &got) == IPC_ERR_PERM,
          "ipc_recv naming the owner's context is still refused");
    CHECK(got.arg0 == 0, "nothing of the peer's message reached the caller");
    ipc_message_t still;
    CHECK(ipc_recv_for(OTHER_CTX, theirs, &still) == IPC_OK && still.arg0 == 0x5EC2E7u,
          "the peer's message is still queued for the peer");

    /* A message that claims the peer's endpoint as its source. */
    ipc_message_t forged = message_from(theirs, mine, 1u);
    sn_user_range_add(CALLER_CTX, &forged, sizeof(forged), 0);
    CHECK(wasmos_sys_ipc_send(OTHER_CTX, mine, &forged) == IPC_ERR_PERM,
          "ipc_send naming the peer's context cannot use the peer's source");
    CHECK(ipc_recv_for(CALLER_CTX, mine, &still) == IPC_EMPTY, "nothing was sent");

    CHECK(wasmos_sys_ipc_wait(OTHER_CTX, theirs, 1) == IPC_ERR_PERM, "ipc_wait is refused");
    CHECK(wasmos_sys_ipc_peer_await(OTHER_CTX, theirs, mine) == IPC_ERR_PERM,
          "ipc_peer_await on the peer's waiter is refused");

    /* A set made while naming the peer's context is the caller's, not the
     * peer's. */
    uint32_t watch[1] = {mine};
    sn_user_range_add(CALLER_CTX, watch, sizeof(watch), 0);
    wasmos_sysret2_t r = wasmos_sys_ipc_select_listen(OTHER_CTX, watch, 1);
    CHECK(r.r0 == 0 && r.r1 != 0, "ipc_select_listen naming the peer's context makes a set");
    CHECK(ipc_select_add((uint32_t)r.r1, theirs, OTHER_CTX) == IPC_ERR_PERM,
          "which the peer's context does not own");
    CHECK(ipc_select_add((uint32_t)r.r1, mine, CALLER_CTX) == IPC_OK, "and the caller's does");
    ipc_select_destroy((uint32_t)r.r1, CALLER_CTX);

    uint32_t their_set = 0;
    CHECK(ipc_select_create(OTHER_CTX, &their_set) == IPC_OK, "fixture: the peer's select set");
    r = wasmos_sys_ipc_select_wait(their_set, OTHER_CTX, 1);
    CHECK(r.r0 == IPC_ERR_PERM && r.r1 == 0, "ipc_select_wait on the peer's set is refused");
    CHECK(wasmos_sys_ipc_select_destroy(their_set, OTHER_CTX) == 0, "ipc_select_destroy returns 0");
    CHECK(ipc_select_add(their_set, theirs, OTHER_CTX) == IPC_OK,
          "and the peer's set still exists");
    ipc_select_destroy(their_set, OTHER_CTX);

    /* The same garbage in the slot does not stop a call on the caller's own
     * objects: the slot is not read at all. */
    ipc_message_t own = message_from(mine, mine, 0xABCDu);
    sn_user_range_add(CALLER_CTX, &own, sizeof(own), 0);
    CHECK(wasmos_sys_ipc_send(OTHER_CTX, mine, &own) == 0, "ipc_send on the caller's endpoint");
    watch[0] = mine;
    r = wasmos_sys_ipc_select_listen(0xFFFFFFFFu, watch, 1);
    CHECK(r.r0 == 0 && r.r1 != 0, "ipc_select_listen on the caller's endpoint yields a set");
    const uint32_t my_set = (uint32_t)r.r1;
    r = wasmos_sys_ipc_select_wait(my_set, OTHER_CTX, 1);
    CHECK(r.r0 == 0 && (uint32_t)r.r1 == mine, "ipc_select_wait reports the ready endpoint");
    CHECK(wasmos_sys_ipc_wait(0, mine, 1) == 0, "ipc_wait sees the queued message");
    CHECK(wasmos_sys_ipc_recv(OTHER_CTX, mine, &got) == 0 && got.arg0 == 0xABCDu,
          "ipc_recv delivers the caller's own message");
    CHECK(wasmos_sys_ipc_select_destroy(my_set, OTHER_CTX) == 0, "destroy the caller's set");
    uint32_t ready = 0;
    CHECK(ipc_select_wait(my_set, CALLER_CTX, &ready, 1) == IPC_ERR_NOENT,
          "the caller's set is gone");

    /* An ignored slot is not width-checked either. */
    wasmos_sysret2_t raw = raw6(WASMOS_SYSCALL_IPC_PEER_AWAIT, WIDE_ARG, mine, theirs, 0);
    CHECK(raw.r0 == 0, "a wide value in an ignored slot is accepted");
}

static void test_a_bad_pointer_is_refused_before_any_effect(void) {
    reset();
    g_sn.policy_allowed = ~0u;
    const uint32_t mine = endpoint_of(CALLER_CTX);
    ipc_message_t queued = message_from(mine, mine, 0x77u);
    CHECK(ipc_send_from(CALLER_CTX, mine, &queued) == IPC_OK, "fixture: a queued message");

    ipc_message_t got;
    memset(&got, 0, sizeof(got));
    CHECK(wasmos_sys_ipc_recv(0, mine, &got) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "ipc_recv into memory outside every region is BAD_POINTER");
    sn_user_range_add(CALLER_CTX, &got, sizeof(got), 0);
    CHECK(wasmos_sys_ipc_recv(0, mine, &got) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "ipc_recv into a read-only region is BAD_POINTER");
    CHECK(wasmos_sys_ipc_recv(0, mine, 0) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "ipc_recv into NULL is BAD_POINTER");
    ipc_message_t still;
    CHECK(ipc_recv_for(CALLER_CTX, mine, &still) == IPC_OK && still.arg0 == 0x77u,
          "the refused receives dequeued nothing");

    /* Another context's region does not make the caller's pointer good. */
    ipc_message_t out = message_from(mine, mine, 1u);
    sn_user_range_add(OTHER_CTX, &out, sizeof(out), 1);
    CHECK(wasmos_sys_ipc_send(OTHER_CTX, mine, &out) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "ipc_send from memory only another context may read is BAD_POINTER");
    CHECK(ipc_recv_for(CALLER_CTX, mine, &still) == IPC_EMPTY, "and nothing was sent");

    char text[4] = "abc";
    CHECK(wasmos_sys_console_write(text, 3) == WASMOS_ERR_KERNEL_BAD_POINTER, "console_write");
    CHECK(g_sn.console_len == 0, "nothing was written");
    CHECK(wasmos_sys_console_read(text, 3) == WASMOS_ERR_KERNEL_BAD_POINTER, "console_read");
    g_sn.early_log = "0123456789";
    g_sn.early_log_len = 10;
    CHECK(wasmos_sys_early_log_copy(text, 0, 3) == WASMOS_ERR_KERNEL_BAD_POINTER, "early_log_copy");
    CHECK(text[0] == 'a', "the buffer is untouched");

    framebuffer_info_t info;
    CHECK(wasmos_sys_framebuffer_info(&info) == WASMOS_ERR_KERNEL_BAD_POINTER, "framebuffer_info");
    wasmos_spawn_info_t si;
    char args[8];
    sn_user_range_add(CALLER_CTX, args, sizeof(args), 1);
    CHECK(wasmos_sys_spawn_info(&si, args, sizeof(args)) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "spawn_info with an unwritable record");
    CHECK(g_sn.core_calls == 0, "no refused call reached a layer");

    uint32_t watch[2] = {mine, mine};
    wasmos_sysret2_t r = wasmos_sys_ipc_select_listen(0, watch, 2);
    CHECK(r.r0 == WASMOS_ERR_KERNEL_BAD_POINTER && r.r1 == 0, "ipc_select_listen id array");

    /* The accessor itself refusing after the range check passed: a page that
     * has no frame the kernel can hold. */
    sn_user_range_add(CALLER_CTX, &info, sizeof(info), 1);
    g_sn.user_copy_rc = WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE;
    CHECK(wasmos_sys_framebuffer_info(&info) == WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE,
          "the accessor's refusal reaches the caller unchanged");
}

static void test_console_calls(void) {
    reset();
    char text[300];
    for (unsigned i = 0; i < sizeof(text); ++i) {
        text[i] = (char)('a' + (i % 26u));
    }
    sn_user_range_add(CALLER_CTX, text, sizeof(text), 1);
    CHECK(wasmos_sys_console_write(text, sizeof(text)) == 0, "console_write of 300 bytes");
    CHECK(g_sn.console_len == sizeof(text) && memcmp(g_sn.console, text, sizeof(text)) == 0,
          "every byte reaches the console in order");
    CHECK(wasmos_sys_console_write(text, 0) == 0 && g_sn.console_len == sizeof(text),
          "a zero length writes nothing and succeeds");
    CHECK(wasmos_sys_console_write(text, 0x80000000u) == WASMOS_INVAL,
          "a length above INT32_MAX is INVAL");

    char in[8];
    memset(in, '#', sizeof(in));
    sn_user_range_add(CALLER_CTX, in, sizeof(in), 1);
    g_sn.serial_input = "xyz";
    CHECK(wasmos_sys_console_read(in, 2) == 2 && in[0] == 'x' && in[1] == 'y' && in[2] == '#',
          "console_read stores at most len bytes");
    CHECK(g_sn.serial_taken == 2, "and takes no byte it does not store");
    CHECK(wasmos_sys_console_read(in, 8) == 1 && in[0] == 'z', "the rest follows");
    CHECK(wasmos_sys_console_read(in, 8) == 0, "nothing pending reads 0");
    CHECK(wasmos_sys_console_read(in, 0) == WASMOS_INVAL, "len 0 is INVAL");

    /* The refusal of a value precedes the refusal of a pointer
     * (abi/syscalls.yaml, `precheck`). */
    int outside = 0;
    g_sn.serial_input = "q";
    g_sn.serial_taken = 0;
    CHECK(wasmos_sys_console_read(ptr_cast(char, &outside), 0x80000000u) == WASMOS_INVAL,
          "len above INT32_MAX is INVAL, also with a buffer the caller may not write");
    CHECK(wasmos_sys_console_read(ptr_cast(char, &outside), 0) == WASMOS_INVAL, "and so is len 0");
    CHECK(wasmos_sys_console_read(ptr_cast(char, &outside), 1) == WASMOS_ERR_KERNEL_BAD_POINTER &&
              g_sn.serial_taken == 0,
          "a valid len with that buffer is BAD_POINTER and takes no byte");

    /* A page that goes away during the read: the bytes stored before it are
     * consumed from the console, so their count is the answer. */
    memset(in, '#', sizeof(in));
    g_sn.serial_input = "abcd";
    g_sn.serial_taken = 0;
    g_sn.user_copy_rc = WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE;
    g_sn.user_write_ok_first = g_sn.user_writes + 2u;
    CHECK(wasmos_sys_console_read(in, 4) == 2 && in[0] == 'a' && in[1] == 'b' && in[2] == '#',
          "a write that fails after two bytes returns 2");
    g_sn.serial_input = "e";
    g_sn.serial_taken = 0;
    g_sn.user_write_ok_first = 0;
    CHECK(wasmos_sys_console_read(in, 4) == WASMOS_ERR_KERNEL_USER_PAGE_UNAVAILABLE,
          "a write that fails on the first byte returns the accessor's code");
    g_sn.user_copy_rc = 0;
}

/* Decision 5 of #175: the framebuffer calls and the FRAMEBUFFER buffer kind
 * need `mmio.map`, and registering the console endpoint also needs the
 * endpoint and the framebuffer object to be the caller's own. */
static void test_framebuffer_calls_need_mmio_map(void) {
    reset();
    framebuffer_info_t info;
    memset(&info, 0x11, sizeof(info));
    sn_user_range_add(CALLER_CTX, &info, sizeof(info), 1);
    const uint32_t mine = endpoint_of(CALLER_CTX);
    g_sn.owns_framebuffer_object = 1;

    CHECK(wasmos_sys_framebuffer_info(&info) == WASMOS_ERR_KERNEL_NOT_AUTHORIZED,
          "framebuffer_info without mmio.map");
    CHECK(info.framebuffer_width == 0x11111111u, "the record is not written");
    CHECK(wasmos_sys_framebuffer_pixel(1, 2, 3) == WASMOS_ERR_KERNEL_NOT_AUTHORIZED,
          "framebuffer_pixel without mmio.map");
    CHECK(wasmos_sys_framebuffer_set_geometry(640, 480, 640) == WASMOS_ERR_KERNEL_NOT_AUTHORIZED,
          "framebuffer_set_geometry without mmio.map");
    CHECK(wasmos_sys_console_register_fb(0, mine) == WASMOS_ERR_KERNEL_NOT_AUTHORIZED,
          "console_register_fb without mmio.map");
    wasmos_sysret2_t r = wasmos_sys_xfer_buffer_acquire(BUFFER_KIND_FRAMEBUFFER, 4096);
    CHECK(r.r0 == WASMOS_ERR_KERNEL_NOT_AUTHORIZED && r.r1 == 0,
          "acquiring the FRAMEBUFFER kind without mmio.map");
    CHECK(g_sn.core_calls == 0 && g_sn.fb_endpoint_sets == 0, "no refused call reached a layer");
    CHECK(g_sn.policy_context == CALLER_CTX, "the capability asked about is the caller's");

    g_sn.core_virt = 0x8400000000ull;
    g_sn.core_id = 5;
    r = wasmos_sys_xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 4096);
    CHECK(r.r0 == 0x8400000000ll && r.r1 == 5, "the TRANSFER kind needs no mmio.map");

    g_sn.policy_allowed = 1u << POLICY_ACTION_MMIO_MAP;
    g_sn.fb_info.framebuffer_width = 1024;
    g_sn.fb_info.framebuffer_height = 768;
    CHECK(wasmos_sys_framebuffer_info(&info) == 0 && info.framebuffer_width == 1024 &&
              info.framebuffer_height == 768,
          "framebuffer_info with mmio.map stores the record");
    CHECK(wasmos_sys_framebuffer_pixel(1, 2, 3) == 0 && g_sn.core_args[0] == 1 &&
              g_sn.core_args[1] == 2 && g_sn.core_args[2] == 3,
          "framebuffer_pixel with mmio.map");
    g_sn.fb_rc = WASMOS_ERR_FRAMEBUFFER_NOT_PRESENT;
    CHECK(wasmos_sys_framebuffer_info(&info) == WASMOS_ERR_FRAMEBUFFER_NOT_PRESENT,
          "the framebuffer layer's refusal passes through");
    g_sn.fb_rc = 0;
    g_sn.core_rc = WASMOS_ERR_KERNEL_NOT_AUTHORIZED;
    CHECK(wasmos_sys_framebuffer_set_geometry(640, 480, 640) == WASMOS_ERR_KERNEL_NOT_AUTHORIZED &&
              g_sn.core_context == CALLER_CTX,
          "set_geometry asks the core about the caller's context");
    g_sn.core_rc = 0;
    r = wasmos_sys_xfer_buffer_acquire(BUFFER_KIND_FRAMEBUFFER, 4096);
    CHECK(r.r0 == 0x8400000000ll && g_sn.core_args[0] == BUFFER_KIND_FRAMEBUFFER,
          "the FRAMEBUFFER kind with mmio.map");

    CHECK(wasmos_sys_console_register_fb(0, IPC_ENDPOINT_NONE) == WASMOS_INVAL,
          "console_register_fb: the null endpoint is INVAL");
    const uint32_t theirs = endpoint_of(OTHER_CTX);
    CHECK(wasmos_sys_console_register_fb(OTHER_CTX, theirs) == WASMOS_ERR_KERNEL_NOT_AUTHORIZED,
          "console_register_fb: another process's endpoint, with its context forged");
    g_sn.owns_framebuffer_object = 0;
    CHECK(wasmos_sys_console_register_fb(0, mine) == WASMOS_ERR_KERNEL_NOT_AUTHORIZED,
          "console_register_fb: a caller that does not own the framebuffer object");
    CHECK(g_sn.fb_endpoint_sets == 0, "no refusal recorded an endpoint");
    g_sn.owns_framebuffer_object = 1;
    CHECK(wasmos_sys_console_register_fb(0, mine) == 0 && g_sn.fb_endpoint == mine &&
              g_sn.fb_endpoint_sets == 1,
          "console_register_fb by the framebuffer's owner records the endpoint");
}

static void test_port_and_register_io(void) {
    reset();
    g_sn.core_value = 0xFFu;
    wasmos_sysret2_t r = wasmos_sys_io_in8(0x3F8);
    CHECK(r.r0 == 0 && r.r1 == 0xFF, "io_in8: status 0 beside the value 0xFF");
    CHECK(g_sn.core_context == CALLER_CTX && g_sn.core_args[0] == 0x3F8 && g_sn.core_args[1] == 1,
          "io_in8 is a 1-byte access for the caller's context");
    g_sn.core_value = 0xBEEFu;
    r = wasmos_sys_io_in16(0x1F0);
    CHECK(r.r0 == 0 && r.r1 == 0xBEEF && g_sn.core_args[1] == 2, "io_in16 is a 2-byte access");
    g_sn.core_rc = WASMOS_ERR_IO_NOT_AUTHORIZED;
    r = wasmos_sys_io_in8(0x60);
    CHECK(r.r0 == WASMOS_ERR_IO_NOT_AUTHORIZED && r.r1 == 0,
          "an unauthorized port read carries no value");
    CHECK(wasmos_sys_io_out8(0x60, 0x12) == WASMOS_ERR_IO_NOT_AUTHORIZED, "io_out8 refusal");
    g_sn.core_rc = 0;
    CHECK(wasmos_sys_io_out16(0x1F0, 0x1234) == 0 && g_sn.core_args[0] == 0x1F0 &&
              g_sn.core_args[1] == 2 && g_sn.core_args[2] == 0x1234,
          "io_out16 passes port, width and value");

    g_sn.core_value = 0xCAFEF00Du;
    r = wasmos_sys_io_region_read(1, 0x10, 4);
    CHECK(r.r0 == 0 && (uint32_t)r.r1 == 0xCAFEF00Du && g_sn.core_context == CALLER_CTX,
          "io_region_read: the value beside status 0");
    g_sn.core_rc = WASMOS_ERR_IO_OUT_OF_WINDOW;
    r = wasmos_sys_io_region_read(1, 0x10000, 4);
    CHECK(r.r0 == WASMOS_ERR_IO_OUT_OF_WINDOW && r.r1 == 0,
          "an access outside the window carries no value");
    CHECK(wasmos_sys_io_region_write(1, 0x10000, 4, 7) == WASMOS_ERR_IO_OUT_OF_WINDOW &&
              g_sn.core_args[3] == 7,
          "io_region_write refusal passes through");
}

static void test_transfer_buffer_calls(void) {
    reset();
    g_sn.core_rc = WASMOS_FULL;
    wasmos_sysret2_t r = wasmos_sys_xfer_buffer_acquire(BUFFER_KIND_TRANSFER, 8192);
    CHECK(r.r0 == WASMOS_FULL && r.r1 == 0, "a refused acquire carries no buffer id");
    CHECK(g_sn.core_context == CALLER_CTX && g_sn.core_args[1] == 8192, "acquire for the caller");
    CHECK(wasmos_sys_xfer_buffer_map_borrowed(BUFFER_KIND_TRANSFER, 3, 4) == WASMOS_FULL,
          "map_borrowed refusal");
    g_sn.core_rc = 0;
    g_sn.core_virt = 0x8401000000ull;
    CHECK(wasmos_sys_xfer_buffer_map_borrowed(BUFFER_KIND_TRANSFER, 3, 4) == 0x8401000000ll &&
              g_sn.core_args[1] == 3 && g_sn.core_args[2] == 4,
          "map_borrowed returns the 64-bit mapping address");
    g_sn.core_id = 0x80000001u;
    CHECK(wasmos_sys_xfer_buffer_borrow(9, 3, BUFFER_BORROW_READ) == 0x80000001ll,
          "a borrow id above INT32_MAX is a datum, not an error");
    CHECK(wasmos_sys_xfer_buffer_lent_borrow(3, 9, BUFFER_BORROW_READ) == 0x80000001ll &&
              g_sn.core_args[0] == 3 && g_sn.core_args[1] == 9,
          "lent_borrow returns the borrow id");
    g_sn.core_value = 12288;
    CHECK(wasmos_sys_xfer_buffer_borrowed_size(4) == 12288, "borrowed_size");
    CHECK(wasmos_sys_xfer_buffer_borrow(9, 3, BUFFER_BORROW_READ | BUFFER_BORROW_OFFER) ==
                  0x80000001ll &&
              g_sn.core_args[2] == (BUFFER_BORROW_READ | BUFFER_BORROW_OFFER),
          "borrow hands OFFER to the core");
    CHECK(wasmos_sys_xfer_buffer_lent_borrow_context(3, 0x1234u, BUFFER_BORROW_WRITE) ==
                  0x80000001ll &&
              g_sn.core_context == CALLER_CTX && g_sn.core_args[0] == 3 &&
              g_sn.core_args[1] == 0x1234u && g_sn.core_args[2] == BUFFER_BORROW_WRITE,
          "lent_borrow_context asks for the caller by the lender's context");
    CHECK(wasmos_sys_xfer_buffer_borrow_size(4) == 12288 && g_sn.core_context == CALLER_CTX &&
              g_sn.core_args[0] == 4,
          "borrow_size answers for the caller's borrow");
    g_sn.core_rc = WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    CHECK(wasmos_sys_xfer_buffer_borrow_size(4) == WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW,
          "borrow_size refusal passes through");
    g_sn.core_rc = WASMOS_ERR_XFER_BUFFER_NOT_LENDER;
    CHECK(wasmos_sys_xfer_buffer_lent_borrow_context(3, 0x1234u, BUFFER_BORROW_READ) ==
              WASMOS_ERR_XFER_BUFFER_NOT_LENDER,
          "lent_borrow_context refusal passes through");
    g_sn.core_rc = 0;
    g_sn.core_rc = WASMOS_ERR_XFER_BUFFER_NOT_MAPPED;
    CHECK(wasmos_sys_xfer_buffer_unmap_borrowed(4) == WASMOS_ERR_XFER_BUFFER_NOT_MAPPED,
          "unmap_borrowed refusal");
    CHECK(wasmos_sys_xfer_buffer_release(3) == WASMOS_ERR_XFER_BUFFER_NOT_MAPPED, "release");
    g_sn.core_rc = WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    CHECK(wasmos_sys_xfer_buffer_unborrow(4) == WASMOS_ERR_XFER_BUFFER_NOT_FOUND, "unborrow");
    CHECK(wasmos_sys_xfer_buffer_borrow(9, 3, BUFFER_BORROW_READ) ==
              WASMOS_ERR_XFER_BUFFER_NOT_FOUND,
          "borrow refusal");
    CHECK(g_sn.core_context == CALLER_CTX, "every call acted for the caller's context");
}

static void test_vm_map_and_unmap(void) {
    reset();
    CHECK(wasmos_sys_vm_map(0) == WASMOS_INVAL && g_sn.pfa_allocs == 0, "vm_map(0) is INVAL");
    g_sn.region_base = MM_USER_NATIVE_HEAP_BASE + 0x3000u;
    CHECK(wasmos_sys_vm_map(0x2001) == (int64_t)(MM_USER_NATIVE_HEAP_BASE + 0x3000u),
          "vm_map returns the region's user address");
    CHECK(g_sn.region_reserves == 1 && g_sn.region_pages == 3 &&
              g_sn.region_window == MM_USER_NATIVE_HEAP_BASE && g_sn.core_context == CALLER_CTX,
          "three pages reserved in the caller's heap window");
    CHECK(g_sn.region_flags ==
              (MEM_REGION_FLAG_READ | MEM_REGION_FLAG_WRITE | MEM_REGION_FLAG_USER),
          "as user read-write memory");
    /* The call reserves; a page gets its frame at first touch (memory.h,
     * mm_user_region_reserve; tests/unit/test_mm_user_access.c). */
    CHECK(wasmos_sys_vm_map(0xFFFFFFFFu) == (int64_t)(MM_USER_NATIVE_HEAP_BASE + 0x3000u) &&
              g_sn.region_pages == 0x100000u,
          "the largest size is a reservation like any other");
    CHECK(g_sn.pfa_allocs == 0 && g_sn.region_places == 0,
          "vm_map allocates no frame, whatever the size");
    g_sn.region_rc = WASMOS_ERR_KERNEL_NO_WINDOW;
    CHECK(wasmos_sys_vm_map(4096) == WASMOS_ERR_KERNEL_NO_WINDOW, "a window refusal is passed on");
    g_sn.region_rc = WASMOS_NOMEM;
    CHECK(wasmos_sys_vm_map(4096) == WASMOS_NOMEM, "and so is a region record that cannot be had");

    reset();
    int local = 0;
    CHECK(wasmos_sys_vm_unmap(&local, 4096) == WASMOS_INVAL, "an address outside the window");
    CHECK(wasmos_sys_vm_unmap(ptr_cast(void, MM_USER_NATIVE_HEAP_BASE), 0) == WASMOS_INVAL,
          "a zero size");
    CHECK(g_sn.region_removes == 0, "neither reached the region table");
    g_sn.region_rc = WASMOS_NOENT;
    CHECK(wasmos_sys_vm_unmap(ptr_cast(void, MM_USER_NATIVE_HEAP_BASE + 0x3000u), 4096) ==
              WASMOS_NOENT,
          "an unknown allocation is NOENT");
    CHECK(g_sn.region_removed_base == MM_USER_NATIVE_HEAP_BASE + 0x3000u &&
              g_sn.core_context == CALLER_CTX,
          "the removal names the caller's context");
}

static void test_dma_region_alloc(void) {
    reset();
    g_sn.core_rc = WASMOS_ERR_DMA_DENY;
    wasmos_sysret2_t r = wasmos_sys_dma_region_alloc(2);
    CHECK(r.r0 == WASMOS_ERR_DMA_DENY && r.r1 == 0, "without dma.buffer: DENY, no address");
    CHECK(g_sn.core_context == CALLER_CTX && g_sn.region_places == 0,
          "the gate saw the caller's context and nothing was mapped");
    g_sn.core_rc = 0;
    g_sn.region_base = MM_USER_NATIVE_DMA_BASE;
    r = wasmos_sys_dma_region_alloc(2);
    CHECK(r.r0 == (int64_t)MM_USER_NATIVE_DMA_BASE && r.r1 != 0,
          "the user address beside the physical base");
    CHECK(g_sn.region_window == MM_USER_NATIVE_DMA_BASE && g_sn.region_pages == 2 &&
              g_sn.region_owned == 1 && g_sn.placed_frames_were_zero,
          "two zeroed owned pages in the DMA window");
    g_sn.region_rc = WASMOS_NOMEM;
    r = wasmos_sys_dma_region_alloc(1);
    CHECK(r.r0 == WASMOS_NOMEM && r.r1 == 0 && g_sn.dma_unreserves == 1,
          "a mapping failure returns the reservation and no address");
}

static void test_spawn_info(void) {
    reset();
    wasmos_spawn_info_t si;
    char args[8];
    memset(&si, 0, sizeof(si));
    memset(args, '#', sizeof(args));
    sn_user_range_add(CALLER_CTX, &si, sizeof(si), 1);
    sn_user_range_add(CALLER_CTX, args, sizeof(args), 1);
    g_proc.spawn_info_buffer_id = 31;

    g_sn.core_rc = WASMOS_NOENT;
    CHECK(wasmos_sys_spawn_info(&si, args, sizeof(args)) == WASMOS_NOENT && args[0] == '#',
          "a process without a startup record: NOENT, nothing stored");
    g_sn.core_rc = 0;
    g_sn.spawn_view.header.magic = WASMOS_SPAWN_INFO_MAGIC;
    g_sn.spawn_view.header.proc_endpoint = 12;
    g_sn.spawn_view.header.args_len = 6;
    g_sn.spawn_view.args = (const uint8_t*)"ab\0cd";
    g_sn.spawn_view.args_whole_len = 3;
    CHECK(wasmos_sys_spawn_info(&si, args, sizeof(args)) == 0, "spawn_info");
    CHECK(g_sn.core_context == CALLER_CTX && g_sn.spawn_buffer_id == 31 &&
              g_sn.core_args[0] == sizeof(args),
          "it reads the caller's own spawn-info buffer");
    CHECK(si.magic == WASMOS_SPAWN_INFO_MAGIC && si.proc_endpoint == 12 && si.args_len == 6,
          "the record is stored with the list's full length");
    CHECK(memcmp(args, "ab\0\0\0\0\0\0", 8) == 0, "whole arguments, then zeros to args_cap");
    memset(args, '#', sizeof(args));
    CHECK(wasmos_sys_spawn_info(&si, 0, 0) == 0 && args[0] == '#',
          "args_cap 0 stores the record only");
}

static void test_early_log(void) {
    reset();
    char log[600];
    for (unsigned i = 0; i < sizeof(log); ++i) {
        log[i] = (char)('A' + (i % 23u));
    }
    g_sn.early_log = log;
    g_sn.early_log_len = sizeof(log);
    CHECK(wasmos_sys_early_log_size() == 600, "early_log_size");
    char out[512];
    memset(out, 0, sizeof(out));
    sn_user_range_add(CALLER_CTX, out, sizeof(out), 1);
    CHECK(wasmos_sys_early_log_copy(out, 10, 500) == 0 && memcmp(out, log + 10, 500) == 0 &&
              out[500] == 0,
          "exactly len bytes from offset");
    CHECK(wasmos_sys_early_log_copy(out, 590, 11) == WASMOS_INVAL, "a range past the end");
    CHECK(wasmos_sys_early_log_copy(out, 601, 0) == WASMOS_INVAL, "an offset past the end");
    CHECK(wasmos_sys_early_log_copy(0, 600, 0) == 0, "len 0 needs no buffer");

    /* The refusal of a value precedes the refusal of a pointer. */
    int outside = 0;
    CHECK(wasmos_sys_early_log_copy(&outside, 590, 11) == WASMOS_INVAL,
          "a range past the end is INVAL, also with a dst the caller may not write");
    CHECK(wasmos_sys_early_log_copy(&outside, 601, 0) == WASMOS_INVAL,
          "and so is an offset past the end");
    CHECK(wasmos_sys_early_log_copy(&outside, 0, 4) == WASMOS_ERR_KERNEL_BAD_POINTER,
          "a range inside the log with that dst is BAD_POINTER");
}

static void test_endpoint_queries(void) {
    reset();
    const uint32_t theirs = endpoint_of(OTHER_CTX);
    wasmos_sysret2_t r = wasmos_sys_ipc_endpoint_owner(theirs);
    CHECK(r.r0 == 0 && r.r1 == OTHER_CTX, "ipc_endpoint_owner: the owner beside status 0");
    r = wasmos_sys_ipc_endpoint_owner(0x7FFFFFF0u);
    CHECK(r.r0 == IPC_ERR_NOENT && r.r1 == 0, "an unknown endpoint: NOENT and no owner");
    g_sn.core_rc = 1;
    CHECK(wasmos_sys_ipc_endpoint_has_cap(theirs, 2) == 1 && g_sn.core_args[0] == theirs &&
              g_sn.core_args[1] == 2,
          "ipc_endpoint_has_cap passes the core's answer");
    g_sn.core_rc = WASMOS_NOENT;
    CHECK(wasmos_sys_ipc_endpoint_has_cap(theirs, 2) == WASMOS_NOENT, "and its refusal");

    uint32_t watch[IPC_SELECT_EPS_MAX + 1u];
    for (unsigned i = 0; i < IPC_SELECT_EPS_MAX + 1u; ++i) {
        watch[i] = theirs;
    }
    sn_user_range_add(CALLER_CTX, watch, sizeof(watch), 0);
    r = wasmos_sys_ipc_select_listen(0, watch, 0);
    CHECK(r.r0 == IPC_ERR_INVALID && r.r1 == 0, "ipc_select_listen: count 0");
    r = wasmos_sys_ipc_select_listen(0, watch, IPC_SELECT_EPS_MAX + 1u);
    CHECK(r.r0 == IPC_ERR_INVALID && r.r1 == 0, "ipc_select_listen: more than the set holds");
}

/* The doorbell calls (docs/architecture/09-process-and-ipc.md, "Notify Grants:
 * Peer Doorbells"): the caller's notification endpoint, a grant to the peer,
 * the peer's ring, and the take; the context slots are not read. */
static void test_doorbell_calls(void) {
    reset();
    const uint32_t theirs = endpoint_of(OTHER_CTX);
    const int64_t bell_rc = wasmos_sys_ipc_notification_create();
    CHECK(bell_rc > 0, "ipc_notification_create returns an id");
    const uint32_t bell = (uint32_t)bell_rc;
    uint32_t owner = 0;
    CHECK(ipc_endpoint_owner(bell, &owner) == IPC_OK && owner == CALLER_CTX,
          "the doorbell belongs to the calling context");
    CHECK(ipc_notify_from(OTHER_CTX, bell) == IPC_ERR_PERM, "an ungranted peer cannot ring");

    CHECK(wasmos_sys_ipc_notify_grant(OTHER_CTX, bell, theirs) == 0,
          "ipc_notify_grant names the peer by its endpoint");
    CHECK(ipc_notify_from(OTHER_CTX, bell) == IPC_OK, "the granted peer rings");
    CHECK(wasmos_sys_ipc_notify(bell) == 0, "the owner rings its own doorbell");
    CHECK(wasmos_sys_ipc_notification_take(OTHER_CTX, bell) == 2, "the take reads both rings");
    CHECK(wasmos_sys_ipc_notification_take(OTHER_CTX, bell) == 0, "and cleared them");

    CHECK(wasmos_sys_ipc_notify_revoke(OTHER_CTX, bell, OTHER_CTX) == 0,
          "ipc_notify_revoke names the peer by context");
    CHECK(ipc_notify_from(OTHER_CTX, bell) == IPC_ERR_PERM, "the revoked peer is refused");

    uint32_t their_bell = 0;
    CHECK(ipc_notification_create(OTHER_CTX, &their_bell) == IPC_OK,
          "fixture: the peer's doorbell");
    CHECK(wasmos_sys_ipc_notify_grant(OTHER_CTX, their_bell, bell) == IPC_ERR_PERM,
          "a grant on the peer's doorbell is refused, whatever the context slot says");
    CHECK(wasmos_sys_ipc_notification_take(OTHER_CTX, their_bell) == IPC_ERR_PERM,
          "and so is a take");
    CHECK(wasmos_sys_ipc_notify(their_bell) == IPC_ERR_PERM, "and a ring");
    CHECK(wasmos_sys_ipc_notification_take(OTHER_CTX, theirs) == IPC_ERR_UNSUPPORTED,
          "a message endpoint cannot be taken");
    ipc_endpoints_release_owner(CALLER_CTX);
    ipc_endpoints_release_owner(OTHER_CTX);
}

int main(void) {
    struct {
        const char* name;
        void (*fn)(void);
    } tests[] = {
        {"N1 the exit wrappers deliver a negative status",
         test_exit_wrappers_deliver_a_negative_status},
        {"N2 a wide argument slot is refused", test_a_wide_argument_slot_is_refused},
        {"N3 a missing caller is NO_CALLER", test_a_missing_caller_is_no_caller},
        {"N4 a forged context id has no effect", test_a_forged_context_id_has_no_effect},
        {"N5 a bad pointer is refused before any effect",
         test_a_bad_pointer_is_refused_before_any_effect},
        {"N6 console calls", test_console_calls},
        {"N7 framebuffer calls need mmio.map", test_framebuffer_calls_need_mmio_map},
        {"N8 port and register I/O", test_port_and_register_io},
        {"N9 transfer-buffer calls", test_transfer_buffer_calls},
        {"N10 vm_map and vm_unmap", test_vm_map_and_unmap},
        {"N11 dma_region_alloc", test_dma_region_alloc},
        {"N12 spawn_info", test_spawn_info},
        {"N13 early log", test_early_log},
        {"N14 endpoint queries", test_endpoint_queries},
        {"N15 doorbell calls", test_doorbell_calls},
    };

    ipc_init();
    const int test_count = (int)(sizeof(tests) / sizeof(tests[0]));
    int order[WASMOS_TEST_MAX_CASES];
    const uint64_t seed = wasmos_test_shuffle(order, test_count);

    for (int i = 0; i < test_count; ++i) {
        int before = g_failures;
        printf("  ... %s\n", tests[order[i]].name);
        fflush(stdout);
        wasmos_test_case_begin(tests[order[i]].name);
        tests[order[i]].fn();
        wasmos_test_case_end();
        if (g_failures != before) {
            printf("[fail] %s\n", tests[order[i]].name);
        }
    }
    printf("test_syscall_native: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
