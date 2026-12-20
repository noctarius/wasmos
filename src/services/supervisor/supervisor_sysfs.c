/* supervisor_sysfs.c - the supervisor's /sys/units subtree. Contract in
 * supervisor_sysfs.h; layout and protocol in docs/architecture/40-sysfs.md. */
#include "supervisor_sysfs.h"

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"

/* A token names a node by the unit it shows:
 *
 *   bits 56..63  group: GROUP_DIR (units/ itself) or GROUP_UNIT
 *   bits  8..39  the unit's id (idtable.h): never given again while the
 *                supervisor runs, so a token of a released unit matches no
 *                later one
 *   bits  0..7   the attribute (sv_sysfs_attr_t); 0 is the unit's directory */
#define GROUP_DIR 1u
#define GROUP_UNIT 2u
#define SV_SYSFS_LOOP_REQ_BASE 0x20000000

static uint64_t make_token(uint32_t group, uint32_t id, uint32_t attr) {
    return ((uint64_t)group << 56) | ((uint64_t)id << 8) | (uint64_t)(attr & 0xFFu);
}

static sv_table_t* g_units;
static int32_t g_endpoint = -1;
static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_sysfs_owner_t g_owner;

static void sysfs_log(const char* text) {
    (void)wasmos_console_write(addr_cast(int32_t, text), (int32_t)strlen(text));
}

static void add_unit(const sv_unit_t* u) {
    char name[SV_SYSFS_NAME_MAX];
    uint64_t self = make_token(GROUP_UNIT, u->header.id, 0);
    if (sv_unit_sysfs_name(u->name, name, sizeof(name)) <= 0 ||
        wasmos_sys_sysfs_owner_add(
            &g_owner, make_token(GROUP_DIR, 0, 0), self, SYSFS_NODE_DIR, name, 0) != 0) {
        return;
    }
    for (uint32_t a = 1; a <= SV_SYSFS_ATTR_COUNT; ++a) {
        (void)wasmos_sys_sysfs_owner_add(&g_owner,
                                         self,
                                         make_token(GROUP_UNIT, u->header.id, a),
                                         SYSFS_NODE_LEAF,
                                         sv_sysfs_attr_name(a),
                                         0);
    }
}

/* The whole subtree, from the table: run for every sysfs that appears. */
static void on_replay(void* user, wasmos_sys_sysfs_owner_t* owner) {
    list_iter_t it;
    (void)user;
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, make_token(GROUP_DIR, 0, 0), SYSFS_NODE_DIR, "units", 0);
    for (sv_unit_t* u = sv_table_first(g_units, &it); u; u = sv_table_next(&it)) {
        add_unit(u);
    }
}

static void on_refused(void* user, int32_t status, int32_t index) {
    char line[128];
    (void)user;
    (void)snprintf(line,
                   sizeof(line),
                   "[supervisor] sysfs did not apply a request: %s at entry %d\n",
                   wasmos_error_code_name((wasmos_error_code_t)status),
                   (int)index);
    sysfs_log(line);
}

static int32_t on_render(void* user, uint64_t token, char* out, uint32_t cap) {
    const sv_unit_t* u;
    (void)user;
    if ((uint32_t)(token >> 56) != GROUP_UNIT) {
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
    u = sv_units_by_id(g_units, (uint32_t)(token >> 8));
    if (!u) {
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
    return sv_unit_render(u, (uint32_t)token & 0xFFu, out, cap);
}

void sv_sysfs_init(sv_table_t* units, int32_t proc_endpoint, int32_t select_id) {
    g_units = units;
    g_endpoint = wasmos_ipc_create_endpoint();
    if (g_endpoint < 0) {
        sysfs_log("[supervisor] sysfs endpoint create failed; /sys/units stays empty\n");
        return;
    }
    /* The loop is drained by sv_sysfs_poll after the supervisor's own park,
     * which the endpoint wakes, so the select set its init makes is not
     * needed. */
    wasmos_sys_event_loop_init(&g_loop, g_endpoint, SV_SYSFS_LOOP_REQ_BASE);
    if (g_loop.select_id >= 0) {
        (void)wasmos_ipc_select_destroy(g_loop.select_id);
        g_loop.select_id = -1;
    }
    if (select_id < 0 || wasmos_ipc_select_add(select_id, g_endpoint) != 0 ||
        wasmos_sys_sysfs_owner_init(
            &g_owner, &g_loop, proc_endpoint, on_render, on_replay, on_refused, 0) != 0) {
        sysfs_log("[supervisor] sysfs owner init failed; /sys/units stays empty\n");
        g_endpoint = -1;
    }
}

void sv_sysfs_poll(void) {
    if (g_endpoint >= 0) {
        (void)wasmos_sys_event_loop_drain(&g_loop, 16);
    }
}

void sv_sysfs_publish(const sv_unit_t* unit) {
    if (g_endpoint >= 0 && unit) {
        add_unit(unit);
        wasmos_sys_sysfs_owner_flush(&g_owner);
    }
}

void sv_sysfs_retire(const sv_unit_t* unit) {
    if (g_endpoint >= 0 && unit) {
        (void)wasmos_sys_sysfs_owner_unregister(&g_owner,
                                                make_token(GROUP_UNIT, unit->header.id, 0));
        wasmos_sys_sysfs_owner_flush(&g_owner);
    }
}
