/* kernel_selftest_runtime.c - Baseline kernel self-tests spawned at boot.
 *
 * Independent kernel processes, each logging a "[test] ... ok" line the boot
 * harness greps for: page-fault recovery, IPC block/wake across a waiter and a
 * sender process, spawn delegation through the wamos-script broker, and -- when
 * enabled -- a preemption pair. They are spawned and left to run, so the status
 * returned by kernel_selftest_spawn_baseline covers spawning only.
 *
 * Every one is marked auto-reap, so a finished self-test does not sit in
 * the process table as a zombie holding a slot the rest of the boot needs.
 */
#include "kernel_selftest_runtime.h"

#include "arch/arch_cpu.h"
#include "ipc.h"
#include "klog.h"
#include "memory.h"
#include "paging.h"
#include "physmap.h"
#include "process.h"
#include "process_manager.h"
#include "wasmos_driver_abi.h"
#include "string.h"
#include "warp/shim.h"

typedef struct {
    uint64_t addr;
    uint8_t stage;
} pf_test_state_t;

typedef struct {
    uint32_t endpoint;
    uint32_t sender_endpoint;
    uint32_t sender_ticks;
    uint8_t done;
} ipc_test_state_t;

typedef struct {
    uint8_t observer_runs;
    uint8_t done;
    uint8_t stop_busy;
} preempt_test_state_t;

static pf_test_state_t g_pf_test_state;
static ipc_test_state_t g_ipc_test_state;
static preempt_test_state_t g_preempt_test_state;

typedef struct {
    uint32_t reply_endpoint;
    uint32_t request_id;
    uint32_t attempts;
    uint8_t phase;
    /* Phase 4: the brokered child whose reap this self-test hands over, and
     * how many times it has re-asserted auto-reap on it. */
    uint32_t child_pid;
    uint32_t reap_attempts;
    /* Per-spawn caller buffer owned by this self-test context: it stages the
     * path for PM to read and must stay live until PM has consumed it. Released
     * before the next acquire and finally reclaimed on process exit. */
    xfer_buffer_owner_t caller_buf;
} broker_spawn_request_state_t;

/* Acquire a self-test-owned transfer buffer, write `path` into it at offset 0,
 * and return the (buffer_id<<12)|path_len arg1 encoding the spawn-path IPC
 * protocol expects. Releases any previously-held buffer first. Returns 0 on
 * failure. */
static uint32_t broker_selftest_stage_path(broker_spawn_request_state_t* state, uint32_t context_id,
                                           const char* path, uint32_t path_len) {
    uint64_t phys = 0u;
    uint8_t* buf = 0;

    if (state->caller_buf.buffer.buffer_id != 0u) {
        (void)xfer_buffer_release_owned(&state->caller_buf);
        state->caller_buf.buffer.buffer_id = 0u;
    }
    if (path_len == 0u || path_len > 0xFFFu) {
        return 0u;
    }
    if (xfer_buffer_acquire(BUFFER_KIND_TRANSFER, context_id, path_len, &state->caller_buf) !=
        WASMOS_ERR_NONE) {
        return 0u;
    }
    phys = xfer_buffer_object_phys(&state->caller_buf.buffer);
    if (phys == 0u) {
        return 0u;
    }
    buf = ptr_cast(uint8_t, phys_to_virt(phys));
    memcpy(buf, path, path_len);
    return (state->caller_buf.buffer.buffer_id << 12) | (path_len & 0xFFFu);
}

static broker_spawn_request_state_t g_broker_spawn_request_state;

/* Logs the tags of the brokered child `pid` -- what /sys/proc/<pid>/runtime
 * and /sys/proc/<pid>/host report. Nothing reaps the child before phase 4
 * hands it over (it was spawned without AUTOREAP and nothing waits on it), so
 * the read cannot race its reap. */
