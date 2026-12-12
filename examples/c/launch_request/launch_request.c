/* launch_request - an unprivileged process asking the workbench to start a
 * package (WORKBENCH_IPC_LAUNCH_REQ with WASMOS_WORKBENCH_LAUNCH_PATH), the
 * fixture of tests/test_workbench_launch_confirm.py (#557).
 *
 * It holds ipc.basic only, so the workbench starts what it names at once only
 * when the package declares nothing beyond what any app gets; anything more
 * waits for the user's answer in a system-modal window. Usage:
 *   launch_request /path/to/package.wap
 * Prints the workbench's answer and exits with 0 when a process started:
 *   [test] launch_request pid=<pid>
 *   [test] launch_request status=<packed code>
 * Nothing blocks: the workbench is found by a service watch, and the request
 * is an intent on one event loop. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_watch;
static const char* g_path;
static int32_t g_buffer = -1;
static int32_t g_exit = -1;

static void on_answer(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)wasmos_xfer_buffer_release(g_buffer);
    if (msg->type == WORKBENCH_IPC_RESP && msg->arg1 > 0) {
        printf("[test] launch_request pid=%d\n", (int)msg->arg1);
        g_exit = 0;
    } else {
        printf("[test] launch_request status=%d\n", (int)msg->arg0);
        g_exit = 1;
    }
}

static void on_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    const uint32_t len = (uint32_t)strlen(g_path);
    wasmos_workbench_request_t d;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_WORKBENCH_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.flags = WASMOS_WORKBENCH_LAUNCH_PATH;
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = len;
    const int32_t size = (int32_t)(sizeof(d) + len);
    g_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_buffer < 0 || wasmos_xfer_buffer_write(g_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(g_buffer, g_path, (int32_t)len, (int32_t)d.name_off) != 0 ||
        wasmos_xfer_buffer_borrow(
            endpoint, g_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) <= 0 ||
        wasmos_sys_intent_send(&g_loop,
                               endpoint,
                               g_loop.receiver_endpoint,
                               WORKBENCH_IPC_LAUNCH_REQ,
                               g_buffer,
                               0,
                               size,
                               0,
                               on_answer,
                               NULL,
                               NULL) != 0) {
        printf("[test] launch_request status=%d\n", (int)WASMOS_ERR_WORKBENCH_BAD_REQUEST);
        g_exit = 1;
        return;
    }
    printf("[test] launch_request asked for %s\n", g_path);
}

int main(int argc, char** argv) {
    const int32_t proc_endpoint = wasmos_startup_arg(0);
    const int32_t endpoint = wasmos_ipc_create_endpoint();
    if (argc < 2 || argv[1][0] != '/' || proc_endpoint <= 0 || endpoint < 0) {
        printf("usage: launch_request /path/to/package.wap\n");
        return 2;
    }
    g_path = argv[1];
    wasmos_sys_event_loop_init(&g_loop, endpoint, 0x6000);
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint) != 0 ||
        wasmos_sys_svc_watch_start(
            &g_watches, &g_watch, WASMOS_WORKBENCH_NAME, 0, on_bound, NULL, NULL) != 0)
        return 2;
    while (g_exit < 0)
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    return g_exit;
}
