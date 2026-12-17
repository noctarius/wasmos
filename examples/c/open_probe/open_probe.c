/* open_probe - the fixture of tests/test_workbench_open.py (#527): a document
 * opened through the workbench's app manifests.
 *
 *   open_probe openers /path/to/document
 *     asks the workbench which apps open the document
 *     (WORKBENCH_IPC_OPENERS_REQ), prints each answer line as
 *       [test] open_probe opener <role> <name> <path>
 *     then "[test] open_probe openers=<n>", and starts the first on the
 *     document (WORKBENCH_IPC_LAUNCH_REQ by path, the document's path its one
 *     argument): "[test] open_probe pid=<pid>", or "[test] open_probe
 *     status=<packed code>" when nothing starts (none, when no app opens it).
 *   open_probe write /path/to/file
 *     creates the file with a line of text: "[test] open_probe wrote <path>".
 *
 * It holds ipc.basic only. Nothing blocks: the workbench is found by a
 * service watch, and each request is an intent on one event loop. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* Where the OPENERS answer's lines go in the request buffer, and their room. */
#define RESULT_OFF 1024u
#define RESULT_CAP 2048u

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_watch;
static int32_t g_workbench = -1;
static const char* g_document;
static int32_t g_buffer = -1;
static int g_exit = -1;

/* Send `type` with descriptor `d` followed by the `len` bytes of `name` at
 * d->name_off and the `args_len` bytes of `args` at d->args_off, in a buffer
 * of `size` bytes this process owns and lends the workbench READ|WRITE. The
 * buffer is released by `reply`, or here when the request cannot be sent. */
static int send_request(int32_t type, wasmos_workbench_request_t* d, const char* name,
                        const char* args, int32_t size,
                        void (*reply)(void* user, const wasmos_ipc_message_t* msg)) {
    g_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_buffer < 0 || wasmos_xfer_buffer_write(g_buffer, d, (int32_t)sizeof(*d), 0) != 0 ||
        wasmos_xfer_buffer_write(g_buffer, name, (int32_t)d->name_len, (int32_t)d->name_off) != 0 ||
        (d->args_len > 0 && wasmos_xfer_buffer_write(
                                g_buffer, args, (int32_t)d->args_len, (int32_t)d->args_off) != 0) ||
        wasmos_xfer_buffer_borrow(
            g_workbench, g_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) <= 0 ||
        wasmos_sys_intent_send(&g_loop,
                               g_workbench,
                               g_loop.receiver_endpoint,
                               type,
                               g_buffer,
                               0,
                               size,
                               0,
                               reply,
                               NULL,
                               NULL) != 0) {
        if (g_buffer >= 0)
            (void)wasmos_xfer_buffer_release(g_buffer);
        g_buffer = -1;
        return -1;
    }
    return 0;
}

static void on_launched(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)wasmos_xfer_buffer_release(g_buffer);
    if (msg->type == WORKBENCH_IPC_RESP && msg->arg1 > 0) {
        printf("[test] open_probe pid=%d\n", (int)msg->arg1);
        g_exit = 0;
    } else {
        printf("[test] open_probe status=%d\n", (int)msg->arg0);
        g_exit = 1;
    }
}

/* Start the package at `package` on the document. */
static void launch(const char* package) {
    wasmos_workbench_request_t d;
    const uint32_t len = (uint32_t)strlen(package);
    const uint32_t args_len = (uint32_t)strlen(g_document) + 1u;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_WORKBENCH_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.flags = WASMOS_WORKBENCH_LAUNCH_PATH;
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = len;
    d.args_off = d.name_off + len;
    d.args_len = args_len;
    if (send_request(WORKBENCH_IPC_LAUNCH_REQ,
                     &d,
                     package,
                     g_document,
                     (int32_t)(d.args_off + args_len),
                     on_launched) != 0) {
        printf("[test] open_probe status=%d\n", (int)WASMOS_ERR_WORKBENCH_BAD_REQUEST);
        g_exit = 1;
    }
}

static void on_openers(void* user, const wasmos_ipc_message_t* msg) {
    char lines[RESULT_CAP + 1];
    char first[512] = "";
    (void)user;
    if (msg->type != WORKBENCH_IPC_RESP) {
        (void)wasmos_xfer_buffer_release(g_buffer);
        printf("[test] open_probe status=%d\n", (int)msg->arg0);
        g_exit = 1;
        return;
    }
    const int32_t bytes = msg->arg2 > 0 && (uint32_t)msg->arg2 <= RESULT_CAP ? msg->arg2 : 0;
    if (bytes > 0 && wasmos_xfer_buffer_read(g_buffer, lines, bytes, (int32_t)RESULT_OFF) != 0)
        lines[0] = '\0';
    else
        lines[bytes] = '\0';
    (void)wasmos_xfer_buffer_release(g_buffer);
    for (char* line = lines; *line;) {
        char* end = strchr(line, '\n');
        if (!end)
            break;
        *end = '\0';
        char* tab1 = strchr(line, '\t');
        char* tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
        if (tab2) {
            *tab1 = *tab2 = '\0';
            printf("[test] open_probe opener %s %s %s\n", line, tab1 + 1, tab2 + 1);
            if (first[0] == '\0')
                snprintf(first, sizeof(first), "%s", tab2 + 1);
        }
        line = end + 1;
    }
    printf("[test] open_probe openers=%d\n", (int)msg->arg1);
    if (first[0] == '\0') {
        printf("[test] open_probe status=none\n");
        g_exit = 1;
        return;
    }
    launch(first);
}

static void on_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    g_workbench = endpoint;
    wasmos_workbench_request_t d;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_WORKBENCH_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = (uint32_t)strlen(g_document);
    d.result_off = RESULT_OFF;
    d.result_cap = RESULT_CAP;
    if (d.name_off + d.name_len > RESULT_OFF || send_request(WORKBENCH_IPC_OPENERS_REQ,
                                                             &d,
                                                             g_document,
                                                             NULL,
                                                             (int32_t)(RESULT_OFF + RESULT_CAP),
                                                             on_openers) != 0) {
        printf("[test] open_probe status=%d\n", (int)WASMOS_ERR_WORKBENCH_BAD_REQUEST);
        g_exit = 1;
    }
}

static int write_file(const char* path) {
    static const char text[] = "a document for open_probe\n";
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("[test] open_probe cannot create %s: %d\n", path, fd);
        return 1;
    }
    const ssize_t n = write(fd, text, sizeof(text) - 1);
    close(fd);
    if (n != (ssize_t)(sizeof(text) - 1)) {
        printf("[test] open_probe cannot write %s\n", path);
        return 1;
    }
    printf("[test] open_probe wrote %s\n", path);
    return 0;
}

int main(int argc, char** argv) {
    const int32_t proc_endpoint = wasmos_startup_arg(0);
    if (argc == 3 && strcmp(argv[1], "write") == 0 && argv[2][0] == '/')
        return write_file(argv[2]);
    const int32_t endpoint = wasmos_ipc_create_endpoint();
    if (argc != 3 || strcmp(argv[1], "openers") != 0 || argv[2][0] != '/' || proc_endpoint <= 0 ||
        endpoint < 0) {
        printf("usage: open_probe openers|write /path\n");
        return 2;
    }
    g_document = argv[2];
    wasmos_sys_event_loop_init(&g_loop, endpoint, 0x6000);
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint) != 0 ||
        wasmos_sys_svc_watch_start(
            &g_watches, &g_watch, WASMOS_WORKBENCH_NAME, 0, on_bound, NULL, NULL) != 0)
        return 2;
    while (g_exit < 0)
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    return g_exit;
}