static void broker_selftest_report_child(uint32_t pid) {
    const char* name = 0;
    process_stats_t stats;
    char runtime[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];
    char host[WASMOS_APP_SUBSYSTEM_TAG_LEN + 1];

    if (process_stats_for_pid(pid, &name, &stats) != 0) {
        klog_printf("[test] broker child pid=%u not found\n", (unsigned)pid);
        return;
    }
    memcpy(runtime, stats.runtime_tag, WASMOS_APP_SUBSYSTEM_TAG_LEN);
    runtime[WASMOS_APP_SUBSYSTEM_TAG_LEN] = '\0';
    memcpy(host, stats.host_tag, WASMOS_APP_SUBSYSTEM_TAG_LEN);
    host[WASMOS_APP_SUBSYSTEM_TAG_LEN] = '\0';
    klog_printf("[test] broker child runtime=%s host=%s\n", runtime, host);
}

static const char* kernel_selftest_spawn_error_name(int32_t err) {
    switch (err) {
    case WASMOS_ERR_PROC_SPAWN_BAD_ENDPOINT:
        return "WASMOS_ERR_PROC_SPAWN_BAD_ENDPOINT";
    case WASMOS_ERR_PROC_SPAWN_NO_CALLER:
        return "WASMOS_ERR_PROC_SPAWN_NO_CALLER";
    case WASMOS_ERR_PROC_SPAWN_BAD_PATH:
        return "WASMOS_ERR_PROC_SPAWN_BAD_PATH";
    case WASMOS_ERR_PROC_SPAWN_CALLER_FSBUF:
        return "WASMOS_ERR_PROC_SPAWN_CALLER_FSBUF";
    case WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG:
        return "WASMOS_ERR_PROC_SPAWN_ARGS_TOOBIG";
    case WASMOS_ERR_PROC_SPAWN_NO_PM_FSBUF:
        return "WASMOS_ERR_PROC_SPAWN_NO_PM_FSBUF";
    case WASMOS_ERR_PROC_SPAWN_FS_READ:
        return "WASMOS_ERR_PROC_SPAWN_FS_READ";
    case WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED:
        return "WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED";
    case WASMOS_ERR_PROC_SPAWN_BROKER_IPC:
        return "WASMOS_ERR_PROC_SPAWN_BROKER_IPC";
    case WASMOS_ERR_PROC_SPAWN_BROKER_PLAN:
        return "WASMOS_ERR_PROC_SPAWN_BROKER_PLAN";
    case WASMOS_ERR_PROC_SPAWN_BROKER_DEFERRED:
        return "WASMOS_ERR_PROC_SPAWN_BROKER_DEFERRED";
    case WASMOS_ERR_PROC_SPAWN_READY_TIMEOUT:
        return "WASMOS_ERR_PROC_SPAWN_READY_TIMEOUT";
    case WASMOS_ERR_PROC_SPAWN_DIED_BEFORE_READY:
        return "WASMOS_ERR_PROC_SPAWN_DIED_BEFORE_READY";
    case WASMOS_ERR_PROC_PM_BUSY:
        return "WASMOS_ERR_PROC_PM_BUSY";
    case WASMOS_ERR_PROC_PM_BAD_ENDPOINT:
        return "WASMOS_ERR_PROC_PM_BAD_ENDPOINT";
    case WASMOS_ERR_PROC_PM_NO_CALLER:
        return "WASMOS_ERR_PROC_PM_NO_CALLER";
    case WASMOS_ERR_PROC_PM_INVALID_NAME:
        return "WASMOS_ERR_PROC_PM_INVALID_NAME";
    case WASMOS_ERR_PROC_PM_INVALID_MODULE:
        return "WASMOS_ERR_PROC_PM_INVALID_MODULE";
    case WASMOS_ERR_PROC_PM_FS_UNAVAILABLE:
        return "WASMOS_ERR_PROC_PM_FS_UNAVAILABLE";
    case WASMOS_ERR_PROC_PM_FS_REQUEST:
        return "WASMOS_ERR_PROC_PM_FS_REQUEST";
    case WASMOS_ERR_PROC_PM_BAD_PATH:
        return "WASMOS_ERR_PROC_PM_BAD_PATH";
    case WASMOS_ERR_PROC_PM_PATH_RESOLVE:
        return "WASMOS_ERR_PROC_PM_PATH_RESOLVE";
    case WASMOS_ERR_PROC_PM_SPAWN_FAILED:
        return "WASMOS_ERR_PROC_PM_SPAWN_FAILED";
    case WASMOS_ERR_PROC_PM_CAPS_APPLY:
        return "WASMOS_ERR_PROC_PM_CAPS_APPLY";
    case WASMOS_ERR_PROC_PM_BAD_CAPS:
        return "WASMOS_ERR_PROC_PM_BAD_CAPS";
    case WASMOS_ERR_PROC_PM_BAD_USER_PTR:
        return "WASMOS_ERR_PROC_PM_BAD_USER_PTR";
    case WASMOS_ERR_PROC_PM_USER_COPY:
        return "WASMOS_ERR_PROC_PM_USER_COPY";
    case WASMOS_ERR_PROC_PM_META_LOOKUP:
        return "WASMOS_ERR_PROC_PM_META_LOOKUP";
    case WASMOS_ERR_PROC_PM_META_NOT_DRIVER:
        return "WASMOS_ERR_PROC_PM_META_NOT_DRIVER";
    case WASMOS_ERR_PROC_PM_META_BAD_SOURCE:
        return "WASMOS_ERR_PROC_PM_META_BAD_SOURCE";
    case WASMOS_ERR_PROC_PM_CALLER_FSBUF:
        return "WASMOS_ERR_PROC_PM_CALLER_FSBUF";
    case WASMOS_ERR_PROC_PM_REPLY_SEND:
        return "WASMOS_ERR_PROC_PM_REPLY_SEND";
    case WASMOS_ERR_PROC_PM_FS_REPLY:
        return "WASMOS_ERR_PROC_PM_FS_REPLY";
    case WASMOS_ERR_PROC_PM_BAD_BROKER:
        return "WASMOS_ERR_PROC_PM_BAD_BROKER";
    case WASMOS_ERR_PROC_PM_BAD_HANDLER:
        return "WASMOS_ERR_PROC_PM_BAD_HANDLER";
    case WASMOS_ERR_PROC_PM_SUBSYSTEM_REG:
        return "WASMOS_ERR_PROC_PM_SUBSYSTEM_REG";
    case WASMOS_ERR_PROC_PM_HANDLER_REG:
        return "WASMOS_ERR_PROC_PM_HANDLER_REG";
    case WASMOS_ERR_PROC_PM_NOT_AUTHORIZED:
        return "WASMOS_ERR_PROC_PM_NOT_AUTHORIZED";
    default:
        return "UNKNOWN";
    }
}

