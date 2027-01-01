/* open_probe - the fixture of tests/test_workbench_open.py (#527): a document
 * opened through the workbench's app manifests.
 *
 *   open_probe openers /path/to/document
 *     asks the app registry which apps open the document
 *     (APPREG_IPC_OPENERS_REQ), prints each answer record as
 *       [test] open_probe opener <role> <name> <path>
 *     then "[test] open_probe openers=<n>", and starts the first on the
 *     document (WORKBENCH_IPC_LAUNCH_REQ by path, the document's path its one
 *     argument): "[test] open_probe pid=<pid>", or "[test] open_probe
 *     status=<packed code>" when nothing starts (none, when no app opens it).
 *   open_probe write /path/to/file
 *     creates the file with a line of text: "[test] open_probe wrote <path>".
 *   open_probe copy /from /to
 *     copies the file at /from to /to, made anew: "[test] open_probe copied
 *     <to> <bytes>", for a test to place a package where a scan finds it.
 *   open_probe rename /from /to
 *     renames /from to /to (libc rename) and prints "[test] open_probe
 *     rename <from> <to>: ok" or ": failed".
 *   open_probe asset <process name> <asset name> <room>
 *     asks the process manager for the asset of the first live process of
 *     that name (PROC_IPC_APP_ASSET, #529) with room for <room> bytes, and
 *     prints "[test] open_probe asset <asset name> status=<code name>
 *     format=<format> size=<size>" (status "none" for success), then, when
 *     bytes came, "[test] open_probe asset text=<the first 160 bytes, each
 *     one outside printable ASCII as '.'>". A process of no such name is
 *     asked about as pid 0x7fffffff.
 *   open_probe badasset <case>
 *     sends PROC_IPC_APP_ASSET for the calculator's app.manifest with one
 *     thing wrong, by hand rather than through wasmos/app_asset.h, and prints
 *     "[test] open_probe badasset <case> status=<code name>". The cases:
 *     version (an unknown descriptor version), noname (name_len 0), longname
 *     (name_len 64), namewrap (name_off 0xfffffff0), datapast (a data area
 *     past the region), regionpast (a region past the buffer), notlent (a
 *     buffer not lent to the process manager), readonly (lent READ only).
 *   open_probe verify /path/to/package
 *     asks the process manager how far the kernel trusts the package
 *     (PROC_IPC_APP_VERIFY, #530) and prints "[test] open_probe verify <path>
 *     status=<code name> trust=<level> size=<size> key=<key id in hex>".
 *   open_probe badverify <case>
 *     sends PROC_IPC_APP_VERIFY for /examples/hello/hello_c.wap with one thing
 *     wrong, by hand, and prints "[test] open_probe badverify <case>
 *     status=<code name>". The cases: version, nopath (path_len 0), longpath
 *     (path_len past SPAWN_WATCH_PATH_MAX), pathinside (path_off inside the
 *     descriptor), pathpast (a path past the region), small (a region
 *     smaller than the descriptor), notlent, readonly.
 *
 * It holds ipc.basic only. Nothing blocks: the registry and the workbench are
 * found by service watches, and each request is an intent on one event loop. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "wasmos/api.h"
#include "wasmos/app_asset.h"
#include "wasmos/app_verify.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"
#include "wasmos_wap_format.h"

/* Where the OPENERS answer's records go in the request buffer, and their room. */
#define RESULT_OFF 1024u
#define RESULT_CAP 2048u

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_watch;
static wasmos_sys_svc_watch_t g_appreg_watch;
static int32_t g_workbench = -1;
static int32_t g_appreg = -1;
static int g_asked; /* the OPENERS is on its way */
static const char* g_document;
static int32_t g_buffer = -1;
static int g_exit = -1;

/* Send `type` to `to` with the `d_len` bytes of descriptor `d` at 0, the
 * `name_len` bytes of `name` at `name_off` and the `args_len` bytes of `args`
 * at `args_off`, in a buffer of `size` bytes this process owns and lends `to`
 * READ|WRITE. The buffer is released by `reply`, or here when the request
 * cannot be sent. */
