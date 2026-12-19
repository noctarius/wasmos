/* pkg - the installed applications as the app registry lists them, and
 * installing and removing them.
 *
 * Usage: pkg [list]    list them, one per line:
 *                      "<trust>\t<category>\t<name>\t<path>[\t<note>...]", where
 *                      trust is the package's (system, publisher, unsigned,
 *                      allowed, invalid) and a note is "renamed" (the name is
 *                      the package's file name: its own belongs to a verified
 *                      app) or "unchecked" (the package could not be verified)
 *        pkg refresh   have the registry list the search path and verify every
 *                      package again, and print "generation N" once it has
 *        pkg install <path>
 *                      install the package at the absolute <path> into
 *                      /user/apps under its file name, and print
 *                      "installed <target> (<trust>, generation N)" once the
 *                      registry lists it
 *        pkg remove <file>
 *                      remove the package file <file> -- "name.wap", "name",
 *                      or "/user/apps/name.wap" -- and print
 *                      "removed <target> (generation N)"
 *
 * Installing and removing need apps.install, which the registry checks on this
 * process: the console shell holds it, and it follows the requester, so pkg
 * holds it only when started by a process that does.
 *
 * A client of the app registry ("appreg", APPREG_IPC_*; wasmos_driver_abi.h,
 * docs/architecture/23-cli-and-user-space.md, "App Registry"). Nothing waits on
 * a reply: the requests are intents on this process's event loop, which parks
 * between messages, and a deadline bounds the whole run. A LIST's descriptor and
 * the records it is answered with share one transfer buffer this process owns
 * and lends the registry READ|WRITE. A listing read in several requests is
 * started over when its generation changes between them. An INSTALL's or a
 * REMOVE's descriptor and path are in the same buffer.
 *
 * Exit status: 0 on success, else the packed code that ended the run --
 * WASMOS_TIMEOUT when the registry did not answer in time, or the registry's
 * code. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/app_verify.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* The whole run may take DEADLINE_POLLS idle polls (each parks up to POLL_MS
 * with nothing arriving): the registry may not be registered yet, or still be
 * in its first pass, in which case its NOT_READY is asked again after an idle
 * poll. An install or a remove may take CHANGE_DEADLINE_POLLS: it is answered
 * after the copy and a whole pass, which verifies every package again. */
#define POLL_MS 250
#define DEADLINE_POLLS 120
#define CHANGE_DEADLINE_POLLS 1200
#define LIST_CAP 8192

typedef enum { MODE_LIST = 0, MODE_REFRESH, MODE_INSTALL, MODE_REMOVE } pkg_mode_t;

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_watch;
static int32_t g_endpoint = -1;
static int32_t g_registry = -1;
static int32_t g_buffer = -1;
static int g_done = 0;
static int32_t g_status = WASMOS_TIMEOUT;
static pkg_mode_t g_mode = MODE_LIST;
static char g_path[256]; /* INSTALL: the source; REMOVE: the file name */
static char g_target[sizeof(WASMOS_APPREG_INSTALL_DIR) + sizeof(g_path)];
static uint32_t g_cursor = 0;
static uint32_t g_generation = 0; /* of the listing being read; 0 before the first part */
static int g_not_ready = 0;       /* a NOT_READY answer waits for the next poll */

static void send_request(void);
static void on_reply(void* user, const wasmos_ipc_message_t* msg);

/* A packed code's name ("appreg.NOT_READY"), or a transport status's. */
static const char* code_name(int32_t code) {
    return code > -64 ? wasmos_status_str((wasmos_status_t)code)
                      : wasmos_error_code_name((wasmos_error_code_t)code);
}

static void finish(int32_t status) {
    g_status = status;
    g_done = 1;
}

static const char* mode_name(void) {
    static const char* const names[] = {"list", "refresh", "install", "remove"};
    return names[g_mode];
}

/* An INSTALL's or a REMOVE's descriptor and g_path into the buffer; its size,
 * or 0 when it cannot be written. */