/* The wamos-script broker realises a delegated `#!` guest script through the
 * standalone wamos-script executor; the requester spawns the broker service,
 * waits for it to register + become ready, then spawns a real `.rc` guest whose
 * shebang line routes it to that broker. */
#define BROKER_TEST_SERVICE_PATH "/init/system/services/wamos_script_broker.wap"
#define BROKER_TEST_PATH "/init/apps/hello.rc"
#define BROKER_TEST_MAX_ATTEMPTS 64u
/* How long this self-test sleeps between re-tests while waiting for a service
 * to come up. A heartbeat, not a latency budget: what it waits for arrives
 * seconds away, and the only cost of a late notice is a late self-test. */
#define BROKER_TEST_READY_WAIT_MS 100u
/* How many times phase 4 re-asserts auto-reap on the brokered child, one
 * BROKER_TEST_READY_WAIT_MS apart, before it gives the child up: about a
 * minute for a script that prints three lines. */
#define BROKER_TEST_REAP_ATTEMPTS 600u

static int kernel_selftest_process_ready_named(const char* name) {
    uint32_t active = 0u;

    if (!name || name[0] == '\0') {
        return 0;
    }
    active = process_count_active();
    for (uint32_t i = 0; i < active; ++i) {
        uint32_t pid = 0u;
        const char* proc_name = 0;
        process_t* proc = 0;
        if (process_info_at(i, &pid, &proc_name) != 0 || !proc_name) {
            continue;
        }
        if (strcmp(proc_name, name) != 0) {
            continue;
        }
        proc = process_get(pid);
        if (proc && proc->ready) {
            return 1;
        }
    }
    return 0;
}

/* TODO(#1271): the self-test tasks below record a bare -1 as their exit status
 * on every failure, so the status says that a self-test failed but not how. */