static int send_request(int32_t to, int32_t type, const void* d, uint32_t d_len, const char* name,
                        uint32_t name_off, uint32_t name_len, const char* args, uint32_t args_off,
                        uint32_t args_len, int32_t size,
                        void (*reply)(void* user, const wasmos_ipc_message_t* msg)) {
    g_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_buffer < 0 || wasmos_xfer_buffer_write(g_buffer, d, (int32_t)d_len, 0) != 0 ||
        wasmos_xfer_buffer_write(g_buffer, name, (int32_t)name_len, (int32_t)name_off) != 0 ||
        (args_len > 0 &&
         wasmos_xfer_buffer_write(g_buffer, args, (int32_t)args_len, (int32_t)args_off) != 0) ||
        wasmos_xfer_buffer_borrow(
            to, g_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) <= 0 ||
        wasmos_sys_intent_send(
            &g_loop, to, g_loop.receiver_endpoint, type, g_buffer, 0, size, 0, reply, NULL, NULL) !=
            0) {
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
    if (send_request(g_workbench,
                     WORKBENCH_IPC_LAUNCH_REQ,
                     &d,
                     (uint32_t)sizeof(d),
                     package,
                     d.name_off,
                     len,
                     g_document,
                     d.args_off,
                     args_len,
                     (int32_t)(d.args_off + args_len),
                     on_launched) != 0) {
        printf("[test] open_probe status=%d\n", (int)WASMOS_ERR_WORKBENCH_BAD_REQUEST);
        g_exit = 1;
    }
}

static void on_openers(void* user, const wasmos_ipc_message_t* msg) {
    static uint8_t records[RESULT_CAP];
    char first[SPAWN_WATCH_PATH_MAX + 1] = "";
    (void)user;
    if (msg->type != APPREG_IPC_RESP) {
        (void)wasmos_xfer_buffer_release(g_buffer);
        printf("[test] open_probe status=%d\n", (int)msg->arg0);
        g_exit = 1;
        return;
    }
    const uint32_t bytes =
        msg->arg2 > 0 && (uint32_t)msg->arg2 <= RESULT_CAP ? (uint32_t)msg->arg2 : 0u;
    if (bytes > 0 &&
        wasmos_xfer_buffer_read(g_buffer, records, (int32_t)bytes, (int32_t)RESULT_OFF) != 0)
        msg = NULL;
    (void)wasmos_xfer_buffer_release(g_buffer);
    int32_t count = msg ? msg->arg1 : 0;
    for (uint32_t i = 0, at = 0; msg && i < (uint32_t)msg->arg1; ++i) {
        wasmos_appreg_opener_t o;
        if (bytes - at < sizeof(o))
            break;
        memcpy(&o, records + at, sizeof(o));
        if (o.bytes < sizeof(o) + (uint32_t)o.name_len + o.path_len || o.bytes > bytes - at ||
            o.name_len > 255u || o.path_len > SPAWN_WATCH_PATH_MAX)
            break;
        char name[256], path[SPAWN_WATCH_PATH_MAX + 1];
        memcpy(name, records + at + sizeof(o), o.name_len);
        name[o.name_len] = '\0';
        memcpy(path, records + at + sizeof(o) + o.name_len, o.path_len);
        path[o.path_len] = '\0';
        printf("[test] open_probe opener %s %s %s\n",
               o.role == WASMOS_APPREG_ROLE_VIEWER ? "viewer" : "editor",
               name,
               path);
        if (first[0] == '\0')
            memcpy(first, path, o.path_len + 1u);
        at += o.bytes;
    }
    printf("[test] open_probe openers=%d\n", (int)count);
    if (first[0] == '\0') {
        printf("[test] open_probe status=none\n");
        g_exit = 1;
        return;
    }
    launch(first);
}

/* Ask the registry once both it and the workbench, which starts the opener,
 * are bound. */
