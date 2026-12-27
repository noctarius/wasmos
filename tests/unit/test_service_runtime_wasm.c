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
int32_t wasmos_ipc_select_create(void) {
    return -1; /* no select set: the runtime's loop is never parked here */
}
int32_t wasmos_ipc_select_add(int32_t s, int32_t e) {
    (void)s;
    (void)e;
    return -1;
}
int32_t wasmos_ipc_select_destroy(int32_t s) {
    (void)s;
    return -1;
}
/* Reached only by a root task left waiting on a reply, which no case starts. */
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
int32_t wasmos_ipc_select_wait(int32_t s) {
    (void)s;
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
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_service_runtime_wasm: ok\n");
    return 0;
}
