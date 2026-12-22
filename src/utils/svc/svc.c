/* svc - talk to the supervisor from the shell.
 *
 *   svc submit <unit> <path> [restart=...] [class=...] [tty=<slot>] [-- args]
 *   svc list
 *   svc status <unit>
 *   svc kill <unit>
 *   svc retract <unit>
 *   svc stop <unit>
 *   svc start <unit>
 *
 * submit passes the spec through unchanged; its grammar is
 * SUPERVISOR_IPC_SUBMIT_REQ's (abi/opcodes.yaml). It prints "svc: <unit>
 * accepted" once the supervisor has recorded the unit. list prints one line
 * per unit; status prints one unit's policy and last end. kill prints "svc:
 * killing <unit> (pid N)" once the supervisor has sent the kill; the unit's
 * policy then judges the end as a failure. retract prints "svc: retracting
 * <unit> (pid N)", or "svc: <unit> retracted" for a unit without an instance;
 * the units bound to it through parent= go with it. stop prints "svc: stopping
 * <unit> (pid N)", or "svc: <unit> stopped" for a unit without a running
 * instance; it is not restarted and its end is not a failure. start prints
 * "svc: starting <unit>" once a stopped, failed or degraded unit is due to be
 * spawned. Each exits 0, or
 * prints "svc: <reason>" and exits 1.
 *
 * Runs on an event loop like a service: the supervisor is found by a name
 * watch and the request is an intent, so nothing here waits inside a request.
 * Every request travels in a buffer svc owns and lends to the supervisor. */
#include "wasmos/args.h"
#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define SVC_FIND_TIMEOUT_MS 5000
#define SVC_TICK_MS 50
#define SVC_LOOP_REQ_BASE 0x5300
/* A listing first asks for room for SVC_LIST_FIRST records. The supervisor's
 * table has no fixed size, so a short room is answered with count < total and
 * the listing is asked again with room for total and SVC_LIST_SLACK more, for
 * units submitted in between. A listing still short after SVC_LIST_ATTEMPTS is
 * INCOMPLETE: `list` prints what it has and says so, and `status` of a unit
 * not among the records says the listing was incomplete rather than that no
 * such unit exists. Both then exit 1. */
#define SVC_LIST_FIRST 32u
#define SVC_LIST_SLACK 8u
#define SVC_LIST_ATTEMPTS 3

typedef enum {
    SVC_SUBMIT,
    SVC_LIST,
    SVC_STATUS,
    SVC_KILL,
    SVC_RETRACT,
    SVC_STOP,
    SVC_START,
} svc_cmd_t;

/* The commands that name one unit, and the request each sends. */
static const struct {
    const char* word;
    svc_cmd_t cmd;
    int32_t op;
} k_unit_cmds[] = {
    {"kill", SVC_KILL, SUPERVISOR_IPC_KILL_REQ},
    {"retract", SVC_RETRACT, SUPERVISOR_IPC_RETRACT_REQ},
    {"stop", SVC_STOP, SUPERVISOR_IPC_STOP_REQ},
    {"start", SVC_START, SUPERVISOR_IPC_START_REQ},
};

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_watch;
static svc_cmd_t g_cmd;
static int32_t g_unit_op; /* the request of a command that names one unit */
static wasmos_supervisor_submit_desc_t g_desc;
static wasmos_supervisor_unit_desc_t g_unit_desc;
static int32_t g_killed_pid;
static wasmos_supervisor_list_desc_t g_list_desc;
static wasmos_supervisor_unit_record_t* g_records; /* room for g_list_capacity */
static uint32_t g_list_capacity;
static int g_list_attempts;
static int32_t g_supervisor_ep = -1;
static int32_t g_ep = -1;
static int32_t g_bid = -1;
static int g_done;
static int32_t g_status; /* 0, or the code that ended the run */

