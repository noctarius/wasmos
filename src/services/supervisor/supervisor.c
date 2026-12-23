/* supervisor.c - keeps submitted units running.
 *
 * A unit is handed over by SUPERVISOR_IPC_SUBMIT_REQ (abi/opcodes.yaml) and
 * from then on the supervisor owns "should be running -> is running": it spawns
 * the unit with PROC_IPC_SPAWN_WATCHED, learns of its READY and its end from
 * PROC_IPC_CHILD_READY / PROC_IPC_CHILD_EXITED, and restarts or gives up by the
 * unit's policy (supervisor_unit.c). SUPERVISOR_IPC_LIST_REQ reports the unit
 * table. SUPERVISOR_IPC_KILL_REQ kills a unit's instance on request; its end is
 * a failure like any kill of the supervisor's own. SUPERVISOR_IPC_RETRACT_REQ
 * withdraws a unit and the units bound to it: they are killed, not restarted,
 * and freed. SUPERVISOR_IPC_STOP_REQ ends a unit without a restart and without
 * counting the end, and holds it stopped; SUPERVISOR_IPC_START_REQ brings a
 * stopped, failed or degraded unit back with its intensity window cleared.
 *
 * A unit submitted with parent=<unit> is bound to that unit's instance. When
 * the parent's instance ends and another follows, the child's instance is
 * killed and respawned at once; when the parent will not run again, the child
 * is stopped and held degraded. Neither counts against the child, and the
 * change travels down the tree one level per end: a child's own end tells its
 * children. The link is for a unit that cannot rebind to a restarted peer; one
 * that can needs none.
 *
 * The boot chain -- fs-manager, fs-tmpfs, fs-init, device-manager -- is the
 * supervisor's own: it records them as critical units before it takes any
 * submission and spawns them from their boot modules (SPAWN_WATCH_FLAG_MODULE),
 * since the filesystem cannot be read before they run.
 *
 * Submitting, killing, retracting, stopping, starting and declaring the boot
 * set require the sender to hold svc.control; a submission that carries grants also requires
 * spawn.grant (sv_authorize). Listing is open.
 *
 * A unit whose READY names its event-loop endpoint (PROC_READY_FLAG_LIVENESS)
 * is probed with WASMOS_IPC_HEALTH_REQ every period (probe=<s>, default 10 s);
 * its loop answers by itself. Three unanswered probes in a row and the
 * supervisor kills it, and its restart policy applies as to any failure.
 *
 * SUPERVISOR_IPC_BOOT_SUBMITTED_REQ, sent by sysinit when sysinit.rc has run,
 * makes the units then held the boot set; the boot milestone is one line,
 * "[supervisor] boot complete ..." once every required one of them is up, or
 * "[supervisor] boot failed: ..." naming the one that will not come up.
 *
 * A critical unit's end takes the system down: a line naming it, a dump of the
 * unit table to the kernel log, then the orderly shutdown sequence and a halt,
 * or a reboot when kenv supervisor.on_critical=reboot. The supervisor is itself
 * critical: kernel init marks it so, and its own end is a kernel panic.
 *
 * kenv keys, read when they are needed:
 *   supervisor.timescale=N    multiply every policy number by N (1-100)
 *   supervisor.on_critical=   halt (default) | reboot
 *   supervisor.fault=trap     trap on the first submission, read at start: the
 *                             supervisor's death on demand, for testing it
 *
 * Everything runs on one event loop on the service endpoint, which is also the
 * spawn's notify endpoint, so the spawn reply precedes every event of the child
 * it names. Nothing here blocks: requests to the process manager are intents
 * answered on the loop, and deadlines are the loop's poll timeout.
 *
 * The unit table is also /sys/units (supervisor_sysfs.h): a unit's directory is
 * registered when it is admitted and unregistered when it is released. Its
 * renders arrive on an owner endpoint of their own, which joins the loop's
 * select set, so the loop's park wakes for them and they are served after
 * each poll (docs/architecture/40-sysfs.md, "Never Blocking"). */
#include <stddef.h>
#include <stdint.h>
#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"
#include "supervisor_unit.h"
#include "supervisor_sysfs.h"

#define SV_LOOP_REQ_BASE 0x5100
#define SV_TIMESCALE_KEY "supervisor.timescale"
#define SV_TIMESCALE_MAX 100u
#define SV_ON_CRITICAL_KEY "supervisor.on_critical"
#define SV_FAULT_KEY "supervisor.fault"

_Static_assert(1000u % WASMOS_SCHED_TICK_HZ == 0u, "a tick must be a whole number of ms");

/* The watched-spawn request in the supervisor's own transfer buffer: the
 * descriptor, then the path and the args at the offsets it names. */
#define SV_SPAWN_PATH_OFF ((uint32_t)sizeof(wasmos_spawn_watch_desc_t))
#define SV_SPAWN_ARGS_OFF (SV_SPAWN_PATH_OFF + SV_PATH_MAX)
#define SV_SPAWN_CAPS_OFF (SV_SPAWN_ARGS_OFF + SV_ARGS_MAX)
#define SV_SPAWN_REGION (SV_SPAWN_CAPS_OFF + SUPERVISOR_CAPS_MAX)

/* Default policy numbers, multiplied by the kenv timescale. */
static const sv_timing_t k_base_timing = {
    .ready_timeout_ms = 10000,
    .stable_ms = 10000,
    .backoff_min_ms = 250,
    .backoff_max_ms = 30000,
    .intensity_max = 5,
    .intensity_window_ms = 60000,
    .probe_interval_ms = 10000,
    .probe_misses_max = 3,
    .scale = 1,
};

/* Liveness probe request ids, apart from the loop's intent ids
 * (SV_LOOP_REQ_BASE up), which a HEALTH_RESP must never match. */
#define SV_PROBE_ID_BASE 0x40000000u

