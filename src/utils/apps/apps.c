/* apps - list and start the installed applications the workbench knows.
 *
 * Usage: apps            list them, one per line: "<category>\t<name>\t<path>"
 *        apps run NAME   start the one whose menu entry is NAME (the rest of
 *                        the line, spaces included), as the Applications menu
 *                        does, and print "started NAME (pid N)"
 *
 * A client of the workbench service ("workbench", WORKBENCH_IPC_LIST_REQ and
 * WORKBENCH_IPC_LAUNCH_REQ; wasmos_driver_abi.h). Nothing waits on a reply:
 * the requests are intents on this process's event loop, which parks between
 * messages, and a deadline bounds the whole run. The request descriptor and the
 * list it is answered with share one transfer buffer this process owns and
 * lends the workbench READ|WRITE.
 *
 * Exit status: 0 on success, else the packed code that ended the run --
 * WASMOS_ERR_WORKBENCH_UNKNOWN_APP for a name no entry has, WASMOS_TIMEOUT when
 * the workbench did not answer in time, or the process manager's code. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* The whole run may take DEADLINE_POLLS idle polls (each parks up to POLL_MS
 * with nothing arriving): the workbench may not be registered yet, or still be
 * scanning, in which case its NOT_READY is asked again after an idle poll. */
#define POLL_MS 250
#define DEADLINE_POLLS 120
#define LIST_CAP 4096

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_watch;
static int32_t g_endpoint = -1;
static int32_t g_workbench = -1;
static int32_t g_buffer = -1;
static int g_done = 0;
static int32_t g_status = WASMOS_TIMEOUT;
static int g_launch = 0;
static char g_name[128];
static uint32_t g_cursor = 0;
static int g_not_ready = 0; /* a NOT_READY answer waits for the next poll */

static void send_request(void);
static void on_reply(void* user, const wasmos_ipc_message_t* msg);

/* A packed code's name ("workbench.UNKNOWN_APP"), or a transport status's. */
static const char* code_name(int32_t code) {
    return code > -64 ? wasmos_status_str((wasmos_status_t)code)
                      : wasmos_error_code_name((wasmos_error_code_t)code);
}

static void finish(int32_t status) {
    g_status = status;
    g_done = 1;
}

static void send_request(void) {
    wasmos_workbench_request_t d;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_WORKBENCH_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    if (g_launch) {
        d.name_off = (uint32_t)sizeof(d);
        d.name_len = (uint32_t)strlen(g_name);
    } else {
        d.cursor = g_cursor;
        d.result_off = (uint32_t)sizeof(d);
        d.result_cap = LIST_CAP - (uint32_t)sizeof(d);
    }
    if (wasmos_xfer_buffer_write(g_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        (g_launch && wasmos_xfer_buffer_write(
                         g_buffer, g_name, (int32_t)d.name_len, (int32_t)sizeof(d)) != 0)) {
        finish(WASMOS_NOMEM);
        return;
    }
    if (wasmos_sys_intent_send(&g_loop,
                               g_workbench,
                               g_endpoint,
                               g_launch ? WORKBENCH_IPC_LAUNCH_REQ : WORKBENCH_IPC_LIST_REQ,
                               g_buffer,
                               0,
                               LIST_CAP,
                               0,
                               on_reply,
                               NULL,
                               NULL) != 0)
        finish(WASMOS_PEER_GONE);
}

static void on_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type == WORKBENCH_IPC_ERROR && msg->arg0 == WASMOS_ERR_WORKBENCH_NOT_READY) {
        g_not_ready = 1; /* asked again after the next poll */
        return;
    }
    if (msg->type != WORKBENCH_IPC_RESP) {
        if (g_launch)
            printf("apps: cannot start %s: %s\n", g_name, code_name(msg->arg0));
        else
            printf("apps: cannot list: %s\n", code_name(msg->arg0));
        finish(msg->arg0 < 0 ? msg->arg0 : WASMOS_PEER_GONE);
        return;
    }
    if (g_launch) {
        printf("started %s (pid %d)\n", g_name, (int)msg->arg1);
        finish(WASMOS_ERR_NONE);
        return;
    }
    const int32_t bytes = msg->arg2;
    static char text[LIST_CAP + 1];
    if (bytes < 0 || bytes > LIST_CAP - (int32_t)sizeof(wasmos_workbench_request_t) ||
        wasmos_xfer_buffer_read(
            g_buffer, text, bytes, (int32_t)sizeof(wasmos_workbench_request_t)) != 0) {
        finish(WASMOS_ERR_WORKBENCH_BAD_REQUEST);
        return;
    }
    text[bytes] = '\0';
    fputs(text, stdout);
    g_cursor = (uint32_t)msg->arg3;
    if (g_cursor == 0) {
        finish(WASMOS_ERR_NONE);
        return;
    }
    send_request();
}

