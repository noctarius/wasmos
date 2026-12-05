/* font_probe - open one font handle and exit, or ask about someone else's.
 *
 * Usage: font_probe [handle]
 *
 * Without an argument it opens a FONT_ID_ROBOTO handle at 14 px and reports
 * "font-probe: handle <id>", or "font-probe: open failed <status>" when the
 * font service refuses it. It never closes the handle: there is no close
 * request, and ending is how a client gives its handles back.
 *
 * With a handle id it sends FONT_IPC_GET_METRICS_REQ for that handle and
 * reports "font-probe: metrics <status>". For a handle another client opened,
 * the service answers WASMOS_ERR_FONT_PERMISSION while the handle exists and
 * WASMOS_ERR_FONT_INVALID once it has been freed, which is how
 * tests/test_font_handle_reclaim.py observes that an ended client's handles
 * were released.
 *
 * Either way "font-probe: no font service" means the name was not bound within
 * the deadline, and "font-probe: request failed <status>" that the request
 * itself could not be completed. Exits 0 when the service answered, 1
 * otherwise.
 *
 * Nothing here waits on a reply directly: the service name is awaited and the
 * request sent as futures on one event loop, which the loop below pumps until
 * they settle. */
#include <stdint.h>

#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/coroutine_wasm.h"
#include "wasmos/font_ipc.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"

#define PROBE_PX 14
#define PROBE_NAME_TIMEOUT_MS 5000

/* How often the loop wakes with nothing delivered, so the name watch's deadline
 * is checked even when no message arrives. */
#define PROBE_POLL_MS 100

/* Pump `loop` until `future` settles; returns its status and value. */
static int32_t probe_wait(wasmos_sys_event_loop_t* loop, wasmos_sys_svc_watch_set_t* set,
                          wasmos_future_t* future, uintptr_t* out_value) {
    int32_t status = -1;
    while (!wasmos_future_poll(future, &status, out_value)) {
        (void)wasmos_sys_event_loop_poll(loop, 1);
        wasmos_sys_svc_watch_set_expire(set);
    }
    return status;
}

/* Parse a positive decimal handle id; 0 when `text` is not one. */
static int32_t probe_parse_handle(const char* text) {
    int32_t value = 0;
    if (!text || !*text) {
        return 0;
    }
    for (; *text; ++text) {
        if (*text < '0' || *text > '9' || value > 100000000) {
            return 0;
        }
        value = value * 10 + (*text - '0');
    }
    return value;
}

int main(void) {
    static wasmos_sys_event_loop_t loop;
    static wasmos_sys_svc_watch_set_t watches;
    static wasmos_sys_svc_await_t await_font;
    static wasmos_sys_wasm_ipc_future_t open_req;
    const int32_t reply_ep = wasmos_ipc_create_endpoint();
    uintptr_t value = 0;
    int32_t status;
    char arg_buf[32];
    char* args[3];
    const int arg_count = wasmos_startup_argv(arg_buf, sizeof(arg_buf), args, 3);
    const int32_t query = arg_count > 1 ? probe_parse_handle(args[1]) : 0;

    if (reply_ep < 0) {
        return 1;
    }
    wasmos_sys_event_loop_init(&loop, reply_ep, 0x100);
    loop.poll_timeout_ms = PROBE_POLL_MS;
    if (wasmos_sys_svc_watch_set_init(&watches, &loop, wasmos_startup_arg(0)) != 0) {
        return 1;
    }
    status =
        probe_wait(&loop,
                   &watches,
                   wasmos_sys_svc_await_start(&watches, &await_font, "font", PROBE_NAME_TIMEOUT_MS),
                   &value);
    if (status != 0) {
        printf("font-probe: no font service\n");
        return 1;
    }
    wasmos_sys_wasm_ipc_future_init(&open_req, NULL, NULL);
    status = probe_wait(
        &loop,
        &watches,
        wasmos_sys_wasm_ipc_future_send(&loop,
                                        &open_req,
                                        (int32_t)value,
                                        reply_ep,
                                        query ? FONT_IPC_GET_METRICS_REQ : FONT_IPC_OPEN_FONT_REQ,
                                        query ? query : FONT_ID_ROBOTO,
                                        query ? 0 : PROBE_PX,
                                        0,
                                        0,
                                        NULL),
        &value);
    if (status != 0) {
        printf("font-probe: request failed %d\n", (int)status);
        return 1;
    }
    const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&open_req);
    if (query) {
        printf("font-probe: metrics %d\n", (int)reply->arg0);
        return 0;
    }
    if (reply->type == FONT_IPC_RESP && reply->arg0 == WASMOS_ERR_NONE && reply->arg1 > 0) {
        printf("font-probe: handle %d\n", (int)reply->arg1);
        return 0;
    }
    printf("font-probe: open failed %d\n", (int)reply->arg0);
    return 1;
}