static wasmos_sys_event_loop_t g_loop;
static int32_t g_ep = -1;
static int32_t g_proc_ep = -1;
static int32_t g_register_bid = -1;
static sv_timing_t g_timing;
/* Every unit held, growing with the submissions (supervisor_unit.h). */
static sv_table_t g_units;
/* One watched spawn is in flight at a time, from this buffer; g_spawn_unit is
 * the id of the unit it is for, 0 when none. */
static int32_t g_spawn_bid = -1;
static uint32_t g_spawn_unit;
static int g_fault_trap;
static uint32_t g_probe_next_id = SV_PROBE_ID_BASE;
/* The boot set has been submitted; the milestone has been logged. */
static int g_boot_submitted;
static int g_boot_reported;

static uint32_t sv_now(void) {
    return (uint32_t)wasmos_sched_ticks() * (1000u / WASMOS_SCHED_TICK_HZ);
}

static void sv_log(const char* line) {
    int32_t len = (int32_t)strlen(line);
    if (len > 0) {
        (void)wasmos_console_write(addr_cast(int32_t, line), len);
    }
}

/* Reads kenv `key` into out[0..size), truncated and NUL-terminated by the host
 * call. Returns its length, or 0 when it is absent or empty. */
static int32_t sv_env(const char* key, char* out, int32_t size) {
    int32_t n = wasmos_env_get(key, (int32_t)strlen(key), out, size);
    if (n <= 0) {
        out[0] = '\0';
        return 0;
    }
    return n;
}

/* The kenv timescale stretches every policy number; CI and test configs raise
 * it instead of tuning each timeout. Absent or out of range reads as 1. */
static void sv_load_timing(void) {
    char buf[8];
    uint32_t scale = 1;
    int32_t n = sv_env(SV_TIMESCALE_KEY, buf, (int32_t)sizeof(buf));
    if (n > 0) {
        uint32_t v = 0;
        int32_t i = 0;
        while (i < n && buf[i] >= '0' && buf[i] <= '9') {
            v = v * 10u + (uint32_t)(buf[i] - '0');
            i++;
        }
        if (i == n && v >= 1u && v <= SV_TIMESCALE_MAX) {
            scale = v;
        }
    }
    g_timing = k_base_timing;
    g_timing.ready_timeout_ms *= scale;
    g_timing.stable_ms *= scale;
    g_timing.backoff_min_ms *= scale;
    g_timing.backoff_max_ms *= scale;
    g_timing.intensity_window_ms *= scale;
    g_timing.probe_interval_ms *= scale;
    g_timing.scale = scale;
}

static sv_unit_t* sv_unit_by_pid(uint32_t pid) {
    list_iter_t it;
    if (pid == 0) {
        return 0;
    }
    for (sv_unit_t* u = sv_table_first(&g_units, &it); u; u = sv_table_next(&it)) {
        if (u->pid == pid) {
            return u;
        }
    }
    return 0;
}

/* Logs how a unit ended -- "[supervisor] <unit> <what> (<reason>, status N)"
 * followed by `tail` -- as ONE write: the kernel log interleaves writers at
 * write granularity, so a report written in pieces can come out with another
 * process's line inside it. */
static void sv_log_end(const sv_unit_t* u, const char* what, const char* tail) {
    char line[256];
    (void)snprintf(line,
                   sizeof(line),
                   "[supervisor] %s %s (%s, status %d)%s",
                   u->name,
                   what,
                   sv_reason_name(u->last_reason),
                   (int)u->last_status,
                   tail);
    sv_log(line);
}

/* Consumes a reply that carries nothing the supervisor acts on: the
 * acknowledgement of NOTIFY_READY, and a kill's, since the killed unit's end
 * arrives as PROC_IPC_CHILD_EXITED either way. */
static void sv_on_ignored_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

static int sv_fault_is_trap(void) {
    char fault[8];
    return sv_env(SV_FAULT_KEY, fault, (int32_t)sizeof(fault)) > 0 && strcmp(fault, "trap") == 0;
}

/* sv_units_list's sink for sv_dump_units: one kernel-log line per unit. */
static int32_t sv_dump_record(void* user, uint32_t index,
                              const wasmos_supervisor_unit_record_t* r) {
    char line[160];
    (void)user;
    (void)index;
    (void)snprintf(line,
                   sizeof(line),
                   "[supervisor]   %s %s pid=%u restarts=%u last=%s status=%d\n",
                   r->name,
                   sv_state_name((sv_state_t)r->state),
                   r->pid,
                   r->restart_count,
                   r->last_reason == 0 ? "-" : sv_reason_name(r->last_reason),
                   (int)r->last_status);
    sv_log(line);
    return 0;
}

/* The unit table in submission order, one line per held unit, for the
 * kernel log. */
static void sv_dump_units(void) {
    sv_log("[supervisor] unit table:\n");
    if (sv_units_list(&g_units, &g_timing, sv_dump_record, 0, UINT32_MAX, 0, 0) != 0) {
        sv_log("[supervisor]   (no memory to order the table)\n");
    }
}

/* A critical unit ended: name it, dump the table, then the orderly shutdown
 * sequence and power-off or reboot. Returns only when the system-control
 * capability is refused, and then the system stays up without the unit rather
 * than in a loop. An unknown supervisor.on_critical halts. */
static void sv_critical(const sv_unit_t* u) {
    char mode[16];
    char line[160];
    int reboot =
        sv_env(SV_ON_CRITICAL_KEY, mode, (int32_t)sizeof(mode)) > 0 && strcmp(mode, "reboot") == 0;
    (void)snprintf(line,
                   sizeof(line),
                   "[supervisor] critical unit %s died (%s, status %d); %s\n",
                   u->name,
                   sv_reason_name(u->last_reason),
                   (int)u->last_status,
                   reboot ? "rebooting" : "halting");
    sv_log(line);
    sv_dump_units();
    if (reboot) {
        /* TODO: nothing bounds a reboot loop: a critical unit that dies on
         * every boot reboots forever. A guard needs a boot counter that
         * survives the reboot (on the ESP or a WFS volume). */
        if (wasmos_system_reboot() != 0) {
            sv_log("[supervisor] reboot refused; continuing without the unit\n");
        }
        return;
    }
    if (wasmos_system_halt() != 0) {
        sv_log("[supervisor] halt refused; continuing without the unit\n");
    }
}

