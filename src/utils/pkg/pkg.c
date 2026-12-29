/* pkg - the installed applications as the app registry lists them, and
 * installing and removing them.
 *
 * Usage: pkg [list]    list them, one per line:
 *                      "<trust>\t<category>\t<name>\t<path>[\t<note>...]", where
 *                      trust is the package's (system, publisher, unsigned,
 *                      allowed, invalid) and a note is "renamed" (the name is
 *                      the package's file name: its own belongs to a verified
 *                      app), "unchecked" (the package could not be verified),
 *                      "icon" (the registry serves the launcher's icon),
 *                      "withheld" (it withholds the icon the package names)
 *                      or "toolarge" (the icon is past WASMOS_APPREG_ICON_MAX)
 *        pkg refresh   have the registry list the search path and verify every
 *                      package again, and print "generation N" once it has
 *        pkg openers <file>
 *                      list the apps that open <file>, one per line:
 *                      "<role>\t<trust>\t<name>\t<path>[\t<note>...]", role
 *                      "editor" or "viewer", the notes as for list
 *        pkg describe <path>
 *                      describe the package file at the absolute <path>,
 *                      listed or not, as one line like list's (an empty
 *                      category): how far it is trusted, checked afresh, and
 *                      the name it shows under the naming rule
 *        pkg watch     print "watching generation N", then wait for the
 *                      listing to change and print "changed generation N";
 *                      with no change in CHANGE_DEADLINE_POLLS polls (about
 *                      five minutes) it ends with WASMOS_TIMEOUT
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
 * between messages, and an idle deadline the registry's progress renews bounds
 * the run. A LIST's or an OPENERS' descriptor, the file name, and the records it is answered with
 * share one transfer buffer this process owns and lends the registry READ|WRITE. A listing read in
 * several requests is started over when its generation changes between them. An INSTALL's or a
 * REMOVE's descriptor and path are in the same buffer.
 *
 * Exit status: 0 on success, else the packed code that ended the run --
 * WASMOS_TIMEOUT when the registry did not answer in time, or the registry's
 * code. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wasmos/api.h"
#include "wasmos/app_verify.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

/* The run ends after DEADLINE_POLLS idle polls (each parks up to POLL_MS with
 * nothing arriving) since it began or since the registry last reported
 * progress (APPREG_IPC_PROGRESS) on the pass that answers it: the registry may
 * not be registered yet, or still be in its first pass, in which case its
 * NOT_READY is asked again after an idle poll. A refresh is answered after a
 * whole pass, which reads and verifies every package and takes as long as
 * there are packages; the pass's progress, not its length, keeps it waited
 * for. An install or a remove may take CHANGE_DEADLINE_POLLS: the copy before
 * its pass reports no progress. */
#define POLL_MS 250
#define DEADLINE_POLLS 120
#define CHANGE_DEADLINE_POLLS 1200
/* A record holds its launcher's icon, at most WASMOS_APPREG_ICON_MAX bytes:
 * every record fits beside the descriptor and the name. */
#define LIST_CAP 65536
/* Where an OPENERS' file name goes, after the descriptor; the records follow. */
#define NAME_CAP 256

typedef enum {
    MODE_LIST = 0,
    MODE_REFRESH,
    MODE_INSTALL,
    MODE_REMOVE,
    MODE_OPENERS,
    MODE_WATCH,
    MODE_DESCRIBE
} pkg_mode_t;

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_watch;
static int32_t g_endpoint = -1;
static int32_t g_registry = -1;
static int32_t g_buffer = -1;
static int g_done = 0;
static int32_t g_status = WASMOS_TIMEOUT;
static pkg_mode_t g_mode = MODE_LIST;
static char g_path[NAME_CAP]; /* INSTALL, DESCRIBE: the path; REMOVE, OPENERS: the file name */
static char g_target[sizeof(WASMOS_APPREG_INSTALL_DIR) + sizeof(g_path)];
static uint32_t g_cursor = 0;
static uint32_t g_generation = 0; /* of the listing being read; 0 before the first part */
static int g_not_ready = 0;       /* a NOT_READY answer waits for the next poll */
static int g_progressed = 0;      /* an APPREG_IPC_PROGRESS came since the last poll */
static int32_t g_request_id = 0;  /* the request in flight to the registry, 0 for none */
static uint8_t* g_records;        /* LIST, OPENERS: an answer's records, LIST_CAP bytes */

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

static const char* mode_name(void);

/* End the run with a failure of this process's own -- an answer it cannot
 * read, a request it cannot write -- and say so. */
static void fail(int32_t status) {
    printf("pkg: %s failed: %s\n", mode_name(), code_name(status));
    finish(status);
}