static process_run_result_t page_fault_test_entry(process_t* process, void* arg) {
    pf_test_state_t* state = (pf_test_state_t*)arg;
    if (!process || !state) {
        return PROCESS_RUN_IDLE;
    }

    if (state->stage == 0) {
        mm_context_t* ctx = mm_context_get(process->context_id);
        mem_region_t linear;
        if (!ctx || mm_context_region_for_type(ctx, MEM_REGION_WASM_LINEAR, &linear) != 0) {
            klog_write("[test] page fault region lookup failed\n");
            process_set_exit_status(process, -1);
            return PROCESS_RUN_EXITED;
        }
        state->addr = linear.base;
        if (mm_handle_page_fault(process->context_id, state->addr, 0, 0) != 0) {
            klog_write("[test] page fault seed map failed\n");
            process_set_exit_status(process, -1);
            return PROCESS_RUN_EXITED;
        }
        if (paging_unmap_4k(state->addr) != 0) {
            klog_write("[test] page fault unmap failed\n");
            process_set_exit_status(process, -1);
            return PROCESS_RUN_EXITED;
        }
        state->stage = 1;
    }

    volatile uint8_t* ptr = ptr_cast(uint8_t, state->addr);
    uint8_t value = *ptr;
    *ptr = (uint8_t)(value + 1);
    klog_write("[test] page fault recovered\n");
    process_set_exit_status(process, 0);
    return PROCESS_RUN_EXITED;
}

static process_run_result_t ipc_wait_test_entry(process_t* process, void* arg) {
    ipc_test_state_t* state = (ipc_test_state_t*)arg;
    ipc_message_t msg;

    if (!process || !state) {
        return PROCESS_RUN_IDLE;
    }
    if (state->done) {
        return PROCESS_RUN_EXITED;
    }
    if (state->endpoint == IPC_ENDPOINT_NONE) {
        klog_write("[test] ipc endpoint missing\n");
        process_set_exit_status(process, -1);
        return PROCESS_RUN_EXITED;
    }

    int rc = ipc_recv_blocking_for(process->context_id, state->endpoint, &msg);
    if (rc != IPC_OK) {
        klog_write("[test] ipc recv failed\n");
        process_set_exit_status(process, -1);
        return PROCESS_RUN_EXITED;
    }

    klog_write("[test] ipc wake ok\n");
    state->done = 1;
    process_set_exit_status(process, 0);
    return PROCESS_RUN_EXITED;
}

static process_run_result_t ipc_send_test_entry(process_t* process, void* arg) {
    ipc_test_state_t* state = (ipc_test_state_t*)arg;
    ipc_message_t msg;

    if (!process || !state) {
        return PROCESS_RUN_IDLE;
    }
    if (state->done) {
        return PROCESS_RUN_EXITED;
    }
    if (state->endpoint == IPC_ENDPOINT_NONE || state->sender_endpoint == IPC_ENDPOINT_NONE) {
        klog_write("[test] ipc sender endpoint missing\n");
        process_set_exit_status(process, -1);
        return PROCESS_RUN_EXITED;
    }

    if (state->sender_ticks < 3) {
        state->sender_ticks++;
        return PROCESS_RUN_YIELDED;
    }

    msg.type = 1;
    msg.source = state->sender_endpoint;
    msg.destination = IPC_ENDPOINT_NONE;
    msg.request_id = 1;
    msg.arg0 = 0x1234u;
    msg.arg1 = 0;
    msg.arg2 = 0;
    msg.arg3 = 0;
    if (ipc_send_from(process->context_id, state->endpoint, &msg) != IPC_OK) {
        klog_write("[test] ipc send failed\n");
        process_set_exit_status(process, -1);
        return PROCESS_RUN_EXITED;
    }

    return PROCESS_RUN_EXITED;
}

/* The busy process never returns to the scheduler: it spins until the observer
 * sets stop_busy. The observer reaching three runs is the assertion — on a
 * single CPU that is only possible if the timer preempts the spinner. */
static process_run_result_t preempt_busy_entry(process_t* process, void* arg) {
    preempt_test_state_t* state = (preempt_test_state_t*)arg;
    if (!process || !state) {
        return PROCESS_RUN_IDLE;
    }
    for (;;) {
        if (state->stop_busy) {
            process_set_exit_status(process, 0);
            return PROCESS_RUN_EXITED;
        }
        arch_cpu_relax();
    }
}