static void ask_openers(void) {
    if (g_asked || g_appreg < 0 || g_workbench < 0)
        return;
    g_asked = 1;
    wasmos_appreg_request_t d;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_APPREG_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = (uint32_t)strlen(g_document);
    d.result_off = RESULT_OFF;
    d.result_cap = RESULT_CAP;
    if (d.name_off + d.name_len > RESULT_OFF || send_request(g_appreg,
                                                             APPREG_IPC_OPENERS_REQ,
                                                             &d,
                                                             (uint32_t)sizeof(d),
                                                             g_document,
                                                             d.name_off,
                                                             d.name_len,
                                                             NULL,
                                                             0,
                                                             0,
                                                             (int32_t)(RESULT_OFF + RESULT_CAP),
                                                             on_openers) != 0) {
        printf("[test] open_probe status=%d\n", (int)WASMOS_ERR_APPREG_BAD_REQUEST);
        g_exit = 1;
    }
}

static void on_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    if (watch == &g_appreg_watch)
        g_appreg = endpoint;
    else
        g_workbench = endpoint;
    ask_openers();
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

/* Static: the probe's stack is too small for a chunk this size. */
static char g_copy_chunk[4096];

static int rename_file(const char* from, const char* to) {
    const int ok = rename(from, to) == 0;
    printf("[test] open_probe rename %s %s: %s\n", from, to, ok ? "ok" : "failed");
    return ok ? 0 : 1;
}

static int copy_file(const char* from, const char* to) {
    char* const chunk = g_copy_chunk;
    const int in = open(from, O_RDONLY, 0);
    if (in < 0) {
        printf("[test] open_probe cannot open %s: %d\n", from, in);
        return 1;
    }
    const int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        close(in);
        printf("[test] open_probe cannot create %s: %d\n", to, out);
        return 1;
    }
    long total = 0;
    ssize_t n;
    while ((n = read(in, chunk, sizeof(g_copy_chunk))) > 0) {
        if (write(out, chunk, (size_t)n) != n) {
            n = -1;
            break;
        }
        total += n;
    }
    close(in);
    close(out);
    if (n < 0) {
        printf("[test] open_probe cannot copy %s to %s\n", from, to);
        return 1;
    }
    printf("[test] open_probe copied %s %ld\n", to, total);
    return 0;
}

static wasmos_app_asset_t g_asset;
static const char* g_asset_name;

/* The most an asset request of this probe takes room for. */
#define ASSET_ROOM_MAX 65536u

static void on_asset(void* user, const wasmos_ipc_message_t* msg) {
    uint32_t format = 0;
    uint32_t size = 0;
    (void)user;
    char* bytes = (char*)malloc(g_asset.data_cap + 1u);
    const int32_t rc = bytes ? wasmos_app_asset_result(&g_asset, msg, &format, &size, bytes)
                             : WASMOS_ERR_PROC_PM_CALLER_FSBUF;
    wasmos_app_asset_release(&g_asset);
    printf("[test] open_probe asset %s status=%s format=%u size=%u\n",
           g_asset_name,
           rc == WASMOS_ERR_NONE ? "none" : wasmos_error_code_name((wasmos_error_code_t)rc),
           (unsigned)format,
           (unsigned)size);
    if (rc == WASMOS_ERR_NONE && size > 0u) {
        const uint32_t shown = size < 160u ? size : 160u;
        for (uint32_t i = 0; i < shown; ++i)
            if (bytes[i] < 0x20 || bytes[i] > 0x7e)
                bytes[i] = '.';
        bytes[shown] = '\0';
        printf("[test] open_probe asset text=%s\n", bytes);
    }
    free(bytes);
    g_exit = rc == WASMOS_ERR_NONE ? 0 : 1;
}

/* The pid of the first live process named `name`, or 0x7fffffff for none. */
static uint32_t pid_of(const char* name) {
    for (int32_t index = 0;; ++index) {
        char found[64];
        uint32_t parent = 0;
        const int32_t pid = wasmos_proc_info_ex(
            index, (int32_t)(uintptr_t)found, (int32_t)sizeof(found), (int32_t)(uintptr_t)&parent);
        if (pid < 0)
            return 0x7fffffffu;
        found[sizeof(found) - 1] = '\0';
        if (strcmp(found, name) == 0)
            return (uint32_t)pid;
    }
}

