/* stubs_libui_zig.c - the host calls the libui Zig shim reaches beyond the
 * event loop's transport (tests/unit/stubs_wasm_loop_ipc.c), for host tests of
 * src/libui/zig/libui.zig.
 *
 * The window gets endpoint STUB_UI_ENDPOINT. The service-name watches start
 * and never report, so an open stays waiting for the gfx and font services:
 * the window is never drawn, and nothing here answers a request. Every other
 * call answers its failure value, so a case that reached one by accident fails
 * rather than proceeding on a fabricated success. */
#include <stdint.h>

#include "wasmos/libsys.h"

#define STUB_UI_ENDPOINT 77

int32_t stub_ui_endpoint(void) {
    return STUB_UI_ENDPOINT;
}
int32_t stub_hangup_type(void) {
    return WASMOS_IPC_HANGUP;
}

int32_t wasmos_ipc_create_endpoint(void) {
    return STUB_UI_ENDPOINT;
}
int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    (void)awaited;
    return -1;
}
int32_t wasmos_ipc_select_one(int32_t endpoint) {
    (void)endpoint;
    return -1;
}
int32_t wasmos_sched_yield(void) {
    return -1;
}
int32_t wasmos_sched_ticks(void) {
    return 0;
}
int32_t wasmos_proc_notify_ready(void) {
    return -1;
}
int32_t wasmos_xfer_buffer_map(int32_t buffer_id) {
    (void)buffer_id;
    return -1;
}
int32_t wasmos_xfer_buffer_unmap(int32_t buffer_id) {
    (void)buffer_id;
    return -1;
}
int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                      wasmos_sys_event_loop_t* loop, int32_t proc_endpoint) {
    (void)set;
    (void)loop;
    (void)proc_endpoint;
    return 0;
}
int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    (void)set;
    (void)watch;
    (void)name;
    (void)timeout_ms;
    (void)on_bind;
    (void)on_fail;
    (void)user;
    return 0;
}
void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
}