static const char* mode_name(void) {
    static const char* const names[] = {
        "list", "refresh", "install", "remove", "openers", "watch", "describe"};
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
    static const int32_t types[] = {APPREG_IPC_LIST_REQ,
                                    APPREG_IPC_REFRESH_REQ,
                                    APPREG_IPC_INSTALL_REQ,
                                    APPREG_IPC_REMOVE_REQ,
                                    APPREG_IPC_OPENERS_REQ,
                                    APPREG_IPC_WATCH_REQ,
                                    APPREG_IPC_DESCRIBE_REQ};
    int32_t a0 = 0, a2 = 0;
    if (g_mode == MODE_INSTALL || g_mode == MODE_REMOVE) {
        a2 = package_request();
        if (a2 == 0) {
            fail(WASMOS_NOMEM);
            return;
        }
        a0 = g_buffer;
    } else if (g_mode == MODE_LIST || g_mode == MODE_OPENERS || g_mode == MODE_DESCRIBE) {
        wasmos_appreg_request_t d;
        memset(&d, 0, sizeof(d));
        d.version = WASMOS_APPREG_VERSION;
        d.bytes = (uint16_t)sizeof(d);
        d.cursor = g_cursor;
        d.result_off = (uint32_t)(sizeof(d) + NAME_CAP);
        d.result_cap = LIST_CAP - d.result_off;
        if (g_mode == MODE_OPENERS || g_mode == MODE_DESCRIBE) {
            d.name_off = (uint32_t)sizeof(d);
            d.name_len = (uint32_t)strlen(g_path);
        }
        if (wasmos_xfer_buffer_write(g_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
            (d.name_len != 0 &&
             wasmos_xfer_buffer_write(g_buffer, g_path, (int32_t)d.name_len, (int32_t)d.name_off) !=
                 0)) {
            fail(WASMOS_NOMEM);
            return;
        }
        a0 = g_buffer;
        a2 = LIST_CAP;
    }
    if (wasmos_sys_intent_send(&g_loop,
                               g_registry,
                               g_endpoint,
                               types[g_mode],
                               a0,
                               0,
                               a2,
                               0,
                               on_reply,
                               NULL,
                               &g_request_id) != 0) {
        g_request_id = 0;
        fail(WASMOS_PEER_GONE);
    }
}

/* `len` bytes of `s` into `out` (cap bytes), NUL-terminated, tabs and
 * newlines as spaces: the wasm printf has no %.*s. */
static void field(char* out, size_t cap, const char* s, uint32_t len) {
    size_t i = 0;
    for (; i < len && i + 1 < cap; ++i)
        out[i] = (s[i] == '\t' || s[i] == '\n') ? ' ' : s[i];
    out[i] = '\0';
}

/* The notes of a record's flags and icon, each after a tab. */
static void notes(char* out, size_t cap, uint8_t flags, uint32_t icon_len) {
    (void)snprintf(out,
                   cap,
                   "%s%s%s%s%s",
                   (flags & WASMOS_APPREG_ENTRY_RENAMED) ? "\trenamed" : "",
                   (flags & WASMOS_APPREG_ENTRY_UNCHECKED) ? "\tunchecked" : "",
                   icon_len ? "\ticon" : "",
                   (flags & WASMOS_APPREG_ENTRY_ICON_WITHHELD) ? "\twithheld" : "",
                   (flags & WASMOS_APPREG_ENTRY_ICON_TOO_LARGE) ? "\ttoolarge" : "");
}

/* Print the `count` LIST records of `bytes` bytes at `data`; WASMOS_ERR_NONE,
 * or BAD_REQUEST for a record that does not fit what was written. */
static int32_t print_entries(const uint8_t* data, uint32_t bytes, int32_t count) {
    uint32_t at = 0;
    for (int32_t i = 0; i < count; ++i) {
        wasmos_appreg_entry_t e;
        if (bytes - at < sizeof(e))
            return WASMOS_ERR_APPREG_BAD_REQUEST;
        memcpy(&e, data + at, sizeof(e));
        const uint64_t content =
            (uint64_t)e.name_len + e.category_len + e.path_len + e.args_len + e.icon_len;
        if (e.bytes < sizeof(e) + content || e.bytes > bytes - at || (e.bytes & 3u) != 0)
            return WASMOS_ERR_APPREG_BAD_REQUEST;
        const char* s = (const char*)data + at + sizeof(e);
        char name[128], category[64], path[256], note[64];
        field(name, sizeof(name), s, e.name_len);
        field(category, sizeof(category), s + e.name_len, e.category_len);
        field(path, sizeof(path), s + e.name_len + e.category_len, e.path_len);
        notes(note, sizeof(note), e.flags, e.icon_len);
        printf("%s\t%s\t%s\t%s%s\n", wasmos_app_trust_name(e.trust), category, name, path, note);
        at += e.bytes;
    }
    return WASMOS_ERR_NONE;
}

/* Print the `count` OPENERS records of `bytes` bytes at `data`, as
 * print_entries. */
static int32_t print_openers(const uint8_t* data, uint32_t bytes, int32_t count) {
    uint32_t at = 0;
    for (int32_t i = 0; i < count; ++i) {
        wasmos_appreg_opener_t o;
        if (bytes - at < sizeof(o))
            return WASMOS_ERR_APPREG_BAD_REQUEST;
        memcpy(&o, data + at, sizeof(o));
        const uint32_t strings = (uint32_t)o.name_len + o.path_len;
        if (o.bytes < sizeof(o) + strings || o.bytes > bytes - at || (o.bytes & 3u) != 0)
            return WASMOS_ERR_APPREG_BAD_REQUEST;
        const char* s = (const char*)data + at + sizeof(o);
        char name[128], path[256], note[64];
        field(name, sizeof(name), s, o.name_len);
        field(path, sizeof(path), s + o.name_len, o.path_len);
        notes(note, sizeof(note), o.flags, 0);
        printf("%s\t%s\t%s\t%s%s\n",
               o.role == WASMOS_APPREG_ROLE_VIEWER ? "viewer" : "editor",
               wasmos_app_trust_name(o.trust),
               name,
               path,
               note);
        at += o.bytes;
    }
    return WASMOS_ERR_NONE;
}

/* APPREG_IPC_CHANGED, while watching: the generation the listing changed to. */
static void on_changed_notify(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_mode != MODE_WATCH || g_generation == UINT32_MAX)
        return; /* before the WATCH's answer: nothing to compare with yet */
    if ((uint32_t)msg->arg1 == g_generation)
        return;
    printf("changed generation %d\n", (int)msg->arg1);
    finish(WASMOS_ERR_NONE);
}

