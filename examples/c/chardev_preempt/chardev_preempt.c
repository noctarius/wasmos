/* chardev_preempt - chardev_client's exchange, started from the shell.
 *
 * Same write-then-read exchange with the wasm chardev driver as
 * chardev_client, with a different byte value and an event loop that draws its
 * request ids from a different base, and it prints an "ok" line on success so
 * a shell test (tests/test_chardev_preempt.py) can match on output rather than
 * only on the exit status. What it checks is that the driver answers each
 * request with the request's own type, request id and byte while the probe is
 * an ordinary preemptible process among the running system's. It runs alone:
 * the driver keeps one byte for all clients, so another client writing between
 * this probe's write and read would fail its read check.
 *
 * As in chardev_client, the driver's name is awaited and each request sent as
 * an IPC future on the loop, which main() runs until that future settles. A
 * HANGUP of the driver rejects an outstanding request with WASMOS_PEER_GONE,
 * and a reply from the driver that matches no outstanding request (another
 * request id) rejects it with WASMOS_ERR_CHARDEV_BAD_REPLY.
 *
 * Returns 0 on success, otherwise the packed code of the first failed step (as
 * chardev_client documents them).
 *
 * Precondition: the "chardev" driver must be running or about to register. */
#include <stdint.h>
#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/coroutine_wasm.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define PREEMPT_NAME_TIMEOUT_MS 10000
/* How often an idle poll returns, so the name await's deadline is checked. */
#define PREEMPT_POLL_MS 100
#define PREEMPT_REQUEST_ID_BASE 101

typedef struct {
    int32_t type;
    int32_t value;
} preempt_expect_t;

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static int32_t g_chardev_endpoint = -1;
/* The request whose reply is outstanding; NULL between requests. */
static wasmos_sys_wasm_ipc_future_t* g_in_flight;

/* Default handler: a message that matches no outstanding request and no
 * handler. One from the driver answers a request this client does not have
 * outstanding -- it carries another request id -- and fails the outstanding
 * one with WASMOS_ERR_CHARDEV_BAD_REPLY rather than leaving it to wait for a
 * reply that will not come. */
static void preempt_on_unclaimed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->source == g_chardev_endpoint && g_in_flight) {
        wasmos_sys_wasm_ipc_future_cancel(g_in_flight, WASMOS_ERR_CHARDEV_BAD_REPLY);
    }
}

static void preempt_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->arg0 == g_chardev_endpoint && g_in_flight) {
        wasmos_sys_wasm_ipc_future_cancel(g_in_flight, WASMOS_PEER_GONE);
    }
}

/* The driver's negative status is passed on; any other reply but the expected
 * type with status 0 and the written byte is WASMOS_ERR_CHARDEV_BAD_REPLY. */
static int32_t preempt_reply_status(void* user, const wasmos_ipc_message_t* reply) {
    const preempt_expect_t* expect = (const preempt_expect_t*)user;
    if ((int32_t)reply->arg0 < 0) {
        return (int32_t)reply->arg0;
    }
    if ((int32_t)reply->type != expect->type || reply->arg0 != 0 ||
        (reply->arg1 & 0xFFu) != ((uint32_t)expect->value & 0xFFu)) {
        return WASMOS_ERR_CHARDEV_BAD_REPLY;
    }
    return 0;
}

/* Run the loop until `future` settles; 0 with its value, or its rejection. */
static int32_t preempt_await(wasmos_future_t* future, uintptr_t* out_value) {
    int32_t status = WASMOS_ERR_LIBSYS_BAD_ARGS;
    uintptr_t value = 0;
    if (!future) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    while (!wasmos_future_poll(future, &status, &value)) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
        wasmos_sys_svc_watch_set_expire(&g_watches);
    }
    if (out_value) {
        *out_value = value;
    }
    return status;
}

static int32_t preempt_request(int32_t reply_endpoint, int32_t type, int32_t arg0,
                               const preempt_expect_t* expect) {
    static wasmos_sys_wasm_ipc_future_t request;
    wasmos_sys_wasm_ipc_future_init(&request, preempt_reply_status, (void*)expect);
    g_in_flight = &request;
    int32_t status = preempt_await(
        wasmos_sys_wasm_ipc_future_send(
            &g_loop, &request, g_chardev_endpoint, reply_endpoint, type, arg0, 0, 0, 0, 0),
        0);
    g_in_flight = 0;
    return status;
}

int main(int argc, char** argv) {
    int32_t proc_endpoint = wasmos_startup_arg(0);
    (void)argc;
    (void)argv;

    int32_t reply_endpoint = wasmos_ipc_create_endpoint();
    if (reply_endpoint < 0) {
        return reply_endpoint;
    }
    if (proc_endpoint <= 0) {
        return WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;
    }
    wasmos_sys_event_loop_init(&g_loop, reply_endpoint, PREEMPT_REQUEST_ID_BASE);
    g_loop.poll_timeout_ms = PREEMPT_POLL_MS;
    int32_t status = wasmos_sys_event_register(&g_loop, WASMOS_IPC_HANGUP, preempt_on_hangup, 0);
    if (status == 0) {
        status = wasmos_sys_event_set_default(&g_loop, preempt_on_unclaimed, 0);
    }
    if (status == 0) {
        status = wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint);
    }
    if (status != 0) {
        return status;
    }

    static wasmos_sys_svc_await_t await_chardev;
    uintptr_t endpoint = 0;
    status = preempt_await(
        wasmos_sys_svc_await_start(&g_watches, &await_chardev, "chardev", PREEMPT_NAME_TIMEOUT_MS),
        &endpoint);
    if (status != 0) {
        return status;
    }
    g_chardev_endpoint = (int32_t)endpoint;
    g_loop.poll_timeout_ms = 0;
    if (wasmos_ipc_peer_await(reply_endpoint, g_chardev_endpoint) == WASMOS_NOENT) {
        return WASMOS_PEER_GONE;
    }

    const int32_t write_value = 0x5A;
    const preempt_expect_t write_reply = {WASM_CHARDEV_IPC_WRITE_RESP, write_value};
    status = preempt_request(reply_endpoint, WASM_CHARDEV_IPC_WRITE_REQ, write_value, &write_reply);
    if (status != 0) {
        return status;
    }
    const preempt_expect_t read_reply = {WASM_CHARDEV_IPC_READ_RESP, write_value};
    status = preempt_request(reply_endpoint, WASM_CHARDEV_IPC_READ_REQ, 0, &read_reply);
    if (status != 0) {
        return status;
    }

    static const char ok[] = "chardev-preempt: ok\n";
    putsn(ok, sizeof(ok) - 1);
    return 0;
}
