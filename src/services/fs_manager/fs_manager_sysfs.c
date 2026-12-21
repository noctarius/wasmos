/* fs_manager_sysfs.c - fs-manager's /sys/mounts subtree. Contract in
 * fs_manager_sysfs.h; layout and protocol in docs/architecture/40-sysfs.md. */
#include "fs_manager_sysfs.h"

#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "fs_manager_backends.h"

/* A token names a node by the mount it shows:
 *
 *   bits 56..63  group: GROUP_DIR (mounts/ itself) or GROUP_MOUNT
 *   bits  8..39  the mount's mount_id: never given again while fs-manager
 *                runs, so a token of a mount that is gone matches no later one
 *   bits  0..7   the attribute (fsmgr_sysfs_attr_t); 0 is the mount's
 *                directory */
#define GROUP_DIR 1u
#define GROUP_MOUNT 2u
#define FSMGR_SYSFS_LOOP_REQ_BASE 0x20000000

static uint64_t make_token(uint32_t group, uint32_t id, uint32_t attr) {
    return ((uint64_t)group << 56) | ((uint64_t)id << 8) | (uint64_t)(attr & 0xFFu);
}

static const fs_backend_t* g_backends;
static uint32_t g_count;
static int32_t g_endpoint = -1;
static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_sysfs_owner_t g_owner;

static void sysfs_log(const char* text) {
    (void)wasmos_console_write(addr_cast(int32_t, text), (int32_t)strlen(text));
}

static void add_mount(const fs_backend_t* b) {
    char name[12];
    uint64_t self = make_token(GROUP_MOUNT, b->mount_id, 0);
    (void)snprintf(name, sizeof(name), "%u", (unsigned)b->mount_id);
    if (wasmos_sys_sysfs_owner_add(
            &g_owner, make_token(GROUP_DIR, 0, 0), self, SYSFS_NODE_DIR, name, 0) != 0) {
        return;
    }
    for (uint32_t a = 1; a <= FSMGR_SYSFS_ATTR_COUNT; ++a) {
        (void)wasmos_sys_sysfs_owner_add(&g_owner,
                                         self,
                                         make_token(GROUP_MOUNT, b->mount_id, a),
                                         SYSFS_NODE_LEAF,
                                         fsmgr_sysfs_attr_name(a),
                                         0);
    }
}

/* The whole subtree, from the table: run for every sysfs that appears. */
static void on_replay(void* user, wasmos_sys_sysfs_owner_t* owner) {
    (void)user;
    (void)wasmos_sys_sysfs_owner_add(
        owner, 0, make_token(GROUP_DIR, 0, 0), SYSFS_NODE_DIR, "mounts", 0);
    for (uint32_t i = 0; i < g_count; ++i) {
        if (g_backends[i].in_use) {
            add_mount(&g_backends[i]);
        }
    }
}

static void on_refused(void* user, int32_t status, int32_t index) {
    char line[128];
    (void)user;
    (void)snprintf(line,
                   sizeof(line),
                   "[fs-manager] sysfs did not apply a request: %s at entry %d\n",
                   wasmos_error_code_name((wasmos_error_code_t)status),
                   (int)index);
    sysfs_log(line);
}

static int32_t on_render(void* user, uint64_t token, char* out, uint32_t cap) {
    uint32_t id = (uint32_t)(token >> 8);
    (void)user;
    if ((uint32_t)(token >> 56) != GROUP_MOUNT) {
        return WASMOS_ERR_SYSFS_NODE_GONE;
    }
    for (uint32_t i = 0; i < g_count; ++i) {
        if (g_backends[i].in_use && g_backends[i].mount_id == id) {
            return fsmgr_backend_render(&g_backends[i], (uint32_t)token & 0xFFu, out, cap);
        }
    }
    return WASMOS_ERR_SYSFS_NODE_GONE;
}

void fsmgr_sysfs_init(const fs_backend_t* backends, uint32_t count, int32_t proc_endpoint,
                      int32_t select_id) {
    g_backends = backends;
    g_count = count;
    g_endpoint = wasmos_ipc_create_endpoint();
    if (g_endpoint < 0) {
        sysfs_log("[fs-manager] sysfs endpoint create failed; /sys/mounts stays empty\n");
        return;
    }
    /* The loop is drained by fsmgr_sysfs_poll from the main loop, whose park
     * the endpoint wakes, so the select set its init makes is not needed. */
    wasmos_sys_event_loop_init(&g_loop, g_endpoint, FSMGR_SYSFS_LOOP_REQ_BASE);
    if (g_loop.select_id >= 0) {
        (void)wasmos_ipc_select_destroy(g_loop.select_id);
        g_loop.select_id = -1;
    }
    if (select_id < 0 || wasmos_ipc_select_add(select_id, g_endpoint) != 0 ||
        wasmos_sys_sysfs_owner_init(
            &g_owner, &g_loop, proc_endpoint, on_render, on_replay, on_refused, 0) != 0) {
        sysfs_log("[fs-manager] sysfs owner init failed; /sys/mounts stays empty\n");
        g_endpoint = -1;
    }
}

void fsmgr_sysfs_poll(void) {
    if (g_endpoint >= 0) {
        (void)wasmos_sys_event_loop_drain(&g_loop, 16);
    }
}

int32_t fsmgr_sysfs_endpoint(void) {
    return g_endpoint;
}

void fsmgr_sysfs_publish(const fs_backend_t* backend) {
    if (g_endpoint >= 0 && backend && backend->in_use) {
        add_mount(backend);
        wasmos_sys_sysfs_owner_flush(&g_owner);
    }
}

void fsmgr_sysfs_retire(const fs_backend_t* backend) {
    if (g_endpoint >= 0 && backend && backend->in_use) {
        (void)wasmos_sys_sysfs_owner_unregister(&g_owner,
                                                make_token(GROUP_MOUNT, backend->mount_id, 0));
        wasmos_sys_sysfs_owner_flush(&g_owner);
    }
}
