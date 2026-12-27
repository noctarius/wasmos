/* libui_host_stubs.c - weak host definitions of the host calls and libsys
 * functions libui references, for the host tests that compile libui
 * (src/libui/src) whole. A test that drives one of them defines it itself and
 * its definition replaces the stub; a stub that is reached aborts the test, as
 * a call the test did not arrange for is a test bug. */
#include <stdlib.h>

#include "stubs_ipc_message.h"
#include "wasmos/libui.h"

/* The tests compile against the WASMOS libc headers, so the host's stdio is
 * not reachable; the stub's name is what a debugger shows at the abort. */
#define LIBUI_HOST_STUB(name)                                                                      \
    do {                                                                                           \
        (void)(name);                                                                              \
        abort();                                                                                   \
    } while (0)

__attribute__((weak)) int32_t wasmos_ipc_create_endpoint(void) {
    LIBUI_HOST_STUB("wasmos_ipc_create_endpoint");
}
__attribute__((weak)) int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    LIBUI_HOST_STUB("wasmos_ipc_drain");
}
__attribute__((weak)) int32_t wasmos_ipc_last_field(int32_t field) {
    (void)field;
    LIBUI_HOST_STUB("wasmos_ipc_last_field");
}
/* Over the drain and last_field a test scripts, one message per call
 * (stubs_ipc_message.h). */
__attribute__((weak)) int32_t wasmos_ipc_try_recv_messages(int32_t endpoint,
                                                           wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}
/* ipc_select_wait_recv over the waits and drain above (stubs_ipc_message.h). */
__attribute__((weak)) int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint,
                                                          wasmos_ipc_message_t* out, int32_t len,
                                                          int32_t timeout_ms) {
    (void)len;
    const int32_t queued = stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
    if (queued != 0) {
        return queued; /* the kernel's wait returns at once on a queued message */
    }
    const int32_t waited = timeout_ms > 0 ? wasmos_ipc_select_wait_timeout(sel, timeout_ms)
                                          : wasmos_ipc_select_wait(sel);
    return waited < 0 ? waited : stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}
__attribute__((weak)) int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    (void)awaited;
    LIBUI_HOST_STUB("wasmos_ipc_peer_await");
}
__attribute__((weak)) int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    (void)sel;
    (void)endpoint;
    LIBUI_HOST_STUB("wasmos_ipc_select_add");
}
__attribute__((weak)) int32_t wasmos_ipc_select_create(void) {
    LIBUI_HOST_STUB("wasmos_ipc_select_create");
}
__attribute__((weak)) int32_t wasmos_ipc_select_destroy(int32_t sel) {
    (void)sel;
    LIBUI_HOST_STUB("wasmos_ipc_select_destroy");
}
__attribute__((weak)) int32_t wasmos_ipc_select_wait(int32_t sel) {
    (void)sel;
    LIBUI_HOST_STUB("wasmos_ipc_select_wait");
}
__attribute__((weak)) int32_t wasmos_ipc_select_wait_timeout(int32_t sel, int32_t timeout_ms) {
    (void)sel;
    (void)timeout_ms;
    LIBUI_HOST_STUB("wasmos_ipc_select_wait_timeout");
}
__attribute__((weak)) int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type,
                                              int32_t request_id, int32_t arg0, int32_t arg1,
                                              int32_t arg2, int32_t arg3) {
    (void)dest;
    (void)src;
    (void)type;
    (void)request_id;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    LIBUI_HOST_STUB("wasmos_ipc_send");
}
__attribute__((weak)) int32_t wasmos_proc_notify_ready(void) {
    LIBUI_HOST_STUB("wasmos_proc_notify_ready");
}
__attribute__((weak)) int32_t wasmos_sched_ticks(void) {
    LIBUI_HOST_STUB("wasmos_sched_ticks");
}
__attribute__((weak)) int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    LIBUI_HOST_STUB("wasmos_ipc_notification_take");
}
__attribute__((weak)) int32_t wasmos_sys_svc_watch_set_init(wasmos_sys_svc_watch_set_t* set,
                                                            wasmos_sys_event_loop_t* loop,
                                                            int32_t proc_endpoint) {
    (void)set;
    (void)loop;
    (void)proc_endpoint;
    LIBUI_HOST_STUB("wasmos_sys_svc_watch_set_init");
}
__attribute__((weak)) int32_t wasmos_sys_svc_watch_start(wasmos_sys_svc_watch_set_t* set,
                                                         wasmos_sys_svc_watch_t* watch,
                                                         const char* name, int32_t timeout_ms,
                                                         wasmos_sys_svc_bind_fn on_bind,
                                                         wasmos_sys_svc_fail_fn on_fail,
                                                         void* user) {
    (void)set;
    (void)watch;
    (void)name;
    (void)timeout_ms;
    (void)on_bind;
    (void)on_fail;
    (void)user;
    LIBUI_HOST_STUB("wasmos_sys_svc_watch_start");
}
__attribute__((weak)) void wasmos_sys_svc_watch_stop(wasmos_sys_svc_watch_t* watch) {
    (void)watch;
    LIBUI_HOST_STUB("wasmos_sys_svc_watch_stop");
}
__attribute__((weak)) int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    LIBUI_HOST_STUB("wasmos_xfer_buffer_acquire");
}
__attribute__((weak)) int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id,
                                                        int32_t flags) {
    (void)grantee;
    (void)buffer_id;
    (void)flags;
    LIBUI_HOST_STUB("wasmos_xfer_buffer_borrow");
}
__attribute__((weak)) int32_t wasmos_xfer_buffer_map(int32_t buffer_id) {
    (void)buffer_id;
    LIBUI_HOST_STUB("wasmos_xfer_buffer_map");
}
__attribute__((weak)) int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len,
                                                      int32_t offset) {
    (void)buffer_id;
    (void)dst;
    (void)len;
    (void)offset;
    LIBUI_HOST_STUB("wasmos_xfer_buffer_read");
}
__attribute__((weak)) int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    LIBUI_HOST_STUB("wasmos_xfer_buffer_release");
}
__attribute__((weak)) int32_t wasmos_xfer_buffer_unmap(int32_t buffer_id) {
    (void)buffer_id;
    LIBUI_HOST_STUB("wasmos_xfer_buffer_unmap");
}