static process_run_result_t preempt_observer_entry(process_t* process, void* arg) {
    preempt_test_state_t* state = (preempt_test_state_t*)arg;

    if (!process || !state) {
        return PROCESS_RUN_IDLE;
    }
    if (state->done) {
        return PROCESS_RUN_EXITED;
    }

    state->observer_runs++;
    if (state->observer_runs >= 3) {
        klog_write("[test] preempt ok\n");
        state->done = 1;
        state->stop_busy = 1;
        process_set_exit_status(process, 0);
        return PROCESS_RUN_EXITED;
    }
    return PROCESS_RUN_YIELDED;
}

static process_run_result_t broker_spawn_request_entry(process_t* process, void* arg) {
    broker_spawn_request_state_t* state = (broker_spawn_request_state_t*)arg;
    ipc_message_t msg;
    uint32_t proc_ep = IPC_ENDPOINT_NONE;

    if (!process || !state) {
        return PROCESS_RUN_IDLE;
    }
    if (state->reply_endpoint == IPC_ENDPOINT_NONE) {
        if (ipc_endpoint_create(process->context_id, &state->reply_endpoint) != IPC_OK) {
            klog_write("[test] broker spawn reply endpoint failed\n");
            process_set_exit_status(process, -1);
            return PROCESS_RUN_EXITED;
        }
        state->request_id = 1u;
        state->phase = 0u;
        state->attempts = 0u;
    }

    if (state->phase == 4u) {
        /* Hands the child to the reaper. One auto-reap set on a live child can
         * be lost to the dispatcher's end-of-dispatch retry (#1266), so it is
         * re-asserted, parked on this self-test's own endpoint between tries
         * as in the font-service wait below, until the pid is gone: a call
         * that finds the child a zombie with no dispatch in progress reaps it
         * directly. */
        const char* child_name = 0;
        process_stats_t child_stats;
        if (process_stats_for_pid(state->child_pid, &child_name, &child_stats) != 0) {
            process_set_exit_status(process, 0);
            return PROCESS_RUN_EXITED;
        }
        if (state->reap_attempts >= BROKER_TEST_REAP_ATTEMPTS) {
            klog_printf("[test] broker child pid=%u still present after %u reap attempts\n",
                        (unsigned)state->child_pid,
                        (unsigned)state->reap_attempts);
            process_set_exit_status(process, -1);
            return PROCESS_RUN_EXITED;
        }
        state->reap_attempts++;
        (void)process_set_auto_reap(state->child_pid, 1u);
        (void)ipc_endpoint_wait_for(
            process->context_id, state->reply_endpoint, BROKER_TEST_READY_WAIT_MS);
        return PROCESS_RUN_YIELDED;
    }

    proc_ep = process_manager_endpoint();
    if (proc_ep == IPC_ENDPOINT_NONE || process_manager_fs_endpoint() == IPC_ENDPOINT_NONE ||
        !kernel_selftest_process_ready_named("font-service")) {
        /* PARK, do not spin.
         *
         * font-service is started from /wasmos, so this wait is as long as storage
         * bring-up takes. Returning PROCESS_RUN_YIELDED alone polled the process
         * table on every dispatch -- ~10^6 across a boot -- and the cost was not
         * the cycles: it kept the run queue non-empty, so the idle thread's
         * sti;hlt never ran and the wait became load on the bring-up it was
         * waiting for. kernel_init_runtime documents the same trap.
         *
         * Bounded, on this self-test's OWN reply endpoint, which nothing sends
         * to while it waits -- so the sleep runs its full length and the timeout
         * is what re-tests the condition. A few wakes per second in place of a
         * million dispatches.
         *
         * Deliberately NOT a wake from process_notify_ready. Broadcasting there
         * would make this event-driven, but it puts cross-CPU wake traffic on a
         * path every service touches during boot, and doing so turned the SMP
         * scheduler stress test intermittently fatal (#354). The
         * condition being waited on is a service coming up once, seconds away;
         * it does not merit a hot-path wake. */
        (void)ipc_endpoint_wait_for(
            process->context_id, state->reply_endpoint, BROKER_TEST_READY_WAIT_MS);
        return PROCESS_RUN_YIELDED;
    }

    if (state->phase == 0u) {
        uint32_t arg1 = broker_selftest_stage_path(state,
                                                   process->context_id,
                                                   BROKER_TEST_SERVICE_PATH,
                                                   (uint32_t)sizeof(BROKER_TEST_SERVICE_PATH) - 1u);
        if (arg1 == 0u) {
            klog_write("[test] broker spawn xfer buffer missing\n");
            process_set_exit_status(process, -1);
            return PROCESS_RUN_EXITED;
        }
        msg.type = PROC_IPC_SPAWN_PATH_SYNC;
        msg.source = state->reply_endpoint;
        msg.destination = proc_ep;
        msg.request_id = state->request_id;
        msg.arg0 = 0u;
        msg.arg1 = arg1;
        msg.arg2 = 0u;
        msg.arg3 = 5000u;
        if (ipc_send_from(process->context_id, proc_ep, &msg) != IPC_OK) {
            return PROCESS_RUN_YIELDED;
        }
        state->phase = 1u;
        return PROCESS_RUN_YIELDED;
    }

    if (state->phase == 2u) {
        uint32_t arg1 = broker_selftest_stage_path(
            state, process->context_id, BROKER_TEST_PATH, (uint32_t)sizeof(BROKER_TEST_PATH) - 1u);
        if (arg1 == 0u) {
            klog_write("[test] broker spawn xf buffer missing\n");
            process_set_exit_status(process, -1);
            return PROCESS_RUN_EXITED;
        }
        /* Not AUTOREAP: the child stays in the process table, as a zombie
         * once it exits, until broker_selftest_report_child has read its tags
         * and phase 4 hands the reap over.
         *
         * No PROC_IPC_ERROR this request can draw follows a child AUTOREAP
         * would have reaped: the plan's host, wamos_script.wap, is kind "app",
         * so it is not ready-gated, and pm_spawn_path_complete applies AUTOREAP
         * only once pm_spawn_from_buffer has succeeded, then answers right
         * after the unpark through the request's reserved reply, which cannot
         * fail. A ready-gated host would be answered by the sync-spawn poll
         * instead, whose PROC_IPC_ERROR names a child left behind in arg2,
         * and the failure path below would have to hand that pid over too. */
        msg.type = PROC_IPC_SPAWN_PATH;
        msg.source = state->reply_endpoint;
        msg.destination = proc_ep;
        msg.request_id = state->request_id;
        msg.arg0 = 0u;
        msg.arg1 = arg1;
        msg.arg2 = 0u;
        msg.arg3 = 0u;
        if (ipc_send_from(process->context_id, proc_ep, &msg) != IPC_OK) {
            return PROCESS_RUN_YIELDED;
        }
        state->phase = 3u;
        return PROCESS_RUN_YIELDED;
    }

    int recv_rc = ipc_recv_blocking_for(process->context_id, state->reply_endpoint, &msg);
    if (recv_rc == IPC_EMPTY) {
        return PROCESS_RUN_YIELDED;
    }
    if (recv_rc != IPC_OK) {
        return PROCESS_RUN_YIELDED;
    }

    if (msg.request_id != state->request_id) {
        return PROCESS_RUN_YIELDED;
    }
    if (state->phase == 1u && msg.type == PROC_IPC_RESP) {
        state->request_id++;
        state->phase = 2u;
        return PROCESS_RUN_YIELDED;
    }
    if (state->phase == 3u && msg.type == PROC_IPC_RESP) {
        broker_selftest_report_child(msg.arg0);
        klog_write("[test] broker spawn delegation ok\n");
        state->child_pid = msg.arg0;
        state->reap_attempts = 0u;
        state->phase = 4u;
        return PROCESS_RUN_YIELDED;
    }
    /* Retried: refusals that created no child, and a busy process manager, for
     * which a repeat of the request is the same request. Not retried:
     * WASMOS_ERR_PROC_SPAWN_READY_TIMEOUT leaves the broker running, and a
     * broker registers its subsystem before it reports ready, so a second one
     * would be refused the duplicate registration and exit
     * (wasmos_subsystem_registry_register_broker), turning a slow boot into a
     * different failure; WASMOS_ERR_PROC_SPAWN_DIED_BEFORE_READY is the broker
     * failing its own start (endpoint or registration), which a repeat meets
     * again. Both end the test with their name. */
    if (msg.type == PROC_IPC_ERROR && state->attempts < BROKER_TEST_MAX_ATTEMPTS &&
        ((uint32_t)msg.arg1 == (uint32_t)WASMOS_ERR_PROC_SPAWN_FS_READ ||
         (uint32_t)msg.arg1 == (uint32_t)WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED ||
         (uint32_t)msg.arg1 == (uint32_t)WASMOS_ERR_PROC_SPAWN_APP_SLOT_ALLOC ||
         (uint32_t)msg.arg1 == (uint32_t)WASMOS_ERR_PROC_SPAWN_PACKAGE_STORAGE ||
         (uint32_t)msg.arg1 == (uint32_t)WASMOS_ERR_PROC_PM_BUSY)) {
        state->attempts++;
        state->request_id++;
        state->phase = (state->phase == 1u) ? 0u : 2u;
        return PROCESS_RUN_YIELDED;
    }

    klog_printf("[test] broker spawn delegation failed err=%016llx (%s)\n",
                (unsigned long long)msg.arg1,
                kernel_selftest_spawn_error_name((int32_t)msg.arg1));
    process_set_exit_status(process, -1);
    return PROCESS_RUN_EXITED;
}