/* Asks the PM to kill the unit's instance. The end arrives as
 * PROC_IPC_CHILD_EXITED and is judged there, so the kill's own reply carries
 * nothing. */
static void sv_kill_pid(uint32_t pid) {
    (void)wasmos_sys_intent_send(
        &g_loop, g_proc_ep, g_ep, PROC_IPC_KILL, (int32_t)pid, -1, 0, 0, sv_on_ignored_reply, 0, 0);
}

static void sv_kill(const sv_unit_t* u) {
    sv_kill_pid(u->pid);
}

static int sv_act(sv_unit_t* u, sv_verdict_t verdict);

/* Tells the units bound to `parent` what its verdict means for them, each of
 * whose own verdict tells theirs in turn. */
static void sv_cascade(const sv_unit_t* parent, sv_verdict_t verdict) {
    sv_parent_event_t event;
    list_iter_t it;
    if (!sv_verdict_parent_event(verdict, &event)) {
        return;
    }
    for (sv_unit_t* c = sv_table_first(&g_units, &it); c; c = sv_table_next(&it)) {
        if (c != parent && strcmp(c->parent, parent->name) == 0) {
            (void)sv_act(c, sv_unit_parent_event(c, &g_timing, event, sv_now()));
        }
    }
}

/* Logs a verdict and carries out the parts that are not the next spawn, then
 * tells the unit's children. A retracted unit is released last, after the log
 * line that names it; that is safe inside the walks this runs in (idtable
 * guarantees it). Returns 1 when `u` was released, so the caller does not
 * touch it again, and 0 otherwise. */
static int sv_act(sv_unit_t* u, sv_verdict_t verdict) {
    char line[160];
    switch (verdict) {
    case SV_VERDICT_CASCADE:
        if (u->stop == SV_STOP_RETRACT) {
            (void)snprintf(
                line, sizeof(line), "[supervisor] %s retracted; killing pid %u\n", u->name, u->pid);
        } else if (u->stop == SV_STOP_STOP) {
            (void)snprintf(line,
                           sizeof(line),
                           "[supervisor] %s stop requested; killing pid %u\n",
                           u->name,
                           u->pid);
        } else {
            (void)snprintf(line,
                           sizeof(line),
                           "[supervisor] %s stopping: its parent %s %s; killing pid %u\n",
                           u->name,
                           u->parent,
                           u->stop == SV_STOP_FOLLOW ? "restarts" : "is down",
                           u->pid);
        }
        sv_log(line);
        sv_kill(u);
        break;
    case SV_VERDICT_FOLLOW:
        (void)snprintf(line, sizeof(line), "; restart %u now\n", u->restart_count);
        sv_log_end(u, "ended for its parent", line);
        break;
    case SV_VERDICT_DEGRADED:
        (void)snprintf(line,
                       sizeof(line),
                       "[supervisor] %s degraded: its parent %s is down\n",
                       u->name,
                       u->parent);
        sv_log(line);
        break;
    case SV_VERDICT_START:
        (void)snprintf(line, sizeof(line), "[supervisor] %s starting\n", u->name);
        sv_log(line);
        break;
    case SV_VERDICT_RETRACTED:
        (void)snprintf(line, sizeof(line), "[supervisor] %s retracted\n", u->name);
        sv_log(line);
        sv_sysfs_retire(u);
        sv_units_release(&g_units, u);
        return 1;
    case SV_VERDICT_RESTART:
        (void)snprintf(line,
                       sizeof(line),
                       "; restart %u in %u ms\n",
                       u->restart_count,
                       u->deadline - sv_now());
        sv_log_end(u, "ended", line);
        break;
    case SV_VERDICT_STOPPED:
        sv_log_end(u, "stopped", "\n");
        break;
    case SV_VERDICT_FAILED:
        (void)snprintf(line, sizeof(line), " after %u restarts; giving up\n", u->restart_count);
        sv_log_end(u, "failed", line);
        break;
    case SV_VERDICT_CRITICAL:
        sv_critical(u);
        break;
    case SV_VERDICT_KILL:
    case SV_VERDICT_HUNG:
        if (verdict == SV_VERDICT_KILL) {
            (void)snprintf(line,
                           sizeof(line),
                           "[supervisor] %s not ready after %u ms; killing pid %u\n",
                           u->name,
                           g_timing.ready_timeout_ms,
                           u->pid);
        } else {
            (void)snprintf(line,
                           sizeof(line),
                           "[supervisor] %s missed %u liveness probes; killing pid %u\n",
                           u->name,
                           u->probe_misses,
                           u->pid);
        }
        sv_log(line);
        sv_kill(u);
        break;
    default:
        break;
    }
    sv_cascade(u, verdict);
    return 0;
}

/* ----------------------------------------------------------------- spawn */

static void sv_spawn_next(void);

/* Logs why the unit's spawn was refused: the cause chain the process manager
 * wrote into the descriptor (wasmos_spawn_watch_desc_t.error_chain), or `code`
 * alone when it wrote none. Each frame is its domain's name and local code
 * ("proc_spawn#8 <- process#1"): a per-code name or description table would
 * take the heap the unit table grows into (heap_pages in linker.metadata). */
