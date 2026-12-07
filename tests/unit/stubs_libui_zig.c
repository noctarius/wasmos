/* stubs_libui_zig.c - the host calls the libui Zig shim reaches beyond the
 * event loop's transport (tests/unit/stubs_wasm_loop_ipc.c), for host tests of
 * src/libui/zig/libui.zig.
 *
 * The window gets endpoint STUB_UI_ENDPOINT. The service-name watches start
 * and report only what a test asks stub_svc_bind for, so an open stays waiting
 * for the gfx and font services:
 * the window is never drawn, and nothing here answers a request. Every other
 * call answers its failure value, so a case that reached one by accident fails
 * rather than proceeding on a fabricated success. */
#include <stddef.h>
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
/* The last watch started: its name, and what stub_svc_bind needs to report a
 * bind to it. */
static char g_watch_name[WASMOS_SVC_NAME_MAX];
static wasmos_sys_svc_watch_t* g_watch;
static wasmos_sys_svc_bind_fn g_watch_bind;
static void* g_watch_user;

const char* stub_svc_watched_name(void) {
    return g_watch_name;
}
/* Report the last watch's name as bound to `endpoint`, as the PM's
 * SVC_IPC_NAME_EVENT would. */
void stub_svc_bind(int32_t endpoint) {
    if (g_watch_bind)
        g_watch_bind(g_watch_user, g_watch, endpoint);
}

int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set, wasmos_sys_svc_watch_t* watch,
                                   const char* name, int32_t timeout_ms,
                                   wasmos_sys_svc_bind_fn on_bind, wasmos_sys_svc_fail_fn on_fail,
                                   void* user) {
    (void)set;
    (void)timeout_ms;
    (void)on_fail;
    size_t i = 0;
    for (; name && name[i] && i + 1 < sizeof(g_watch_name); i++)
        g_watch_name[i] = name[i];
    g_watch_name[i] = 0;
    g_watch = watch;
    g_watch_bind = on_bind;
    g_watch_user = user;
    return 0;
}
void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
}
