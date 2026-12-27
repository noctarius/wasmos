/* Host unit test for the async service runtime (src/libsys/wasm/service_runtime_wasm.c).
 *
 * wasmos_sys_wasm_async_run() is what an `async_initialize` entry returns, and
 * that return is the process's exit status (#556). These cases pin that it is
 * the root task's own outcome: its completion value, or the packed code its
 * completion was rejected with -- never a bare -1 in place of the code. */
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "wasmos/service_runtime_wasm.h"
#include "stubs_ipc_message.h"

/* ---- the IPC the runtime touches -------------------------------------------- */

int32_t wasmos_ipc_create_endpoint(void) {
    return 5;
}
/* The select set a case gives the runtime's loop: -1 (the default) gives it
 * none, so its poll never parks; a positive id gives it one, and every park
 * on it is counted by wasmos_ipc_select_wait. */
static int32_t g_select_id = -1;
int32_t wasmos_ipc_select_create(void) {
    return g_select_id;
}
int32_t wasmos_ipc_select_add(int32_t s, int32_t e) {
    (void)e;
    return s > 0 ? 0 : -1;
}
int32_t wasmos_ipc_select_destroy(int32_t s) {
    (void)s;
    return -1;
}
/* No message ever arrives: every endpoint is empty. */
int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_ipc_last_field(int32_t field) {
    (void)field;
    return 0;
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}
int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    (void)len;
    const int32_t queued = stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
    if (queued != 0) {
        return queued; /* the kernel's wait returns at once on a queued message */
    }
    const int32_t waited = timeout_ms > 0 ? wasmos_ipc_select_wait_timeout(sel, timeout_ms)
                                          : wasmos_ipc_select_wait(sel);
    return waited < 0 ? waited : stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}

/* The loop here takes no doorbell and arms no timer: a notification endpoint
 * is never raised and the clock never has to move. */
int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_sched_ticks(void) {
    return 0;
}
/* A park on the loop's select set. No message ever arrives here, so a real
 * park would block for good; this one counts the park, and whether a task of
 * the runtime was ready to run when it was made, and returns a failure so the
 * case ends. */
static uint32_t g_parks;
static uint32_t g_parks_with_ready_task;
int32_t wasmos_ipc_select_wait(int32_t s) {
    (void)s;
    const wasmos_wasm_runtime_t* runtime = wasmos_sys_wasm_async_runtime();
    g_parks++;
    if (runtime && runtime->ready_head) {
        g_parks_with_ready_task++;
    }
    return -1;
}
int32_t wasmos_ipc_select_wait_timeout(int32_t s, int32_t ms) {
    (void)s;
    (void)ms;
    return -1;
}
int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    (void)dest, (void)src, (void)type, (void)request_id, (void)a0, (void)a1, (void)a2, (void)a3;
    return -1;
}

/* ---- root tasks -------------------------------------------------------------- */

static int32_t reject_with_device_init(void* user, uintptr_t* out_value) {
    (void)user;
    (void)out_value;
    return WASMOS_ERR_DRIVER_DEVICE_INIT;
}

static int32_t complete_with_zero(void* user, uintptr_t* out_value) {
    (void)user;
    *out_value = 0u;
    return WASMOS_WASM_TASK_COMPLETE;
}

static wasmos_sys_wasm_async_config_t g_config;

static int32_t child_completes_with_41(void* user, uintptr_t* out_value) {
    (void)user;
    *out_value = 41u;
    return WASMOS_WASM_TASK_COMPLETE;
}

/* A root task that starts a second task on the pump's runtime and awaits its
 * completion, then completes with the child's value plus one. */
typedef struct {
    int32_t step;
    wasmos_wasm_coroutine_t child;
    wasmos_future_t* child_done;
} root_with_child_t;

static int32_t root_awaits_a_child(void* user, uintptr_t* out_value) {
    root_with_child_t* state = user;
    uintptr_t value = 0u;
    if (state->step == 0) {
        state->child_done = wasmos_async_start(
            wasmos_sys_wasm_async_runtime(), &state->child, child_completes_with_41, NULL);
        if (!state->child_done) {
            return WASMOS_ERR_DRIVER_EVENT_LOOP;
        }
        state->step = 1;
    }
    const int rc = wasmos_future_await(state->child_done, &value);
    if (rc == WASMOS_WASM_AWAIT_PENDING) {
        return WASMOS_WASM_TASK_YIELDED;
    }
    if (rc != 0) {
        return rc;
    }
    *out_value = value + 1u;
    return WASMOS_WASM_TASK_COMPLETE;
}

/* Regression: #1158 -- the pump resumed one task and, whenever the root was
 * waiting, polled its event loop, which parks on the loop's select set. A
 * root awaiting a task it started left that task on the ready queue, and the
 * pump parked with no message to wake it: the service hung unless unrelated
 * traffic arrived. The pump never parks while a task is ready. */
static int test_a_root_awaiting_its_own_task_does_not_park(void) {
    root_with_child_t state;
    memset(&state, 0, sizeof(state));
    memset(&g_config, 0, sizeof(g_config));
    g_select_id = 3;
    g_parks = g_parks_with_ready_task = 0u;
    g_config.resume = root_awaits_a_child;
    g_config.user = &state;
    const int32_t rc = wasmos_sys_wasm_async_run(&g_config, 0, 0, 0, 0);
    g_select_id = -1;
    if (g_parks_with_ready_task != 0u) {
        return __LINE__; /* the pump parked while the child was ready to run */
    }
    if (rc != 42) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #556 -- a rejected root task's code was collapsed to a bare -1,
 * so a driver that ended with, say, WASMOS_ERR_DRIVER_DEVICE_INIT exited with
 * no reason anyone could decode. */
static int test_a_rejected_root_returns_its_code(void) {
    memset(&g_config, 0, sizeof(g_config));
    g_config.resume = reject_with_device_init;
    const int32_t rc = wasmos_sys_wasm_async_run(&g_config, 0, 0, 0, 0);
    return rc == WASMOS_ERR_DRIVER_DEVICE_INIT ? 0 : __LINE__;
}

static int test_a_completed_root_returns_its_value(void) {
    memset(&g_config, 0, sizeof(g_config));
    g_config.resume = complete_with_zero;
    return wasmos_sys_wasm_async_run(&g_config, 0, 0, 0, 0) == 0 ? 0 : __LINE__;
}

/* A runtime that cannot run its task says so with a packed code, not -1. */
static int test_a_config_without_a_task_is_an_event_loop_failure(void) {
    memset(&g_config, 0, sizeof(g_config));
    if (wasmos_sys_wasm_async_run(NULL, 0, 0, 0, 0) != WASMOS_ERR_DRIVER_EVENT_LOOP ||
        wasmos_sys_wasm_async_run(&g_config, 0, 0, 0, 0) != WASMOS_ERR_DRIVER_EVENT_LOOP) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_rejected_root_returns_its_code),
        WASMOS_TEST_CASE(test_a_completed_root_returns_its_value),
        WASMOS_TEST_CASE(test_a_config_without_a_task_is_an_event_loop_failure),
        WASMOS_TEST_CASE(test_a_root_awaiting_its_own_task_does_not_park),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_service_runtime_wasm: ok\n");
    return 0;
}