static void sv_log_spawn_cause(const sv_unit_t* u, int32_t code) {
    wasmos_error_t err;
    char chain[256];
    char line[320];
    wasmos_error_init(&err);
    if (wasmos_xfer_buffer_read(g_spawn_bid,
                                &err.flags,
                                (int32_t)sizeof(err.flags),
                                (int32_t)offsetof(wasmos_spawn_watch_desc_t, error_flags)) != 0 ||
        wasmos_xfer_buffer_read(g_spawn_bid,
                                err.chain,
                                (int32_t)sizeof(err.chain),
                                (int32_t)offsetof(wasmos_spawn_watch_desc_t, error_chain)) != 0 ||
        err.chain[0].domain == 0) {
        wasmos_error_set(&err, WASMOS_ERR_DOMAIN_OF(code), WASMOS_ERR_CODE_OF(code), 0u);
    }
    size_t w = 0;
    chain[0] = '\0';
    for (int i = 0; i < WASMOS_ERR_CHAIN_DEPTH && err.chain[i].domain != 0 && w < sizeof(chain);
         ++i) {
        int n = snprintf(chain + w,
                         sizeof(chain) - w,
                         "%s%s#%u",
                         i > 0 ? " <- " : "",
                         wasmos_error_domain_name((wasmos_error_domain_t)err.chain[i].domain),
                         (unsigned)err.chain[i].code);
        if (n < 0) {
            break;
        }
        w += (size_t)n;
    }
    (void)snprintf(line, sizeof(line), "[supervisor] %s spawn refused: %s\n", u->name, chain);
    sv_log(line);
}

/* `user` is the unit's id. A unit is not released while its spawn is in
 * flight (sv_unit_retract defers to the reply), so the id finds it. Should it
 * not, a child the reply reports would run with no unit to watch, probe or
 * stop it, so it is killed. */
static void sv_on_spawn_reply(void* user, const wasmos_ipc_message_t* msg) {
    sv_unit_t* u = sv_units_by_id(&g_units, (uint32_t)(uintptr_t)user);
    int spawned = msg->type == PROC_IPC_RESP && msg->arg0 > 0;
    g_spawn_unit = 0;
    if (!u) {
        if (spawned) {
            char line[96];
            (void)snprintf(line,
                           sizeof(line),
                           "[supervisor] pid %d spawned for a unit no longer held; killing it\n",
                           (int)msg->arg0);
            sv_log(line);
            sv_kill_pid((uint32_t)msg->arg0);
        }
        sv_spawn_next();
        return;
    }
    if (spawned) {
        (void)sv_act(u, sv_unit_spawned(u, &g_timing, (uint32_t)msg->arg0, sv_now()));
    } else {
        int32_t code = msg->type == PROC_IPC_ERROR ? msg->arg1 : WASMOS_ERR_PROC_SPAWN_SPAWN_FAILED;
        sv_log_spawn_cause(u, code);
        (void)sv_act(u, sv_unit_spawn_failed(u, &g_timing, code, sv_now()));
    }
    sv_spawn_next();
}

/* Writes the unit's watched-spawn request into the spawn buffer and sends it.
 * Returns 0, or -1 with nothing in flight. */
static int sv_spawn_send(sv_unit_t* u) {
    wasmos_spawn_watch_desc_t desc;
    const char* module = sv_unit_module(u);
    const char* path = module ? module : u->path;
    uint32_t path_len = (uint32_t)strlen(path);
    uint32_t args_len = u->args_len;

    memset(&desc, 0, sizeof(desc));
    desc.version = SPAWN_WATCH_DESC_VERSION;
    desc.flags = module ? SPAWN_WATCH_FLAG_MODULE : 0u;
    desc.notify_endpoint = (uint32_t)g_ep;
    desc.tty = u->tty;
    desc.path_off = SV_SPAWN_PATH_OFF;
    desc.path_len = path_len;
    desc.args_off = SV_SPAWN_ARGS_OFF;
    desc.args_len = args_len;
    desc.caps_off = SV_SPAWN_CAPS_OFF;
    desc.caps_len = u->caps_len;
    if (wasmos_xfer_buffer_write(g_spawn_bid, &desc, (int32_t)sizeof(desc), 0) != 0 ||
        wasmos_xfer_buffer_write(
            g_spawn_bid, path, (int32_t)path_len, (int32_t)SV_SPAWN_PATH_OFF) != 0 ||
        (args_len > 0 &&
         wasmos_xfer_buffer_write(
             g_spawn_bid, u->args, (int32_t)args_len, (int32_t)SV_SPAWN_ARGS_OFF) != 0) ||
        (u->caps_len > 0 &&
         wasmos_xfer_buffer_write(
             g_spawn_bid, u->caps, (int32_t)u->caps_len, (int32_t)SV_SPAWN_CAPS_OFF) != 0)) {
        return -1;
    }
    if (wasmos_sys_intent_send(&g_loop,
                               g_proc_ep,
                               g_ep,
                               PROC_IPC_SPAWN_WATCHED,
                               g_spawn_bid,
                               0,
                               (int32_t)SV_SPAWN_REGION,
                               0,
                               sv_on_spawn_reply,
                               (void*)(uintptr_t)u->header.id,
                               0) != 0) {
        return -1;
    }
    sv_unit_spawn_sent(u);
    g_spawn_unit = u->header.id;
    return 0;
}

/* Sends the next due spawn, the earliest submitted, unless one is in flight.
 * A unit whose request cannot be sent is deferred (sv_unit_spawn_unsent) and
 * the next due unit is tried, so one unit's failing request holds up no other
 * and its passed deadline does not spin the loop. */
static void sv_spawn_next(void) {
    sv_unit_t* u;
    char line[128];
    if (g_spawn_unit != 0) {
        return;
    }
    while ((u = sv_units_next_spawn(&g_units, &g_timing, sv_now())) != 0) {
        if (sv_spawn_send(u) == 0) {
            return;
        }
        sv_unit_spawn_unsent(u, &g_timing, sv_now());
        (void)snprintf(line,
                       sizeof(line),
                       "[supervisor] %s: spawn request not sent; retry in %u ms\n",
                       u->name,
                       g_timing.backoff_min_ms);
        sv_log(line);
    }
}

