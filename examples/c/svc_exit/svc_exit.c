/* svc_exit - a service whose READY and whose exit are two observable moments
 * (tests/test_cli.py).
 *
 * Its manifest is kind "service", so the process manager expects an explicit
 * READY from it. It sleeps SVC_EXIT_READY_AFTER_MS, prints "svc_exit: ready"
 * and sends PROC_IPC_NOTIFY_READY; sleeps SVC_EXIT_RUN_MS, prints
 * "svc_exit: ending" and ends with exit status SVC_EXIT_STATUS. A spawner that
 * continues at READY is seen to continue between the two lines, one that waits
 * for the exit after the second, with that status. No arguments, no
 * preconditions. */
#include <stdint.h>

#include "string.h"
#include "wasmos/api.h"
#include "wasmos/imports.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define SVC_EXIT_READY_AFTER_MS 400
#define SVC_EXIT_RUN_MS 800
#define SVC_EXIT_STATUS 7

static void svc_exit_say(const char* line) {
    (void)wasmos_console_write(addr_cast(int32_t, line), (int32_t)strlen(line));
}

WASMOS_WASM_EXPORT int32_t initialize(void) {
    const int32_t proc_endpoint = wasmos_startup_proc_endpoint();
    const int32_t endpoint = wasmos_ipc_create_endpoint();

    (void)wasmos_sched_sleep_ms(SVC_EXIT_READY_AFTER_MS);
    svc_exit_say("svc_exit: ready\n");
    if (proc_endpoint >= 0 && endpoint >= 0) {
        /* The acknowledgement is never received: the endpoint ends with the
         * process. */
        (void)wasmos_ipc_send(proc_endpoint, endpoint, PROC_IPC_NOTIFY_READY, 1, 0, 0, 0, 0);
    }
    (void)wasmos_sched_sleep_ms(SVC_EXIT_RUN_MS);
    svc_exit_say("svc_exit: ending\n");
    return SVC_EXIT_STATUS;
}