/* Regression: #803 -- a runtime region that raised the preemption depth for
 * each call left a guest that blocked in a host call holding that level when
 * it left the CPU through process_yield, and the dispatcher resumes saved
 * contexts without passing process_trampoline, so every thread resumed there
 * next ran at depth 1: process_preempt_from_irq refused it even in user mode.
 * The contract checked: a runtime region (warp_runtime_enter) binds the CPU's
 * allocator and leaves its preemption depth alone. */
static process_run_result_t runtime_region_test_entry(process_t* process, void* arg) {
    (void)arg;
    if (!process) {
        return PROCESS_RUN_IDLE;
    }
    uint32_t outside = preempt_disable_depth();
    uint32_t previous_pid = warp_runtime_enter(process->pid);
    uint32_t inside = preempt_disable_depth();
    warp_runtime_leave(previous_pid);
    if (inside == outside) {
        klog_write("[test] runtime region preemptible ok\n");
    } else {
        klog_printf("[test] runtime region preemptible failed depth=%u inside=%u\n",
                    (unsigned)outside,
                    (unsigned)inside);
    }
    process_set_exit_status(process, 0);
    return PROCESS_RUN_EXITED;
}

/* Spawns the baseline kernel self-tests as children of init_pid: the demand
 * page-fault test, the IPC wait/send pair, the broker spawn-delegation test,
 * the runtime-region test, and — only when preempt_test_enabled is non-zero —
 * the preemption busy/observer pair.
 *
 * The one-shot tests are marked auto-reap so they do not linger as zombies
 * holding process slots.  Each test's static state is reset here, so only one
 * baseline run can be in flight.
 *
 * Returns 0 when everything was spawned and -1 at the FIRST failure, leaving
 * earlier tests running.  A 0 says they started; the verdicts arrive later as
 * "[test] ..." log lines and the individual exit statuses. */