static const char* svc_reason(int32_t code) {
    switch (code) {
    case WASMOS_ERR_SUPERVISOR_BAD_DESC:
        return "the supervisor could not read the submission";
    case WASMOS_ERR_SUPERVISOR_BAD_SPEC:
        return "bad unit spec";
    case WASMOS_ERR_SUPERVISOR_EXISTS:
        return "a unit of that name exists";
    case WASMOS_ERR_SUPERVISOR_NO_SPACE:
        return "the supervisor's unit table cannot grow";
    case WASMOS_ERR_SUPERVISOR_DMA_CAPS:
        return "a DMA unit cannot be restarted safely";
    case WASMOS_ERR_SUPERVISOR_NO_UNIT:
        return "no unit of that name";
    case WASMOS_ERR_SUPERVISOR_NOT_RUNNING:
        return "the unit has no running instance";
    case WASMOS_ERR_SUPERVISOR_NO_PARENT:
        return "no parent unit of that name";
    case WASMOS_ERR_SUPERVISOR_CRITICAL:
        return "the unit or one bound to it is critical";
    case WASMOS_ERR_SUPERVISOR_RUNNING:
        return "the unit is not stopped, failed or degraded";
    case WASMOS_ERR_SUPERVISOR_PARENT_DOWN:
        return "the unit's parent is down; start the parent";
    case WASMOS_ERR_SUPERVISOR_NOT_AUTHORIZED:
        return "not authorized";
    case WASMOS_ERR_PROC_PM_SVC_AWAIT_TIMEOUT:
        return "no supervisor is running";
    default:
        return "request failed";
    }
}

static void svc_finish(int32_t status) {
    if (g_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_bid);
        g_bid = -1;
    }
    g_status = status;
    g_done = 1;
}

static int svc_list_send(void);

/* A list reply is read back out of the buffer before svc_finish releases it.
 * A short one is asked again with room for the total it reported. */
static void svc_on_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != SUPERVISOR_IPC_RESP) {
        svc_finish(msg->type == SUPERVISOR_IPC_ERROR ? msg->arg0 : -1);
        return;
    }
    if (g_unit_op != 0) {
        g_killed_pid = msg->arg1;
    } else if (g_cmd != SVC_SUBMIT) {
        if (wasmos_xfer_buffer_read(g_bid, &g_list_desc, (int32_t)sizeof(g_list_desc), 0) != 0 ||
            g_list_desc.count > g_list_capacity) {
            svc_finish(-1);
            return;
        }
        if (g_list_desc.count < g_list_desc.total && g_list_attempts < SVC_LIST_ATTEMPTS) {
            (void)wasmos_xfer_buffer_release(g_bid);
            g_bid = -1;
            g_list_capacity = g_list_desc.total + SVC_LIST_SLACK;
            if (svc_list_send() != 0) {
                svc_finish(-1);
            }
            return;
        }
        if (g_list_desc.count > 0 &&
            wasmos_xfer_buffer_read(
                g_bid,
                g_records,
                (int32_t)(g_list_desc.count * sizeof(wasmos_supervisor_unit_record_t)),
                (int32_t)sizeof(g_list_desc)) != 0) {
            svc_finish(-1);
            return;
        }
    }
    svc_finish(0);
}

/* Lends the supervisor a buffer for a listing of g_list_capacity records,
 * READ|WRITE, and asks for it; the records are read into g_records, sized to
 * match. Returns 0, or -1 with nothing in flight. */
