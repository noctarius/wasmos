#include "wasmos/args.h"
#include "supervisor_unit.h"

#include <stdio.h>
#include <string.h>

#include "../../../abi/generated/c/wasmos_constants.h"
#include "../../../abi/generated/c/wasmos_status.h"
#include "../../shared/container_alloc.h"

_Static_assert(sizeof(((wasmos_supervisor_unit_record_t*)0)->name) == SV_UNIT_NAME_MAX,
               "a unit name is copied whole into its list record");

static int sv_due(uint32_t deadline, uint32_t now) {
    return (int32_t)(now - deadline) >= 0;
}

static int sv_is_space(char c) {
    return c == ' ' || c == '\t';
}

static const char* sv_skip_space(const char* s) {
    while (sv_is_space(*s)) {
        s++;
    }
    return s;
}

static uint32_t sv_token_len(const char* s) {
    uint32_t n = 0;
    while (s[n] != '\0' && !sv_is_space(s[n])) {
        n++;
    }
    return n;
}

static int sv_token_is(const char* s, uint32_t len, const char* word) {
    uint32_t wlen = (uint32_t)strlen(word);
    return len == wlen && memcmp(s, word, len) == 0;
}

/* Parses an unsigned decimal of 1..3 digits filling exactly `len` bytes. */
static int sv_parse_small(const char* s, uint32_t len, uint32_t* out) {
    uint32_t v = 0;
    if (len == 0 || len > 3) {
        return -1;
    }
    for (uint32_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    *out = v;
    return 0;
}

static int sv_parse_option(sv_unit_t* unit, const char* tok, uint32_t len) {
    const char* eq = 0;
    for (uint32_t i = 0; i < len; ++i) {
        if (tok[i] == '=') {
            eq = &tok[i];
            break;
        }
    }
    if (!eq) {
        return -1;
    }
    uint32_t key_len = (uint32_t)(eq - tok);
    const char* val = eq + 1;
    uint32_t val_len = len - key_len - 1u;

    if (sv_token_is(tok, key_len, "restart")) {
        if (sv_token_is(val, val_len, "never")) {
            unit->restart = SV_RESTART_NEVER;
        } else if (sv_token_is(val, val_len, "on-failure")) {
            unit->restart = SV_RESTART_ON_FAILURE;
        } else if (sv_token_is(val, val_len, "always")) {
            unit->restart = SV_RESTART_ALWAYS;
        } else {
            return -1;
        }
        return 0;
    }
    if (sv_token_is(tok, key_len, "class")) {
        if (sv_token_is(val, val_len, "optional")) {
            unit->cls = SV_CLASS_OPTIONAL;
        } else if (sv_token_is(val, val_len, "required")) {
            unit->cls = SV_CLASS_REQUIRED;
        } else if (sv_token_is(val, val_len, "critical")) {
            unit->cls = SV_CLASS_CRITICAL;
        } else {
            return -1;
        }
        return 0;
    }
    if (sv_token_is(tok, key_len, "tty")) {
        uint32_t slot = 0;
        /* Slot 0 is no controlling slot -- the child's console output goes to
         * the kernel log -- so it is not a pin; the PM hands shells 1 and up.
         * The descriptor carries slot + 1. */
        if (sv_parse_small(val, val_len, &slot) != 0 || slot == 0u || slot > 254u) {
            return -1;
        }
        unit->tty = slot + 1u;
        return 0;
    }
    if (sv_token_is(tok, key_len, "probe")) {
        uint32_t seconds = 0;
        if (sv_parse_small(val, val_len, &seconds) != 0 || seconds == 0u) {
            return -1;
        }
        unit->probe_s = seconds;
        return 0;
    }
    if (sv_token_is(tok, key_len, "parent")) {
        if (val_len == 0 || val_len >= SV_UNIT_NAME_MAX) {
            return -1;
        }
        memcpy(unit->parent, val, val_len);
        unit->parent[val_len] = '\0';
        return 0;
    }
    return -1;
}

int32_t sv_unit_set_caps(sv_unit_t* unit, const uint8_t* caps, uint32_t len) {
    wasmos_spawn_caps_v2_t hdr;
    if (!unit) {
        return WASMOS_ERR_SUPERVISOR_BAD_DESC;
    }
    if (len == 0u) {
        unit->caps_len = 0;
        return 0;
    }
    if (!caps || len < (uint32_t)sizeof(hdr) || len > SUPERVISOR_CAPS_MAX) {
        return WASMOS_ERR_SUPERVISOR_BAD_DESC;
    }
    memcpy(&hdr, caps, sizeof(hdr));
    /* A DMA device restarted under a new driver must not still be mastering
     * into the old one's frames. The kernel stops it at the driver's end only
     * when the descriptor names its PCI function (DEVMGR_CAP_PCI_FUNCTION). */
    if ((hdr.cap_flags & DEVMGR_CAP_DMA) != 0u && (hdr.cap_flags & DEVMGR_CAP_PCI_FUNCTION) == 0u) {
        return WASMOS_ERR_SUPERVISOR_DMA_CAPS;
    }
    memcpy(unit->caps, caps, len);
    unit->caps_len = len;
    return 0;
}

int32_t sv_spec_parse(const char* spec, const sv_timing_t* timing, uint32_t now, sv_unit_t* out) {
    sv_unit_t unit;
    const char* p;
    uint32_t len;

    if (!spec || !timing || !out) {
        return WASMOS_ERR_SUPERVISOR_BAD_SPEC;
    }
    memset(&unit, 0, sizeof(unit));
    unit.restart = SV_RESTART_ON_FAILURE;
    unit.cls = SV_CLASS_OPTIONAL;

    p = sv_skip_space(spec);
    len = sv_token_len(p);
    if (len == 0 || len >= SV_UNIT_NAME_MAX) {
        return WASMOS_ERR_SUPERVISOR_BAD_SPEC;
    }
    memcpy(unit.name, p, len);
    p = sv_skip_space(p + len);

    len = sv_token_len(p);
    if (len == 0 || len >= SV_PATH_MAX ||
        (p[0] != '/' &&
         (len <= SV_MODULE_PREFIX_LEN || memcmp(p, SV_MODULE_PREFIX, SV_MODULE_PREFIX_LEN) != 0))) {
        return WASMOS_ERR_SUPERVISOR_BAD_SPEC;
    }
    memcpy(unit.path, p, len);
    p = sv_skip_space(p + len);

    while (*p != '\0') {
        len = sv_token_len(p);
        if (sv_token_is(p, len, "--")) {
            /* At most what a watched spawn carries (SPAWN_WATCH_ARGS_MAX). */
            int32_t args_len = wasmos_args_from_text(p + len, unit.args, SV_ARGS_MAX - 1u);
            if (args_len < 0) {
                return WASMOS_ERR_SUPERVISOR_BAD_SPEC;
            }
            unit.args_len = (uint32_t)args_len;
            break;
        }
        if (sv_parse_option(&unit, p, len) != 0) {
            return WASMOS_ERR_SUPERVISOR_BAD_SPEC;
        }
        p = sv_skip_space(p + len);
    }
    /* A boot module is spawned from its image, which takes neither arguments
     * nor a tty pin (SPAWN_WATCH_FLAG_MODULE). */
    if (sv_unit_module(&unit) && (unit.args_len != 0u || unit.tty != 0)) {
        return WASMOS_ERR_SUPERVISOR_BAD_SPEC;
    }

    unit.state = SV_UNIT_SPAWN_DUE;
    unit.deadline = now;
    unit.backoff_ms = timing->backoff_min_ms;
    unit.probe_ep = SV_PROBE_NONE;
    *out = unit;
    return 0;
}

static sv_verdict_t sv_unit_decide(sv_unit_t* unit, const sv_timing_t* timing, int failure,
                                   uint32_t now);

/* The instance ended, or its spawn answered, while a stop of the
 * supervisor's own was pending: the end is the stop's, not the instance's, and
 * nothing is counted against the unit. A critical unit's end is critical
 * whatever caused it. */
static sv_verdict_t sv_unit_settle(sv_unit_t* unit, const sv_timing_t* timing, uint32_t now) {
    sv_stop_t stop = unit->stop;
    unit->stop = SV_STOP_NONE;
    if (unit->cls == SV_CLASS_CRITICAL) {
        return sv_unit_decide(unit, timing, 1, now);
    }
    unit->pid = 0;
    unit->probe_ep = SV_PROBE_NONE;
    unit->probe_pending = 0;
    switch (stop) {
    case SV_STOP_FOLLOW:
        unit->state = SV_UNIT_SPAWN_DUE;
        unit->deadline = now;
        unit->restart_count++;
        return SV_VERDICT_FOLLOW;
    case SV_STOP_DEGRADE:
        unit->state = SV_UNIT_DEGRADED;
        return SV_VERDICT_DEGRADED;
    case SV_STOP_STOP:
        unit->state = SV_UNIT_STOPPED;
        return SV_VERDICT_STOPPED;
    default:
        unit->state = SV_UNIT_FREE;
        return SV_VERDICT_RETRACTED;
    }
}

/* Makes `stop` pending unless a stronger one already is (sv_stop_t order). */
static void sv_unit_pend(sv_unit_t* unit, sv_stop_t stop) {
    if (stop > unit->stop) {
        unit->stop = stop;
    }
}

static int sv_has_instance(const sv_unit_t* unit) {
    return unit->state == SV_UNIT_STARTING || unit->state == SV_UNIT_RUNNING ||
           unit->state == SV_UNIT_STABLE;
}

/* The unit ended (or never started). `failure` says whether the end counts
 * against it; the restart policy and the intensity window decide the rest.
 * Every end that would restart the unit is recorded in the window, clean ends
 * under restart=always included, so a unit that exits at once in a loop gives
 * up like one that crashes. */
static sv_verdict_t sv_unit_decide(sv_unit_t* unit, const sv_timing_t* timing, int failure,
                                   uint32_t now) {
    uint32_t in_window = 0;

    unit->pid = 0;
    unit->probe_ep = SV_PROBE_NONE;
    unit->probe_pending = 0;
    if (unit->cls == SV_CLASS_CRITICAL) {
        unit->state = SV_UNIT_FAILED;
        return SV_VERDICT_CRITICAL;
    }
    if (unit->restart == SV_RESTART_NEVER || (unit->restart == SV_RESTART_ON_FAILURE && !failure)) {
        unit->state = failure ? SV_UNIT_FAILED : SV_UNIT_STOPPED;
        return failure ? SV_VERDICT_FAILED : SV_VERDICT_STOPPED;
    }

    unit->ends_at[unit->ends_head] = now;
    unit->ends_head = (unit->ends_head + 1u) % SV_INTENSITY_SLOTS;
    if (unit->ends_recorded < SV_INTENSITY_SLOTS) {
        unit->ends_recorded++;
    }
    for (uint32_t i = 0; i < unit->ends_recorded; ++i) {
        if (now - unit->ends_at[i] < timing->intensity_window_ms) {
            in_window++;
        }
    }
    if (in_window >= timing->intensity_max) {
        unit->state = SV_UNIT_FAILED;
        return SV_VERDICT_FAILED;
    }

    unit->state = SV_UNIT_SPAWN_DUE;
    unit->deadline = now + unit->backoff_ms;
    unit->backoff_ms = unit->backoff_ms > timing->backoff_max_ms / 2u ? timing->backoff_max_ms
                                                                      : unit->backoff_ms * 2u;
    unit->restart_count++;
    return SV_VERDICT_RESTART;
}

void sv_unit_spawn_sent(sv_unit_t* unit) {
    if (unit && unit->state == SV_UNIT_SPAWN_DUE) {
        unit->state = SV_UNIT_SPAWNING;
    }
}

sv_verdict_t sv_unit_spawned(sv_unit_t* unit, const sv_timing_t* timing, uint32_t pid,
                             uint32_t now) {
    if (!unit || !timing || unit->state != SV_UNIT_SPAWNING) {
        return SV_VERDICT_NONE;
    }
    unit->pid = pid;
    unit->state = SV_UNIT_STARTING;
    unit->deadline = now + timing->ready_timeout_ms;
    unit->probe_ep = SV_PROBE_NONE;
    unit->probe_pending = 0;
    unit->probes_answered = 0;
    unit->probe_misses = 0;
    if (unit->stop != SV_STOP_NONE) {
        unit->state = SV_UNIT_STOPPING;
        return SV_VERDICT_CASCADE;
    }
    return SV_VERDICT_NONE;
}

sv_verdict_t sv_unit_spawn_failed(sv_unit_t* unit, const sv_timing_t* timing, int32_t code,
                                  uint32_t now) {
    if (!unit || !timing || unit->state != SV_UNIT_SPAWNING) {
        return SV_VERDICT_NONE;
    }
    unit->last_status = code;
    unit->last_reason = PROC_EXIT_REASON_START_FAILED;
    if (unit->stop != SV_STOP_NONE) {
        return sv_unit_settle(unit, timing, now);
    }
    return sv_unit_decide(unit, timing, 1, now);
}

void sv_unit_ready(sv_unit_t* unit, const sv_timing_t* timing, uint32_t probe_ep, uint32_t now) {
    if (!unit || !timing || unit->state != SV_UNIT_STARTING) {
        return;
    }
    unit->state = SV_UNIT_RUNNING;
    unit->deadline = now + timing->stable_ms;
    unit->probe_ep = probe_ep;
    unit->probe_due = now;
}

/* Probed and not yet answered once: READY alone does not show the loop runs. */
static int sv_awaits_first_answer(const sv_unit_t* unit) {
    return unit->probe_ep != SV_PROBE_NONE && unit->probes_answered == 0;
}

static int sv_is_probed(const sv_unit_t* unit) {
    return unit->probe_ep != SV_PROBE_NONE &&
           (unit->state == SV_UNIT_RUNNING || unit->state == SV_UNIT_STABLE);
}

uint32_t sv_unit_probe_interval(const sv_unit_t* unit, const sv_timing_t* timing) {
    if (!unit || !timing) {
        return 0;
    }
    return unit->probe_s != 0u ? unit->probe_s * 1000u * timing->scale : timing->probe_interval_ms;
}

sv_verdict_t sv_unit_probe_tick(sv_unit_t* unit, const sv_timing_t* timing, uint32_t now) {
    if (!unit || !timing || !sv_is_probed(unit) || !sv_due(unit->probe_due, now)) {
        return SV_VERDICT_NONE;
    }
    if (unit->probe_pending != 0u) {
        unit->probe_pending = 0;
        unit->probe_misses++;
        if (unit->probe_misses >= timing->probe_misses_max) {
            unit->state = SV_UNIT_STOPPING;
            return SV_VERDICT_HUNG;
        }
    }
    return SV_VERDICT_PROBE;
}

void sv_unit_probe_sent(sv_unit_t* unit, const sv_timing_t* timing, uint32_t request_id,
                        uint32_t now) {
    if (!unit || !timing || !sv_is_probed(unit)) {
        return;
    }
    unit->probe_pending = request_id;
    unit->probe_due = now + sv_unit_probe_interval(unit, timing);
}

int sv_unit_probe_answered(sv_unit_t* unit, const sv_timing_t* timing, uint32_t request_id,
                           uint32_t now) {
    if (!unit || !timing || !sv_is_probed(unit) || request_id == 0u ||
        unit->probe_pending != request_id) {
        return 0;
    }
    unit->probe_pending = 0;
    unit->probe_misses = 0;
    unit->probes_answered++;
    if (unit->state == SV_UNIT_RUNNING && sv_due(unit->deadline, now)) {
        unit->state = SV_UNIT_STABLE;
        unit->backoff_ms = timing->backoff_min_ms;
    }
    return 1;
}

sv_verdict_t sv_unit_exited(sv_unit_t* unit, const sv_timing_t* timing, int32_t status,
                            uint32_t reason, uint32_t now) {
    int failure;
    if (!unit || !timing) {
        return SV_VERDICT_NONE;
    }
    if (unit->state != SV_UNIT_STARTING && unit->state != SV_UNIT_RUNNING &&
        unit->state != SV_UNIT_STABLE && unit->state != SV_UNIT_STOPPING) {
        return SV_VERDICT_NONE;
    }
    unit->last_status = status;
    unit->last_reason = reason;
    if (unit->stop != SV_STOP_NONE) {
        return sv_unit_settle(unit, timing, now);
    }
    /* A unit the supervisor killed failed, whatever its exit says. */
    failure = unit->state == SV_UNIT_STOPPING || sv_exit_is_failure(status, reason);
    return sv_unit_decide(unit, timing, failure, now);
}

int32_t sv_unit_kill(sv_unit_t* unit) {
    if (!unit || !sv_has_instance(unit)) {
        return WASMOS_ERR_SUPERVISOR_NOT_RUNNING;
    }
    unit->state = SV_UNIT_STOPPING;
    return 0;
}

/* Makes a stopped, failed or degraded unit due at `now`, as a fresh
 * submission is. */
static void sv_unit_rearm(sv_unit_t* unit, const sv_timing_t* timing, uint32_t now) {
    unit->state = SV_UNIT_SPAWN_DUE;
    unit->deadline = now;
    unit->stop = SV_STOP_NONE;
    unit->backoff_ms = timing->backoff_min_ms;
    unit->ends_head = 0;
    unit->ends_recorded = 0;
}

static int sv_is_down(const sv_unit_t* unit) {
    return unit->state == SV_UNIT_STOPPED || unit->state == SV_UNIT_FAILED ||
           unit->state == SV_UNIT_DEGRADED;
}

sv_verdict_t sv_unit_parent_event(sv_unit_t* unit, const sv_timing_t* timing,
                                  sv_parent_event_t event, uint32_t now) {
    sv_stop_t stop = event == SV_PARENT_RESTARTING ? SV_STOP_FOLLOW : SV_STOP_DEGRADE;
    if (!unit || !timing) {
        return SV_VERDICT_NONE;
    }
    if (event == SV_PARENT_STARTING) {
        if (unit->state != SV_UNIT_DEGRADED) {
            return SV_VERDICT_NONE;
        }
        sv_unit_rearm(unit, timing, now);
        return SV_VERDICT_START;
    }
    if (sv_has_instance(unit)) {
        sv_unit_pend(unit, stop);
        unit->state = SV_UNIT_STOPPING;
        return SV_VERDICT_CASCADE;
    }
    switch (unit->state) {
    case SV_UNIT_SPAWNING:
    case SV_UNIT_STOPPING:
        sv_unit_pend(unit, stop);
        return SV_VERDICT_NONE;
    case SV_UNIT_SPAWN_DUE:
        if (event == SV_PARENT_RESTARTING) {
            return SV_VERDICT_NONE;
        }
        unit->stop = SV_STOP_DEGRADE;
        return sv_unit_settle(unit, timing, now);
    default:
        return SV_VERDICT_NONE;
    }
}

int32_t sv_unit_retract(sv_unit_t* unit, sv_verdict_t* verdict) {
    sv_verdict_t v = SV_VERDICT_NONE;
    if (!unit || unit->state == SV_UNIT_FREE) {
        return WASMOS_ERR_SUPERVISOR_NO_UNIT;
    }
    if (unit->cls == SV_CLASS_CRITICAL) {
        return WASMOS_ERR_SUPERVISOR_CRITICAL;
    }
    if (sv_has_instance(unit)) {
        unit->stop = SV_STOP_RETRACT;
        unit->state = SV_UNIT_STOPPING;
        v = SV_VERDICT_CASCADE;
    } else if (unit->state == SV_UNIT_SPAWNING || unit->state == SV_UNIT_STOPPING) {
        unit->stop = SV_STOP_RETRACT;
    } else {
        unit->stop = SV_STOP_NONE;
        unit->pid = 0;
        unit->state = SV_UNIT_FREE;
        v = SV_VERDICT_RETRACTED;
    }
    if (verdict) {
        *verdict = v;
    }
    return 0;
}

int32_t sv_unit_stop(sv_unit_t* unit, sv_verdict_t* verdict) {
    sv_verdict_t v = SV_VERDICT_NONE;
    if (!unit || unit->state == SV_UNIT_FREE) {
        return WASMOS_ERR_SUPERVISOR_NO_UNIT;
    }
    if (unit->cls == SV_CLASS_CRITICAL) {
        return WASMOS_ERR_SUPERVISOR_CRITICAL;
    }
    if (sv_is_down(unit)) {
        return WASMOS_ERR_SUPERVISOR_NOT_RUNNING;
    }
    if (sv_has_instance(unit)) {
        sv_unit_pend(unit, SV_STOP_STOP);
        unit->state = SV_UNIT_STOPPING;
        v = SV_VERDICT_CASCADE;
    } else if (unit->state == SV_UNIT_SPAWNING || unit->state == SV_UNIT_STOPPING) {
        sv_unit_pend(unit, SV_STOP_STOP);
    } else {
        unit->stop = SV_STOP_NONE;
        unit->pid = 0;
        unit->state = SV_UNIT_STOPPED;
        v = SV_VERDICT_STOPPED;
    }
    if (verdict) {
        *verdict = v;
    }
    return 0;
}

int32_t sv_unit_start(sv_unit_t* unit, const sv_unit_t* parent, const sv_timing_t* timing,
                      uint32_t now) {
    if (!unit || !timing || unit->state == SV_UNIT_FREE) {
        return WASMOS_ERR_SUPERVISOR_NO_UNIT;
    }
    if (!sv_is_down(unit)) {
        return WASMOS_ERR_SUPERVISOR_RUNNING;
    }
    if (parent && sv_is_down(parent)) {
        return WASMOS_ERR_SUPERVISOR_PARENT_DOWN;
    }
    sv_unit_rearm(unit, timing, now);
    return 0;
}

int sv_verdict_parent_event(sv_verdict_t verdict, sv_parent_event_t* event) {
    sv_parent_event_t ev;
    switch (verdict) {
    case SV_VERDICT_RESTART:
    case SV_VERDICT_FOLLOW:
        ev = SV_PARENT_RESTARTING;
        break;
    case SV_VERDICT_STOPPED:
    case SV_VERDICT_FAILED:
    case SV_VERDICT_DEGRADED:
        ev = SV_PARENT_GONE;
        break;
    case SV_VERDICT_START:
        ev = SV_PARENT_STARTING;
        break;
    default:
        return 0;
    }
    if (event) {
        *event = ev;
    }
    return 1;
}

sv_verdict_t sv_unit_tick(sv_unit_t* unit, const sv_timing_t* timing, uint32_t now) {
    if (!unit || !timing || !sv_due(unit->deadline, now)) {
        return SV_VERDICT_NONE;
    }
    switch (unit->state) {
    case SV_UNIT_SPAWN_DUE:
        return SV_VERDICT_SPAWN;
    case SV_UNIT_STARTING:
        unit->state = SV_UNIT_STOPPING;
        return SV_VERDICT_KILL;
    case SV_UNIT_RUNNING:
        if (sv_awaits_first_answer(unit)) {
            return SV_VERDICT_NONE;
        }
        unit->state = SV_UNIT_STABLE;
        unit->backoff_ms = timing->backoff_min_ms;
        return SV_VERDICT_NONE;
    default:
        return SV_VERDICT_NONE;
    }
}

int sv_unit_deadline(const sv_unit_t* unit, uint32_t* out) {
    uint32_t earliest = 0;
    int have = 0;
    if (!unit) {
        return 0;
    }
    /* A running unit's stable deadline waits for its first answer instead,
     * which promotes it (sv_unit_probe_answered). */
    if (unit->state == SV_UNIT_SPAWN_DUE || unit->state == SV_UNIT_STARTING ||
        (unit->state == SV_UNIT_RUNNING && !sv_awaits_first_answer(unit))) {
        earliest = unit->deadline;
        have = 1;
    }
    if (sv_is_probed(unit) && (!have || (int32_t)(unit->probe_due - earliest) < 0)) {
        earliest = unit->probe_due;
        have = 1;
    }
    if (have && out) {
        *out = earliest;
    }
    return have;
}

int sv_unit_is_up(const sv_unit_t* unit) {
    return unit && (unit->state == SV_UNIT_RUNNING || unit->state == SV_UNIT_STABLE) &&
           !sv_awaits_first_answer(unit);
}

/* ------------------------------------------------------------------ table */

int32_t sv_table_init(sv_table_t* table) {
    if (!table ||
        idtable_init(table, (uint32_t)sizeof(sv_unit_t), SV_TABLE_CHUNK, 0u) != WASMOS_OK) {
        return WASMOS_ERR_SUPERVISOR_NO_SPACE;
    }
    return 0;
}

sv_unit_t* sv_table_first(sv_table_t* table, list_iter_t* it) {
    return (sv_unit_t*)idtable_first(table, it);
}

sv_unit_t* sv_table_next(list_iter_t* it) {
    return (sv_unit_t*)idtable_next(it);
}

uint32_t sv_units_held(sv_table_t* table) {
    list_iter_t it;
    uint32_t held = 0;
    for (sv_unit_t* u = sv_table_first(table, &it); u; u = sv_table_next(&it)) {
        held++;
    }
    return held;
}

sv_unit_t* sv_units_by_id(sv_table_t* table, uint32_t id) {
    return (sv_unit_t*)idtable_get(table, id);
}

sv_unit_t* sv_units_find(sv_table_t* table, const char* name) {
    list_iter_t it;
    if (!name) {
        return 0;
    }
    for (sv_unit_t* u = sv_table_first(table, &it); u; u = sv_table_next(&it)) {
        if (strcmp(u->name, name) == 0) {
            return u;
        }
    }
    return 0;
}

int32_t sv_units_admit(sv_table_t* table, const sv_unit_t* unit, sv_unit_t** out) {
    sv_unit_t* parent = 0;
    sv_unit_t* slot;
    idtable_header_t header;
    int status = WASMOS_OK;
    if (!table || !unit || !out) {
        return WASMOS_ERR_SUPERVISOR_BAD_SPEC;
    }
    if (sv_units_find(table, unit->name)) {
        return WASMOS_ERR_SUPERVISOR_EXISTS;
    }
    if (unit->parent[0] != '\0') {
        parent = sv_units_find(table, unit->parent);
        if (!parent || parent->stop == SV_STOP_RETRACT) {
            return WASMOS_ERR_SUPERVISOR_NO_PARENT;
        }
    }
    /* No owner: the table has no per-owner quota and releases nothing by owner
     * (a unit outlives its submitter, #323). */
    slot = (sv_unit_t*)idtable_alloc(table, 0u, &status);
    if (!slot) {
        return WASMOS_ERR_SUPERVISOR_NO_SPACE;
    }
    header = slot->header;
    *slot = *unit;
    slot->header = header;
    if (parent) {
        sv_state_t ps = parent->state;
        if (ps == SV_UNIT_STOPPED || ps == SV_UNIT_FAILED || ps == SV_UNIT_DEGRADED) {
            slot->state = SV_UNIT_DEGRADED;
        }
    }
    *out = slot;
    return 0;
}

void sv_units_release(sv_table_t* table, sv_unit_t* unit) {
    if (table && unit) {
        (void)idtable_free(table, unit->header.id);
    }
}

/* Units are admitted only under a parent already held and names are unique,
 * so the parent links form a forest; `depth` bounds the walk regardless, by
 * the number of units held. */
static int sv_subtree_critical(sv_table_t* table, const sv_unit_t* unit, uint32_t depth,
                               uint32_t held) {
    list_iter_t it;
    if (unit->cls == SV_CLASS_CRITICAL) {
        return 1;
    }
    if (depth >= held) {
        return 0;
    }
    for (sv_unit_t* c = sv_table_first(table, &it); c; c = sv_table_next(&it)) {
        if (c != unit && strcmp(c->parent, unit->name) == 0 &&
            sv_subtree_critical(table, c, depth + 1u, held)) {
            return 1;
        }
    }
    return 0;
}

int sv_units_subtree_critical(sv_table_t* table, const sv_unit_t* unit) {
    if (!table || !unit) {
        return 0;
    }
    return sv_subtree_critical(table, unit, 0, sv_units_held(table));
}

sv_unit_t* sv_units_next_spawn(sv_table_t* table, const sv_timing_t* timing, uint32_t now) {
    list_iter_t it;
    sv_unit_t* best = 0;
    for (sv_unit_t* u = sv_table_first(table, &it); u; u = sv_table_next(&it)) {
        if (u->state == SV_UNIT_SPAWN_DUE && sv_unit_tick(u, timing, now) == SV_VERDICT_SPAWN &&
            (!best || u->header.id < best->header.id)) {
            best = u;
        }
    }
    return best;
}

void sv_unit_spawn_unsent(sv_unit_t* unit, const sv_timing_t* timing, uint32_t now) {
    if (!unit || !timing || unit->state != SV_UNIT_SPAWN_DUE) {
        return;
    }
    /* At least 1 ms, or a zero backoff would leave it due at `now` and
     * sv_spawn_next would pick it again at once. */
    unit->deadline = now + (timing->backoff_min_ms > 0u ? timing->backoff_min_ms : 1u);
}

static void sv_unit_record(const sv_unit_t* u, const sv_timing_t* timing,
                           wasmos_supervisor_unit_record_t* r) {
    memset(r, 0, sizeof(*r));
    memcpy(r->name, u->name, sizeof(u->name));
    r->state = (uint32_t)u->state;
    r->restart = (uint32_t)u->restart;
    r->cls = (uint32_t)u->cls;
    r->tty = u->tty;
    r->pid = u->pid;
    r->restart_count = u->restart_count;
    r->last_reason = u->last_reason;
    r->last_status = u->last_status;
    r->probe_interval_ms = sv_is_probed(u) ? sv_unit_probe_interval(u, timing) : 0u;
    r->probes_answered = u->probes_answered;
    r->probe_misses = u->probe_misses;
    memcpy(r->parent, u->parent, sizeof(u->parent));
}

/* Restores the heap property below `root` in by_id[0..n), largest id on top. */
static void sv_sift_down(sv_unit_t** by_id, uint32_t root, uint32_t n) {
    for (;;) {
        uint32_t child = 2u * root + 1u;
        sv_unit_t* swap;
        if (child >= n) {
            return;
        }
        if (child + 1u < n && by_id[child + 1u]->header.id > by_id[child]->header.id) {
            child++;
        }
        if (by_id[root]->header.id >= by_id[child]->header.id) {
            return;
        }
        swap = by_id[root];
        by_id[root] = by_id[child];
        by_id[child] = swap;
        root = child;
    }
}

/* Sorts by_id[0..n) by ascending id, in place, in O(n log n). */
static void sv_sort_by_id(sv_unit_t** by_id, uint32_t n) {
    for (uint32_t i = n / 2u; i > 0u; --i) {
        sv_sift_down(by_id, i - 1u, n);
    }
    for (uint32_t end = n; end > 1u; --end) {
        sv_unit_t* top = by_id[0];
        by_id[0] = by_id[end - 1u];
        by_id[end - 1u] = top;
        sv_sift_down(by_id, 0, end - 1u);
    }
}

/* Submission order is ascending id: ids rise in submission order until the id
 * counter wraps (2^32 - 2 submissions), after which the order is merely
 * deterministic. The store's own walk visits its newest chunk first and reuses
 * slots, so the held units are collected once and sorted. */
int32_t sv_units_list(sv_table_t* table, const sv_timing_t* timing, sv_record_sink_t sink,
                      void* user, uint32_t capacity, uint32_t* count, uint32_t* total) {
    list_iter_t it;
    uint32_t held = sv_units_held(table);
    uint32_t n = 0;
    uint32_t written = 0;
    int32_t rc = 0;
    sv_unit_t** by_id = 0;

    if (sink && capacity > 0u && held > 0u) {
        by_id = (sv_unit_t**)container_alloc((size_t)held * sizeof(*by_id));
        if (!by_id) {
            return WASMOS_ERR_SUPERVISOR_NO_SPACE;
        }
        for (sv_unit_t* u = sv_table_first(table, &it); u && n < held; u = sv_table_next(&it)) {
            by_id[n++] = u;
        }
        sv_sort_by_id(by_id, n);
        for (; written < n && written < capacity; ++written) {
            wasmos_supervisor_unit_record_t record;
            sv_unit_record(by_id[written], timing, &record);
            rc = sink(user, written, &record);
            if (rc != 0) {
                break;
            }
        }
        container_free(by_id);
    }
    if (rc != 0) {
        return rc;
    }
    if (count) {
        *count = written;
    }
    if (total) {
        *total = held;
    }
    return 0;
}

/* Of several failed units the earliest submitted is named: the boot chain is
 * submitted in dependency order, so it is the root cause rather than a unit
 * that went down with it. */
sv_boot_t sv_boot_check(sv_table_t* table, uint32_t* count, const sv_unit_t** failed) {
    list_iter_t it;
    uint32_t up = 0;
    int pending = 0;
    const sv_unit_t* first_failed = 0;
    for (sv_unit_t* u = sv_table_first(table, &it); u; u = sv_table_next(&it)) {
        if (!u->boot || u->cls == SV_CLASS_OPTIONAL) {
            continue;
        }
        if (u->state == SV_UNIT_FAILED || u->state == SV_UNIT_STOPPED ||
            u->state == SV_UNIT_DEGRADED) {
            if (!first_failed || u->header.id < first_failed->header.id) {
                first_failed = u;
            }
            continue;
        }
        if (sv_unit_is_up(u)) {
            up++;
        } else {
            pending = 1;
        }
    }
    if (first_failed) {
        if (failed) {
            *failed = first_failed;
        }
        return SV_BOOT_FAILED;
    }
    if (pending) {
        return SV_BOOT_PENDING;
    }
    if (count) {
        *count = up;
    }
    return SV_BOOT_COMPLETE;
}

int sv_exit_is_failure(int32_t status, uint32_t reason) {
    /* TODO(#718): an end with PROC_EXIT_REASON_DEVICE_GONE is final and no
     * failure (docs/architecture/43-device-lifecycle.md); judged a failure here,
     * an on-failure or always unit whose device left is restarted. */
    return !(reason == PROC_EXIT_REASON_EXITED && status == 0);
}

const char* sv_unit_module(const sv_unit_t* unit) {
    if (memcmp(unit->path, SV_MODULE_PREFIX, SV_MODULE_PREFIX_LEN) != 0) {
        return 0;
    }
    return unit->path + SV_MODULE_PREFIX_LEN;
}

int32_t sv_authorize(uint32_t type, uint32_t sender, uint32_t caps_len) {
    if (type == SUPERVISOR_IPC_LIST_REQ) {
        return 0;
    }
    if ((sender & SV_SENDER_CONTROL) == 0) {
        return WASMOS_ERR_SUPERVISOR_NOT_AUTHORIZED;
    }
    if (type == SUPERVISOR_IPC_SUBMIT_REQ && caps_len > 0 && (sender & SV_SENDER_GRANT) == 0) {
        return WASMOS_ERR_SUPERVISOR_GRANT_NOT_AUTHORIZED;
    }
    return 0;
}

const char* sv_state_name(sv_state_t state) {
    switch (state) {
    case SV_UNIT_SPAWN_DUE:
        return "spawn-due";
    case SV_UNIT_SPAWNING:
        return "spawning";
    case SV_UNIT_STARTING:
        return "starting";
    case SV_UNIT_RUNNING:
        return "running";
    case SV_UNIT_STABLE:
        return "stable";
    case SV_UNIT_STOPPING:
        return "stopping";
    case SV_UNIT_STOPPED:
        return "stopped";
    case SV_UNIT_FAILED:
        return "failed";
    case SV_UNIT_DEGRADED:
        return "degraded";
    default:
        return "free";
    }
}

const char* sv_reason_name(uint32_t reason) {
    switch (reason) {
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

const char* sv_restart_name(sv_restart_t restart) {
    switch (restart) {
    case SV_RESTART_NEVER:
        return "never";
    case SV_RESTART_ALWAYS:
        return "always";
    default:
        return "on-failure";
    }
}

static const char* const k_sysfs_attrs[] = {0, "state", "restart", "pid", "exit"};
_Static_assert(sizeof(k_sysfs_attrs) / sizeof(k_sysfs_attrs[0]) == SV_SYSFS_ATTR_COUNT + 1u,
               "one file name per attribute");

const char* sv_sysfs_attr_name(uint32_t attr) {
    return attr >= 1u && attr <= SV_SYSFS_ATTR_COUNT ? k_sysfs_attrs[attr] : 0;
}

int32_t sv_unit_sysfs_name(const char* name, char* out, uint32_t cap) {
    uint32_t len = 0;
    if (!out || cap == 0u) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    for (const char* c = name ? name : ""; *c != '\0'; ++c) {
        const char* esc = *c == '%' ? "%25" : *c == '/' ? "%2F" : 0;
        uint32_t n = esc ? 3u : 1u;
        if (len + n >= cap) {
            out[0] = '\0';
            return WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
        if (esc) {
            memcpy(out + len, esc, 3u);
        } else {
            out[len] = *c;
        }
        len += n;
    }
    out[len] = '\0';
    return (int32_t)len;
}

int32_t sv_unit_render(const sv_unit_t* unit, uint32_t attr, char* out, uint32_t cap) {
    int n;
    switch (attr) {
    case SV_SYSFS_STATE:
        n = snprintf(out, cap, "%s\n", sv_state_name(unit->state));
        break;
    case SV_SYSFS_RESTART:
        n = snprintf(out, cap, "%s\n", sv_restart_name(unit->restart));
        break;
    case SV_SYSFS_PID:
        n = snprintf(out, cap, "%u\n", (unsigned)unit->pid);
        break;
    case SV_SYSFS_EXIT:
        n = unit->last_reason == 0u ? snprintf(out, cap, "none\n")
                                    : snprintf(out,
                                               cap,
                                               "%s %d\n",
                                               sv_reason_name(unit->last_reason),
                                               (int)unit->last_status);
        break;
    default:
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
    if (n < 0 || (uint32_t)n >= cap) {
        return WASMOS_ERR_SYSFS_BAD_REQUEST;
    }
    return (int32_t)n;
}
