/* ready_then_exit - a service that reports ready and ends at once
 * (tests/test_spawn_ready_codes.py).
 *
 * Its manifest is kind "service", so the process manager waits for an explicit
 * READY. It latches READY through the proc_notify_ready host call, which sends
 * no IPC, so the process manager learns of it only when it next polls the
 * spawn (pm_poll_sync_spawn), and by then this process has usually ended: its
 * entry returns 0 straight after. A spawner answered at READY is answered
 * READY. No arguments, no preconditions. */
#include <stdint.h>

#include "wasmos/api.h"
#include "wasmos/imports.h"

WASMOS_WASM_EXPORT int32_t initialize(void) {
    (void)wasmos_proc_notify_ready();
    return 0;
}