static int32_t package_request(void) {
    wasmos_appreg_package_t d;
    memset(&d, 0, sizeof(d));
    d.version = WASMOS_APPREG_VERSION;
    d.bytes = (uint16_t)sizeof(d);
    d.path_off = (uint32_t)sizeof(d);
    d.path_len = (uint32_t)strlen(g_path);
    if (wasmos_xfer_buffer_write(g_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_write(g_buffer, g_path, (int32_t)d.path_len, (int32_t)d.path_off) != 0)
        return 0;
    return (int32_t)(d.path_off + d.path_len);
}

static void send_request(void) {
    static const int32_t types[] = {
        APPREG_IPC_LIST_REQ, APPREG_IPC_REFRESH_REQ, APPREG_IPC_INSTALL_REQ, APPREG_IPC_REMOVE_REQ};
    int32_t a0 = 0, a2 = 0;
    if (g_mode == MODE_INSTALL || g_mode == MODE_REMOVE) {
        a2 = package_request();
        if (a2 == 0) {
            finish(WASMOS_NOMEM);
            return;
        }
        a0 = g_buffer;
    } else if (g_mode == MODE_LIST) {
        wasmos_appreg_request_t d;
        memset(&d, 0, sizeof(d));
        d.version = WASMOS_APPREG_VERSION;
        d.bytes = (uint16_t)sizeof(d);
        d.cursor = g_cursor;
        d.result_off = (uint32_t)sizeof(d);
        d.result_cap = LIST_CAP - (uint32_t)sizeof(d);
        if (wasmos_xfer_buffer_write(g_buffer, &d, (int32_t)sizeof(d), 0) != 0) {
            finish(WASMOS_NOMEM);
            return;
        }
        a0 = g_buffer;
        a2 = LIST_CAP;
    }
    if (wasmos_sys_intent_send(
            &g_loop, g_registry, g_endpoint, types[g_mode], a0, 0, a2, 0, on_reply, NULL, NULL) !=
        0)
        finish(WASMOS_PEER_GONE);
}

/* `len` bytes of `s` into `out` (cap bytes), NUL-terminated, tabs and
 * newlines as spaces: the wasm printf has no %.*s. */
static void field(char* out, size_t cap, const char* s, uint32_t len) {
    size_t i = 0;
    for (; i < len && i + 1 < cap; ++i)
        out[i] = (s[i] == '\t' || s[i] == '\n') ? ' ' : s[i];
    out[i] = '\0';
}

/* Print the `count` records of `bytes` bytes at `data`; WASMOS_ERR_NONE, or
 * BAD_REQUEST for a record that does not fit what was written. */
static int32_t print_records(const uint8_t* data, uint32_t bytes, int32_t count) {
    uint32_t at = 0;
    for (int32_t i = 0; i < count; ++i) {
        wasmos_appreg_entry_t e;
        if (bytes - at < sizeof(e))
            return WASMOS_ERR_APPREG_BAD_REQUEST;
        memcpy(&e, data + at, sizeof(e));
        const uint32_t strings = (uint32_t)e.name_len + e.category_len + e.path_len + e.args_len;
        if (e.bytes < sizeof(e) + strings || e.bytes > bytes - at || (e.bytes & 3u) != 0)
            return WASMOS_ERR_APPREG_BAD_REQUEST;
        const char* s = (const char*)data + at + sizeof(e);
        char name[128], category[64], path[256];
        field(name, sizeof(name), s, e.name_len);
        field(category, sizeof(category), s + e.name_len, e.category_len);
        field(path, sizeof(path), s + e.name_len + e.category_len, e.path_len);
        printf("%s\t%s\t%s\t%s%s%s\n",
               wasmos_app_trust_name(e.trust),
               category,
               name,
               path,
               (e.flags & WASMOS_APPREG_ENTRY_RENAMED) ? "\trenamed" : "",
               (e.flags & WASMOS_APPREG_ENTRY_UNCHECKED) ? "\tunchecked" : "");
        at += e.bytes;
    }
    return WASMOS_ERR_NONE;
}

static void on_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type == APPREG_IPC_ERROR && msg->arg0 == WASMOS_ERR_APPREG_NOT_READY) {
        g_not_ready = 1; /* asked again after the next poll */
        return;
    }
    if (msg->type != APPREG_IPC_RESP) {
        printf("pkg: %s failed: %s\n", mode_name(), code_name(msg->arg0));
        finish(msg->arg0 < 0 ? msg->arg0 : WASMOS_PEER_GONE);
        return;
    }
    if (g_mode == MODE_REFRESH) {
        printf("generation %d\n", (int)msg->arg1);
        finish(WASMOS_ERR_NONE);
        return;
    }
    if (g_mode == MODE_INSTALL) {
        printf("installed %s (%s, generation %d)\n",
               g_target,
               wasmos_app_trust_name((uint32_t)msg->arg2),
               (int)msg->arg1);
        finish(WASMOS_ERR_NONE);
        return;
    }
    if (g_mode == MODE_REMOVE) {
        printf("removed %s (generation %d)\n", g_target, (int)msg->arg1);
        finish(WASMOS_ERR_NONE);
        return;
    }
    static uint8_t data[LIST_CAP];
    wasmos_appreg_request_t d;
    const int32_t bytes = msg->arg2;
    if (bytes < 0 || bytes > LIST_CAP - (int32_t)sizeof(d) ||
        wasmos_xfer_buffer_read(g_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_read(g_buffer, data, bytes, (int32_t)sizeof(d)) != 0) {
        finish(WASMOS_ERR_APPREG_BAD_REQUEST);
        return;
    }
    if (g_generation != 0 && d.generation != g_generation) {
        /* The listing changed between two parts: read it again from the
         * start, under a line saying so. */
        puts("pkg: the listing changed; again from the start");
        g_cursor = 0;
        g_generation = 0;
        send_request();
        return;
    }
    g_generation = d.generation;
    const int32_t rc = print_records(data, (uint32_t)bytes, msg->arg1);
    if (rc != WASMOS_ERR_NONE) {
        finish(rc);
        return;
    }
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
    if (g_registry >= 0)
        return; /* a later binding: the request in flight went to the first */
    g_registry = endpoint;
    if (g_mode != MODE_REFRESH) {
        g_buffer = wasmos_xfer_buffer_acquire(LIST_CAP);
        if (g_buffer < 0 ||
            wasmos_xfer_buffer_borrow(
                endpoint, g_buffer, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0) {
            finish(g_buffer < 0 ? g_buffer : WASMOS_PEER_GONE);
            return;
        }
    }
    send_request();
}

static void on_unbound(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    printf("pkg: no app registry: %s\n", code_name(status));
    finish(status < 0 ? status : WASMOS_TIMEOUT);
}

/* g_path and g_target for `install <arg>`: the absolute path as given. */
static int32_t parse_install(const char* arg) {
    const size_t len = strlen(arg);
    const char* file = strrchr(arg, '/');
    if (arg[0] != '/' || len >= sizeof(g_path) || !file || len < 5 ||
        strcmp(arg + len - 4, ".wap") != 0) {
        puts("pkg: install needs the absolute path of a .wap package");
        return WASMOS_INVAL;
    }
    memcpy(g_path, arg, len + 1);
    (void)snprintf(g_target, sizeof(g_target), "%s%s", WASMOS_APPREG_INSTALL_DIR, file);
    return WASMOS_ERR_NONE;
}

/* g_path and g_target for `remove <arg>`: "name.wap", "name" (".wap" added),
 * or the package's path in the install directory. */
static int32_t parse_remove(const char* arg) {
    static const char dir[] = WASMOS_APPREG_INSTALL_DIR "/";
    if (strncmp(arg, dir, sizeof(dir) - 1) == 0)
        arg += sizeof(dir) - 1;
    const size_t len = strlen(arg);
    const int has_wap = len > 4 && strcmp(arg + len - 4, ".wap") == 0;
    if (len == 0 || strchr(arg, '/') || len + 5 > sizeof(g_path)) {
        printf("pkg: remove needs a package file in %s\n", WASMOS_APPREG_INSTALL_DIR);
        return WASMOS_INVAL;
    }
    (void)snprintf(g_path, sizeof(g_path), "%s%s", arg, has_wap ? "" : ".wap");
    (void)snprintf(g_target, sizeof(g_target), "%s%s", dir, g_path);
    return WASMOS_ERR_NONE;
}

int main(int argc, char** argv) {
    const char* cmd = argc >= 2 ? argv[1] : "list";
    int32_t rc = WASMOS_ERR_NONE;
    if (strcmp(cmd, "list") == 0 && argc <= 2) {
        g_mode = MODE_LIST;
    } else if (strcmp(cmd, "refresh") == 0 && argc == 2) {
        g_mode = MODE_REFRESH;
    } else if (strcmp(cmd, "install") == 0 && argc == 3) {
        g_mode = MODE_INSTALL;
        rc = parse_install(argv[2]);
    } else if (strcmp(cmd, "remove") == 0 && argc == 3) {
        g_mode = MODE_REMOVE;
        rc = parse_remove(argv[2]);
    } else {
        puts("usage: pkg [list | refresh | install <absolute path> | remove <file>]");
        return WASMOS_INVAL;
    }
    if (rc != WASMOS_ERR_NONE)
        return rc;
    const int deadline =
        (g_mode == MODE_INSTALL || g_mode == MODE_REMOVE) ? CHANGE_DEADLINE_POLLS : DEADLINE_POLLS;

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
                                   WASMOS_APPREG_NAME,
                                   POLL_MS * deadline,
                                   on_bound,
                                   on_unbound,
                                   NULL) != 0)
        return WASMOS_PEER_GONE;

    for (int idle = 0; !g_done && idle < deadline;) {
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
        printf("pkg: the app registry did not answer\n");
    wasmos_sys_svc_watch_stop(&g_watch);
    if (g_buffer >= 0)
        (void)wasmos_xfer_buffer_release(g_buffer);
    return g_status;
}
