/* test_syscall_errors.c — host tests for the failure statuses the ring-3
 * syscall dispatcher (src/kernel/syscall.c) answers.
 *
 * Every refusal the dispatcher reports crosses into ring 3 as the guest's
 * result register, so each one is a status a peer decodes and must be a
 * distinct generated code from abi/errors.yaml (AGENTS.md; docs/architecture/
 * 34-abi-idl-and-error-model.md). This suite drives syscall_dispatch with a
 * syscall_frame_t per refusal and asserts the exact code it returns, plus the
 * secondary-return register where the call has one.
 *
 * The process, thread and user-mutex layers behind the dispatcher are stubs
 * whose result each case sets: what is under test is what the dispatcher
 * itself answers and what it passes through unchanged, not the layers' own
 * refusal logic (test_process_lifecycle.c covers process_wait and
 * process_thread_spawn_user_internal). ipc.c is the real one, so the IPC
 * cases fail for the reason the kernel would.
 *
 * Built three times: plain, with WASMOS_WASM_RUNTIME_WARP, which adds the
 * WARP_RETURN trampoline, the memory helper and the host-call range the
 * dispatcher intercepts before its switch, and (on an arm64 host) against
 * aarch64's syscall registers.
 *
 * Regression: #727
 * Regression: #761
 */

#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "cpu_local.h"
#include "ipc.h"
#include "process.h"
#include "sched_event.h"
#include "syscall.h"
#include "thread.h"
#include "user_mutex.h"
#include "wasmos_status.h"
#ifdef WASMOS_WASM_RUNTIME_WARP
#include "warp_ring3.h"
#endif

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

static thread_t g_thread;
static process_t g_proc;
static int g_have_proc;
static cpu_local_t g_cpu;
_Thread_local cpu_local_t* g_host_cpu_local;

/* What the stubbed layers answer; each case sets the one it reaches. */
static int g_spawn_rc;
static uint32_t g_spawn_tid;
static int g_detach_rc;
static int g_wait_rc;
static int32_t g_wait_status;
static int g_mutex_rc;

uint64_t timer_ticks(void) {
    return 0;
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
/* No reschedule is ever pending: the calls here return without the exit
 * preemption point yielding (test_syscall_ipc covers that point). */
int process_should_resched(void) {
    return 0;
}
void process_clear_resched(void) {}
int preempt_is_enabled(void) {
    return 1;
}
uint32_t process_current_pid(void) {
    return CALLER_PID;
}
/* Only the caller resolves, and only while a case says it is alive: a NULL
 * here is the "calling process could not be resolved" refusal. */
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
    (void)status;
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
    return g_detach_rc;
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
    if (g_spawn_rc == 0) {
        *out_tid = g_spawn_tid;
    }
    return g_spawn_rc;
}
int process_wait(process_t* p, uint32_t target, int32_t* out) {
    (void)p;
    (void)target;
    if (g_wait_rc == 0 && out) {
        *out = g_wait_status;
    }
    return g_wait_rc;
}
int user_mutex_user_try_lock(uint32_t context_id, uint64_t user_addr, uint32_t tid,
                             user_mutex_state_t* out_state) {
    (void)context_id;
    (void)user_addr;
    (void)tid;
    (void)out_state;
    return g_mutex_rc;
}
int user_mutex_user_unlock(uint32_t context_id, uint64_t user_addr, uint32_t tid,
                           user_mutex_state_t* out_state) {
    (void)context_id;
    (void)user_addr;
    (void)tid;
    (void)out_state;
    return g_mutex_rc;
}

#ifdef WASMOS_WASM_RUNTIME_WARP
/* The WARP host-call dispatch and memory helper, which resolve a call context
 * from the caller's registers (src/kernel/warp/link.cpp, warp_call_ctx). The
 * stubs count their calls and record the host-call id, so a case can assert
 * that a refused caller never reached them. */