/* Ask the process manager for asset `name` of process `process`. */
static int ask_asset(int32_t proc_endpoint, int32_t endpoint, const char* process, const char* name,
                     const char* room) {
    int32_t a0, a1, a2;
    char* end = NULL;
    const long cap = strtol(room, &end, 10);
    if (!end || *end != '\0' || end == room || cap < 0 || cap > (long)ASSET_ROOM_MAX) {
        printf("usage: open_probe asset <process> <asset> <room up to 65536>\n");
        return 2;
    }
    g_asset_name = name;
    wasmos_sys_event_loop_init(&g_loop, endpoint, 0x6000);
    int32_t rc =
        wasmos_app_asset_prepare(&g_asset, proc_endpoint, pid_of(process), name, (uint32_t)cap);
    if (rc == WASMOS_ERR_NONE) {
        wasmos_app_asset_args(&g_asset, &a0, &a1, &a2);
        if (wasmos_sys_intent_send(&g_loop,
                                   proc_endpoint,
                                   endpoint,
                                   PROC_IPC_APP_ASSET,
                                   a0,
                                   a1,
                                   a2,
                                   0,
                                   on_asset,
                                   NULL,
                                   NULL) != 0) {
            wasmos_app_asset_release(&g_asset);
            rc = WASMOS_ERR_PROC_PM_REPLY_SEND;
        }
    }
    if (rc != WASMOS_ERR_NONE) {
        printf("[test] open_probe asset %s status=%s format=0 size=0\n",
               name,
               wasmos_error_code_name((wasmos_error_code_t)rc));
        return 1;
    }
    while (g_exit < 0)
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    return g_exit;
}

static const char* g_bad_case;
static int32_t g_bad_buffer = -1;

static void on_bad_asset(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)wasmos_xfer_buffer_release(g_bad_buffer);
    const int32_t rc = msg->type == PROC_IPC_RESP ? WASMOS_ERR_NONE : msg->arg1;
    printf("[test] open_probe badasset %s status=%s\n",
           g_bad_case,
           rc == WASMOS_ERR_NONE ? "none" : wasmos_error_code_name((wasmos_error_code_t)rc));
    g_exit = 0;
}

/* PROC_IPC_APP_ASSET with the one fault `which` names. */
static int ask_bad_asset(int32_t proc_endpoint, int32_t endpoint, const char* which) {
    static const char name[] = WASMOS_APP_MANIFEST_ASSET;
    const int32_t size = 4096;
    wasmos_app_asset_desc_t d;
    int32_t region_off = 0;
    int32_t region_size = size;
    uint32_t grant = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_APP_ASSET_DESC_VERSION;
    d.pid = pid_of("Calculator");
    d.name_off = (uint32_t)sizeof(d);
    d.name_len = (uint32_t)sizeof(name) - 1u;
    d.data_off = 128u;
    d.data_cap = 1024u;
    if (strcmp(which, "version") == 0)
        d.version = 99u;
    else if (strcmp(which, "noname") == 0)
        d.name_len = 0u;
    else if (strcmp(which, "longname") == 0)
        d.name_len = 64u;
    else if (strcmp(which, "namewrap") == 0)
        d.name_off = 0xfffffff0u;
    else if (strcmp(which, "datapast") == 0)
        d.data_cap = (uint32_t)size;
    else if (strcmp(which, "regionpast") == 0)
        region_off = size;
    else if (strcmp(which, "notlent") == 0)
        grant = 0u;
    else if (strcmp(which, "readonly") == 0)
        grant = WASMOS_BUFFER_GRANT_READ;
    else {
        printf("usage: open_probe badasset version|noname|longname|namewrap|datapast|"
               "regionpast|notlent|readonly\n");
        return 2;
    }
    g_bad_case = which;
    wasmos_sys_event_loop_init(&g_loop, endpoint, 0x6000);
    g_bad_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_bad_buffer <= 0 ||
        wasmos_xfer_buffer_write(g_bad_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(
            g_bad_buffer, name, (int32_t)sizeof(name) - 1, (int32_t)sizeof(d)) != 0 ||
        (grant != 0u && wasmos_xfer_buffer_borrow(proc_endpoint, g_bad_buffer, grant) <= 0) ||
        wasmos_sys_intent_send(&g_loop,
                               proc_endpoint,
                               endpoint,
                               PROC_IPC_APP_ASSET,
                               g_bad_buffer,
                               region_off,
                               region_size,
                               0,
                               on_bad_asset,
                               NULL,
                               NULL) != 0) {
        printf("[test] open_probe badasset %s cannot send\n", which);
        return 1;
    }
    while (g_exit < 0)
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    return g_exit;
}

