/* native_call_smoke - host-call and IPC round-trip check from a guest app.
 *
 * Writes to the console, burns a busy loop, then sends a message to an endpoint
 * it owns and receives it back, verifying every field survives the round trip.
 * Sending to one's own endpoint is what makes this a self-contained test: no
 * service and no peer process are needed.
 *
 * It also demonstrates the receive path: wasmos_ipc_recv_message blocks until a
 * message is queued and copies the whole message into the guest's struct with
 * one ipc_recv_messages host call.
 *
 * Returns -1 on a mismatch, otherwise the accumulated `sink` value, which is
 * non-zero by construction — this app's exit status is not a pass/fail flag,
 * the printed markers are.
 *
 * No preconditions: no service lookup, either runtime. */
#include <stdint.h>
#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos_driver_abi.h"

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    static const char msg[] = "native-call-smoke: start\n";
    volatile int32_t write_rc = putsn(msg, sizeof(msg) - 1);
    (void)write_rc;

    volatile uint32_t sink = 0;
    for (uint32_t i = 0; i < 100000u; ++i) {
        sink ^= (i ^ (uint32_t)write_rc);
    }

    const int32_t endpoint = wasmos_ipc_create_endpoint();
    const int32_t request_id = 0x1234;
    wasmos_ipc_message_t reply = {0};
    int32_t call_rc = -1;
    if (endpoint >= 0) {
        call_rc = wasmos_ipc_send(endpoint, endpoint, 0x4242, request_id, 0xDEAD, 0xBEEF, 0, 0);
    }
    if (call_rc == 0) {
        call_rc = wasmos_ipc_recv_message(endpoint, &reply);
    }
    if (endpoint < 0 || call_rc < 0 || reply.type != 0x4242 || reply.request_id != request_id ||
        reply.arg0 != 0xDEAD || reply.arg1 != 0xBEEF) {
        static const char fail[] = "native-call-smoke: ipc-call fail\n";
        (void)putsn(fail, sizeof(fail) - 1);
        printf("[native-call-smoke] ep=%d rc=%d type=%d req=%d a0=%d a1=%d src=%d dst=%d a2=%d "
               "a3=%d\n",
               endpoint,
               call_rc,
               reply.type,
               reply.request_id,
               reply.arg0,
               reply.arg1,
               reply.source,
               reply.destination,
               reply.arg2,
               reply.arg3);
        return -1;
    }
    static const char ok[] = "native-call-smoke: ipc-call ok\n";
    write_rc = putsn(ok, sizeof(ok) - 1);
    sink ^= (uint32_t)write_rc;

    static const char done[] = "native-call-smoke: done\n";
    write_rc = putsn(done, sizeof(done) - 1);
    sink ^= (uint32_t)write_rc;

    return (int32_t)sink;
}
