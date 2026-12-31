/* ready_never - a service that never reports ready
 * (tests/test_spawn_ready_codes.py).
 *
 * Its manifest is kind "service", so the process manager waits for an explicit
 * PROC_IPC_NOTIFY_READY, which this module never sends: it parks on its own
 * endpoint, which nothing sends to, for the rest of its life. A receive does
 * not stand in for READY for a service (process_t.require_explicit_ready). A
 * spawner waiting for READY with a deadline is therefore answered at the
 * deadline. No arguments, no preconditions. */
#include <stdint.h>

#include "wasmos/imports.h"
#include "wasmos/ipc.h"

WASMOS_WASM_EXPORT int32_t initialize(void) {
    const int32_t endpoint = wasmos_ipc_create_endpoint();
    wasmos_ipc_message_t ignored;

    if (endpoint < 0) {
        return endpoint;
    }
    for (;;) {
        (void)wasmos_ipc_recv_message(endpoint, &ignored);
    }
}
