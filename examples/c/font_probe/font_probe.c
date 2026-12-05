/* font_probe - open one font handle and exit.
 *
 * Opens a FONT_ID_ROBOTO handle at 14 px and reports the outcome on its console:
 * "font-probe: handle <id>" on success, "font-probe: open failed <status>" when
 * the font service refuses it, "font-probe: no font service" when the name is
 * not bound within the deadline. Exits 0 on success, 1 otherwise. It never
 * closes the handle: there is no close request, and ending is how a client
 * gives its handles back. tests/test_font_handle_reclaim.py runs it repeatedly
 * to show that a client's handles are released when it ends.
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

int main(void) {
    static wasmos_sys_event_loop_t loop;
    static wasmos_sys_svc_watch_set_t watches;
    static wasmos_sys_svc_await_t await_font;
    static wasmos_sys_wasm_ipc_future_t open_req;
    const int32_t reply_ep = wasmos_ipc_create_endpoint();
    uintptr_t value = 0;
    int32_t status;

    if (reply_ep < 0) {
        return 1;
    }
    wasmos_sys_event_loop_init(&loop, reply_ep, 0x100);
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
    (void)probe_wait(&loop,
                     &watches,
                     wasmos_sys_wasm_ipc_future_send(&loop,
                                                     &open_req,
                                                     (int32_t)value,
                                                     reply_ep,
                                                     FONT_IPC_OPEN_FONT_REQ,
                                                     FONT_ID_ROBOTO,
                                                     PROBE_PX,
                                                     0,
                                                     0,
                                                     NULL),
                     &value);
    const wasmos_ipc_message_t* reply = wasmos_sys_wasm_ipc_future_reply(&open_req);
    if (reply->type == FONT_IPC_RESP && reply->arg0 == WASMOS_ERR_NONE && reply->arg1 > 0) {
        printf("font-probe: handle %d\n", (int)reply->arg1);
        return 0;
    }
    printf("font-probe: open failed %d\n", (int)reply->arg0);
    return 1;
}
