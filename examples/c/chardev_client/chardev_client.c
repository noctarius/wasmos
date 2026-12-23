/* chardev_client - the minimal "talk to a driver over IPC" tutorial.
 *
 * Demonstrates the standard client sequence every WASMOS guest uses to reach a
 * service, with nothing that waits on a reply directly:
 *   1. read the process-manager endpoint from startup argument 0
 *      (wasmos_startup_arg(0)) — it is not passed in argv;
 *   2. create an endpoint of one's own and bind an event loop to it
 *      (wasmos_sys_event_loop_init): every message for this process arrives
 *      there, and the loop routes it — a reply to the request it answers, any
 *      other message to a handler by type;
 *   3. await the service by name (wasmos_sys_svc_await_start): a future that
 *      resolves with the endpoint once a driver has registered "chardev", and
 *      rejects with WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT when none does in
 *      time — the driver may still be starting, so the name is watched rather
 *      than looked up in a retry loop;
 *   4. send each request as an IPC future (wasmos_sys_wasm_ipc_future_send):
 *      the request goes out at once, and the reply that carries its request id
 *      from the endpoint it was sent to settles the future. A reply-status
 *      callback decides whether that reply resolves or rejects it.
 * Between those steps main() runs the loop until the future it needs has
 * settled (chardev_await): each poll parks on the loop's select set until a
 * message arrives, then delivers it. The process keeps serving its endpoint
 * the whole time, and the loop answers a liveness probe or a peer's HANGUP
 * while a request is outstanding, which a receive blocked on one reply cannot.
 *
 * A driver that ends while a request is outstanding never answers it. The
 * kernel reports that end as WASMOS_IPC_HANGUP once the client has registered
 * an await on the driver's endpoint (wasmos_ipc_peer_await,
 * docs/architecture/09-process-and-ipc.md "Peer Hangup"), and the handler
 * rejects the outstanding future with WASMOS_PEER_GONE.
 *
 * The exchange itself writes one byte to the wasm chardev driver and reads it
 * back; each reply must be of the request's type and carry status 0 and the
 * byte written (docs/architecture/17-console-io-and-character-device.md). A
 * reply from the driver that matches no outstanding request (another request
 * id) reaches the loop's default handler, which fails the outstanding request.
 *
 * Returns 0 on success, otherwise the packed code of the first failed step:
 * WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT when the spawn info names no process
 * manager, the code of the host call or of the name await, the driver's own
 * status (WASMOS_ERR_CHARDEV_*), WASMOS_PEER_GONE, or
 * WASMOS_ERR_CHARDEV_BAD_REPLY for a reply that breaks the protocol. There is no console output, so
 * the exit status is the whole result.
 *
 * Precondition: the "chardev" driver must be running or about to register. */
#include <stdint.h>
#include "wasmos/api.h"
#include "wasmos/coroutine_wasm.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* How long the driver has to register its name. */
#define CHARDEV_NAME_TIMEOUT_MS 10000
/* How often an idle poll returns, so the name await's deadline is checked even
 * when no message arrives. */
#define CHARDEV_POLL_MS 100

/* What a reply must be for the reply-status callback to resolve its future. */
typedef struct {
    int32_t type;
    int32_t value;
} chardev_expect_t;

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static int32_t g_chardev_endpoint = -1;
/* The request whose reply is outstanding, which a HANGUP of the driver
 * rejects; NULL between requests. */
static wasmos_sys_wasm_ipc_future_t* g_in_flight;

/* The kernel reports the end of an awaited peer with arg0 naming its endpoint. */
/* Default handler: a message that matches no outstanding request and no
 * handler. One from the driver answers a request this client does not have
 * outstanding -- it carries another request id -- and fails the outstanding
 * one with WASMOS_ERR_CHARDEV_BAD_REPLY rather than leaving it to wait for a
 * reply that will not come. */
static void chardev_on_unclaimed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->source == g_chardev_endpoint && g_in_flight) {
        wasmos_sys_wasm_ipc_future_cancel(g_in_flight, WASMOS_ERR_CHARDEV_BAD_REPLY);
    }
}

static void chardev_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->arg0 == g_chardev_endpoint && g_in_flight) {
        wasmos_sys_wasm_ipc_future_cancel(g_in_flight, WASMOS_PEER_GONE);
    }
}

/* Reply-status callback: 0 resolves the future, a negative code rejects it. A
 * negative status word is the driver's own verdict and is passed on. */
static int32_t chardev_reply_status(void* user, const wasmos_ipc_message_t* reply) {
    const chardev_expect_t* expect = (const chardev_expect_t*)user;
    if ((int32_t)reply->arg0 < 0) {
        return (int32_t)reply->arg0;
    }
    if ((int32_t)reply->type != expect->type || reply->arg0 != 0 ||
        (reply->arg1 & 0xFFu) != ((uint32_t)expect->value & 0xFFu)) {
        return WASMOS_ERR_CHARDEV_BAD_REPLY;
    }
    return 0;
}

/* Run the loop until `future` settles. Returns 0 with the resolved value in
 * *out_value (optional), or the code the future was rejected with. */
static int32_t chardev_await(wasmos_future_t* future, uintptr_t* out_value) {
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

/* Send one request to the driver and await the reply `expect` describes.
 * Returns 0 or the code its future was rejected with. */
static int32_t chardev_request(int32_t reply_endpoint, int32_t type, int32_t arg0,
                               const chardev_expect_t* expect) {
    static wasmos_sys_wasm_ipc_future_t request;
    wasmos_sys_wasm_ipc_future_init(&request, chardev_reply_status, (void*)expect);
    g_in_flight = &request;
    int32_t status = chardev_await(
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
    wasmos_sys_event_loop_init(&g_loop, reply_endpoint, 1);
    g_loop.poll_timeout_ms = CHARDEV_POLL_MS;
    int32_t status = wasmos_sys_event_register(&g_loop, WASMOS_IPC_HANGUP, chardev_on_hangup, 0);
    if (status == 0) {
        status = wasmos_sys_event_set_default(&g_loop, chardev_on_unclaimed, 0);
    }
    if (status == 0) {
        status = wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint);
    }
    if (status != 0) {
        return status;
    }

    static wasmos_sys_svc_await_t await_chardev;
    uintptr_t endpoint = 0;
    status = chardev_await(
        wasmos_sys_svc_await_start(&g_watches, &await_chardev, "chardev", CHARDEV_NAME_TIMEOUT_MS),
        &endpoint);
    if (status != 0) {
        return status;
    }
    g_chardev_endpoint = (int32_t)endpoint;
    /* Nothing is left to time out: from here a poll parks until a message. */
    g_loop.poll_timeout_ms = 0;
    if (wasmos_ipc_peer_await(reply_endpoint, g_chardev_endpoint) == WASMOS_NOENT) {
        return WASMOS_PEER_GONE;
    }

    const int32_t write_value = 0x41;
    const chardev_expect_t write_reply = {WASM_CHARDEV_IPC_WRITE_RESP, write_value};
    status = chardev_request(reply_endpoint, WASM_CHARDEV_IPC_WRITE_REQ, write_value, &write_reply);
    if (status != 0) {
        return status;
    }
    const chardev_expect_t read_reply = {WASM_CHARDEV_IPC_READ_RESP, write_value};
    return chardev_request(reply_endpoint, WASM_CHARDEV_IPC_READ_REQ, 0, &read_reply);
}