static void on_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    if (g_workbench >= 0)
        return; /* a later binding: the request in flight went to the first */
    g_workbench = endpoint;
    g_buffer = wasmos_xfer_buffer_acquire(LIST_CAP);
    if (g_buffer < 0 ||
        wasmos_xfer_buffer_borrow(
            endpoint, g_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0) {
        finish(g_buffer < 0 ? g_buffer : WASMOS_PEER_GONE);
        return;
    }
    send_request();
}

static void on_unbound(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    printf("apps: no workbench: %s\n", code_name(status));
    finish(status < 0 ? status : WASMOS_TIMEOUT);
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "run") == 0) {
        /* The name is the rest of the arguments, joined by single spaces, so
         * `apps run Launch Probe` and `apps run "Launch Probe"` name the same
         * entry. */
        size_t len = 0;
        for (int i = 2; i < argc; ++i) {
            const size_t n = strlen(argv[i]);
            if (len + (len ? 1u : 0u) + n >= sizeof(g_name)) {
                puts("apps: the name is too long");
                return WASMOS_INVAL;
            }
            if (len)
                g_name[len++] = ' ';
            memcpy(g_name + len, argv[i], n);
            len += n;
        }
        g_name[len] = '\0';
        if (len == 0) {
            puts("usage: apps [run NAME]");
            return WASMOS_INVAL;
        }
        g_launch = 1;
    } else if (argc >= 2) {
        puts("usage: apps [run NAME]");
        return WASMOS_INVAL;
    }

    const int32_t proc_endpoint = (int32_t)(uint32_t)wasmos_startup_arg(0);
    g_endpoint = wasmos_ipc_create_endpoint();
    if (g_endpoint < 0)
        return g_endpoint;
    wasmos_sys_event_loop_init(&g_loop, g_endpoint, 0x100);
    g_loop.poll_timeout_ms = POLL_MS;
    memset(&g_watch, 0, sizeof(g_watch));
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint) != 0 ||
        wasmos_sys_svc_watch_start(&g_watches,
                                   &g_watch,
                                   WASMOS_WORKBENCH_NAME,
                                   POLL_MS * DEADLINE_POLLS,
                                   on_bound,
                                   on_unbound,
                                   NULL) != 0)
        return WASMOS_PEER_GONE;

    for (int idle = 0; !g_done && idle < DEADLINE_POLLS;) {
        if (wasmos_sys_event_loop_poll(&g_loop, 8) > 0)
            continue;
        idle++;
        wasmos_sys_svc_watch_set_expire(&g_watches);
        if (g_not_ready && !g_done) {
            g_not_ready = 0;
            send_request();
        }
    }
    if (!g_done)
        printf("apps: the workbench did not answer\n");
    wasmos_sys_svc_watch_stop(&g_watch);
    if (g_buffer >= 0)
        (void)wasmos_xfer_buffer_release(g_buffer);
    return g_status;
}