static int svc_list_send(void) {
    int32_t region = (int32_t)(sizeof(wasmos_supervisor_list_desc_t) +
                               g_list_capacity * sizeof(wasmos_supervisor_unit_record_t));
    wasmos_supervisor_unit_record_t* records =
        realloc(g_records, g_list_capacity * sizeof(wasmos_supervisor_unit_record_t));
    if (!records) {
        return -1;
    }
    g_records = records;
    g_list_attempts++;
    memset(&g_list_desc, 0, sizeof(g_list_desc));
    g_list_desc.version = SUPERVISOR_LIST_DESC_VERSION;
    g_list_desc.capacity = g_list_capacity;
    g_bid = wasmos_xfer_buffer_acquire(region);
    if (g_bid < 0) {
        g_bid = -1;
        return -1;
    }
    if (wasmos_xfer_buffer_write(g_bid, &g_list_desc, (int32_t)sizeof(g_list_desc), 0) != 0 ||
        wasmos_xfer_buffer_borrow(
            g_supervisor_ep, g_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0 ||
        wasmos_sys_intent_send(&g_loop,
                               g_supervisor_ep,
                               g_ep,
                               SUPERVISOR_IPC_LIST_REQ,
                               g_bid,
                               0,
                               region,
                               0,
                               svc_on_reply,
                               0,
                               0) != 0) {
        (void)wasmos_xfer_buffer_release(g_bid);
        g_bid = -1;
        return -1;
    }
    return 0;
}

/* submit and the commands that name one unit lend their descriptor READ; list and status lend the
 * descriptor and the room for the records READ|WRITE (svc_list_send). Releasing the buffer after
 * the reply revokes the loan. */
static void svc_on_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    int32_t region;
    int32_t rights;
    int32_t op;
    (void)user;
    wasmos_sys_svc_watch_stop(watch);
    g_supervisor_ep = endpoint;
    if (g_cmd != SVC_SUBMIT && g_unit_op == 0) {
        if (svc_list_send() != 0) {
            svc_finish(-1);
        }
        return;
    }
    if (g_cmd == SVC_SUBMIT) {
        region = (int32_t)sizeof(g_desc);
        rights = WASMOS_BUFFER_GRANT_READ;
        op = SUPERVISOR_IPC_SUBMIT_REQ;
        g_bid = wasmos_xfer_stage(&g_desc, region);
    } else {
        region = (int32_t)sizeof(g_unit_desc);
        rights = WASMOS_BUFFER_GRANT_READ;
        op = g_unit_op;
        g_bid = wasmos_xfer_stage(&g_unit_desc, region);
    }
    if (g_bid < 0) {
        g_bid = -1;
        svc_finish(-1);
        return;
    }
    if (wasmos_xfer_buffer_borrow(endpoint, g_bid, rights) < 0 ||
        wasmos_sys_intent_send(
            &g_loop, endpoint, g_ep, op, g_bid, 0, region, 0, svc_on_reply, 0, 0) != 0) {
        svc_finish(-1);
    }
}

static void svc_on_missing(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    svc_finish(status);
}

static void svc_on_tick(void* user) {
    (void)user;
    wasmos_sys_svc_watch_set_expire(&g_watches);
}

static const char* svc_state_name(uint32_t state) {
    switch (state) {
    case SUPERVISOR_UNIT_STATE_SPAWN_DUE:
        return "spawn-due";
    case SUPERVISOR_UNIT_STATE_SPAWNING:
        return "spawning";
    case SUPERVISOR_UNIT_STATE_STARTING:
        return "starting";
    case SUPERVISOR_UNIT_STATE_RUNNING:
        return "running";
    case SUPERVISOR_UNIT_STATE_STABLE:
        return "stable";
    case SUPERVISOR_UNIT_STATE_STOPPING:
        return "stopping";
    case SUPERVISOR_UNIT_STATE_STOPPED:
        return "stopped";
    case SUPERVISOR_UNIT_STATE_FAILED:
        return "failed";
    case SUPERVISOR_UNIT_STATE_DEGRADED:
        return "degraded";
    default:
        return "?";
    }
}

static const char* svc_restart_name(uint32_t restart) {
    switch (restart) {
    case SUPERVISOR_RESTART_NEVER:
        return "never";
    case SUPERVISOR_RESTART_ON_FAILURE:
        return "on-failure";
    case SUPERVISOR_RESTART_ALWAYS:
        return "always";
    default:
        return "?";
    }
}