/* -------------------------------------------------------------- liveness */

/* Sends the unit's next probe. A send that fails is recorded as sent, so it
 * counts as a miss like a probe that went unanswered. */
static void sv_probe_send(sv_unit_t* u) {
    uint32_t id = g_probe_next_id++;
    if (g_probe_next_id < SV_PROBE_ID_BASE) {
        g_probe_next_id = SV_PROBE_ID_BASE;
    }
    (void)wasmos_ipc_send(
        (int32_t)u->probe_ep, g_ep, WASMOS_IPC_HEALTH_REQ, (int32_t)id, 0, 0, 0, 0);
    sv_unit_probe_sent(u, &g_timing, id, sv_now());
}

static void sv_on_health_resp(void* user, const wasmos_ipc_message_t* msg) {
    list_iter_t it;
    (void)user;
    for (sv_unit_t* u = sv_table_first(&g_units, &it); u; u = sv_table_next(&it)) {
        if (u->probe_ep == (uint32_t)msg->source &&
            sv_unit_probe_answered(u, &g_timing, (uint32_t)msg->request_id, sv_now())) {
            return;
        }
    }
}

/* -------------------------------------------------------------- deadlines */

/* Runs every unit's due deadline, then starts the next spawn and bounds the
 * loop's park by the earliest deadline left. A due spawn waiting behind the
 * one in flight is not a deadline: the reply wakes the loop for it. */
static void sv_tick(void) {
    uint32_t now = sv_now();
    uint32_t next = 0;
    int have_next = 0;
    list_iter_t it;

    for (sv_unit_t* u = sv_table_first(&g_units, &it); u; u = sv_table_next(&it)) {
        sv_verdict_t probe;
        if (u->state == SV_UNIT_SPAWN_DUE) {
            continue;
        }
        if (sv_act(u, sv_unit_tick(u, &g_timing, now))) {
            continue;
        }
        probe = sv_unit_probe_tick(u, &g_timing, now);
        if (probe == SV_VERDICT_PROBE) {
            sv_probe_send(u);
        } else {
            (void)sv_act(u, probe);
        }
    }
    sv_spawn_next();

    now = sv_now();
    for (sv_unit_t* u = sv_table_first(&g_units, &it); u; u = sv_table_next(&it)) {
        uint32_t d = 0;
        if (!sv_unit_deadline(u, &d)) {
            continue;
        }
        if (u->state == SV_UNIT_SPAWN_DUE && g_spawn_unit != 0) {
            continue;
        }
        if (!have_next || (int32_t)(d - next) < 0) {
            next = d;
            have_next = 1;
        }
    }
    if (!have_next) {
        g_loop.poll_timeout_ms = 0;
    } else if ((int32_t)(next - now) <= 0) {
        g_loop.poll_timeout_ms = 1;
    } else {
        g_loop.poll_timeout_ms = (int32_t)(next - now);
    }
}

/* ------------------------------------------------------------- milestone */

/* Logs the boot milestone the first time it is decided. */
static void sv_boot_report(void) {
    char line[160];
    uint32_t count = 0;
    const sv_unit_t* failed = 0;
    sv_boot_t boot;
    if (!g_boot_submitted || g_boot_reported) {
        return;
    }
    boot = sv_boot_check(&g_units, &count, &failed);
    if (boot == SV_BOOT_PENDING) {
        return;
    }
    g_boot_reported = 1;
    if (boot == SV_BOOT_COMPLETE) {
        (void)snprintf(line,
                       sizeof(line),
                       "[supervisor] boot complete at %u ms: %u required units up\n",
                       sv_now(),
                       count);
    } else {
        const sv_unit_t* u = failed;
        (void)snprintf(line,
                       sizeof(line),
                       "[supervisor] boot failed: required unit %s %s (%s, status %d)\n",
                       u->name,
                       sv_state_name(u->state),
                       sv_reason_name(u->last_reason),
                       (int)u->last_status);
    }
    sv_log(line);
}

/* ---------------------------------------------------------------- events */

static void sv_on_child_ready(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    sv_unit_t* u = sv_unit_by_pid((uint32_t)msg->arg0);
    if (u) {
        sv_unit_ready(u, &g_timing, (uint32_t)msg->arg1, sv_now());
    }
}

static void sv_on_child_exited(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    sv_unit_t* u = sv_unit_by_pid((uint32_t)msg->arg0);
    if (u) {
        (void)sv_act(u, sv_unit_exited(u, &g_timing, msg->arg1, (uint32_t)msg->arg2, sv_now()));
    }
}

/* arg1 rides along on a SUPERVISOR_IPC_RESP only. */
static void sv_reply_arg(const wasmos_ipc_message_t* msg, int32_t code, int32_t arg1) {
    (void)wasmos_ipc_send(msg->source,
                          g_ep,
                          code == 0 ? SUPERVISOR_IPC_RESP : SUPERVISOR_IPC_ERROR,
                          msg->request_id,
                          code,
                          code == 0 ? arg1 : 0,
                          0,
                          0);
}

static void sv_reply(const wasmos_ipc_message_t* msg, int32_t code) {
    sv_reply_arg(msg, code, 0);
}

/* What the sender of `msg` holds (SV_SENDER_*). The kernel refuses a message
 * whose source endpoint the sender does not own, so the source's owner is the
 * sender; a sender that has since exited holds nothing. */
static uint32_t sv_sender(const wasmos_ipc_message_t* msg) {
    uint32_t sender = 0;
    if (wasmos_ipc_endpoint_has_cap(msg->source, WASMOS_CAP_SVC_CONTROL) == 1) {
        sender |= SV_SENDER_CONTROL;
    }
    if (wasmos_ipc_endpoint_has_cap(msg->source, WASMOS_CAP_SPAWN_GRANT) == 1) {
        sender |= SV_SENDER_GRANT;
    }
    return sender;
}