static wasmos_app_verify_t g_verify;
static const char* g_verify_path;

static void on_verify(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_app_verify_desc_t d;
    char key[33];
    (void)user;
    const int32_t rc = wasmos_app_verify_result(&g_verify, msg, &d);
    wasmos_app_verify_release(&g_verify);
    for (uint32_t i = 0; i < 16u; ++i)
        snprintf(key + 2u * i, 3, "%02x", (unsigned)d.key_id[i]);
    printf("[test] open_probe verify %s status=%s trust=%s size=%u key=%s\n",
           g_verify_path,
           rc == WASMOS_ERR_NONE ? "none" : wasmos_error_code_name((wasmos_error_code_t)rc),
           rc == WASMOS_ERR_NONE ? wasmos_app_trust_name(d.trust) : "none",
           (unsigned)d.size,
           key);
    g_exit = rc == WASMOS_ERR_NONE ? 0 : 1;
}

/* Ask the process manager how far the kernel trusts the package at `path`. */
static int ask_verify(int32_t proc_endpoint, int32_t endpoint, const char* path) {
    int32_t a0, a1, a2;
    g_verify_path = path;
    wasmos_sys_event_loop_init(&g_loop, endpoint, 0x6000);
    int32_t rc = wasmos_app_verify_prepare(&g_verify, proc_endpoint, path);
    if (rc == WASMOS_ERR_NONE) {
        wasmos_app_verify_args(&g_verify, &a0, &a1, &a2);
        if (wasmos_sys_intent_send(&g_loop,
                                   proc_endpoint,
                                   endpoint,
                                   PROC_IPC_APP_VERIFY,
                                   a0,
                                   a1,
                                   a2,
                                   0,
                                   on_verify,
                                   NULL,
                                   NULL) != 0) {
            wasmos_app_verify_release(&g_verify);
            rc = WASMOS_ERR_PROC_PM_REPLY_SEND;
        }
    }
    if (rc != WASMOS_ERR_NONE) {
        printf("[test] open_probe verify %s status=%s\n",
               path,
               wasmos_error_code_name((wasmos_error_code_t)rc));
        return 1;
    }
    while (g_exit < 0)
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    return g_exit;
}

static void on_bad_verify(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)wasmos_xfer_buffer_release(g_bad_buffer);
    const int32_t rc = msg->type == PROC_IPC_RESP ? WASMOS_ERR_NONE : msg->arg1;
    printf("[test] open_probe badverify %s status=%s\n",
           g_bad_case,
           rc == WASMOS_ERR_NONE ? "none" : wasmos_error_code_name((wasmos_error_code_t)rc));
    g_exit = 0;
}