/* APPREG_IPC_PROGRESS: the pass this run's request waits for moved on. Only
 * the bound registry's notice about that request (arg0) counts. */
static void on_progress(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->source == g_registry && g_request_id != 0 && msg->arg0 == g_request_id)
        g_progressed = 1;
}

static void on_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_request_id = 0;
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
    if (g_mode == MODE_WATCH) {
        g_generation = (uint32_t)msg->arg1;
        printf("watching generation %d\n", (int)msg->arg1);
        return; /* the run ends at the first APPREG_IPC_CHANGED after this */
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
    uint8_t* data = g_records;
    wasmos_appreg_request_t d;
    const int32_t bytes = msg->arg2;
    const int32_t result_off = (int32_t)(sizeof(d) + NAME_CAP);
    if (bytes < 0 || bytes > LIST_CAP - result_off ||
        wasmos_xfer_buffer_read(g_buffer, &d, (int32_t)sizeof(d), 0) != 0 ||
        wasmos_xfer_buffer_read(g_buffer, data, bytes, result_off) != 0) {
        fail(WASMOS_ERR_APPREG_BAD_REQUEST);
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
    const int32_t rc = g_mode == MODE_OPENERS ? print_openers(data, (uint32_t)bytes, msg->arg1)
                                              : print_entries(data, (uint32_t)bytes, msg->arg1);
    if (rc != WASMOS_ERR_NONE) {
        fail(rc);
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
    if (g_mode != MODE_REFRESH && g_mode != MODE_WATCH) {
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
    } else if (strcmp(cmd, "openers") == 0 && argc == 3 && argv[2][0] &&
               strlen(argv[2]) < sizeof(g_path)) {
        g_mode = MODE_OPENERS;
        memcpy(g_path, argv[2], strlen(argv[2]) + 1);
    } else if (strcmp(cmd, "describe") == 0 && argc == 3 && argv[2][0] == '/' &&
               strlen(argv[2]) < sizeof(g_path)) {
        g_mode = MODE_DESCRIBE;
        memcpy(g_path, argv[2], strlen(argv[2]) + 1);
    } else if (strcmp(cmd, "watch") == 0 && argc == 2) {
        g_mode = MODE_WATCH;
        g_generation = UINT32_MAX; /* no answer yet */
    } else {
        puts("usage: pkg [list | refresh | install <absolute path> | remove <file> | "
             "openers <file> | describe <absolute path> | watch]");
        return WASMOS_INVAL;
    }
    if (rc != WASMOS_ERR_NONE)
        return rc;
    if (g_mode == MODE_LIST || g_mode == MODE_OPENERS || g_mode == MODE_DESCRIBE) {
        g_records = (uint8_t*)malloc(LIST_CAP);
        if (!g_records)
            return WASMOS_NOMEM;
    }
    /* A describe reads and verifies a whole package, which may take long. */
    const int deadline = (g_mode == MODE_INSTALL || g_mode == MODE_REMOVE || g_mode == MODE_WATCH ||
                          g_mode == MODE_DESCRIBE)
                             ? CHANGE_DEADLINE_POLLS
                             : DEADLINE_POLLS;

    const int32_t proc_endpoint = (int32_t)(uint32_t)wasmos_startup_arg(0);
    g_endpoint = wasmos_ipc_create_endpoint();
    if (g_endpoint < 0)
        return g_endpoint;
    wasmos_sys_event_loop_init(&g_loop, g_endpoint, 0x100);
    g_loop.poll_timeout_ms = POLL_MS;
    if (wasmos_sys_event_register(&g_loop, APPREG_IPC_CHANGED, on_changed_notify, NULL) != 0 ||
        wasmos_sys_event_register(&g_loop, APPREG_IPC_PROGRESS, on_progress, NULL) != 0)
        return WASMOS_NOMEM;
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
        if (wasmos_sys_event_loop_poll(&g_loop, 8) > 0) {
            if (g_progressed) {
                g_progressed = 0;
                idle = 0;
            }
            continue;
        }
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