#define WARP_DISPATCH_RESULT 0x1234u
#define WARP_HELPER_RESULT 0x0000008000001000ull
static unsigned g_warp_dispatch_calls;
static uint32_t g_warp_dispatch_hc_id;
static unsigned g_warp_helper_calls;
uint32_t warp_ring3_dispatch(uint32_t hc_id, void* frame) {
    (void)frame;
    g_warp_dispatch_calls++;
    g_warp_dispatch_hc_id = hc_id;
    return WARP_DISPATCH_RESULT;
}
uint64_t warp_r3_memory_helper(uint64_t min_linmem_len, uint32_t basedata_len,
                               uint64_t original_linmem_user_va) {
    (void)min_linmem_len;
    (void)basedata_len;
    (void)original_linmem_user_va;
    g_warp_helper_calls++;
    return WARP_HELPER_RESULT;
}
#endif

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
    g_spawn_rc = 0;
    g_spawn_tid = 0;
    g_detach_rc = 0;
    g_wait_rc = 0;
    g_wait_status = 0;
    g_mutex_rc = 0;
#ifdef WASMOS_WASM_RUNTIME_WARP
    g_warp_dispatch_calls = 0;
    g_warp_dispatch_hc_id = 0;
    g_warp_helper_calls = 0;
#endif
}

/* Syscall argument `index`, where the build's architecture passes it. */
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

static syscall_frame_t make_user_syscall(uint64_t number) {
    syscall_frame_t f;
    memset(&f, 0, sizeof(f));
#if defined(WASMOS_ARCH_AARCH64)
    f.x[8] = number;
    f.spsr = AARCH64_SPSR_EL0T;
#else
    f.rax = number;
    f.cs = 0x1Bu; /* ring 3 */
#endif
    return f;
}

/* The whole 64-bit result register, as ring 3 reads it through the libc
 * wrappers' int64_t. An error is sign-extended and a tid zero-extended
 * (docs/architecture/11-ring3-isolation-and-separation.md), so a code compared
 * here must match in all 64 bits: a site that zero-extends a negative code
 * reads as a large positive value and fails. */
static int64_t call(syscall_frame_t* f) {
    return (int64_t)syscall_dispatch(f);
}

/* A syscall argument with bits above 32, which every 32-bit argument refuses. */
#define WIDE_ARG 0x100000001ull

/* ------------------------------------------------------------------ cases */

static void test_a_null_frame_has_no_caller(void) {
    reset();
    CHECK((int64_t)syscall_dispatch(0) == (int64_t)WASMOS_ERR_KERNEL_NO_CALLER,
          "a NULL frame answers kernel.NO_CALLER");
}

static void test_an_unknown_number_is_unknown_syscall(void) {
    reset();
    syscall_frame_t f = make_user_syscall(0xFFu);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL, "number 255 answers UNKNOWN_SYSCALL");
    /* The number register is 64 bits wide; bits above 31 name no call, even
     * when the low half names one (EXIT, NOP). */
    static const uint64_t wide[] = {0x100000002ull, 0x100000000ull, 0x8000000000000001ull};
    for (unsigned i = 0; i < sizeof(wide) / sizeof(wide[0]); ++i) {
        f = make_user_syscall(wide[i]);
        CHECK(call(&f) == WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL,
              "a number with a bit above 31 set answers UNKNOWN_SYSCALL");
    }
#ifndef WASMOS_WASM_RUNTIME_WARP
    /* Without WARP the trampoline numbers name no system call either. */
    f = make_user_syscall(WASMOS_SYSCALL_WARP_RETURN);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL,
          "WARP_RETURN on a non-WARP kernel answers UNKNOWN_SYSCALL");
#endif
}

static void test_exit_refusals(void) {
    static const uint32_t numbers[] = {
        WASMOS_SYSCALL_EXIT, WASMOS_SYSCALL_EXIT_REASON, WASMOS_SYSCALL_THREAD_EXIT};
    for (unsigned i = 0; i < sizeof(numbers) / sizeof(numbers[0]); ++i) {
        reset();
        g_have_proc = 0;
        syscall_frame_t f = make_user_syscall(numbers[i]);
        CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_CALLER, "exit with no caller answers NO_CALLER");
        reset();
        f = make_user_syscall(numbers[i]);
        set_arg(&f, 0, WIDE_ARG);
        CHECK(call(&f) == WASMOS_INVAL, "exit with a non-i32 status answers INVAL");
    }
}