static const char* svc_class_name(uint32_t cls) {
    switch (cls) {
    case SUPERVISOR_CLASS_OPTIONAL:
        return "optional";
    case SUPERVISOR_CLASS_REQUIRED:
        return "required";
    case SUPERVISOR_CLASS_CRITICAL:
        return "critical";
    default:
        return "?";
    }
}

/* "-" before the unit's first end. */
static const char* svc_end_name(uint32_t reason) {
    switch (reason) {
    case 0:
        return "-";
    case PROC_EXIT_REASON_EXITED:
        return "exited";
    case PROC_EXIT_REASON_TRAPPED:
        return "trapped";
    case PROC_EXIT_REASON_FAULTED:
        return "faulted";
    case PROC_EXIT_REASON_KILLED:
        return "killed";
    case PROC_EXIT_REASON_START_FAILED:
        return "start failed";
    case PROC_EXIT_REASON_DEVICE_GONE:
        return "device gone";
    default:
        return "unknown";
    }
}

/* Appends `s` to line[*at..], then spaces up to column `col` (at least one).
 * The libc printf pads on the left only. */
static void svc_column(char* line, uint32_t size, uint32_t* at, const char* s, uint32_t col) {
    while (*s != '\0' && *at + 1u < size) {
        line[(*at)++] = *s++;
    }
    do {
        if (*at + 1u < size) {
            line[(*at)++] = ' ';
        }
    } while (*at < col && *at + 1u < size);
    line[*at] = '\0';
}

/* Widens `*width` to hold `s` and the two-space gap after it. */
static void svc_fit(uint32_t* width, const char* s) {
    uint32_t n = (uint32_t)strlen(s) + 2u;
    if (n > *width) {
        *width = n;
    }
}

/* 1 when the records are short of the units held: the table kept outgrowing
 * the room asked for (SVC_LIST_ATTEMPTS). */
static int svc_list_incomplete(void) {
    return g_list_desc.count < g_list_desc.total;
}

/* Each column is as wide as its widest value, heading included, plus a
 * two-space gap, so every value sits under its heading whatever the unit
 * names are. Returns 0, or 1 when the listing is incomplete. */
static int svc_print_list(void) {
    char line[128];
    char num[16];
    uint32_t col[4] = {0u, 0u, 0u, 0u};
    uint32_t at = 0;
    svc_fit(&col[0], "UNIT");
    svc_fit(&col[1], "STATE");
    svc_fit(&col[2], "PID");
    svc_fit(&col[3], "RESTARTS");
    for (uint32_t i = 0; i < g_list_desc.count; ++i) {
        const wasmos_supervisor_unit_record_t* r = &g_records[i];
        svc_fit(&col[0], r->name);
        svc_fit(&col[1], svc_state_name(r->state));
        (void)snprintf(num, sizeof(num), "%u", r->pid);
        svc_fit(&col[2], num);
        (void)snprintf(num, sizeof(num), "%u", r->restart_count);
        svc_fit(&col[3], num);
    }
    for (uint32_t c = 1; c < 4u; ++c) {
        col[c] += col[c - 1u]; /* widths to the column each one ends at */
    }
    svc_column(line, sizeof(line), &at, "UNIT", col[0]);
    svc_column(line, sizeof(line), &at, "STATE", col[1]);
    svc_column(line, sizeof(line), &at, "PID", col[2]);
    svc_column(line, sizeof(line), &at, "RESTARTS", col[3]);
    printf("%sLAST\n", line);
    for (uint32_t i = 0; i < g_list_desc.count; ++i) {
        const wasmos_supervisor_unit_record_t* r = &g_records[i];
        at = 0;
        svc_column(line, sizeof(line), &at, r->name, col[0]);
        svc_column(line, sizeof(line), &at, svc_state_name(r->state), col[1]);
        (void)snprintf(num, sizeof(num), "%u", r->pid);
        svc_column(line, sizeof(line), &at, num, col[2]);
        (void)snprintf(num, sizeof(num), "%u", r->restart_count);
        svc_column(line, sizeof(line), &at, num, col[3]);
        if (r->last_reason == 0) {
            printf("%s-\n", line);
        } else {
            printf("%s%s (status %d)\n", line, svc_end_name(r->last_reason), (int)r->last_status);
        }
    }
    if (svc_list_incomplete()) {
        printf("svc: listing incomplete: %u of %u units shown; units arrived faster than they "
               "could be listed\n",
               g_list_desc.count,
               g_list_desc.total);
        return 1;
    }
    return 0;
}