/* SUPERVISOR_IPC_SUBMIT_REQ: arg0=buffer_id arg1=offset arg2=size of a
 * wasmos_supervisor_submit_desc_t the submitter lent READ. The descriptor is
 * copied once; the unit is recorded and answered before it is spawned. */
static void sv_on_submit(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_supervisor_submit_desc_t desc;
    sv_unit_t unit;
    sv_unit_t* held = 0;
    uint32_t sender = sv_sender(msg);
    int32_t rc;
    (void)user;

    if (g_fault_trap) {
        sv_log("[supervisor] supervisor.fault=trap: trapping\n");
        __builtin_trap();
    }
    rc = sv_authorize(SUPERVISOR_IPC_SUBMIT_REQ, sender, 0);
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    if (msg->arg2 < (int32_t)sizeof(desc) || msg->arg1 < 0 ||
        wasmos_xfer_buffer_read(msg->arg0, &desc, (int32_t)sizeof(desc), msg->arg1) != 0 ||
        desc.version != SUPERVISOR_SUBMIT_DESC_VERSION || desc.spec_len > SUPERVISOR_SPEC_MAX ||
        desc.spec[desc.spec_len] != '\0') {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_BAD_DESC);
        return;
    }
    rc = sv_authorize(SUPERVISOR_IPC_SUBMIT_REQ, sender, desc.caps_len);
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    sv_load_timing();
    rc = sv_spec_parse(desc.spec, &g_timing, sv_now(), &unit);
    if (rc == 0) {
        rc = sv_unit_set_caps(&unit, desc.caps, desc.caps_len);
    }
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    rc = sv_units_admit(&g_units, &unit, &held);
    if (rc == 0) {
        sv_sysfs_publish(held);
    }
    if (rc == 0 && held->state == SV_UNIT_DEGRADED) {
        (void)sv_act(held, SV_VERDICT_DEGRADED);
    }
    sv_reply(msg, rc);
}

/* SUPERVISOR_IPC_BOOT_SUBMITTED_REQ: the units held now are the boot set. */
static void sv_on_boot_submitted(void* user, const wasmos_ipc_message_t* msg) {
    int32_t rc = sv_authorize(SUPERVISOR_IPC_BOOT_SUBMITTED_REQ, sv_sender(msg), 0);
    (void)user;
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    if (!g_boot_submitted) {
        list_iter_t it;
        g_boot_submitted = 1;
        for (sv_unit_t* u = sv_table_first(&g_units, &it); u; u = sv_table_next(&it)) {
            u->boot = 1;
        }
    }
    sv_reply(msg, 0);
}

/* Reads the wasmos_supervisor_unit_desc_t a request about one unit lent READ
 * (arg0=buffer_id arg1=offset arg2=size). Returns 0, or
 * WASMOS_ERR_SUPERVISOR_BAD_DESC, also for a descriptor carrying a flag. */
static int32_t sv_read_unit_desc(const wasmos_ipc_message_t* msg,
                                 wasmos_supervisor_unit_desc_t* desc) {
    if (msg->arg2 < (int32_t)sizeof(*desc) || msg->arg1 < 0 ||
        wasmos_xfer_buffer_read(msg->arg0, desc, (int32_t)sizeof(*desc), msg->arg1) != 0 ||
        desc->version != SUPERVISOR_UNIT_DESC_VERSION ||
        desc->name_len > SUPERVISOR_UNIT_NAME_MAX || desc->name[desc->name_len] != '\0') {
        return WASMOS_ERR_SUPERVISOR_BAD_DESC;
    }
    /* TODO(#718): SUPERVISOR_UNIT_FLAG_DEVICE_GONE on a retraction is refused
     * here, so a device's removal cannot yet record PROC_EXIT_REASON_DEVICE_GONE
     * for its unit nor wait for the instance to end
     * (docs/architecture/43-device-lifecycle.md). */
    if (desc->flags != 0u) {
        return WASMOS_ERR_SUPERVISOR_BAD_DESC;
    }
    return 0;
}

/* SUPERVISOR_IPC_KILL_REQ: arg0=buffer_id arg1=offset arg2=size of a
 * wasmos_supervisor_unit_desc_t the caller lent READ. Answered once the kill is
 * sent, with the pid in arg1; the end is judged when it arrives. */
static void sv_on_kill(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_supervisor_unit_desc_t desc;
    char line[160];
    sv_unit_t* u;
    int32_t auth = sv_authorize(SUPERVISOR_IPC_KILL_REQ, sv_sender(msg), 0);
    (void)user;

    if (auth != 0) {
        sv_reply(msg, auth);
        return;
    }
    auth = sv_read_unit_desc(msg, &desc);
    if (auth != 0) {
        sv_reply(msg, auth);
        return;
    }
    u = sv_units_find(&g_units, desc.name);
    if (!u) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_NO_UNIT);
        return;
    }
    auth = sv_unit_kill(u);
    if (auth != 0) {
        sv_reply(msg, auth);
        return;
    }
    (void)snprintf(
        line, sizeof(line), "[supervisor] %s kill requested; killing pid %u\n", u->name, u->pid);
    sv_log(line);
    sv_kill(u);
    sv_reply_arg(msg, 0, (int32_t)u->pid);
}

/* Retracts `u` after the units bound to it, deepest first, so no child
 * outlives its parent's slot. Parent links form a forest, and `depth` stops
 * at the number of units held regardless. */
static void sv_retract_tree(sv_unit_t* u, uint32_t depth, uint32_t held) {
    sv_verdict_t verdict = SV_VERDICT_NONE;
    list_iter_t it;
    for (sv_unit_t* c = sv_table_first(&g_units, &it); depth < held && c; c = sv_table_next(&it)) {
        if (c != u && strcmp(c->parent, u->name) == 0) {
            sv_retract_tree(c, depth + 1u, held);
        }
    }
    if (sv_unit_retract(u, &verdict) == 0) {
        (void)sv_act(u, verdict);
    }
}