/* PROC_IPC_APP_VERIFY with the one fault `which` names. */
static int ask_bad_verify(int32_t proc_endpoint, int32_t endpoint, const char* which) {
    static const char path[] = "/examples/hello/hello_c.wap";
    const int32_t size = 4096;
    wasmos_app_verify_desc_t d;
    int32_t region_size = size;
    uint32_t grant = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    memset(&d, 0, sizeof(d));
    d.version = APP_VERIFY_DESC_VERSION;
    d.path_off = (uint32_t)sizeof(d);
    d.path_len = (uint32_t)sizeof(path) - 1u;
    if (strcmp(which, "version") == 0)
        d.version = 99u;
    else if (strcmp(which, "nopath") == 0)
        d.path_len = 0u;
    else if (strcmp(which, "longpath") == 0)
        d.path_len = SPAWN_WATCH_PATH_MAX + 1u;
    else if (strcmp(which, "pathinside") == 0)
        d.path_off = 4u;
    else if (strcmp(which, "pathpast") == 0)
        region_size = (int32_t)(sizeof(d) + 4u);
    else if (strcmp(which, "small") == 0)
        region_size = (int32_t)(sizeof(d) - 4u);
    else if (strcmp(which, "notlent") == 0)
        grant = 0u;
    else if (strcmp(which, "readonly") == 0)
        grant = WASMOS_BUFFER_GRANT_READ;
    else {
        printf("usage: open_probe badverify version|nopath|longpath|pathinside|pathpast|"
               "small|notlent|readonly\n");
        return 2;
    }
    g_bad_case = which;
    wasmos_sys_event_loop_init(&g_loop, endpoint, 0x6000);
    g_bad_buffer = wasmos_xfer_buffer_acquire(size);
    if (g_bad_buffer <= 0 ||
        wasmos_xfer_buffer_write(g_bad_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(
            g_bad_buffer, path, (int32_t)sizeof(path) - 1, (int32_t)sizeof(d)) != 0 ||
        (grant != 0u && wasmos_xfer_buffer_borrow(proc_endpoint, g_bad_buffer, grant) <= 0) ||
        wasmos_sys_intent_send(&g_loop,
                               proc_endpoint,
                               endpoint,
                               PROC_IPC_APP_VERIFY,
                               g_bad_buffer,
                               0,
                               region_size,
                               0,
                               on_bad_verify,
                               NULL,
                               NULL) != 0) {
        printf("[test] open_probe badverify %s cannot send\n", which);
        return 1;
    }
    while (g_exit < 0)
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    return g_exit;
}

int main(int argc, char** argv) {
    const int32_t proc_endpoint = wasmos_startup_arg(0);
    if (argc == 3 && strcmp(argv[1], "write") == 0 && argv[2][0] == '/')
        return write_file(argv[2]);
    if (argc == 4 && strcmp(argv[1], "copy") == 0 && argv[2][0] == '/' && argv[3][0] == '/')
        return copy_file(argv[2], argv[3]);
    if (argc == 4 && strcmp(argv[1], "rename") == 0 && argv[2][0] == '/' && argv[3][0] == '/')
        return rename_file(argv[2], argv[3]);
    const int32_t endpoint = wasmos_ipc_create_endpoint();
    if (argc == 5 && strcmp(argv[1], "asset") == 0 && proc_endpoint > 0 && endpoint >= 0)
        return ask_asset(proc_endpoint, endpoint, argv[2], argv[3], argv[4]);
    if (argc == 3 && strcmp(argv[1], "badasset") == 0 && proc_endpoint > 0 && endpoint >= 0)
        return ask_bad_asset(proc_endpoint, endpoint, argv[2]);
    if (argc == 3 && strcmp(argv[1], "verify") == 0 && proc_endpoint > 0 && endpoint >= 0)
        return ask_verify(proc_endpoint, endpoint, argv[2]);
    if (argc == 3 && strcmp(argv[1], "badverify") == 0 && proc_endpoint > 0 && endpoint >= 0)
        return ask_bad_verify(proc_endpoint, endpoint, argv[2]);
    if (argc != 3 || strcmp(argv[1], "openers") != 0 || argv[2][0] != '/' || proc_endpoint <= 0 ||
        endpoint < 0) {
        printf("usage: open_probe openers|write /path | copy|rename /from /to | asset <process> "
               "<asset> "
               "<room> | "
               "badasset <case> | verify /path | badverify <case>\n");
        return 2;
    }
    g_document = argv[2];
    wasmos_sys_event_loop_init(&g_loop, endpoint, 0x6000);
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_endpoint) != 0 ||
        wasmos_sys_svc_watch_start(
            &g_watches, &g_watch, WASMOS_WORKBENCH_NAME, 0, on_bound, NULL, NULL) != 0 ||
        wasmos_sys_svc_watch_start(
            &g_watches, &g_appreg_watch, WASMOS_APPREG_NAME, 0, on_bound, NULL, NULL) != 0)
        return 2;
    while (g_exit < 0)
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    return g_exit;
}