/* Returns 0, or 1 when no unit of that name is among the records: either none
 * exists or, when the listing is incomplete, it may be among the units left
 * out, which is said instead. */
static int svc_print_status(const char* name) {
    for (uint32_t i = 0; i < g_list_desc.count; ++i) {
        const wasmos_supervisor_unit_record_t* r = &g_records[i];
        if (strcmp(r->name, name) != 0) {
            continue;
        }
        printf("%s: %s, pid %u\n", r->name, svc_state_name(r->state), r->pid);
        printf("  restart=%s class=%s", svc_restart_name(r->restart), svc_class_name(r->cls));
        if (r->tty != 0) {
            printf(" tty=%u", r->tty - 1u);
        }
        if (r->parent[0] != '\0') {
            printf(" parent=%s", r->parent);
        }
        printf("\n  restarts: %u\n", r->restart_count);
        if (r->probe_interval_ms == 0) {
            printf("  liveness: not probed\n");
        } else {
            printf("  liveness: every %u ms, %u answered, %u missed in a row\n",
                   r->probe_interval_ms,
                   r->probes_answered,
                   r->probe_misses);
        }
        if (r->last_reason == 0) {
            printf("  last end: -\n");
        } else {
            printf(
                "  last end: %s (status %d)\n", svc_end_name(r->last_reason), (int)r->last_status);
        }
        return 0;
    }
    if (svc_list_incomplete()) {
        printf("svc: listing incomplete (%u of %u units); %s was not among them, try again\n",
               g_list_desc.count,
               g_list_desc.total,
               name);
        return 1;
    }
    printf("svc: no unit named %s\n", name);
    return 1;
}

static void svc_usage(void) {
    puts("usage: svc submit <unit> <path> [restart=never|on-failure|always]");
    puts("                  [class=optional|required|critical] [tty=<slot>]");
    puts("                  [probe=<seconds>] [parent=<unit>] [-- args]");
    puts("       svc list");
    puts("       svc status <unit>");
    puts("       svc kill <unit>");
    puts("       svc retract <unit>");
    puts("       svc stop <unit>");
    puts("       svc start <unit>");
}

