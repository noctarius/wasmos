/* stubs_loop_unpolled_ipc.c - the IPC imports src/shared/libsys/event_loop.c
 * references, for host suites that link the loop for its timers and never
 * poll or park it (test_fat_bringup, test_fs_backend_trust and its Zig twin,
 * test_fs_init_chan). Weak: a suite that drives one of these calls defines
 * its own, which wins. A select set cannot be created and nothing is ever
 * queued, so a poll that did run would find no message and return. */
#include <stdint.h>

#include "wasmos/libsys.h"

__attribute__((weak)) int32_t wasmos_ipc_select_create(void) {
    return WASMOS_INVAL;
}
__attribute__((weak)) int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    (void)sel;
    (void)endpoint;
    return WASMOS_INVAL;
}
__attribute__((weak)) int32_t wasmos_ipc_select_destroy(int32_t sel) {
    (void)sel;
    return WASMOS_INVAL;
}
__attribute__((weak)) int32_t wasmos_ipc_try_recv_messages(int32_t endpoint,
                                                           wasmos_ipc_message_t* out, int32_t len) {
    (void)endpoint;
    (void)out;
    (void)len;
    return 0;
}
__attribute__((weak)) int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint,
                                                          wasmos_ipc_message_t* out, int32_t len,
                                                          int32_t timeout_ms) {
    (void)sel;
    (void)endpoint;
    (void)out;
    (void)len;
    (void)timeout_ms;
    return 0;
}
__attribute__((weak)) int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