int kernel_selftest_spawn_baseline(uint32_t init_pid, uint8_t preempt_test_enabled) {
    uint32_t pf_test_pid = 0;
    uint32_t ipc_wait_pid = 0;
    uint32_t ipc_send_pid = 0;
    process_t* ipc_wait_proc = 0;
    process_t* ipc_send_proc = 0;
    uint32_t preempt_busy_pid = 0;
    uint32_t preempt_observer_pid = 0;

    g_pf_test_state.addr = 0;
    g_pf_test_state.stage = 0;
    if (process_spawn_as(
            init_pid, "pagefault-test", page_fault_test_entry, &g_pf_test_state, &pf_test_pid) !=
        0) {
        klog_write("[kernel] page fault test spawn failed\n");
        return -1;
    }

    klog_printf("[kernel] page fault test pid=%016llx\n", (unsigned long long)pf_test_pid);
    /* One-shot self-test: auto-reap on exit so it does not linger as a zombie
     * holding a process table slot (mirrors the threading self-tests). */
    (void)process_set_auto_reap(pf_test_pid, 1);

    g_ipc_test_state.endpoint = IPC_ENDPOINT_NONE;
    g_ipc_test_state.sender_endpoint = IPC_ENDPOINT_NONE;
    g_ipc_test_state.sender_ticks = 0;
    g_ipc_test_state.done = 0;
    if (process_spawn_as(
            init_pid, "ipc-wait-test", ipc_wait_test_entry, &g_ipc_test_state, &ipc_wait_pid) !=
            0 ||
        process_spawn_as(
            init_pid, "ipc-send-test", ipc_send_test_entry, &g_ipc_test_state, &ipc_send_pid) !=
            0) {
        klog_write("[kernel] ipc test spawn failed\n");
        return -1;
    }

    ipc_wait_proc = process_get(ipc_wait_pid);
    ipc_send_proc = process_get(ipc_send_pid);
    if (!ipc_wait_proc || !ipc_send_proc) {
        klog_write("[kernel] ipc test lookup failed\n");
        return -1;
    }
    /* One-shot self-tests: auto-reap on exit (see above). */
    (void)process_set_auto_reap(ipc_wait_pid, 1);
    (void)process_set_auto_reap(ipc_send_pid, 1);

    if (ipc_endpoint_create(ipc_wait_proc->context_id, &g_ipc_test_state.endpoint) != IPC_OK ||
        ipc_endpoint_create(ipc_send_proc->context_id, &g_ipc_test_state.sender_endpoint) !=
            IPC_OK) {
        klog_write("[kernel] ipc test endpoint create failed\n");
        return -1;
    }

    uint32_t runtime_region_pid = 0;
    if (process_spawn_as(
            init_pid, "runtime-region-test", runtime_region_test_entry, 0, &runtime_region_pid) !=
        0) {
        klog_write("[kernel] runtime region test spawn failed\n");
        return -1;
    }
    (void)process_set_auto_reap(runtime_region_pid, 1);

    if (preempt_test_enabled) {
        g_preempt_test_state.observer_runs = 0;
        g_preempt_test_state.done = 0;
        g_preempt_test_state.stop_busy = 0;
        if (process_spawn_as(init_pid,
                             "preempt-busy",
                             preempt_busy_entry,
                             &g_preempt_test_state,
                             &preempt_busy_pid) != 0 ||
            process_spawn_as(init_pid,
                             "preempt-observer",
                             preempt_observer_entry,
                             &g_preempt_test_state,
                             &preempt_observer_pid) != 0) {
            klog_write("[kernel] preempt test spawn failed\n");
            return -1;
        }
        (void)process_set_auto_reap(preempt_busy_pid, 1);
        (void)process_set_auto_reap(preempt_observer_pid, 1);
    }

    return 0;
}