/* Recognizes a command word of k_unit_cmds, setting g_cmd and g_unit_op. */
static int svc_unit_cmd(const char* word) {
    for (uint32_t i = 0; i < sizeof(k_unit_cmds) / sizeof(k_unit_cmds[0]); ++i) {
        if (strcmp(word, k_unit_cmds[i].word) == 0) {
            g_cmd = k_unit_cmds[i].cmd;
            g_unit_op = k_unit_cmds[i].op;
            return 1;
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    char unit[SUPERVISOR_UNIT_NAME_MAX + 1];
    const char* cmd = argc >= 2 ? argv[1] : "";
    const char* spec = "";
    uint32_t len;
    uint32_t n = 0;

    if (strcmp(cmd, "submit") == 0 && argc >= 3) {
        /* The spec is text the supervisor parses: rebuilt from the arguments,
         * each quoted where it needs to be, so an argument after `--` that
         * holds a space reaches the unit as one argument. */
        int32_t text_len = 0;
        g_cmd = SVC_SUBMIT;
        spec = argv[2]; /* the unit's name, which the answer reports */
        memset(&g_desc, 0, sizeof(g_desc));
        for (int i = 2; i < argc && text_len >= 0; ++i) {
            text_len = wasmos_args_quote_append(
                g_desc.spec, sizeof(g_desc.spec), (uint32_t)text_len, argv[i]);
        }
        if (text_len <= 0 || (uint32_t)text_len > SUPERVISOR_SPEC_MAX) {
            printf("svc: %s\n", svc_reason(WASMOS_ERR_SUPERVISOR_BAD_SPEC));
            return 1;
        }
        g_desc.version = SUPERVISOR_SUBMIT_DESC_VERSION;
        g_desc.spec_len = (uint32_t)text_len;
    } else if ((strcmp(cmd, "list") == 0 && argc == 2) ||
               (strcmp(cmd, "status") == 0 && argc == 3)) {
        g_cmd = cmd[0] == 'l' ? SVC_LIST : SVC_STATUS;
        if (g_cmd == SVC_STATUS) {
            spec = argv[2];
        }
        g_list_capacity = SVC_LIST_FIRST;
    } else if (argc == 3 && svc_unit_cmd(cmd)) {
        spec = argv[2];
        len = (uint32_t)strlen(spec);
        if (len == 0) {
            svc_usage();
            return 2;
        }
        if (len > SUPERVISOR_UNIT_NAME_MAX) {
            printf("svc: %s\n", svc_reason(WASMOS_ERR_SUPERVISOR_NO_UNIT));
            return 1;
        }
        memset(&g_unit_desc, 0, sizeof(g_unit_desc));
        g_unit_desc.version = SUPERVISOR_UNIT_DESC_VERSION;
        g_unit_desc.name_len = len;
        memcpy(g_unit_desc.name, spec, len + 1u);
    } else {
        svc_usage();
        return 2;
    }

    g_ep = wasmos_ipc_create_endpoint();
    if (g_ep < 0) {
        puts("svc: cannot create an endpoint");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, g_ep, SVC_LOOP_REQ_BASE);
    g_loop.on_timeout = svc_on_tick;
    g_loop.poll_timeout_ms = SVC_TICK_MS;
    if (wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, wasmos_startup_proc_endpoint()) != 0 ||
        wasmos_sys_svc_watch_start(&g_watches,
                                   &g_watch,
                                   "supervisor",
                                   SVC_FIND_TIMEOUT_MS,
                                   svc_on_bound,
                                   svc_on_missing,
                                   0) != 0) {
        puts("svc: cannot look for the supervisor");
        return 1;
    }
    while (!g_done) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
        wasmos_sys_svc_watch_set_expire(&g_watches);
    }
    if (g_status != 0) {
        printf("svc: %s\n", svc_reason(g_status));
        return 1;
    }
    if (g_cmd == SVC_LIST) {
        return svc_print_list();
    }
    if (g_cmd == SVC_STATUS) {
        return svc_print_status(spec);
    }
    if (g_cmd == SVC_KILL) {
        printf("svc: killing %s (pid %d)\n", spec, (int)g_killed_pid);
        return 0;
    }
    if (g_cmd == SVC_RETRACT) {
        if (g_killed_pid > 0) {
            printf("svc: retracting %s (pid %d)\n", spec, (int)g_killed_pid);
        } else {
            printf("svc: %s retracted\n", spec);
        }
        return 0;
    }
    if (g_cmd == SVC_STOP) {
        if (g_killed_pid > 0) {
            printf("svc: stopping %s (pid %d)\n", spec, (int)g_killed_pid);
        } else {
            printf("svc: %s stopped\n", spec);
        }
        return 0;
    }
    if (g_cmd == SVC_START) {
        printf("svc: starting %s\n", spec);
        return 0;
    }
    while (n < SUPERVISOR_UNIT_NAME_MAX && spec[n] != '\0' && spec[n] != ' ' && spec[n] != '\t') {
        unit[n] = spec[n];
        n++;
    }
    unit[n] = '\0';
    printf("svc: %s accepted\n", unit);
    return 0;
}