static void test_thread_create_refusals(void) {
    reset();
    g_have_proc = 0;
    syscall_frame_t f = make_user_syscall(WASMOS_SYSCALL_THREAD_CREATE);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_CALLER, "create with no caller answers NO_CALLER");

    reset();
    g_spawn_rc = WASMOS_ERR_PROCESS_THREAD_TABLE_FULL;
    f = make_user_syscall(WASMOS_SYSCALL_THREAD_CREATE);
    CHECK(call(&f) == WASMOS_ERR_PROCESS_THREAD_TABLE_FULL,
          "create passes the spawn's code through");

    reset();
    g_spawn_tid = 17u;
    f = make_user_syscall(WASMOS_SYSCALL_THREAD_CREATE);
    CHECK(call(&f) == 17, "create answers the new tid");

    /* A tid with bit 31 set is zero-extended: positive as int64, upper half 0. */
    reset();
    g_spawn_tid = 0x80000001u;
    f = make_user_syscall(WASMOS_SYSCALL_THREAD_CREATE);
    uint64_t raw = syscall_dispatch(&f);
    CHECK(raw == 0x80000001ull, "create zero-extends a tid with bit 31 set");
    CHECK((raw >> 32) == 0, "the upper 32 bits of a tid are zero");
}

static void test_thread_detach_refusals(void) {
    reset();
    g_have_proc = 0;
    syscall_frame_t f = make_user_syscall(WASMOS_SYSCALL_THREAD_DETACH);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_CALLER, "detach with no caller answers NO_CALLER");

    reset();
    f = make_user_syscall(WASMOS_SYSCALL_THREAD_DETACH);
    set_arg(&f, 0, WIDE_ARG);
    CHECK(call(&f) == WASMOS_INVAL, "detach of a non-u32 tid answers INVAL");

    static const int codes[] = {WASMOS_INVAL,
                                WASMOS_ERR_KERNEL_NO_CALLER,
                                WASMOS_ERR_THREAD_NOT_FOUND,
                                WASMOS_ERR_THREAD_NOT_OWNER,
                                WASMOS_ERR_THREAD_BUSY};
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i) {
        reset();
        g_detach_rc = codes[i];
        f = make_user_syscall(WASMOS_SYSCALL_THREAD_DETACH);
        set_arg(&f, 0, 2u);
        CHECK(call(&f) == codes[i], "detach passes process_thread_detach's code through");
    }
}

static void test_thread_join_without_a_caller_clears_result2(void) {
    reset();
    g_have_proc = 0;
    syscall_frame_t f = make_user_syscall(WASMOS_SYSCALL_THREAD_JOIN);
    arch_syscall_set_result2(&f, 0x5A5Au);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_CALLER, "join with no caller answers NO_CALLER");
    CHECK(arch_syscall_result2(&f) == 0, "and leaves no stale secondary result");
}

static void test_mutex_without_a_caller(void) {
    static const uint32_t numbers[] = {WASMOS_SYSCALL_MUTEX_TRY_LOCK, WASMOS_SYSCALL_MUTEX_UNLOCK};
    for (unsigned i = 0; i < 2u; ++i) {
        reset();
        g_have_proc = 0;
        syscall_frame_t f = make_user_syscall(numbers[i]);
        set_arg(&f, 0, 0x1000u);
        CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_CALLER, "mutex with no caller answers NO_CALLER");
    }
}

static void test_wait_refusals(void) {
    reset();
    g_have_proc = 0;
    syscall_frame_t f = make_user_syscall(WASMOS_SYSCALL_WAIT);
    arch_syscall_set_result2(&f, 0x5A5Au);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_CALLER, "wait with no caller answers NO_CALLER");
    CHECK(arch_syscall_result2(&f) == 0, "and leaves no stale secondary result");

    reset();
    f = make_user_syscall(WASMOS_SYSCALL_WAIT);
    set_arg(&f, 0, WIDE_ARG);
    CHECK(call(&f) == WASMOS_INVAL, "wait on a non-u32 pid answers INVAL");

    static const int codes[] = {
        WASMOS_INVAL, WASMOS_ERR_KERNEL_NO_SUCH_PROCESS, WASMOS_ERR_KERNEL_NOT_PARENT};
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); ++i) {
        reset();
        g_wait_rc = codes[i];
        f = make_user_syscall(WASMOS_SYSCALL_WAIT);
        set_arg(&f, 0, 2u);
        CHECK(call(&f) == codes[i], "wait passes process_wait's code through");
        CHECK(arch_syscall_result2(&f) == 0, "with no secondary result");
    }
}