/* SUPERVISOR_IPC_RETRACT_REQ: arg0=buffer_id arg1=offset arg2=size of a
 * wasmos_supervisor_unit_desc_t the caller lent READ. The whole tree is
 * refused when any unit of it is critical; otherwise every unit of it is
 * retracted and the request is answered once the kills are sent, with the
 * named unit's pid in arg1 (0 when it had no instance). */
static void sv_on_retract(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_supervisor_unit_desc_t desc;
    int32_t rc = sv_authorize(SUPERVISOR_IPC_RETRACT_REQ, sv_sender(msg), 0);
    sv_unit_t* u;
    uint32_t pid;
    (void)user;

    if (rc == 0) {
        rc = sv_read_unit_desc(msg, &desc);
    }
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    u = sv_units_find(&g_units, desc.name);
    if (!u) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_NO_UNIT);
        return;
    }
    if (sv_units_subtree_critical(&g_units, u)) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_CRITICAL);
        return;
    }
    pid = u->pid;
    sv_retract_tree(u, 0, sv_units_held(&g_units));
    sv_reply_arg(msg, 0, (int32_t)pid);
}

/* SUPERVISOR_IPC_STOP_REQ: arg0=buffer_id arg1=offset arg2=size of a
 * wasmos_supervisor_unit_desc_t the caller lent READ. A unit with a critical
 * descendant is refused: stopping it degrades them. Answered once the kill is
 * sent, with the pid in arg1 (0 when the unit had no running instance). */
static void sv_on_stop(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_supervisor_unit_desc_t desc;
    sv_verdict_t verdict = SV_VERDICT_NONE;
    int32_t rc = sv_authorize(SUPERVISOR_IPC_STOP_REQ, sv_sender(msg), 0);
    sv_unit_t* u;
    uint32_t pid;
    (void)user;

    if (rc == 0) {
        rc = sv_read_unit_desc(msg, &desc);
    }
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    u = sv_units_find(&g_units, desc.name);
    if (!u) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_NO_UNIT);
        return;
    }
    if (sv_units_subtree_critical(&g_units, u)) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_CRITICAL);
        return;
    }
    rc = sv_unit_stop(u, &verdict);
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    pid = verdict == SV_VERDICT_CASCADE ? u->pid : 0u;
    (void)sv_act(u, verdict);
    sv_reply_arg(msg, 0, (int32_t)pid);
}

/* SUPERVISOR_IPC_START_REQ: arg0=buffer_id arg1=offset arg2=size of a
 * wasmos_supervisor_unit_desc_t the caller lent READ. Answered once the unit
 * and its degraded children are due; the next tick spawns them. */
static void sv_on_start(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_supervisor_unit_desc_t desc;
    int32_t rc = sv_authorize(SUPERVISOR_IPC_START_REQ, sv_sender(msg), 0);
    sv_unit_t* parent = 0;
    sv_unit_t* u;
    (void)user;

    if (rc == 0) {
        rc = sv_read_unit_desc(msg, &desc);
    }
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    u = sv_units_find(&g_units, desc.name);
    if (!u) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_NO_UNIT);
        return;
    }
    if (u->parent[0] != '\0') {
        parent = sv_units_find(&g_units, u->parent);
    }
    rc = sv_unit_start(u, parent, &g_timing, sv_now());
    if (rc != 0) {
        sv_reply(msg, rc);
        return;
    }
    (void)sv_act(u, SV_VERDICT_START);
    sv_reply(msg, 0);
}

/* Where a listing's records go: the region of the request's buffer after its
 * descriptor. */
typedef struct {
    int32_t buffer_id;
    int32_t offset;
} sv_list_out_t;

static int32_t sv_list_write(void* user, uint32_t index,
                             const wasmos_supervisor_unit_record_t* record) {
    const sv_list_out_t* out = (const sv_list_out_t*)user;
    int32_t at = out->offset + (int32_t)(index * sizeof(*record));
    if (wasmos_xfer_buffer_write(out->buffer_id, record, (int32_t)sizeof(*record), at) != 0) {
        return WASMOS_ERR_SUPERVISOR_BAD_DESC;
    }
    return 0;
}

/* SUPERVISOR_IPC_LIST_REQ: arg0=buffer_id arg1=offset arg2=size of a
 * wasmos_supervisor_list_desc_t and the room for its records, lent READ|WRITE.
 * A capacity the region cannot hold is a bad descriptor. Records are written
 * straight into the region, in submission order; a short capacity is answered
 * with count < total, and the caller asks again with room for total. */
static void sv_on_list(void* user, const wasmos_ipc_message_t* msg) {
    wasmos_supervisor_list_desc_t desc;
    sv_list_out_t out;
    uint32_t room;
    uint32_t total = 0;
    uint32_t count = 0;
    int32_t rc;
    (void)user;

    if (msg->arg2 < (int32_t)sizeof(desc) || msg->arg1 < 0 ||
        wasmos_xfer_buffer_read(msg->arg0, &desc, (int32_t)sizeof(desc), msg->arg1) != 0 ||
        desc.version != SUPERVISOR_LIST_DESC_VERSION) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_BAD_DESC);
        return;
    }
    room = ((uint32_t)msg->arg2 - (uint32_t)sizeof(desc)) /
           (uint32_t)sizeof(wasmos_supervisor_unit_record_t);
    if (desc.capacity > room) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_BAD_DESC);
        return;
    }
    out.buffer_id = msg->arg0;
    out.offset = msg->arg1 + (int32_t)sizeof(desc);
    rc = sv_units_list(&g_units, &g_timing, sv_list_write, &out, desc.capacity, &count, &total);
    desc.total = total;
    desc.count = count;
    if (rc != 0 ||
        wasmos_xfer_buffer_write(msg->arg0, &desc, (int32_t)sizeof(desc), msg->arg1) != 0) {
        sv_reply(msg, WASMOS_ERR_SUPERVISOR_BAD_DESC);
        return;
    }
    sv_reply(msg, 0);
}

