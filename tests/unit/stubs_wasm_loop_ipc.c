/* stubs_wasm_loop_ipc.c - a scripted IPC transport for host tests that link
 * src/libsys/wasm/ipc_future_wasm.c (the libsys event loop's callable
 * exports) from another language.
 *
 * One pending message: stub_ipc_queue arms it and the next wasmos_ipc_drain
 * delivers it; wasmos_ipc_send records the last message sent, which the
 * stub_ipc_sent_* accessors report. Select sets cannot be created, so a loop
 * never parks and drives the queued path only. The transfer-buffer calls
 * succeed and move nothing: these tests exercise the loop, not buffers. */
#include <stdint.h>

#include "wasmos/libsys.h"
#include "stubs_ipc_message.h"

static wasmos_ipc_message_t g_sent;
static wasmos_ipc_message_t g_queued;
static int g_armed;

/* The armed message comes from the endpoint the last request went to, as a
 * real reply does: a loop resolves an intent only from that endpoint. */
void stub_ipc_queue(int32_t type, int32_t request_id, int32_t arg0) {
    g_queued = (wasmos_ipc_message_t){
        .type = type, .request_id = request_id, .arg0 = arg0, .source = g_sent.destination};
    g_armed = 1;
}
int32_t stub_ipc_sent_type(void) {
    return g_sent.type;
}
int32_t stub_ipc_sent_request_id(void) {
    return g_sent.request_id;
}
int32_t stub_ipc_sent_arg(int32_t i) {
    const int32_t args[4] = {g_sent.arg0, g_sent.arg1, g_sent.arg2, g_sent.arg3};
    return (i >= 0 && i < 4) ? args[i] : 0;
}

int32_t wasmos_ipc_send(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                        int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    g_sent = (wasmos_ipc_message_t){.type = type,
                                    .request_id = request_id,
                                    .arg0 = arg0,
                                    .arg1 = arg1,
                                    .arg2 = arg2,
                                    .arg3 = arg3,
                                    .source = source,
                                    .destination = destination};
    return 0;
}
/* Every awaited endpoint has a live owner: the IPC-future bridge awaits the
 * destination before each send, and these tests never end a server. */
int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    (void)awaited;
    return 0;
}
int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    if (!g_armed) {
        return 0;
    }
    g_armed = 0;
    return 1;
}
/* Fields in wasmos_ipc_message_read_last's order: 0=type, 1=request_id,
 * 2=arg0, 3=arg1, 4=source, 5=destination, 6=arg2, 7=arg3. */
int32_t wasmos_ipc_last_field(int32_t field) {
    switch (field) {
    case 0:
        return g_queued.type;
    case 1:
        return g_queued.request_id;
    case 2:
        return g_queued.arg0;
    case 3:
        return g_queued.arg1;
    case 4:
        return g_queued.source;
    case 5:
        return g_queued.destination;
    case 6:
        return g_queued.arg2;
    case 7:
        return g_queued.arg3;
    default:
        return 0;
    }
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
/* The loops here take no doorbell: a notification endpoint is never raised. */
int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
/* The loops here arm no timer, so the clock never has to move. Weak: a suite
 * linking this file with a clock of its own (stubs_libui_zig.c) keeps it. */
__attribute__((weak)) int32_t wasmos_sched_ticks(void) {
    return 0;
}
/* The FS request future (ipc_future_wasm.c) yields before re-sending a request
 * fs-manager answered BUSY; nothing here runs concurrently, so it returns. */
int32_t wasmos_sched_yield(void) {
    return 0;
}

int32_t wasmos_ipc_select_create(void) {
    return -1;
}
int32_t wasmos_ipc_select_add(int32_t select_id, int32_t endpoint) {
    (void)select_id;
    (void)endpoint;
    return -1;
}
int32_t wasmos_ipc_select_wait(int32_t select_id) {
    (void)select_id;
    return -1;
}
int32_t wasmos_ipc_select_wait_timeout(int32_t select_id, int32_t timeout_ms) {
    (void)select_id;
    (void)timeout_ms;
    return -1;
}
int32_t wasmos_ipc_select_destroy(int32_t select_id) {
    (void)select_id;
    return -1;
}
int32_t wasmos_xfer_buffer_acquire(int32_t size) {
    return size > 0 ? 1 : -1;
}
int32_t wasmos_xfer_buffer_borrow(int32_t endpoint, int32_t buffer, int32_t flags) {
    (void)endpoint;
    (void)buffer;
    (void)flags;
    return 1;
}
int32_t wasmos_xfer_buffer_release(int32_t buffer) {
    (void)buffer;
    return 0;
}
int32_t wasmos_xfer_buffer_write(int32_t buffer, const void* ptr, int32_t len, int32_t offset) {
    (void)buffer;
    (void)ptr;
    (void)len;
    (void)offset;
    return 0;
}
int32_t wasmos_xfer_buffer_read(int32_t buffer, void* ptr, int32_t len, int32_t offset) {
    (void)buffer;
    (void)ptr;
    (void)len;
    (void)offset;
    return 0;
}
