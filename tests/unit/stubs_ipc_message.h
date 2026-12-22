/* stubs_ipc_message.h - the whole-message receive calls (ipc_recv_messages,
 * ipc_try_recv_messages, ipc_last_message; abi/hostcalls.yaml) for host tests
 * whose scripted transport fakes the one-message receives and ipc_last_field.
 *
 * A stub defines each call it needs on top of its own receive fake:
 *
 *     int32_t wasmos_ipc_try_recv_messages(int32_t ep, wasmos_ipc_message_t* out,
 *                                          int32_t len) {
 *         (void)len;
 *         return stub_ipc_message_take(wasmos_ipc_drain(ep), out);
 *     }
 *
 * A receive that reports a message is read back through the stub's
 * wasmos_ipc_last_field into the guest layout, one message per call: a batch
 * receive may return any count from 1 to its capacity, so a scripted transport
 * that hands out one message at a time honors the contract. */
#ifndef WASMOS_TESTS_UNIT_STUBS_IPC_MESSAGE_H
#define WASMOS_TESTS_UNIT_STUBS_IPC_MESSAGE_H

#include <stdint.h>

#include "wasmos/api.h"

/* The last-received message as the stub's wasmos_ipc_last_field reports it, in
 * wasmos_ipc_message_t order. The field ids are WASMOS_IPC_FIELD_*
 * (wasmos_driver_abi.h), which number the fields in a different order: type 0,
 * request_id 1, arg0 2, arg1 3, source 4, destination 5, arg2 6, arg3 7. */
static inline void stub_ipc_message_from_last_field(wasmos_ipc_message_t* out) {
    out->type = wasmos_ipc_last_field(0);
    out->request_id = wasmos_ipc_last_field(1);
    out->arg0 = wasmos_ipc_last_field(2);
    out->arg1 = wasmos_ipc_last_field(3);
    out->arg2 = wasmos_ipc_last_field(6);
    out->arg3 = wasmos_ipc_last_field(7);
    out->source = wasmos_ipc_last_field(4);
    out->destination = wasmos_ipc_last_field(5);
}

/* `rc` is a one-message receive's result: positive when it took a message.
 * Returns 1 with `*out` filled for a taken message, else `rc` unchanged (0 for
 * an empty queue, the receive's negative code). */
static inline int32_t stub_ipc_message_take(int32_t rc, wasmos_ipc_message_t* out) {
    if (rc <= 0) {
        return rc;
    }
    stub_ipc_message_from_last_field(out);
    return 1;
}

/* ipc_select_wait_recv over a stub's waits and one-message receive: `waited` is
 * what the stub's wait returned and `rc` its receive from the call's endpoint,
 * made after the wait. A stub's wait does not block and may report a timeout
 * for a wake that delivered, so the receive is made whatever the wait said, and
 * a message it took wins. Otherwise a failed wait's code is returned, else 0:
 * the wake was for another endpoint of the set.
 *
 *     int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t ep,
 *                                         wasmos_ipc_message_t* out, int32_t len,
 *                                         int32_t timeout_ms) {
 *         (void)len;
 *         const int32_t waited = timeout_ms > 0
 *                                    ? wasmos_ipc_select_wait_timeout(sel, timeout_ms)
 *                                    : wasmos_ipc_select_wait(sel);
 *         return stub_ipc_select_wait_take(waited, wasmos_ipc_drain(ep), out);
 *     }
 */
static inline int32_t stub_ipc_select_wait_take(int32_t waited, int32_t rc,
                                                wasmos_ipc_message_t* out) {
    if (rc > 0) {
        return stub_ipc_message_take(rc, out);
    }
    if (rc < 0) {
        return rc;
    }
    return waited < 0 ? waited : 0;
}

#endif