/* A child's exit status is guest-chosen and spans the whole 32-bit range, so it
 * travels in result2: a child that exits with a value equal to an error code
 * must still read as a successful wait. */
static void test_wait_delivers_any_exit_status_beside_the_outcome(void) {
    static const int32_t statuses[] = {0, 42, -1, WASMOS_ERR_KERNEL_NOT_PARENT};
    for (unsigned i = 0; i < sizeof(statuses) / sizeof(statuses[0]); ++i) {
        reset();
        g_wait_status = statuses[i];
        syscall_frame_t f = make_user_syscall(WASMOS_SYSCALL_WAIT);
        set_arg(&f, 0, 2u);
        CHECK(call(&f) == 0, "a reaped child answers 0");
        CHECK((int32_t)(uint32_t)arch_syscall_result2(&f) == statuses[i],
              "and its exit status in result2");
    }
}

static void test_ipc_without_a_caller(void) {
    reset();
    g_have_proc = 0;
    syscall_frame_t f = make_user_syscall(WASMOS_SYSCALL_IPC_NOTIFY);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_CALLER, "notify with no caller answers NO_CALLER");

    reset();
    g_have_proc = 0;
    f = make_user_syscall(WASMOS_SYSCALL_IPC_CALL);
    set_arg(&f, 1, 0x5A5Au); /* x1 doubles as result2 on aarch64 */
    set_arg(&f, 2, 0x5A5Au); /* RDX doubles as result2 on x86_64 */
    CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_CALLER, "call with no caller answers NO_CALLER");
    CHECK(arch_syscall_result2(&f) == 0, "and leaves no caller input in result2");
}

#ifdef WASMOS_WASM_RUNTIME_WARP
/* The return trampoline completes a ring-3 WARP call; entered with none in
 * flight there is nothing to return to, and the guest is told so. */
static void test_a_stray_warp_return_has_no_ring3_call(void) {
    reset();
    syscall_frame_t f = make_user_syscall(WASMOS_SYSCALL_WARP_RETURN);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_RING3_CALL,
          "WARP_RETURN with no current thread answers NO_RING3_CALL");

    reset();
    g_cpu.current_thread = &g_thread;
    g_thread.warp_r3_active = 0;
    f = make_user_syscall(WASMOS_SYSCALL_WARP_RETURN);
    CHECK(call(&f) == WASMOS_ERR_KERNEL_NO_RING3_CALL,
          "WARP_RETURN with no call in flight answers NO_RING3_CALL");
}

/* Regression: #761. The host-call range and the memory helper belong to a
 * thread with a ring-3 WARP call in flight: its JIT trampolines set the
 * registers the dispatch reads a kernel call context from. Any other ring-3
 * caller chooses those registers itself, so it is refused before the dispatch
 * runs. */
static void test_warp_ranges_refuse_a_caller_with_no_ring3_call(void) {
    static const uint64_t numbers[] = {
        WARP_HC_SYSCALL_BASE, WARP_HC_SYSCALL_BASE + 7u, WARP_HC_SYSCALL_BASE + WARP_HC_MAX - 1u};
    for (unsigned with_thread = 0; with_thread < 2u; ++with_thread) {
        for (unsigned i = 0; i < sizeof(numbers) / sizeof(numbers[0]); ++i) {
            reset();
            if (with_thread) {
                g_cpu.current_thread = &g_thread;
                g_thread.warp_r3_active = 0;
            }
            syscall_frame_t f = make_user_syscall(numbers[i]);
            /* A forged call context in every argument register. */
            for (unsigned a = 0; a < 6u; ++a) {
                set_arg(&f, a, 0xFFFF800000001000ull);
            }
            CHECK(call(&f) == WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL,
                  "a host-call number with no ring-3 WARP call answers UNKNOWN_SYSCALL");
            CHECK(g_warp_dispatch_calls == 0, "and never reaches the host-call dispatch");
        }
        reset();
        if (with_thread) {
            g_cpu.current_thread = &g_thread;
            g_thread.warp_r3_active = 0;
        }
        syscall_frame_t f = make_user_syscall(WASMOS_SYSCALL_WARP_MEMORY_HELPER);
        set_arg(&f, 0, 0x10000u);
        set_arg(&f, 1, 64u);
        set_arg(&f, 2, 0x0000008000001000ull);
        CHECK(call(&f) == WASMOS_ERR_KERNEL_UNKNOWN_SYSCALL,
              "the memory helper with no ring-3 WARP call answers UNKNOWN_SYSCALL");
        CHECK(g_warp_helper_calls == 0, "and never reaches the memory helper");
    }
}