/* Messages no intent or handler claims are dropped, never answered: an error
 * reply to an unsolicited message can ping-pong with a peer that does the
 * same. */
static void sv_on_unclaimed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

static void sv_on_registered(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_register_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_register_bid);
        g_register_bid = -1;
    }
    if (msg->type != SVC_IPC_REGISTER_RESP) {
        sv_log("[supervisor] registering \"supervisor\" failed\n");
    }
}

static int sv_register(void) {
    svc_register_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)g_ep;
    memcpy(desc.name, "supervisor", sizeof("supervisor"));
    g_register_bid = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (g_register_bid < 0) {
        g_register_bid = -1;
        return -1;
    }
    if (wasmos_sys_intent_send(&g_loop,
                               g_proc_ep,
                               g_ep,
                               SVC_IPC_REGISTER_DESC_REQ,
                               0,
                               (int32_t)sizeof(desc),
                               g_register_bid,
                               0,
                               sv_on_registered,
                               0,
                               0) != 0) {
        (void)wasmos_xfer_buffer_release(g_register_bid);
        g_register_bid = -1;
        return -1;
    }
    return 0;
}

/* A supervisor that cannot set itself up exits: it is a critical process, so
 * the kernel panics naming it rather than running on with nothing supervised. */
/* The boot chain, started from boot modules in this order: fs-tmpfs serves
 * "/", the directory every mount point is made in, so it starts before fs-init
 * and device-manager mount anything onto it. Start order is not a correctness
 * property of the others (docs/architecture/03, invariant 5). Each is critical:
 * nothing stands in for the filesystem or for device-manager, so the death of
 * one ends the system with a line naming it. */
static const char* const k_boot_units[] = {
    "fs-manager module:fs-manager class=critical",
    "fs-tmpfs module:fs-tmpfs class=critical",
    "fs-init module:fs-init class=critical",
    "device-manager module:device-manager class=critical",
};

static void sv_fatal(const char* msg) {
    sv_log(msg);
    (void)wasmos_proc_exit(1);
    __builtin_trap();
}

/* Records the boot chain as the first units, due at once, submitted by the
 * supervisor's own endpoint. */
static void sv_seed_boot_units(void) {
    if (sv_table_init(&g_units) != 0) {
        sv_fatal("[supervisor] cannot create the unit table\n");
    }
    for (uint32_t i = 0; i < sizeof(k_boot_units) / sizeof(k_boot_units[0]); ++i) {
        sv_unit_t unit;
        sv_unit_t* held = 0;
        if (sv_spec_parse(k_boot_units[i], &g_timing, sv_now(), &unit) != 0 ||
            sv_units_admit(&g_units, &unit, &held) != 0) {
            sv_fatal("[supervisor] cannot record a boot-chain unit\n");
        }
    }
}

WASMOS_WASM_EXPORT int32_t initialize(void) {
    g_proc_ep = wasmos_startup_proc_endpoint();
    if (g_proc_ep < 0) {
        sv_fatal("[supervisor] invalid init args\n");
    }
    g_ep = wasmos_ipc_create_endpoint();
    if (g_ep < 0) {
        sv_fatal("[supervisor] cannot create the service endpoint\n");
    }
    /* The spawn descriptor's buffer is lent to the PM once, READ|WRITE, for
     * every PROC_IPC_SPAWN_WATCHED this supervisor sends: the PM writes the
     * reply fields and a refusal's cause chain back into it (doc 12, the client
     * owns the buffer). */
    g_spawn_bid = wasmos_xfer_buffer_acquire((int32_t)SV_SPAWN_REGION);
    if (g_spawn_bid < 0) {
        sv_fatal("[supervisor] cannot acquire the spawn buffer\n");
    }
    if (wasmos_xfer_buffer_borrow(
            g_proc_ep, g_spawn_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0) {
        sv_fatal("[supervisor] cannot lend the spawn buffer to the process manager\n");
    }
    sv_load_timing();
    g_fault_trap = sv_fault_is_trap();
    sv_seed_boot_units();

    wasmos_sys_event_loop_init(&g_loop, g_ep, SV_LOOP_REQ_BASE);
    (void)wasmos_sys_event_set_default(&g_loop, sv_on_unclaimed, 0);
    if (wasmos_sys_event_register(&g_loop, SUPERVISOR_IPC_SUBMIT_REQ, sv_on_submit, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, SUPERVISOR_IPC_LIST_REQ, sv_on_list, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, SUPERVISOR_IPC_KILL_REQ, sv_on_kill, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, SUPERVISOR_IPC_RETRACT_REQ, sv_on_retract, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, SUPERVISOR_IPC_STOP_REQ, sv_on_stop, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, SUPERVISOR_IPC_START_REQ, sv_on_start, 0) != 0 ||
        wasmos_sys_event_register(
            &g_loop, SUPERVISOR_IPC_BOOT_SUBMITTED_REQ, sv_on_boot_submitted, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, PROC_IPC_CHILD_READY, sv_on_child_ready, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, PROC_IPC_CHILD_EXITED, sv_on_child_exited, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, WASMOS_IPC_HEALTH_RESP, sv_on_health_resp, 0) != 0) {
        sv_fatal("[supervisor] cannot register message handlers\n");
    }
    if (sv_register() != 0) {
        sv_fatal("[supervisor] cannot register \"supervisor\"\n");
    }
    sv_sysfs_init(&g_units, g_proc_ep, g_loop.select_id);
    /* Sent after the registration: the process manager serves one sender in
     * order, so "supervisor" is registered by the time anyone sees it ready. */
    (void)wasmos_sys_intent_send(
        &g_loop, g_proc_ep, g_ep, PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, sv_on_ignored_reply, 0, 0);

    for (;;) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
        sv_sysfs_poll();
        sv_tick();
        sv_boot_report();
    }
}