/* Spawns the broker spawn self-test: it starts the wamos-script broker and drives
 * a `#!` guest script (initfs apps/hello.rc) through it, delegated spawn plan to
 * standalone executor. Returns 0 once the request process is spawned, -1 if it
 * cannot be.
 * TODO: this self-test is the only thing that starts the broker, so the system's
 * `#!` support depends on it running at every boot; the broker belongs in the
 * service set (sysinit or the supervisor) and this test should only drive it. */
int kernel_selftest_spawn_script_broker(uint32_t init_pid) {
    g_broker_spawn_request_state.reply_endpoint = IPC_ENDPOINT_NONE;
    g_broker_spawn_request_state.request_id = 1u;
    g_broker_spawn_request_state.attempts = 0u;
    g_broker_spawn_request_state.phase = 0u;
    g_broker_spawn_request_state.child_pid = 0u;
    g_broker_spawn_request_state.reap_attempts = 0u;

    uint32_t broker_request_pid = 0;
    if (process_spawn_as(init_pid,
                         "broker-spawn-test",
                         broker_spawn_request_entry,
                         &g_broker_spawn_request_state,
                         &broker_request_pid) != 0) {
        klog_write("[kernel] broker spawn request failed\n");
        return -1;
    }
    (void)process_set_auto_reap(broker_request_pid, 1);
    return 0;
}