/* The same numbers from a thread inside a ring-3 WARP call are served. */
static void test_warp_ranges_serve_a_ring3_warp_call(void) {
    reset();
    g_cpu.current_thread = &g_thread;
    g_thread.warp_r3_active = 1;
    syscall_frame_t f = make_user_syscall(WARP_HC_SYSCALL_BASE + 7u);
    CHECK(call(&f) == (int64_t)WARP_DISPATCH_RESULT, "a host call answers the dispatch's result");
    CHECK(g_warp_dispatch_calls == 1 && g_warp_dispatch_hc_id == 7u,
          "and reaches the dispatch with its host-call id");

    reset();
    g_cpu.current_thread = &g_thread;
    g_thread.warp_r3_active = 1;
    f = make_user_syscall(WASMOS_SYSCALL_WARP_MEMORY_HELPER);
    set_arg(&f, 0, 0x10000u);
    set_arg(&f, 1, 64u);
    set_arg(&f, 2, 0x0000008000001000ull);
    CHECK((uint64_t)call(&f) == WARP_HELPER_RESULT, "the memory helper answers its result");
    CHECK(g_warp_helper_calls == 1, "and is called once");
}
#endif

int main(void) {
    struct {
        const char* name;
        void (*fn)(void);
    } tests[] = {
        {"E1 a NULL frame has no caller", test_a_null_frame_has_no_caller},
        {"E2 an unknown number is UNKNOWN_SYSCALL", test_an_unknown_number_is_unknown_syscall},
        {"E3 EXIT, EXIT_REASON and THREAD_EXIT refusals", test_exit_refusals},
        {"E4 THREAD_CREATE refusals", test_thread_create_refusals},
        {"E5 THREAD_DETACH refusals", test_thread_detach_refusals},
        {"E6 THREAD_JOIN without a caller clears result2",
         test_thread_join_without_a_caller_clears_result2},
        {"E7 MUTEX_* without a caller", test_mutex_without_a_caller},
        {"E8 WAIT refusals", test_wait_refusals},
        {"E9 WAIT delivers any exit status beside the outcome",
         test_wait_delivers_any_exit_status_beside_the_outcome},
        {"E10 IPC_NOTIFY and IPC_CALL without a caller", test_ipc_without_a_caller},
#ifdef WASMOS_WASM_RUNTIME_WARP
        {"E11 a stray WARP_RETURN has no ring-3 call", test_a_stray_warp_return_has_no_ring3_call},
        {"E12 the WARP ranges refuse a caller with no ring-3 call",
         test_warp_ranges_refuse_a_caller_with_no_ring3_call},
        {"E13 the WARP ranges serve a ring-3 WARP call", test_warp_ranges_serve_a_ring3_warp_call},
#endif
    };

    ipc_init();
    const int test_count = (int)(sizeof(tests) / sizeof(tests[0]));
    int order[WASMOS_TEST_MAX_CASES];
    const uint64_t seed = wasmos_test_shuffle(order, test_count);

    for (int i = 0; i < test_count; ++i) {
        int before = g_failures;
        printf("  ... %s\n", tests[order[i]].name);
        fflush(stdout);
        tests[order[i]].fn();
        if (g_failures != before) {
            printf("[fail] %s\n", tests[order[i]].name);
        }
    }
    printf("test_syscall_errors: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
