/* device_manager.c - user-space service coordinating early hardware startup.
 *
 * It does no bus enumeration itself: the separate pci-bus and acpi-bus services
 * scan and publish device records over IPC, and device-manager consumes those,
 * matches them against the rule files, and spawns drivers in dependency order
 * (pci-bus/acpi-bus -> storage bootstrap (ata/fs-fat) -> rule-matched drivers).
 * Exactly one spawn is in flight at a time. */
#include "wasmos/args.h"
#include <stddef.h>
#include <stdint.h>
#include "stdio.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"
#include "device_manager_types.h"
#include "device_manager_records.h"
#include "device_manager_rules.h"
#include "device_manager_sysfs.h"
#include "device_manager_unit.h"

static device_manager_state_t g_dm = {
    .phase = HW_PHASE_INIT,
    .pending = HW_SPAWN_NONE,
    .reply_endpoint = -1,
    .proc_endpoint = -1,
    .inventory_endpoint = -1,
    .query_endpoint = -1,
    .rule_reply_endpoint = -1,
    .mount_reply_endpoint = -1,
    .fs_endpoint = -1,
    .request_id = 1,
    .module_count = 0,
    .pci_bus_index = -1,
    .rules_roots_logged = 0,
    .idle_logged = 0,
    .rules_init_fail_logged = 0,
    .rules_init_loaded = 0,
    .rules_system_loaded = 0,
    .rules_system_retry_delay = 0,
    .rules_system_failures = 0,
    .rules_init_active = 0,
    .rules_system_active = 0,
    .rule_spawn_pending = 0,
    .rule_spawn_retries = 0,
    .rule_spawn_path = {0},
    .active_rule_fstype = {0},
    .mount_req_pending = 0,
    .mount_req_id = -1,
    .mount_req_bid = -1,
    .submit_req_bid = -1,
    .sv_endpoint = -1,
    .supervisor_endpoint = -1,
    .watch_spawn_bid = -1,
    .meta_req_bid = -1,
    .spawn_endpoint = -1,
    .active_rule_spawn_kind = 0,
    .active_rule_spawn_index = -1,
    .active_rule_spawn_generation = 0,
    .always_spawn_rules = {0},
    .always_spawn_rule_count = 0,
    .block_fs_rules = {0},
    .block_fs_rule_count = 0,
    .pci_match_rules = {0},
    .pci_match_rule_count = 0,
    .acpi_match_rules = {0},
    .acpi_match_rule_count = 0,
    .boot_mount_ready = 0,
    .system_mount_ready = 0,
    .user_mount_ready = 0,
};

static wasmos_sys_event_loop_t g_dm_ipc_loop;
static wasmos_sys_event_loop_t g_dm_inventory_loop;
static wasmos_sys_event_loop_t g_dm_query_loop;
static wasmos_sys_event_loop_t g_dm_rules_loop;
static wasmos_sys_event_loop_t g_dm_mount_loop;
static int32_t g_dm_call_select_id = -1;
/* Select set the IDLE phase blocks on (reply/query/inventory) instead of
 * yield-spinning.  rule_reply is deliberately excluded: it is owned by
 * g_dm_rules_loop and only relevant during boot, when the IDLE wait is timed. */
static int32_t g_dm_idle_select_id = -1;

#define DM_SPAWN_TIMEOUT_MS 5000
/* IDLE wait cadence while boot-time rule loading is still in flight (retrying FS
 * reads until the fs service is up, and polling the async boot-rules read).
 * Once everything is loaded and ready, IDLE blocks indefinitely on real events. */
#define DM_IDLE_HOUSEKEEP_MS 25
#define DM_SPAWN_POLL_MAX 65536
/* Sync spawns rely on PM's own DM_SPAWN_TIMEOUT_MS deadline for termination;
 * the DM-side poll cap must not fire first. */
#define DM_SPAWN_SYNC_POLL_MAX 0x7FFFFFFF
#define DM_RULE_SPAWN_ARGS_MAX 192u
static uint8_t g_dm_pci_scan_done = 0;

typedef struct {
    uint8_t pending;
    uint8_t done;
    wasmos_ipc_message_t msg;
} dm_rules_wait_t;

/* The reply to the mount request in flight. */
static dm_rules_wait_t g_dm_mount_wait = {0};
/* Pumped from the IDLE phase without blocking: it has no select-set of its own,
 * and its endpoint is in the idle select set instead (see dm_supervisor_init). */
static wasmos_sys_event_loop_t g_dm_sv_loop;
/* Owns spawn_endpoint: the watched rule spawns' replies and their children's
 * CHILD_READY / CHILD_EXITED. Pumped from the IDLE phase like g_dm_sv_loop. */
static wasmos_sys_event_loop_t g_dm_spawn_loop;
static uint8_t g_dm_watch_spawn_req[DM_WATCH_SPAWN_MAX];
static wasmos_sys_svc_watch_set_t g_dm_sv_watches;
static wasmos_sys_svc_watch_t g_dm_sv_watch;

static void console_write(const char* s) {
    if (!s) {
        return;
    }
    if (s[0] == '\0') {
        return;
    }
    (void)printf("%s", s);
}

static void hex16_from_sha256(const char* in, char out[17]) {
    wasmos_sha256_hex16_prefix(in, out);
}

static void log_rule_roots_once(void) {
    if (g_dm.rules_roots_logged) {
        return;
    }
    g_dm.rules_roots_logged = 1;
    console_write("[device-manager] rule roots: " DEVMGR_RULES_INIT_ROOT
                  " (bootstrap), " DEVMGR_RULES_SYSTEM_ROOT " (system)\n");
    /* TODO: a rule's action field is parsed but never consulted — only its match
     * and spawn_path drive behaviour, so bind/unbind/mount actions are ignored. */
}

static int proc_running(const char* name);
static int ensure_fs_endpoint(void);
static int query_module_meta_by_path(const char* path, uint32_t source, int32_t* out_index);
static int pci_rule_matches_record(const pci_match_rule_t* rule, const pci_device_record_t* rec);
static void load_pci_rule_metadata(void);
static void kick_system_rules_read_async(void);
static void poll_system_rules_async(void);
static void queue_always_spawn_rules(void);
static void queue_pci_match_rule_spawns(void);
static void queue_acpi_match_rule_spawns(void);
static void queue_block_fs_rule_spawns(void);
static void dm_meta_file_next(void);
static void queue_block_fs_rules_for_known_devices(void);
static int module_index_by_name(const char* name);
static const char* devmgr_subsystem_name(uint8_t subsystem);
static uint32_t queue_block_fs_rules_for_record(const block_device_record_t* rec);
static uint32_t queue_block_fs_rules_for_volume(const volume_record_t* rec);
static uint16_t count_loaded_active_rules(void);
static int is_mount_already_active(const char* mount);
static void handle_query_message_fields(const wasmos_ipc_message_t* msg);
static void handle_query_endpoint_nonblocking(void);
static void consume_inventory_events_nonblocking(void);
static void drain_reply_endpoint_nonblocking(int32_t budget);
static int dm_ipc_call(int32_t destination_endpoint, int32_t source_endpoint, int32_t msg_type,
                       int32_t request_id, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3,
                       wasmos_ipc_message_t* out_msg, int32_t max_empty_polls);
static void dm_handle_ipc_default(void* user, const wasmos_ipc_message_t* msg);
static void dm_handle_mount_reply(void* user, const wasmos_ipc_message_t* msg);
static int dm_register_ipc_handlers(void);
static void dm_remove_record(dm_record_t* record, const char* why);
static void dm_on_inventory_hangup(void* user, const wasmos_ipc_message_t* msg);
static int dm_register_inventory_handlers(void);
static int dm_register_query_handlers(void);
static int dm_register_rules_handlers(void);
static int dm_register_mount_handlers(void);

/* Synchronous IPC call: send the request, then block on g_dm_call_select_id
 * until the reply with the matching request_id arrives.  The wait is a real
 * block, not a spin; the query endpoint is in the same select set and is served
 * from here so external callers do not stall behind this call.  Replies for
 * other request ids are consumed and discarded, and reset the empty-poll count.
 * max_empty_polls > 0 bounds how many times the source endpoint may wake with
 * nothing to dequeue before giving up; <= 0 means wait indefinitely.
 * Returns 0 and fills *out_msg on success, -1 on send failure, a select error,
 * or budget exhaustion.
 * TODO(#139): a synchronous request/reply; a peer that needs this service to
 * answer something before it replies stalls it for the whole wait. Callers:
 * is_mount_already_active, dm_spawn_sync_call, query_module_meta_by_path,
 * query_driver_module_meta. The query and sysfs endpoints are served from the
 * wait, which keeps the known loops (40-sysfs.md, "Never Blocking") open. */
static int dm_ipc_call(int32_t destination_endpoint, int32_t source_endpoint, int32_t msg_type,
                       int32_t request_id, int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3,
                       wasmos_ipc_message_t* out_msg, int32_t max_empty_polls) {
    wasmos_ipc_message_t msg;
    int32_t empty_polls = 0;
    if (request_id <= 0 || !out_msg) {
        return -1;
    }
    if (wasmos_ipc_send(
            destination_endpoint, source_endpoint, msg_type, request_id, arg0, arg1, arg2, arg3) !=
        0) {
        return -1;
    }
    for (;;) {
        int32_t ready_ep = -1;
        if (g_dm_call_select_id < 0) {
            return -1;
        }
        ready_ep = wasmos_ipc_select_wait(g_dm_call_select_id);
        if (ready_ep < 0) {
            return -1;
        }
        if (ready_ep == source_endpoint) {
            int32_t recv_rc = wasmos_ipc_try_recv_message(source_endpoint, &msg);
            if (recv_rc < 0) {
                return -1;
            }
            if (recv_rc == 0) {
                if (max_empty_polls > 0 && ++empty_polls >= max_empty_polls) {
                    return -1;
                }
                continue;
            }
            if (msg.request_id != request_id) {
                empty_polls = 0;
                continue;
            }
            *out_msg = msg;
            return 0;
        }
        if (ready_ep == g_dm.query_endpoint) {
            int32_t handled = wasmos_sys_event_loop_poll(&g_dm_query_loop, 16);
            if (handled < 0) {
                return -1;
            }
            empty_polls = 0;
            continue;
        }
        /* A sysfs render waits on this service while a read of /sys may be
         * what the call is waiting for (40-sysfs.md, "Never Blocking"). */
        if (ready_ep == dm_sysfs_endpoint()) {
            dm_sysfs_poll();
            empty_polls = 0;
            continue;
        }
        if (max_empty_polls > 0 && ++empty_polls >= max_empty_polls) {
            return -1;
        }
    }
}

static int copy_mount_name_token(const char* line, char* out, uint32_t out_len) {
    uint32_t i = 0;
    uint32_t pos = 0;
    if (!line || !out || out_len < 2u) {
        return -1;
    }
    if (line[0] != '/') {
        return -1;
    }
    for (i = 1; line[i] != '\0'; ++i) {
        if (line[i] == ' ') {
            break;
        }
        if (pos + 1u >= out_len) {
            break;
        }
        out[pos++] = line[i];
    }
    out[pos] = '\0';
    if (pos == 0) {
        return -1;
    }
    return 0;
}

static int is_mount_already_active(const char* mount) {
    char buf[384];
    int32_t req_id = 0;
    int32_t resp_type = 0;
    int32_t n = 0;
    uint32_t i = 0;
    char mount_name[16];
    if (!mount || mount[0] != '/') {
        return 0;
    }
    if (ensure_fs_endpoint() != 0) {
        return 0;
    }
    if (g_dm.reply_endpoint < 0) {
        return 0;
    }
    req_id = g_dm.request_id++;
    wasmos_ipc_message_t resp;
    /* Owner-push: acquire a buffer and GRANT fs-manager WRITE so it can write the
     * mounts listing back into it; ship bid (arg2) + b1 (arg3). */
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(buf));
    if (bid < 0) {
        return 0;
    }
    int32_t b1 = wasmos_xfer_buffer_borrow(g_dm.fs_endpoint, bid, WASMOS_BUFFER_GRANT_WRITE);
    if (b1 < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return 0;
    }
    /* TODO(#1032): a synchronous exchange with fs-manager (dm_ipc_call); the
     * device manager serves only its query and sysfs endpoints until it ends.
     * TODO(#1251): the wait has no deadline. fs-manager answers with one send,
     * lost when a stranger keeps g_dm.reply_endpoint full; max_empty_polls
     * counts only wakes with nothing to take, so a lost answer leaves the
     * call blocked, and every wrong-id message a stranger sends resets the
     * count. The device manager then stays in this wait for good. */
    if (dm_ipc_call(g_dm.fs_endpoint,
                    g_dm.reply_endpoint,
                    FSMGR_IPC_QUERY_MOUNTS_REQ,
                    req_id,
                    0,
                    0,
                    bid,
                    b1,
                    &resp,
                    128) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return 0;
    }
    resp_type = resp.type;
    if (resp_type != FSMGR_IPC_QUERY_MOUNTS_RESP) {
        (void)wasmos_xfer_buffer_release(bid);
        return 0;
    }
    n = resp.arg0;
    if (n <= 0 || n >= (int32_t)sizeof(buf)) {
        (void)wasmos_xfer_buffer_release(bid);
        return 0;
    }
    if (wasmos_xfer_buffer_read(bid, buf, n, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return 0;
    }
    (void)wasmos_xfer_buffer_release(bid);
    buf[n] = '\0';
    while (mount[0] == '/') {
        mount++;
    }
    while (buf[i] != '\0') {
        char line[64];
        uint32_t pos = 0;
        while (buf[i] != '\0' && buf[i] != '\n' && pos + 1u < sizeof(line)) {
            line[pos++] = buf[i++];
        }
        line[pos] = '\0';
        if (buf[i] == '\n') {
            i++;
        }
        if (copy_mount_name_token(line, mount_name, sizeof(mount_name)) == 0 &&
            wasmos_sys_streq(mount_name, mount)) {
            return 1;
        }
    }
    return 0;
}

static void log_mount_already_active(const char* mount) {
    char msg[96];
    if (!mount || mount[0] == '\0') {
        return;
    }
    (void)snprintf(
        msg, sizeof(msg), "[device-manager] mount already active; skipping rule mount=%s\n", mount);
    console_write(msg);
}

static uint16_t count_loaded_active_rules(void) {
    uint16_t count = 0;
    for (uint32_t i = 0; i < g_dm.always_spawn_rule_count; ++i) {
        if (g_dm.always_spawn_rules[i].active) {
            count++;
        }
    }
    for (uint32_t i = 0; i < g_dm.block_fs_rule_count; ++i) {
        if (g_dm.block_fs_rules[i].active) {
            count++;
        }
    }
    for (uint32_t i = 0; i < g_dm.pci_match_rule_count; ++i) {
        if (g_dm.pci_match_rules[i].active) {
            count++;
        }
    }
    for (uint32_t i = 0; i < g_dm.acpi_match_rule_count; ++i) {
        if (g_dm.acpi_match_rules[i].active) {
            count++;
        }
    }
    return count;
}

static int ensure_fs_endpoint(void) {
    if (g_dm.fs_endpoint >= 0) {
        return 0;
    }
    g_dm.fs_endpoint = wasmos_svc_lookup(g_dm.proc_endpoint, g_dm.reply_endpoint, "fs.vfs", 1);
    if (g_dm.fs_endpoint < 0) {
        g_dm.fs_endpoint = wasmos_svc_lookup(g_dm.proc_endpoint, g_dm.reply_endpoint, "fs", 1);
    }
    return (g_dm.fs_endpoint >= 0) ? 0 : -1;
}

/* The rule file's text, for whichever of the two loaders runs; they never
 * overlap. Static rather than on the stack: the guest stack is small, and the
 * read needs one byte past the cap to tell a file that fits from one that does
 * not, plus the NUL. */
static char g_rule_text[DEVMGR_RULE_TEXT_CAP + 2];

/* The rules read in flight: a FS_IPC_READ_PATH_REQ of the libsys fs layer's
 * callback form on g_dm_rules_loop's fs channel (wasmos/libsys.h, "The libsys
 * fs layer"), reading the init or the system rule file into g_rule_text. One runs
 * at a time, which keeps the two loaders from overlapping on g_rule_text.
 * `which` is DM_RULES_READ_INIT or DM_RULES_READ_SYSTEM while one is in flight or
 * ended but not taken, DM_RULES_READ_NONE otherwise. */
#define DM_RULES_READ_NONE 0u
#define DM_RULES_READ_INIT 1u
#define DM_RULES_READ_SYSTEM 2u
static wasmos_sys_wasm_fs_request_t g_dm_rules_req;
static struct {
    uint8_t which;
    uint8_t done;   /* it ended: status and len hold its outcome */
    int32_t status; /* 0, or the code it ended with */
    int32_t len;    /* bytes read into g_rule_text */
} g_dm_rules_read;

static void dm_rules_read_done(void* user, wasmos_sys_wasm_fs_request_t* request, int32_t status) {
    (void)user;
    g_dm_rules_read.done = 1;
    g_dm_rules_read.status = status;
    g_dm_rules_read.len = status == 0 ? (int32_t)request->reply.arg0 : 0;
}

/* Start reading the rule file at `path` for loader `which`: at most
 * DEVMGR_RULE_TEXT_CAP + 1 bytes, the byte past the cap telling a file that
 * fits from one that does not (READ_PATH returns at most result_max bytes,
 * docs/architecture/33-completion-ports.md, "Completion encoding"). Returns 0
 * once it is in flight, or the fs layer's refusal. */
static int32_t dm_rules_read_start(uint8_t which, const char* path) {
    if (g_dm_rules_read.which != DM_RULES_READ_NONE) {
        return WASMOS_AGAIN;
    }
    const int32_t rc = wasmos_sys_wasm_fs_path_send_cb(&g_dm_rules_loop,
                                                       &g_dm_rules_req,
                                                       g_dm.fs_endpoint,
                                                       FS_IPC_READ_PATH_REQ,
                                                       path,
                                                       0,
                                                       g_rule_text,
                                                       DEVMGR_RULE_TEXT_CAP + 1u,
                                                       dm_rules_read_done,
                                                       0);
    if (rc == 0) {
        g_dm_rules_read.which = which;
        g_dm_rules_read.done = 0;
    }
    return rc;
}

/* The outcome of loader `which`'s read once it has ended: 1 with *status (0,
 * or the code it ended with) and the text NUL-terminated after *len bytes in
 * g_rule_text, and the read taken; 0 while it is in flight or not this
 * loader's. Takes what the rules loop has without parking on it: the idle
 * loop's housekeeping wait brings the next look while a read is in flight. */
static int dm_rules_read_take(uint8_t which, int32_t* status, int32_t* len) {
    if (g_dm_rules_read.which != which) {
        return 0;
    }
    if (!g_dm_rules_read.done) {
        (void)wasmos_sys_event_loop_drain(&g_dm_rules_loop, 8);
    }
    if (!g_dm_rules_read.done) {
        return 0;
    }
    g_dm_rules_read.which = DM_RULES_READ_NONE;
    *status = g_dm_rules_read.status;
    *len = g_dm_rules_read.len;
    if (*status == 0 && (*len < 0 || *len > (int32_t)DEVMGR_RULE_TEXT_CAP + 1)) {
        *status = WASMOS_ERR_FS_IO; /* more than asked for: not the file's text */
    }
    g_rule_text[*status == 0 ? *len : 0] = '\0';
    return 1;
}

/* Whether a rules read is in flight or ended but not taken. */
static int dm_rules_read_busy(void) {
    return g_dm_rules_read.which != DM_RULES_READ_NONE;
}

/* Cuts the text read from `path` to what can be parsed and says so when the
 * file did not fit. Returns the parsed length; the text is NUL-terminated. */
static uint32_t rules_text_take(const char* path, int32_t read_len) {
    char msg[160];
    int truncated = 0;
    uint32_t len = dm_rules_text_usable(g_rule_text, read_len, DEVMGR_RULE_TEXT_CAP, &truncated);
    if (truncated) {
        snprintf(msg,
                 sizeof(msg),
                 "[device-manager] %s exceeds %u bytes; rules past byte %u are not loaded\n",
                 path,
                 (unsigned)DEVMGR_RULE_TEXT_CAP,
                 (unsigned)len);
        console_write(msg);
    }
    return len;
}

/* Whether the system rules are due: /wasmos, which holds them, is mounted, and
 * so is /boot, whose bootstrap rule loading them would drop from the table
 * before it ran (DEVMGR_RULES_SYSTEM_ROOT). */
static int dm_system_rules_due(void) {
    return g_dm.system_mount_ready && g_dm.boot_mount_ready;
}

static void kick_system_rules_read_async(void) {
    char path[96];
    if (g_dm.rules_system_loaded || dm_rules_read_busy()) {
        return;
    }
    if (g_dm.rules_system_retry_delay > 0) {
        g_dm.rules_system_retry_delay--;
        return;
    }
    if (!dm_system_rules_due()) {
        return;
    }
    if (ensure_fs_endpoint() != 0) {
        return;
    }
    path[0] = '\0';
    str_copy(path, sizeof(path), DEVMGR_RULES_SYSTEM_ROOT);
    wasmos_sys_str_append(path, sizeof(path), "/");
    wasmos_sys_str_append(path, sizeof(path), DEVMGR_RULE_FILE);
    if (dm_rules_read_start(DM_RULES_READ_SYSTEM, path) != 0) {
        g_dm.rules_system_loaded = 1;
        g_dm.rules_system_active = 0;
        console_write("[device-manager] system rules request send failed; skipping\n");
    }
}

/* A rule set larger than its table: the rules past the table never match, so
 * the boot log says how many were left out. */
static void dm_report_dropped_rules(const char* kind, uint32_t dropped) {
    if (dropped == 0u) {
        return;
    }
    (void)printf("[device-manager] %u %s rule(s) did not fit the rule table and were ignored\n",
                 (unsigned)dropped,
                 kind);
}

static void poll_system_rules_async(void) {
    int32_t read_len = 0;
    int32_t status = 0;
    char* text = g_rule_text;
    char msg[128];
    if (!dm_rules_read_take(DM_RULES_READ_SYSTEM, &status, &read_len)) {
        return;
    }
    if (status != 0) {
        if (g_dm.rules_system_failures < 255u) {
            g_dm.rules_system_failures++;
        }
        if (g_dm.rules_system_failures >= 8u) {
            g_dm.rules_system_loaded = 1;
            g_dm.rules_system_active = 0;
            console_write("[device-manager] system rules unavailable; using bootstrap rules\n");
            return;
        }
        g_dm.rules_system_retry_delay = 64;
        return;
    }
    g_dm.rules_system_failures = 0;
    (void)rules_text_take(DEVMGR_RULES_SYSTEM_ROOT "/" DEVMGR_RULE_FILE, read_len);
    dm_rules_load_always_spawn(&g_dm, text);
    dm_rules_load_block_fs(&g_dm, text);
    dm_report_dropped_rules("pci", dm_rules_load_pci_match(&g_dm, text));
    dm_records_clear_rule_state(1, 0);
    /* Loading rules dropped every cached module descriptor. Refetching them
     * takes blocking requests, which must not run here: a rule spawn may be in
     * flight, and draining the reply endpoint under it corrupts
     * active_rule_spawn_* state. Mark it and let the spawn-quiescent point in
     * initialize() do the work. */
    g_dm.pci_rule_meta_dirty = 1;
    dm_report_dropped_rules("acpi", dm_rules_load_acpi_match(&g_dm, text));
    dm_records_clear_rule_state(0, 1);
    g_dm.rules_system_active = count_loaded_active_rules();
    if (g_dm.always_spawn_rule_count > 0) {
        console_write("[device-manager] system rules loaded always_spawn\n");
        queue_always_spawn_rules();
        queue_block_fs_rule_spawns();
    }
    if (g_dm.pci_match_rule_count > 0) {
        console_write("[device-manager] system rules loaded pci_match\n");
    }
    if (g_dm.block_fs_rule_count > 0) {
        console_write("[device-manager] system rules loaded block_fs\n");
        queue_block_fs_rules_for_known_devices();
    }
    if (g_dm.acpi_match_rule_count > 0) {
        console_write("[device-manager] system rules loaded acpi_match\n");
        queue_acpi_match_rule_spawns();
    }
    g_dm.rules_system_loaded = 1;
    snprintf(msg,
             sizeof(msg),
             "[device-manager] loaded system rules: %d active\n",
             (int)g_dm.rules_system_active);
    console_write(msg);
}

static void load_rules_if_available(void) {
    if (!g_dm.rules_init_loaded) {
        char path[96];
        char* text = g_rule_text;
        int32_t read_len = 0;
        int32_t status = WASMOS_AGAIN;
        path[0] = '\0';
        str_copy(path, sizeof(path), DEVMGR_RULES_INIT_ROOT);
        wasmos_sys_str_append(path, sizeof(path), "/");
        wasmos_sys_str_append(path, sizeof(path), DEVMGR_RULE_FILE);
        /* Read asynchronously: started on one pass and taken on a later one,
         * once it has ended (WASMOS_AGAIN until then). A read that cannot even
         * start counts as a failed one. */
        if (!dm_rules_read_busy()) {
            status = ensure_fs_endpoint() != 0 ? WASMOS_ERR_FS_NOT_READY
                                               : dm_rules_read_start(DM_RULES_READ_INIT, path);
            if (status == 0) {
                status = WASMOS_AGAIN;
            }
        } else if (!dm_rules_read_take(DM_RULES_READ_INIT, &status, &read_len)) {
            status = WASMOS_AGAIN;
        }
        if (status == 0) {
            (void)rules_text_take(path, read_len);
            g_dm.rules_init_loaded = 1;
            g_dm.rules_init_active = dm_rules_count_active(text);
            dm_rules_load_always_spawn(&g_dm, text);
            dm_rules_load_block_fs(&g_dm, text);
            dm_report_dropped_rules("pci", dm_rules_load_pci_match(&g_dm, text));
            dm_records_clear_rule_state(1, 0);
            /* Loading rules dropped every cached module descriptor. Refetching them
             * takes blocking requests, which must not run here: a rule spawn may be in
             * flight, and draining the reply endpoint under it corrupts
             * active_rule_spawn_* state. Mark it and let the spawn-quiescent point in
             * initialize() do the work. */
            g_dm.pci_rule_meta_dirty = 1;
            dm_report_dropped_rules("acpi", dm_rules_load_acpi_match(&g_dm, text));
            dm_records_clear_rule_state(0, 1);
            if (g_dm.always_spawn_rule_count > 0) {
                console_write("[device-manager] init rules loaded always_spawn\n");
                queue_always_spawn_rules();
                queue_block_fs_rule_spawns();
            }
            if (g_dm.pci_match_rule_count > 0) {
                console_write("[device-manager] init rules loaded pci_match\n");
            }
            if (g_dm.block_fs_rule_count > 0) {
                console_write("[device-manager] init rules loaded block_fs\n");
                queue_block_fs_rules_for_known_devices();
            }
            if (g_dm.acpi_match_rule_count > 0) {
                console_write("[device-manager] init rules loaded acpi_match\n");
                queue_acpi_match_rule_spawns();
            }
        } else if (status != WASMOS_AGAIN && !g_dm.rules_init_fail_logged) {
            g_dm.rules_init_fail_logged = 1;
            console_write("[device-manager] init rules read failed (will retry)\n");
        }
    }
    kick_system_rules_read_async();
    poll_system_rules_async();
}

static int proc_running(const char* name) {
    int32_t count = wasmos_proc_count();
    if (count <= 0) {
        return 0;
    }
    if (count > 64) {
        count = 64;
    }
    for (int32_t i = 0; i < count; ++i) {
        char buf[32];
        buf[0] = '\0';
        int32_t pid = wasmos_proc_info(i, addr_cast(int32_t, buf), (int32_t)sizeof(buf));
        if (pid <= 0) {
            continue;
        }
        if (wasmos_sys_streq(buf, name)) {
            return 1;
        }
    }
    return 0;
}

static int module_index_by_name(const char* name) {
    int32_t scan_limit = g_dm.module_count;
    if (!name) {
        return -1;
    }
    if (scan_limit <= 0) {
        /* Fallback when module.count startup binding is unavailable/malformed. */
        scan_limit = 64;
    }
    for (int32_t i = 0; i < scan_limit; ++i) {
        char buf[32];
        buf[0] = '\0';
        if (wasmos_boot_module_name(i, addr_cast(int32_t, buf), (int32_t)sizeof(buf)) < 0) {
            continue;
        }
        if (wasmos_sync_user_read(addr_cast(int32_t, buf), (int32_t)sizeof(buf)) != 0) {
            continue;
        }
        if (wasmos_sys_streq(buf, name)) {
            return i;
        }
    }
    return -1;
}

static void hw_scan_acpi(void) {
    acpi_rsdp_t rsdp;
    uint32_t length = 0;
    int32_t rc = wasmos_acpi_rsdp_info(
        addr_cast(int32_t, &rsdp), addr_cast(int32_t, &length), (int32_t)sizeof(rsdp));
    if (rc != 0) {
        console_write("[device-manager] ACPI RSDP not found\n");
        return;
    }
    if (wasmos_sync_user_read(addr_cast(int32_t, &length), (int32_t)sizeof(length)) != 0 ||
        wasmos_sync_user_read(addr_cast(int32_t, &rsdp), (int32_t)sizeof(rsdp)) != 0) {
        console_write("[device-manager] ACPI sync failed\n");
        return;
    }
    if (length < 20) {
        console_write("[device-manager] ACPI RSDP too small\n");
        return;
    }
    if (!(rsdp.signature[0] == 'R' && rsdp.signature[1] == 'S' && rsdp.signature[2] == 'D' &&
          rsdp.signature[3] == ' ' && rsdp.signature[4] == 'P' && rsdp.signature[5] == 'T' &&
          rsdp.signature[6] == 'R' && rsdp.signature[7] == ' ')) {
        console_write("[device-manager] ACPI RSDP signature mismatch\n");
        return;
    }
    console_write("[device-manager] ACPI RSDP ok\n");
}

static int dm_spawn_sync_call(int32_t msg_type, int32_t arg0, int32_t arg1, int32_t arg2,
                              int32_t arg3) {
    wasmos_ipc_message_t resp;
    /* TODO(#1032): a synchronous exchange with the process manager
     * (dm_ipc_call); the device manager serves only its query and sysfs
     * endpoints until it ends. */
    if (dm_ipc_call(g_dm.proc_endpoint,
                    g_dm.reply_endpoint,
                    msg_type,
                    g_dm.request_id++,
                    arg0,
                    arg1,
                    arg2,
                    arg3,
                    &resp,
                    DM_SPAWN_SYNC_POLL_MAX) != 0) {
        return -1;
    }
    return resp.type == PROC_IPC_RESP ? 0 : -1;
}

static int hw_spawn_driver_index(int32_t index) {
    if (index < 0) {
        return -1;
    }
    return dm_spawn_sync_call(PROC_IPC_SPAWN_SYNC, index, DM_SPAWN_TIMEOUT_MS, 0, 0);
}

/* Interrupt grants. A record's hint of DM_IRQ_HINT_NONE names no interrupt; a
 * PCI driver's grant is dm_pci_irqs (device_manager_unit.c). An interrupt is granted only
 * with DEVMGR_CAP_IRQ in the caps' cap_flags, which every caller sets first:
 * the kernel refuses an interrupt grant without it, and a driver that declares
 * no interrupt (virtio_serial raises none) must not be handed one. */

static void caps_irqs_none(spawn_caps_t* caps) {
    caps->irq_count = 0;
}

static void caps_irqs_one(spawn_caps_t* caps, uint32_t irq) {
    caps_irqs_none(caps);
    if ((caps->cap_flags & DEVMGR_CAP_IRQ) != 0u) {
        caps->irqs[0] = irq;
        caps->irq_count = 1;
    }
}

static void caps_irqs_from_hint(spawn_caps_t* caps, uint32_t hint) {
    if (hint == DM_IRQ_HINT_NONE) {
        caps_irqs_none(caps);
    } else {
        caps_irqs_one(caps, hint);
    }
}

/* What a driver is actually granted is otherwise invisible: the driver addresses
 * its device by region index and never learns the ports, and a capability
 * refusal surfaces far from here. One line at the point of decision makes a
 * mis-granted window obvious in a boot log instead of a mystery later. */
static void log_spawn_grant(const char* what, const spawn_caps_t* caps) {
    char irqs[48];
    int n = 0;
    irqs[0] = '\0';
    for (uint32_t i = 0; i < caps->irq_count && n >= 0 && (uint32_t)n < sizeof(irqs); ++i) {
        n += snprintf(
            irqs + n, sizeof(irqs) - (uint32_t)n, "%s%u", i ? "," : "", (unsigned)caps->irqs[i]);
    }
    (void)printf("[device-manager] grant %s irqs=[%s] caps=%X windows=%u\n",
                 what,
                 irqs,
                 (unsigned)caps->cap_flags,
                 (unsigned)(caps->region_count ? caps->region_count : 1u));
    if (caps->region_count == 0u) {
        (void)printf("[device-manager]   io[0] %04X-%04X\n",
                     (unsigned)caps->io_port_min,
                     (unsigned)caps->io_port_max);
        return;
    }
    for (uint32_t i = 0; i < caps->region_count; ++i) {
        const wasmos_region_grant_t* g = &caps->regions[i];
        if (g->kind == WASMOS_REGION_GRANT_IO) {
            (void)printf("[device-manager]   io[%u] %04X-%04X\n",
                         (unsigned)i,
                         (unsigned)g->base,
                         (unsigned)(g->base + g->length - 1u));
        } else {
            (void)printf("[device-manager]   mmio[%u] %08X%08X+%X\n",
                         (unsigned)i,
                         (unsigned)(g->base >> 32),
                         (unsigned)(g->base & 0xFFFFFFFFu),
                         (unsigned)g->length);
        }
    }
}

/* Large enough for either payload that crosses to process-manager: a module
 * metadata descriptor, or a spawn-caps descriptor with its trailing arrays. */
#define DM_PM_BUFFER_BYTES 256u

/* One transfer buffer shared with process-manager for the life of the service,
 * granted R|W: PM writes module metadata into it and reads spawn-caps
 * descriptors out of it. Everything crossing to PM goes through the buffer
 * object rather than a raw pointer, because PM cannot resolve a WARP linear
 * memory offset -- see the note in pm_handle_spawn_caps_v2. */
static int32_t g_dm_meta_bid = -1;
static int32_t g_dm_meta_borrow = -1;

static int32_t dm_pm_buffer(void) {
    if (g_dm_meta_bid >= 0) {
        return g_dm_meta_bid;
    }
    g_dm_meta_bid = wasmos_xfer_buffer_acquire((int32_t)DM_PM_BUFFER_BYTES);
    if (g_dm_meta_bid < 0) {
        return -1;
    }
    g_dm_meta_borrow = wasmos_xfer_buffer_borrow(
        g_dm.proc_endpoint, g_dm_meta_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (g_dm_meta_borrow < 0) {
        (void)wasmos_xfer_buffer_release(g_dm_meta_bid);
        g_dm_meta_bid = -1;
        return -1;
    }
    return g_dm_meta_bid;
}

/* Descriptor payload for a spawn carrying more than one window. A byte buffer
 * rather than a struct, because the trailing arrays are sized by their USED
 * counts: process-manager locates the DMA windows at
 * header + region_count * sizeof(grant), so a fixed-size member array would
 * put them at the wrong offset. Static because PM reads it out of this process's
 * linear memory by pointer, after this function returns. */
static uint8_t g_dm_caps_payload[sizeof(wasmos_spawn_caps_v2_t) +
                                 (WASMOS_REGION_LIMIT * sizeof(wasmos_region_grant_t)) +
                                 sizeof(wasmos_dma_window_t)];

/* Spawn with the windows the driver declared. The packed-arg opcodes are out of
 * argument slots, so a driver needing more than one goes through the descriptor
 * form, with arg3 asking for the same sync ready-wait. */
static int hw_spawn_driver_index_caps_v2(int32_t index, const spawn_caps_t* caps) {
    int32_t payload_size = dm_caps_v2_encode(caps, g_dm_caps_payload, sizeof(g_dm_caps_payload));
    if (payload_size < 0) {
        return -1;
    }
    if (dm_pm_buffer() < 0 ||
        wasmos_xfer_buffer_write(g_dm_meta_bid, g_dm_caps_payload, (int32_t)payload_size, 0) != 0) {
        return -1;
    }
    return dm_spawn_sync_call(PROC_IPC_SPAWN_CAPS_V2,
                              index,
                              g_dm_meta_bid,
                              (int32_t)payload_size,
                              (int32_t)DM_SPAWN_TIMEOUT_MS);
}

/* Spawn a boot module with a capability grant. Every grant travels in the
 * descriptor form (PROC_IPC_SPAWN_CAPS_V2): the packed opcodes that carried a
 * single window and an interrupt mask in argument words are retired.
 * TODO: pci-bus and acpi-bus are spawned by module index here; spawning them
 * by path (PROC_IPC_SPAWN_WATCHED) would retire the index-based form too, but
 * needs device-manager's synchronous spawn calls turned into deferred ones
 * (#217). */
static int hw_spawn_driver_index_caps(int32_t index, const spawn_caps_t* caps) {
    char what[24];
    if (!caps) {
        return hw_spawn_driver_index(index);
    }
    if (index < 0) {
        return -1;
    }
    (void)snprintf(what, sizeof(what), "module=%d", (int)index);
    log_spawn_grant(what, caps);
    return hw_spawn_driver_index_caps_v2(index, caps);
}

static int hw_spawn_driver_path(const char* path) {
    uint32_t path_len = 0;
    if (!path || path[0] == '\0') {
        return -1;
    }
    while (path[path_len]) {
        path_len++;
    }
    if (path_len == 0 || path_len > 95u) {
        return -1;
    }
    /* Owner-push spawn: PM reads the caller's buffer via ownership. */
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)path_len);
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_write(bid, path, (int32_t)path_len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    int rc = dm_spawn_sync_call(
        PROC_IPC_SPAWN_PATH_SYNC,
        PROC_SPAWN_PATH_FLAG_AUTOREAP, /* reap one-shot enumerators (pci/acpi) on exit */
        (int32_t)(((uint32_t)bid << 12) | (path_len & 0xFFFu)),
        0,
        DM_SPAWN_TIMEOUT_MS);
    (void)wasmos_xfer_buffer_release(bid);
    return rc;
}

/* Spawn a driver from a path with arguments -- `args` is their text, which
 * becomes the argument list the driver receives (wasmos/args.h) -- and no
 * capability grant (PROC_IPC_SPAWN_PATH_SYNC with args_len), auto-reaped on
 * exit as one-shot enumerators must be. */
static int hw_spawn_driver_path_args(const char* path, const char* args) {
    char list[DM_RULE_SPAWN_ARGS_MAX];
    int32_t list_len = wasmos_args_from_text(args, list, sizeof(list));
    uint32_t path_len = 0;
    uint32_t args_len;
    if (!path || path[0] == '\0' || list_len < 0) {
        return -1;
    }
    args_len = (uint32_t)list_len;
    while (path[path_len]) {
        path_len++;
    }
    if (path_len == 0 || path_len > 95u) {
        return -1;
    }
    /* Owner-push spawn: PM reads the caller's buffer via ownership. */
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)(path_len + args_len + 1u));
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_write(bid, path, (int32_t)path_len, 0) != 0 ||
        (args_len > 0u &&
         wasmos_xfer_buffer_write(bid, list, (int32_t)args_len, (int32_t)path_len) != 0)) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    int rc = dm_spawn_sync_call(PROC_IPC_SPAWN_PATH_SYNC,
                                PROC_SPAWN_PATH_FLAG_AUTOREAP,
                                (int32_t)(((uint32_t)bid << 12) | (path_len & 0xFFFu)),
                                (int32_t)args_len,
                                DM_SPAWN_TIMEOUT_MS);
    (void)wasmos_xfer_buffer_release(bid);
    return rc;
}

/* What a block-filesystem driver is told about the device it was spawned for.
 *
 * TWO tokens, and only these two. `id=` is the address: the canonical id the
 * backend published, which the driver fingerprints to get the `block` class
 * instance that backend registered under, and off whose descriptor it reads the
 * backend and unit it wants for itself. `driver=` and `unit=` used to travel
 * alongside and were dead weight -- a unit is backend-local, so `unit=0` alone
 * names a different disk on every backend that has one, and a partition
 * publishes under its disk's unit so it does not even name a volume. One place
 * spells a disk, and it is the publisher.
 *
 * `mount=` is the rule's decision about WHERE the volume goes, delivered at
 * spawn. It travels here rather than being fetched back from this service
 * afterwards because the rule that chose it is the rule doing the spawning; a
 * query keyed on anything less than the full identity -- as the retired
 * DEVMGR_QUERY_BLOCK_MOUNT_REQ was, keyed on the unit -- cannot tell two volumes
 * on one disk apart.
 *
 * Only /boot is spawned this way now; every other block filesystem is mounted
 * through fs-manager, which builds the same two tokens itself.
 *
 * Refuses rather than truncates: a truncated id fingerprints to a different
 * value than the backend registered, so the filesystem would search forever for
 * an instance that does not exist, and a truncated mount path puts a volume
 * somewhere nobody asked for. */
static int build_block_fs_spawn_args(const char* canonical_id, const char* mount, char* out,
                                     uint32_t out_cap) {
    int n = 0;
    if (!out || out_cap == 0u || !canonical_id || canonical_id[0] == '\0' || !mount ||
        mount[0] == '\0') {
        return -1;
    }
    /* The mount path is quoted where it needs to be: the text becomes the
     * driver's argument list, where `mount=<path>` is one argument. */
    char mount_arg[DM_RULE_SPAWN_ARGS_MAX];
    n = snprintf(mount_arg, sizeof(mount_arg), "mount=%s", mount);
    if (n <= 0 || (uint32_t)n >= sizeof(mount_arg)) {
        return -1;
    }
    n = snprintf(out, out_cap, "id=%s", canonical_id);
    if (n <= 0 || (uint32_t)n >= out_cap) {
        return -1;
    }
    n = wasmos_args_quote_append(out, out_cap, (uint32_t)n, mount_arg);
    return n < 0 ? -1 : n;
}

static int build_pci_spawn_args(const pci_device_record_t* rec, char* out, uint32_t out_cap) {
    int n = 0;
    if (!rec || !out || out_cap == 0u) {
        return -1;
    }
    n = snprintf(out,
                 out_cap,
                 "pci=%02X:%02X.%02X vendor=%04X device=%04X io=%04X irq=%02X",
                 (unsigned)rec->bus,
                 (unsigned)rec->device,
                 (unsigned)rec->function,
                 (unsigned)rec->vendor_id,
                 (unsigned)rec->device_id,
                 (unsigned)rec->io_port_base,
                 (unsigned)(rec->irq_hint == DM_IRQ_HINT_NONE ? 0xFFu : rec->irq_hint));
    if (n <= 0 || (uint32_t)n >= out_cap) {
        return -1;
    }
    return n;
}

/* Resolve a rule's RUN+= target to a boot-module index, without spawning
 * anything.  Tries the path as an initfs module, then the basename with the
 * extension stripped, then that basename with underscores turned into dashes
 * (manifest names use dashes where file names use underscores).  Returns the
 * index, or -1 when the rule names something not among the boot modules -- which
 * a caller may legitimately handle by loading it from /wasmos instead. */
static int32_t rule_module_index(const char* rule_path) {
    int32_t module_index = -1;
    if (!rule_path || rule_path[0] == '\0' || rule_path[0] == '/') {
        return -1;
    }
    if (query_module_meta_by_path(rule_path, PROC_MODULE_SOURCE_INITFS, &module_index) == 0 &&
        module_index >= 0) {
        return module_index;
    }
    const char* tail = rule_path;
    char name[32];
    uint32_t n = 0;
    for (uint32_t i = 0; rule_path[i] != '\0'; ++i) {
        if (rule_path[i] == '/') {
            tail = &rule_path[i + 1];
        }
    }
    while (tail[n] && tail[n] != '.' && n + 1u < sizeof(name)) {
        name[n] = tail[n];
        n++;
    }
    name[n] = '\0';
    if (name[0] == '\0') {
        return -1;
    }
    module_index = module_index_by_name(name);
    if (module_index < 0) {
        for (uint32_t i = 0; name[i]; ++i) {
            if (name[i] == '_') {
                name[i] = '-';
            }
        }
        module_index = module_index_by_name(name);
    }
    return module_index;
}

static int hw_spawn_rule_target(const char* rule_path) {
    int32_t module_index = -1;
    if (!rule_path || rule_path[0] == '\0') {
        return -1;
    }
    if (rule_path[0] == '/') {
        return hw_spawn_driver_path(rule_path);
    }
    module_index = rule_module_index(rule_path);
    if (module_index < 0) {
        /* A package that is not an initfs module lives on the system volume. */
        char system_path[96];
        system_path[0] = '\0';
        str_copy(system_path, sizeof(system_path), DEVMGR_SYSTEM_PREFIX);
        wasmos_sys_str_append(system_path, sizeof(system_path), rule_path);
        if (hw_spawn_driver_path(system_path) == 0) {
            return 0;
        }
        return hw_spawn_driver_path(rule_path);
    }
    return hw_spawn_driver_index(module_index);
}

/* Spawn a rule's target, carrying startup arguments.
 *
 * Startup args ride only on the PATH spawn opcode, never on the index one, so a
 * rule that has something to tell its driver must name the package by path.
 * A relative rule path is tried under /init/ first and /wasmos/ second, the
 * same order and for the same reason as the capability-carrying spawn: a
 * boot-time package lives in the initfs, and /wasmos is the volume a storage
 * driver has to bring up before anything can be read from it.
 *
 * No capabilities are granted. A boot rule targets no device, so there is nothing
 * to grant -- what it can carry is a mount, which is placement rather than
 * permission. */
static int hw_spawn_rule_target_args(const char* rule_path, const char* args) {
    char candidate[104];

    if (!rule_path || rule_path[0] == '\0') {
        return -1;
    }
    if (!args || args[0] == '\0') {
        return hw_spawn_rule_target(rule_path);
    }
    if (rule_path[0] == '/') {
        return hw_spawn_driver_path_args(rule_path, args);
    }
    candidate[0] = '\0';
    str_copy(candidate, sizeof(candidate), "/init/");
    wasmos_sys_str_append(candidate, sizeof(candidate), rule_path);
    if (hw_spawn_driver_path_args(candidate, args) == 0) {
        return 0;
    }
    candidate[0] = '\0';
    str_copy(candidate, sizeof(candidate), DEVMGR_SYSTEM_PREFIX);
    wasmos_sys_str_append(candidate, sizeof(candidate), rule_path);
    return hw_spawn_driver_path_args(candidate, args);
}

static int query_module_meta_by_path(const char* path, uint32_t source, int32_t* out_index) {
    uint32_t path_len = 0;
    wasmos_ipc_message_t resp;
    if (!path || !out_index) {
        return -1;
    }
    *out_index = -1;
    while (path[path_len] != '\0') {
        path_len++;
    }
    if (path_len == 0 || path_len > 95u) {
        return -1;
    }
    /* Owner-push: PM reads the caller's buffer via ownership; pack bid+path_len. */
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)path_len);
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_write(bid, path, (int32_t)path_len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    /* TODO(#1032): a synchronous exchange with the process manager
     * (dm_ipc_call); the device manager serves only its query and sysfs
     * endpoints until it ends. */
    if (dm_ipc_call(g_dm.proc_endpoint,
                    g_dm.reply_endpoint,
                    PROC_IPC_MODULE_META_PATH,
                    g_dm.request_id++,
                    0,
                    (int32_t)(((uint32_t)bid << 12) | (path_len & 0xFFFu)),
                    (int32_t)source,
                    0,
                    &resp,
                    128) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    (void)wasmos_xfer_buffer_release(bid);
    if (resp.type != PROC_IPC_RESP) {
        return -1;
    }
    *out_index = resp.arg0;
    return (*out_index >= 0) ? 0 : -1;
}

/* The context that sent `msg`: the owner of its source endpoint, which the
 * kernel answers and no sender can claim for another. A record's publisher. */
static uint32_t dm_sender_context(const wasmos_ipc_message_t* msg) {
    return (uint32_t)wasmos_ipc_endpoint_owner(msg->source);
}

/* A publication the record table refused: an identity another live publisher
 * holds or an unusable one (packed devmgr codes), or a table that cannot grow
 * (a transport status, dm_record_publish). The publication is dropped. */
static void dm_log_unrecorded(const char* identity, int32_t status) {
    char line[224];
    (void)snprintf(line,
                   sizeof(line),
                   "[device-manager] %s not recorded: %s\n",
                   identity && identity[0] ? identity : "(no identity)",
                   WASMOS_ERR_DOMAIN_OF(status) != 0
                       ? wasmos_error_code_name((wasmos_error_code_t)status)
                       : "the record table cannot grow");
    console_write(line);
}

/* dm_record_publish, logging the adoption of an orphan: a restarted publisher
 * taking back a record its predecessor left, so nothing is stopped or
 * re-matched (docs/architecture/43-device-lifecycle.md, "Publication and
 * Removal"). */
static dm_record_t* dm_publish(uint32_t kind, const char* identity, uint32_t publisher,
                               int* created, int32_t* status) {
    const dm_record_t* prior = dm_record_find(kind, identity);
    const int was_orphan = prior && prior->orphaned;
    dm_record_t* record = dm_record_publish(kind, identity, publisher, created, status);
    if (record && was_orphan) {
        char line[224];
        (void)snprintf(line,
                       sizeof(line),
                       "[device-manager] %s adopted by a restarted publisher (generation %u)\n",
                       identity,
                       (unsigned)dm_record_generation(record));
        console_write(line);
    }
    return record;
}

/* The smallest ordinal no other live ACPI record of `hid` holds: in acpi-bus's
 * namespace order at boot, the device's position among those of its _HID. */
static uint32_t dm_acpi_ordinal_for(const char* hid, const dm_record_t* self) {
    for (uint32_t n = 0;; ++n) {
        int taken = 0;
        for (dm_record_t* r = dm_record_next(DEVMGR_RECORD_KIND_ACPI, 0u); r;
             r = dm_record_next(DEVMGR_RECORD_KIND_ACPI, dm_record_generation(r))) {
            if (r != self && r->acpi_ordinal == n && strcmp(r->u.dev.hid, hid) == 0) {
                taken = 1;
                break;
            }
        }
        if (!taken) {
            return n;
        }
    }
}

/* Consume a wasmos_pci_device_desc_t published into a borrowed buffer
 * (DEVMGR_PUBLISH_DEVICE_DESC) by context `publisher`. The record's identity is
 * `pci:BB:DD.F`; republishing a function updates its record in place. The
 * io_port_base/mmio_hint fields are derived from BAR0 so the arg-packed match
 * and spawn paths keep working alongside the full BAR table. */
static void registry_add_from_desc(int32_t buffer_id, int32_t offset, int32_t size,
                                   uint32_t publisher) {
    wasmos_pci_device_desc_t desc;
    char identity[DEVMGR_IDENTITY_MAX];
    dm_record_t* record;
    pci_device_record_t* rec;
    int created = 0;
    int32_t status = WASMOS_OK;
    if (size < (int32_t)sizeof(desc) ||
        wasmos_xfer_buffer_read(buffer_id, &desc, (int32_t)sizeof(desc), offset) != 0) {
        console_write("[device-manager] device descriptor read failed\n");
        return;
    }
    if (desc.version != WASMOS_PCI_DEVICE_DESC_VERSION) {
        console_write("[device-manager] device descriptor version mismatch\n");
        return;
    }
    (void)snprintf(identity,
                   sizeof(identity),
                   "pci:%02x:%02x.%u",
                   (unsigned)desc.bus,
                   (unsigned)desc.device,
                   (unsigned)desc.function);
    record = dm_publish(DEVMGR_RECORD_KIND_PCI, identity, publisher, &created, &status);
    if (!record) {
        dm_log_unrecorded(identity, status);
        return;
    }
    rec = &record->u.dev;
    memset(rec, 0, sizeof(*rec));
    rec->bus = desc.bus;
    rec->device = desc.device;
    rec->function = desc.function;
    rec->class_code = desc.class_code;
    rec->subclass = desc.subclass;
    rec->prog_if = desc.prog_if;
    rec->vendor_id = desc.vendor_id;
    rec->device_id = desc.device_id;
    rec->irq_hint = desc.irq_line == 0xFFu ? DM_IRQ_HINT_NONE : desc.irq_line;
    rec->irq_pin = desc.irq_pin;
    rec->msi_cap_offset = desc.msi_cap_offset;
    rec->msix_cap_offset = desc.msix_cap_offset;
    for (uint32_t i = 0; i < WASMOS_PCI_BAR_COUNT; ++i) {
        rec->bars[i] = desc.bars[i];
    }
    if (desc.bars[0].kind == WASMOS_PCI_BAR_IO) {
        rec->io_port_base = (uint16_t)(desc.bars[0].base & 0xFFFFu);
    } else if (desc.bars[0].kind != WASMOS_PCI_BAR_NONE) {
        rec->mmio_hint = 1u;
    }
    dm_sysfs_publish(record);
    queue_block_fs_rule_spawns();
}

/* Add one ACPI device from a wasmos_acpi_device_desc_t that acpi-bus wrote at
 * `offset` in a buffer it owns and lent to this service. The record's identity
 * is `acpi:` and the descriptor's namespace path (version 2), which acpi-bus
 * never leaves empty; a descriptor without one is dropped. The payload is
 * marked bus 0xFF (not PCI); its windows become bars[] in the order acpi-bus
 * listed them, and io_port_base is the first I/O window, the base an ATTR{io}
 * rule names. A descriptor of another version is dropped rather than half
 * read. */
static void registry_add_from_acpi_desc(int32_t buffer_id, int32_t offset, int32_t size,
                                        uint32_t publisher) {
    wasmos_acpi_device_desc_t desc;
    char identity[DEVMGR_IDENTITY_MAX];
    dm_record_t* record;
    pci_device_record_t* rec;
    int created = 0;
    int32_t status = WASMOS_OK;
    if (size < (int32_t)sizeof(desc) ||
        wasmos_xfer_buffer_read(buffer_id, &desc, (int32_t)sizeof(desc), offset) != 0) {
        console_write("[device-manager] acpi descriptor read failed\n");
        return;
    }
    if (desc.version != WASMOS_ACPI_DEVICE_DESC_VERSION) {
        console_write("[device-manager] acpi descriptor version mismatch\n");
        return;
    }
    if (desc.path[0] == '\0' || desc.path[sizeof(desc.path) - 1u] != '\0') {
        console_write("[device-manager] acpi descriptor names no namespace path\n");
        return;
    }
    (void)snprintf(identity, sizeof(identity), "acpi:%s", desc.path);
    record = dm_publish(DEVMGR_RECORD_KIND_ACPI, identity, publisher, &created, &status);
    if (!record) {
        dm_log_unrecorded(identity, status);
        return;
    }
    rec = &record->u.dev;
    memset(rec, 0, sizeof(*rec));
    rec->bus = 0xFFu;
    rec->class_code = desc.class_code;
    rec->subclass = desc.subclass;
    rec->prog_if = desc.prog_if;
    rec->irq_hint = desc.irq == WASMOS_ACPI_NO_IRQ ? DM_IRQ_HINT_NONE : desc.irq;
    rec->acpi_flags = desc.flags;
    (void)str_copy_bytes(rec->hid,
                         sizeof(rec->hid),
                         (const uint8_t*)desc.hid,
                         strnlen(desc.hid, sizeof(desc.hid) - 1u));
    for (uint32_t i = 0; i < desc.window_count && i < WASMOS_REGION_LIMIT; ++i) {
        const wasmos_region_grant_t* w = &desc.windows[i];
        wasmos_pci_bar_t* bar = &rec->bars[i];
        bar->kind = w->kind == WASMOS_REGION_GRANT_IO ? WASMOS_PCI_BAR_IO : WASMOS_PCI_BAR_MEM64;
        bar->base = w->base;
        bar->size = w->length;
        if (bar->kind == WASMOS_PCI_BAR_IO && rec->io_port_base == 0u) {
            rec->io_port_base = (uint16_t)(w->base & 0xFFFFu);
        } else if (bar->kind != WASMOS_PCI_BAR_IO) {
            rec->mmio_hint = 1u;
        }
    }
    if (created) {
        record->acpi_ordinal = dm_acpi_ordinal_for(rec->hid, record);
    }
    dm_sysfs_publish(record);
    queue_block_fs_rule_spawns();
}

static void queue_always_spawn_rules(void) {
    for (uint32_t i = 0; i < g_dm.always_spawn_rule_count; ++i) {
        always_spawn_rule_t* rule = &g_dm.always_spawn_rules[i];
        if (!rule->active || rule->spawned) {
            continue;
        }
        rule->queued = 1;
    }
}

/* Walk pci_match_rules against the PCI records, in publication order; for the first unspawned
 * match, populate active_rule_spawn_* and set rule_spawn_pending=1.
 * Only one spawn is queued at a time; caller re-invokes after completion. */
static void queue_pci_match_rule_spawns(void) {
    /* A rule set was loaded and its drivers' metadata is not fetched again yet
     * (load_pci_rule_metadata runs at the spawn-quiescent point in initialize()
     * and re-drives this queue): every PCI rule would be armed without the
     * windows its driver declares. */
    if (g_dm.pci_rule_meta_dirty) {
        return;
    }
    for (uint32_t ri = 0; ri < g_dm.pci_match_rule_count; ++ri) {
        pci_match_rule_t* rule = &g_dm.pci_match_rules[ri];
        /* A rule whose driver is still being described waits: armed now, it
         * would spawn without the windows the driver declares. */
        if (!rule->active || rule->spawn_path[0] == '\0' || rule->meta_pending) {
            continue;
        }
        const uint32_t bit = 1u << ri;
        for (dm_record_t* record = dm_record_next(DEVMGR_RECORD_KIND_PCI, 0u); record;
             record = dm_record_next(DEVMGR_RECORD_KIND_PCI, dm_record_generation(record))) {
            const pci_device_record_t* rec = &record->u.dev;
            if (((record->pci_rules_spawned | record->pci_rules_given_up) & bit) != 0u) {
                continue;
            }
            if (!pci_rule_matches_record(rule, rec)) {
                continue;
            }
            /* Grant only the device's own resources: its I/O-port window and
             * IRQ line. DMA is NOT granted here — a DMA window is installed by
             * PM only when the driver's manifest declares the dma.buffer
             * capability (see pm_apply_spawn_caps). The device manager does not
             * hand out DMA windows per spawn path.
             *
             * A driver that declares its windows gets those instead of the
             * single io_port_base-derived guess, which cannot describe a device
             * whose registers are split across a fixed legacy range and a
             * firmware-assigned BAR. */
            g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
            if (rule->meta_valid && rule->meta.region_count > 0u) {
                /* The driver named its windows, so grant those and the
                 * capability set it declared -- not the single
                 * io_port_base-derived guess, which cannot describe a device
                 * whose registers are split across a fixed legacy range and a
                 * firmware-assigned BAR. */
                g_dm.active_rule_spawn_caps.cap_flags = rule->meta.cap_flags & 0xFFFFu;
                g_dm.active_rule_spawn_caps.dma_max_bytes = rule->meta.dma_budget_pages * 4096u;
                dm_pci_irqs(rec, &g_dm.active_rule_spawn_caps);
                if (dm_resolve_declared_regions(&rule->meta, rec, &g_dm.active_rule_spawn_caps) !=
                    0) {
                    /* A window the device cannot supply would leave the driver
                     * addressing different regions than it declared; it is
                     * not spawned for this device at all. */
                    (void)printf(
                        "[device-manager] declared regions unresolvable; not spawning %s\n",
                        rule->spawn_path);
                    record->pci_rules_given_up |= bit;
                    g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
                    continue;
                }
            } else if (rec->io_port_base != 0u) {
                g_dm.active_rule_spawn_caps.cap_flags = DEVMGR_CAP_IO_PORT | DEVMGR_CAP_IRQ;
                g_dm.active_rule_spawn_caps.io_port_min = rec->io_port_base;
                g_dm.active_rule_spawn_caps.io_port_max = (uint16_t)(rec->io_port_base + 0x3Fu);
                caps_irqs_from_hint(&g_dm.active_rule_spawn_caps, rec->irq_hint);
            }
            /* Carried only by the descriptor form; the kernel quiesces this
             * function when the driver ends (DEVMGR_CAP_PCI_FUNCTION). */
            g_dm.active_rule_spawn_caps.pci_function_valid = 1;
            g_dm.active_rule_spawn_caps.pci_function =
                (uint16_t)(((uint32_t)rec->bus << 8) | ((uint32_t)rec->device << 3) |
                           (uint32_t)rec->function);
            str_copy(g_dm.rule_spawn_path, sizeof(g_dm.rule_spawn_path), rule->spawn_path);
            g_dm.active_rule_fstype[0] = '\0';
            g_dm.rule_spawn_pending = 1;
            g_dm.rule_spawn_retries = 0;
            g_dm.active_rule_spawn_kind = RULE_SPAWN_KIND_PCI_MATCH;
            g_dm.active_rule_spawn_index = (int32_t)ri;
            g_dm.active_rule_spawn_generation = dm_record_generation(record);
            return;
        }
    }
}

static void queue_acpi_match_rule_spawns(void) {
    /* As for PCI rules: until the loaded rules' driver descriptors are asked
     * for, a rule would be armed without the DMA its driver declares. */
    if (g_dm.rule_spawn_pending || g_dm.pci_rule_meta_dirty) {
        return;
    }
    for (uint32_t ri = 0; ri < g_dm.acpi_match_rule_count; ++ri) {
        acpi_match_rule_t* rule = &g_dm.acpi_match_rules[ri];
        if (!rule->active || rule->spawn_path[0] == '\0' || rule->meta_pending) {
            continue;
        }
        const uint32_t bit = 1u << ri;
        for (dm_record_t* record = dm_record_next(DEVMGR_RECORD_KIND_ACPI, 0u); record;
             record = dm_record_next(DEVMGR_RECORD_KIND_ACPI, dm_record_generation(record))) {
            const pci_device_record_t* rec = &record->u.dev;
            if (((record->acpi_rules_spawned | record->acpi_rules_given_up) & bit) != 0u) {
                continue;
            }
            /* One driver per device however many rules select it: the
             * firmware's console UART can match both a rule for its port and a
             * rule for the console. */
            if (!dm_acpi_rule_matches(rule, rec) || record->acpi_rules_spawned != 0u) {
                continue;
            }
            /* From zero: the previous rule's ranges and PCI function are not
             * this device's. */
            g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
            dm_acpi_caps(rec, rule->meta_valid ? &rule->meta : 0, &g_dm.active_rule_spawn_caps);
            str_copy(g_dm.rule_spawn_path, sizeof(g_dm.rule_spawn_path), rule->spawn_path);
            g_dm.active_rule_fstype[0] = '\0';
            g_dm.rule_spawn_pending = 1;
            g_dm.rule_spawn_retries = 0;
            g_dm.active_rule_spawn_kind = RULE_SPAWN_KIND_ACPI_MATCH;
            g_dm.active_rule_spawn_index = (int32_t)ri;
            g_dm.active_rule_spawn_generation = dm_record_generation(record);
            return;
        }
    }
}

/* Evaluate all spawn rules in priority order and arm the first pending one.
 *
 * Only one spawn is in-flight at a time (rule_spawn_pending gate).  Priority:
 *   1. always_spawn  — unconditional; queued at startup by queue_always_spawn_rules
 *   2. pci_match     — first unspawned device/rule pair
 *   3. acpi_match    — first unspawned ACPI match
 *   4. block_fs      — filesystem drivers for known block devices
 *
 * Callers re-invoke after each spawn completes so lower-priority rules are
 * eventually processed without starving higher-priority ones. */
static void queue_block_fs_rule_spawns(void) {
    if (g_dm.rule_spawn_pending) {
        return;
    }
    for (uint32_t i = 0; i < g_dm.always_spawn_rule_count; ++i) {
        always_spawn_rule_t* rule = &g_dm.always_spawn_rules[i];
        if (!rule->active || !rule->queued || rule->spawned) {
            continue;
        }
        str_copy(g_dm.rule_spawn_path, sizeof(g_dm.rule_spawn_path), rule->spawn_path);
        str_copy(g_dm.active_rule_fstype, sizeof(g_dm.active_rule_fstype), rule->fstype);
        /* Clear the grant: active_rule_spawn_caps is one shared slot, and a
         * spawn must never inherit the capabilities resolved for a previous
         * one. An always-spawn rule targets no device and grants nothing. */
        g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
        g_dm.rule_spawn_pending = 1;
        g_dm.rule_spawn_retries = 0;
        g_dm.active_rule_spawn_kind = RULE_SPAWN_KIND_ALWAYS;
        g_dm.active_rule_spawn_index = (int32_t)i;
        return;
    }
    if (g_dm.rule_spawn_pending) {
        return;
    }
    queue_pci_match_rule_spawns();
    if (g_dm.rule_spawn_pending) {
        return;
    }
    queue_acpi_match_rule_spawns();
    if (g_dm.rule_spawn_pending) {
        return;
    }
    for (uint32_t i = 0; i < g_dm.block_fs_rule_count; ++i) {
        block_fs_rule_t* rule = &g_dm.block_fs_rules[i];
        if (!rule->active || !rule->queued || rule->spawned) {
            continue;
        }
        if (is_mount_already_active(rule->mount)) {
            rule->queued = 0;
            rule->spawned = 1;
            log_mount_already_active(rule->mount);
            continue;
        }
        str_copy(g_dm.rule_spawn_path, sizeof(g_dm.rule_spawn_path), rule->spawn_path);
        str_copy(g_dm.active_rule_fstype, sizeof(g_dm.active_rule_fstype), rule->fstype);
        /* Clear the grant: see the always-spawn path. A block-filesystem
         * driver reaches its device over IPC and needs no hardware window. */
        g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
        g_dm.rule_spawn_pending = 1;
        g_dm.rule_spawn_retries = 0;
        g_dm.active_rule_spawn_kind = RULE_SPAWN_KIND_BLOCK_FS;
        g_dm.active_rule_spawn_index = (int32_t)i;
        return;
    }
}

/* Queue every rule this device satisfies, and remember WHICH device satisfied
 * each -- the filesystem driver is told about the matched device, not about the
 * rule's pattern.
 *
 * This is the ONLY place a block rule is tested against a device, and both entry
 * points go through it: the walk over already-known devices and the publish
 * handler that runs when a live one arrives. A second copy of the predicate
 * would be free to disagree with this one about what a rule matches, and a
 * disagreement here mounts a filesystem on the wrong disk.
 *
 * Returns how many rules were queued. */
/* memcmp over a fixed run, as a named predicate: the matcher below reads as a
 * list of "does this disagree" tests and a raw memcmp inverts that sense. */
static int bytes_equal(const uint8_t* a, const uint8_t* b, uint32_t len) {
    for (uint32_t i = 0; i < len; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/* Does `rule` match the device `desc` describes?
 *
 * Every matcher is optional and an omitted one matches anything, so the test is
 * "nothing the rule named disagrees" rather than "everything matched". The
 * SUBSYSTEM is the exception: it is not a matcher but a partition of the device
 * space, and it always applies.
 *
 * That distinction is load-bearing. A partition reports the same backend and
 * unit as the disk beneath it -- `block:ata:0p1` is backend ata, unit 0, exactly
 * as `block:ata:0` is -- so before the subsystem existed a rule naming
 * (backend, unit) matched both, and which one a filesystem landed on depended
 * only on which record happened to be published first. */
static int block_rule_matches(const block_fs_rule_t* rule, const wasmos_block_descriptor_t* desc) {
    const int is_partition = desc->partition != 0u;
    /* A volume rule is matched against the VOLUME inventory, never against a
     * block device: the two describe different things and share only this rule
     * table. */
    if (rule->subsystem == (uint8_t)DEVMGR_BLOCK_SUBSYS_VOLUME) {
        return 0;
    }
    if (rule->subsystem == (uint8_t)DEVMGR_BLOCK_SUBSYS_PARTITION) {
        if (!is_partition) {
            return 0;
        }
    } else if (is_partition) {
        return 0;
    }

    if (rule->backend != (uint8_t)BLOCK_BACKEND_UNKNOWN &&
        rule->backend != (uint8_t)desc->backend) {
        return 0;
    }
    if (rule->unit != 0xFFu && rule->unit != (uint8_t)desc->unit) {
        return 0;
    }
    /* GUIDs compare as the RAW on-disk bytes both sides hold: the rule parser
     * converted the canonical text once at load time, so there is no encoding
     * step here and no second place to get the mixed-endian layout wrong. */
    if (rule->has_type_guid && !bytes_equal(rule->type_guid, desc->type_guid, 16u)) {
        return 0;
    }
    if (rule->has_part_guid && !bytes_equal(rule->part_guid, desc->part_guid, 16u)) {
        return 0;
    }
    if (rule->has_fs_type && rule->fs_type != desc->fs_type) {
        return 0;
    }
    if (rule->has_scheme && rule->scheme != desc->scheme) {
        return 0;
    }
    if (rule->partlabel[0] && !wasmos_sys_streq(rule->partlabel, desc->label)) {
        return 0;
    }
    if (rule->device_name[0] && !wasmos_sys_streq(rule->device_name, desc->canonical_id)) {
        return 0;
    }
    return 1;
}

static uint32_t queue_block_fs_rules_for_record(const block_device_record_t* rec) {
    uint32_t queued = 0;
    const char* queued_mount = "";
    if (!rec || (rec->desc.flags & BLOCK_DESCRIPTOR_FLAG_PRESENT) == 0u) {
        return 0;
    }
    for (uint32_t ri = 0; ri < g_dm.block_fs_rule_count; ++ri) {
        block_fs_rule_t* rule = &g_dm.block_fs_rules[ri];
        if (!rule->active || rule->spawned || rule->queued) {
            continue;
        }
        if (is_mount_already_active(rule->mount)) {
            rule->spawned = 1;
            log_mount_already_active(rule->mount);
            continue;
        }
        if (block_rule_matches(rule, &rec->desc)) {
            rule->queued = 1;
            rule->matched_backend = (uint8_t)rec->desc.backend;
            rule->matched_unit = (uint8_t)rec->desc.unit;
            (void)str_copy(rule->matched_id, sizeof(rule->matched_id), rec->desc.canonical_id);
            rule->matched_from_volume = 0u;
            queued_mount = rule->mount;
            queued++;
        }
    }
    /* Reported here, not at the call site, because a device is matched from two
     * paths and both must be visible: the live publish, and the re-scan of
     * already-registered devices that runs when a later rule set is loaded. A
     * device publishing BEFORE the override rules arrive -- which is ordinary
     * when /wasmos mounts slowly -- is matched only by the re-scan, and reporting
     * from the publish path alone made that outcome silent while the mount
     * itself succeeded. Name the device a rule was queued FOR, since a rule
     * matching the wrong backend is otherwise invisible until a filesystem
     * mounts the wrong volume. */
    if (queued > 0u) {
        char queued_msg[160];
        (void)snprintf(queued_msg,
                       sizeof(queued_msg),
                       "[device-manager] %s rule queued mount=%s id=%s\n",
                       devmgr_subsystem_name(rec->desc.partition != 0u
                                                 ? (uint8_t)DEVMGR_BLOCK_SUBSYS_PARTITION
                                                 : (uint8_t)DEVMGR_BLOCK_SUBSYS_DISK),
                       queued_mount[0] ? queued_mount : "(none)",
                       rec->desc.canonical_id);
        console_write(queued_msg);
    }
    return queued;
}

/* The canonical id of the block device a volume sits on.
 *
 * The volume descriptor names it by CLASS INSTANCE, which is a fingerprint of
 * that id -- so this recomputes the fingerprint of every registered device and
 * compares. Deliberately not carried in the volume descriptor: the backend that
 * assigned the id already published it here, and a second copy is a second place
 * that can disagree, which would mean a filesystem looking up a class instance
 * nothing holds.
 *
 * Returns NULL when the backing device is not in the inventory, which is a real
 * state rather than an error: a volume can be published before its disk's record
 * arrives, and the rescan that runs on the next publish picks it up. */
static const block_device_record_t*
devmgr_backing_record_for_volume(const wasmos_volume_descriptor_t* desc) {
    if (!desc) {
        return 0;
    }
    for (dm_record_t* record = dm_record_next(DEVMGR_RECORD_KIND_BLOCK, 0u); record;
         record = dm_record_next(DEVMGR_RECORD_KIND_BLOCK, dm_record_generation(record))) {
        const block_device_record_t* rec = &record->u.block;
        if (wasmos_block_fingerprint(rec->desc.canonical_id) == desc->backing_instance) {
            return rec;
        }
    }
    return 0;
}

static int volume_rule_matches(const block_fs_rule_t* rule,
                               const wasmos_volume_descriptor_t* desc) {
    if (rule->subsystem != (uint8_t)DEVMGR_BLOCK_SUBSYS_VOLUME) {
        return 0;
    }
    if (rule->has_fs_type && rule->fs_type != desc->fs_type) {
        return 0;
    }
    /* An unlabelled format can never match a label matcher, which is not the
     * same as matching an empty label: WFS carries no label at all, while a FAT
     * volume may genuinely be named "". HAS_LABEL separates them on the
     * descriptor and `has_label` does the same for the rule, so
     * ATTR{label}=="" selects exactly the volumes whose label is blank. */
    if (rule->has_label) {
        if ((desc->flags & VOLUME_DESCRIPTOR_FLAG_HAS_LABEL) == 0u) {
            return 0;
        }
        if (!wasmos_sys_streq(rule->label, desc->label)) {
            return 0;
        }
    }
    if (rule->has_boot) {
        uint8_t is_boot = (desc->flags & VOLUME_DESCRIPTOR_FLAG_BOOT) != 0u;
        if (is_boot != rule->boot) {
            return 0;
        }
    }
    if (rule->has_system) {
        uint8_t is_system = (desc->flags & VOLUME_DESCRIPTOR_FLAG_SYSTEM) != 0u;
        if (is_system != rule->system) {
            return 0;
        }
    }
    if (rule->has_uuid) {
        if ((desc->flags & VOLUME_DESCRIPTOR_FLAG_HAS_UUID) == 0u) {
            return 0;
        }
        /* The whole field, not uuid_len bytes of it: a short id is zero-padded,
         * so comparing the full width keeps a 4-byte FAT serial from aliasing
         * the first four bytes of a 16-byte one. */
        if (!bytes_equal(rule->uuid, desc->uuid, VOLUME_DESCRIPTOR_UUID_MAX)) {
            return 0;
        }
    }
    if (rule->device_name[0] && !wasmos_sys_streq(rule->device_name, desc->canonical_id)) {
        return 0;
    }
    return 1;
}

/* Queue any volume rule this volume satisfies.
 *
 * The filesystem driver is told about the BACKING BLOCK DEVICE, not about the
 * volume: a driver mounts a block device, and the volume is what selected which
 * one. That is the whole shape of this layer -- the rule matches on what the
 * volume IS, and the mount happens on the device beneath it. */
static uint32_t queue_block_fs_rules_for_volume(const volume_record_t* rec) {
    uint32_t queued = 0;
    const block_device_record_t* backing = 0;
    char queued_msg[160];
    if (!rec || (rec->desc.flags & VOLUME_DESCRIPTOR_FLAG_PRESENT) == 0u) {
        return 0;
    }
    backing = devmgr_backing_record_for_volume(&rec->desc);
    if (!backing) {
        return 0;
    }
    for (uint32_t ri = 0; ri < g_dm.block_fs_rule_count; ++ri) {
        block_fs_rule_t* rule = &g_dm.block_fs_rules[ri];
        if (!rule->active || rule->spawned || rule->queued) {
            continue;
        }
        if (is_mount_already_active(rule->mount)) {
            rule->spawned = 1;
            log_mount_already_active(rule->mount);
            continue;
        }
        if (volume_rule_matches(rule, &rec->desc)) {
            rule->queued = 1;
            /* All three facts come from the BACKING device, not from the volume:
             * the driver mounts a block device and identifies it exactly as a
             * block rule's driver would. Leaving backend and unit at zero handed
             * fs_wfs a unit it does not own, and its fs.backend class instance --
             * which packs (kind, unit) -- collided with another backend's. */
            rule->matched_backend = (uint8_t)backing->desc.backend;
            rule->matched_unit = (uint8_t)backing->desc.unit;
            (void)str_copy(rule->matched_id, sizeof(rule->matched_id), backing->desc.canonical_id);
            rule->matched_from_volume = 1u;
            queued++;
            /* Per RULE and naming its mount, not once per volume: a rule matches
             * on identity, so two rules selecting different volumes is ordinary,
             * and which volume ends up at which path is the fact this layer
             * decides. The mount is what makes that readable from a log. */
            (void)snprintf(queued_msg,
                           sizeof(queued_msg),
                           "[device-manager] volume rule queued mount=%s id=%s on %s\n",
                           rule->mount[0] ? rule->mount : "(none)",
                           rec->desc.canonical_id,
                           backing->desc.canonical_id);
            console_write(queued_msg);
        }
    }
    return queued;
}

static void queue_block_fs_rules_for_known_devices(void) {
    for (dm_record_t* record = dm_record_next(DEVMGR_RECORD_KIND_BLOCK, 0u); record;
         record = dm_record_next(DEVMGR_RECORD_KIND_BLOCK, dm_record_generation(record))) {
        (void)queue_block_fs_rules_for_record(&record->u.block);
    }
    /* Volumes after devices, because a volume's rule needs its backing device's
     * record to resolve the id the filesystem driver is given. */
    for (dm_record_t* record = dm_record_next(DEVMGR_RECORD_KIND_VOLUME, 0u); record;
         record = dm_record_next(DEVMGR_RECORD_KIND_VOLUME, dm_record_generation(record))) {
        (void)queue_block_fs_rules_for_volume(&record->u.volume);
    }
    queue_block_fs_rule_spawns();
}

/* The rule's SUBSYSTEM, spelled as a rule file spells it.
 *
 * Reported rather than the rule table's name: disk and partition rules share one
 * table called block_fs, so a message naming the table said "block_fs" for a
 * `SUBSYSTEM=="partition"` rule and left a reader unable to tell which of the
 * two had matched. */
static const char* devmgr_subsystem_name(uint8_t subsystem) {
    switch (subsystem) {
    case (uint8_t)DEVMGR_BLOCK_SUBSYS_DISK:
        return "block";
    case (uint8_t)DEVMGR_BLOCK_SUBSYS_PARTITION:
        return "partition";
    case (uint8_t)DEVMGR_BLOCK_SUBSYS_VOLUME:
        return "volume";
    default:
        return "unknown";
    }
}

/* ---- retiring an inventory record ----------------------------------------- */

/* A bounded id check, applied to every id that arrives from another process.
 *
 * `cap` is the inventory field's size including its NUL, so an id that fills it
 * exactly has nowhere to be terminated and names nothing this service holds. */
static int devmgr_id_usable(const char* id, uint32_t cap) {
    uint32_t n = 0;
    if (!id || id[0] == '\0') {
        return 0;
    }
    while (n < cap && id[n] != '\0') {
        ++n;
    }
    return n < cap;
}

/* Copy a caller-supplied record id out of `src`, which holds the `len` bytes a
 * retire request carried.
 *
 * PURE, so it is reachable from a host test without a transfer buffer -- the
 * same reason registry_add_block is split from its own decode: a decode tested
 * through a stubbed host call tests the stub.
 *
 * The bytes must CONTAIN a terminator. Writing one at the end instead accepts an
 * unterminated payload and silently renames it: `block:ata:0X` with len 12 would
 * become `block:ata:0` and retire that record, which the caller never named and
 * which exists.
 *
 * `cap` is the destination's size including its NUL.
 *
 * Regression: 2026-10-17-devmgr-retire-truncates-an-unterminated-id */
static wasmos_error_code_t devmgr_copy_record_id(const char* src, int32_t len, char* out,
                                                 uint32_t cap) {
    uint32_t n = 0;
    if (!src || !out || len <= 0 || (uint32_t)len > cap) {
        return WASMOS_ERR_DEVMGR_BAD_RECORD_ID;
    }
    while (n < (uint32_t)len && src[n] != '\0') {
        ++n;
    }
    if (n == (uint32_t)len || n == 0u) {
        /* No terminator in what was read, or an empty id: neither names a
         * record, and neither may be repaired into one. */
        return WASMOS_ERR_DEVMGR_BAD_RECORD_ID;
    }
    memcpy(out, src, (size_t)n + 1u);
    return WASMOS_ERR_NONE;
}

/* Disarm every rule that this record armed but that has not spawned yet.
 *
 * A queued rule holds the matched device's canonical id and will later spawn a
 * mount naming it. If the record is retired in between, that mount addresses a
 * device the inventory no longer has -- the rule outlives the thing that
 * selected it. A rule that already SPAWNED is left alone: its filesystem is
 * running, and retiring an inventory record does not unmount anything.
 *
 * `from_volume` picks which arming to cancel. `matched_id` is the backing
 * device's id whichever selected the rule, so retiring a whole-disk volume must
 * not cancel a rule the DISK itself matched. */
static void cancel_rules_armed_by(const char* id, uint8_t from_volume) {
    if (!id || id[0] == '\0') {
        return;
    }
    for (uint32_t ri = 0; ri < g_dm.block_fs_rule_count; ++ri) {
        block_fs_rule_t* rule = &g_dm.block_fs_rules[ri];
        if (!rule->active || !rule->queued || rule->spawned) {
            continue;
        }
        if (rule->matched_from_volume != from_volume || !wasmos_sys_streq(rule->matched_id, id)) {
            continue;
        }
        rule->queued = 0;
        rule->matched_id[0] = '\0';
        rule->matched_backend = 0;
        rule->matched_unit = 0;
        rule->matched_from_volume = 0;

        char msg[200];
        (void)snprintf(msg,
                       sizeof(msg),
                       "[device-manager] rule disarmed mount=%s: %s was retired before it "
                       "mounted\n",
                       rule->mount,
                       id);
        console_write(msg);
    }
}

/* Retire one block device. Returns WASMOS_ERR_NONE, or a devmgr code.
 *
 * Refused for an id nobody published, rather than ignored, so a caller that
 * retires twice cannot read the second as having retired something.
 *
 * NOT refused for a device something has mounted, because this inventory is
 * rule-matching state and no mount addresses it: a filesystem reaches its disk
 * through the `block` class, and the double-mount guard asks FS-MANAGER
 * (is_mount_already_active), not this table. Retiring a record therefore cannot
 * disturb a running filesystem, and a check here would be enforcing a property
 * this service neither holds nor is told about -- devmgr learns of the mounts it
 * causes and never of an unmount, so a flag set on mount would make any device
 * mounted once unretirable for the rest of the boot. The caller unmounts first,
 * and fs-manager is what refuses a busy unmount.
 *
 * The record is dropped: its generation ends, and a republication of the same
 * id is a new record with the next one. */
static wasmos_error_code_t registry_remove_block(const char* id) {
    dm_record_t* record;
    if (!devmgr_id_usable(id, (uint32_t)BLOCK_DESCRIPTOR_ID_MAX)) {
        return WASMOS_ERR_DEVMGR_BAD_RECORD_ID;
    }
    record = dm_record_find(DEVMGR_RECORD_KIND_BLOCK, id);
    if (!record) {
        return WASMOS_ERR_DEVMGR_NO_SUCH_RECORD;
    }
    cancel_rules_armed_by(id, 0u);

    char msg[160];
    (void)snprintf(msg, sizeof(msg), "[device-manager] block retire id=%s\n", id);
    console_write(msg);
    dm_sysfs_retire(record);
    dm_record_drop(record);
    return WASMOS_ERR_NONE;
}

/* Retire one volume. Same terms as registry_remove_block, including that a
 * mounted volume is not refused -- see there for why this service is not the
 * place that knows. */
static wasmos_error_code_t registry_remove_volume(const char* id) {
    dm_record_t* record;
    if (!devmgr_id_usable(id, (uint32_t)VOLUME_DESCRIPTOR_ID_MAX)) {
        return WASMOS_ERR_DEVMGR_BAD_RECORD_ID;
    }
    record = dm_record_find(DEVMGR_RECORD_KIND_VOLUME, id);
    if (!record) {
        return WASMOS_ERR_DEVMGR_NO_SUCH_RECORD;
    }
    /* Rules a volume armed carry the BACKING device's id, so the arming is found
     * through it rather than through the volume's own. */
    const block_device_record_t* backing = devmgr_backing_record_for_volume(&record->u.volume.desc);
    if (backing) {
        cancel_rules_armed_by(backing->desc.canonical_id, 1u);
    }

    char msg[160];
    (void)snprintf(msg, sizeof(msg), "[device-manager] volume retire id=%s\n", id);
    console_write(msg);
    dm_sysfs_retire(record);
    dm_record_drop(record);
    return WASMOS_ERR_NONE;
}

/* Consume a wasmos_block_descriptor_t published into a borrowed buffer
 * (DEVMGR_PUBLISH_BLOCK_DEVICE): arg0=buffer_id arg1=byte_offset arg2=size.
 *
 * Upserts by canonical_id, which is the device's identity. Keying on anything
 * derived instead was wrong twice over: on the unit alone, because ATA and
 * virtio-blk both number their first disk 0 and a virtio publish would have
 * overwritten the ATA boot disk's record; and on (backend, unit), because two
 * IDE controllers would still collide. An id the publisher assigns has neither
 * problem, and this service is not in a position to invent a better one -- it
 * never probed the bus the disk is on. */
static void registry_add_block(const wasmos_block_descriptor_t* in, uint32_t publisher);

static void registry_add_block_from_desc(int32_t buffer_id, int32_t offset, int32_t size,
                                         uint32_t publisher) {
    wasmos_block_descriptor_t desc;
    if (size < (int32_t)sizeof(desc) ||
        wasmos_xfer_buffer_read(buffer_id, &desc, (int32_t)sizeof(desc), offset) != 0) {
        console_write("[device-manager] block descriptor read failed\n");
        return;
    }
    registry_add_block(&desc, publisher);
}

/* Upsert one described device and match it against the block rules.
 *
 * Split from the transfer-buffer decode above so the matcher can be exercised
 * without a buffer: the rule-matching behaviour is what has bugs, and reaching
 * it through a stubbed host call tests the stub as much as the code.
 *
 * `desc` is taken BY VALUE-ish (const pointer, copied into the record) because
 * it is untrusted input from another process, whatever route it arrived by. */
static void registry_add_block(const wasmos_block_descriptor_t* in, uint32_t publisher) {
    wasmos_block_descriptor_t desc = *in;
    block_device_record_t* rec = 0;
    dm_record_t* record;
    int created = 0;
    int32_t status = WASMOS_OK;
    if (desc.version != BLOCK_DESCRIPTOR_VERSION) {
        console_write("[device-manager] block descriptor version mismatch\n");
        return;
    }
    /* An unterminated id would run past the field into hash_id and the log. The
     * publisher is a separate process, so this is untrusted input however
     * cooperative it means to be. */
    if (desc.canonical_id[sizeof(desc.canonical_id) - 1u] != '\0' || desc.canonical_id[0] == '\0') {
        console_write("[device-manager] block descriptor has no usable canonical id\n");
        return;
    }
    desc.label[sizeof(desc.label) - 1u] = '\0';
    record = dm_publish(DEVMGR_RECORD_KIND_BLOCK, desc.canonical_id, publisher, &created, &status);
    if (!record) {
        dm_log_unrecorded(desc.canonical_id, status);
        return;
    }
    rec = &record->u.block;
    rec->desc = desc;
    hex16_from_sha256(rec->desc.canonical_id, rec->hash_id);
    dm_sysfs_publish(record);

    char msg[224];
    (void)snprintf(msg,
                   sizeof(msg),
                   "[device-manager] block add id=%s hash=%s present=%u sectors=%u\n",
                   rec->desc.canonical_id,
                   rec->hash_id,
                   (unsigned)((rec->desc.flags & BLOCK_DESCRIPTOR_FLAG_PRESENT) != 0u),
                   (unsigned)rec->desc.lba_count);
    console_write(msg);

    if (queue_block_fs_rules_for_record(rec) > 0u) {
        queue_block_fs_rule_spawns();
    }
}

/* Consume a wasmos_volume_descriptor_t published into a borrowed buffer
 * (DEVMGR_PUBLISH_VOLUME): arg0=buffer_id arg1=byte_offset arg2=size.
 *
 * Upserts by canonical_id, like the block inventory and for the same reason: the
 * id is the volume's identity, and it is derived from the backing device's id
 * rather than allocated, so it is the same string every boot. */
/* The LBA range the firmware said this system was loaded from, as the kernel
 * published it in `boot.partition` (see kernel_publish_boot_partition).
 *
 * Read once and cached, because the value cannot change while the system runs:
 * it describes the boot that is already over. g_boot_partition_known stays 0
 * when the variable is absent -- a network boot, or a whole disk with no table --
 * and then no volume is ever marked, which is distinct from marking one that
 * matches nothing. */
static uint8_t g_boot_partition_known;
static uint64_t g_boot_partition_start;
static uint64_t g_boot_partition_count;

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void load_boot_partition(void) {
    char value[64];
    uint64_t start = 0;
    uint64_t count = 0;
    uint32_t i = 0;
    int digits = 0;

    static const char key[] = "boot.partition";
    g_boot_partition_known = 0;
    if (wasmos_env_get(key, (int32_t)(sizeof(key) - 1u), value, (int32_t)sizeof(value)) <= 0) {
        console_write("[device-manager] no boot.partition; a volume rule cannot select /boot\n");
        return;
    }
    /* `<start>:<count>`, both hexadecimal without a prefix. */
    for (; value[i] != '\0' && value[i] != ':'; ++i) {
        int nib = hex_digit(value[i]);
        if (nib < 0) {
            return;
        }
        start = (start << 4) | (uint64_t)nib;
        digits++;
    }
    if (value[i] != ':' || digits == 0) {
        return;
    }
    ++i;
    digits = 0;
    for (; value[i] != '\0'; ++i) {
        int nib = hex_digit(value[i]);
        if (nib < 0) {
            return;
        }
        count = (count << 4) | (uint64_t)nib;
        digits++;
    }
    if (digits == 0) {
        return;
    }
    g_boot_partition_start = start;
    g_boot_partition_count = count;
    g_boot_partition_known = 1;
}

/* Set VOLUME_DESCRIPTOR_FLAG_BOOT when this volume sits on the partition the
 * firmware booted from.
 *
 * Matched on the BACKING device's LBA range, because that is the only fact both
 * sides describe the same way: the firmware's HARDDRIVE node gives a start and a
 * length on the whole disk, and that is exactly what a partition-table reader
 * publishes. Nothing on the volume itself could answer this -- an ESP's
 * filesystem is an ordinary FAT volume.
 *
 * TODO: the range alone can collide. Two disks partitioned by the same tool
 * commonly both start at LBA 2048, so identical (start, count) pairs across
 * disks are plausible rather than contrived. The firmware also supplies an MBR
 * disk signature or a GPT partition GUID that would settle it, but no block
 * descriptor carries the former today. A second match is logged rather than
 * silently taken. */
static void mark_volume_if_booted(volume_record_t* rec) {
    const block_device_record_t* backing = 0;
    if (!rec || !g_boot_partition_known) {
        return;
    }
    backing = devmgr_backing_record_for_volume(&rec->desc);
    if (!backing) {
        return;
    }
    if (backing->desc.lba_start != g_boot_partition_start ||
        backing->desc.lba_count != g_boot_partition_count) {
        return;
    }
    for (dm_record_t* record = dm_record_next(DEVMGR_RECORD_KIND_VOLUME, 0u); record;
         record = dm_record_next(DEVMGR_RECORD_KIND_VOLUME, dm_record_generation(record))) {
        const volume_record_t* other = &record->u.volume;
        if (other == rec) {
            continue;
        }
        if ((other->desc.flags & VOLUME_DESCRIPTOR_FLAG_BOOT) != 0u) {
            char dup[192];
            (void)snprintf(dup,
                           sizeof(dup),
                           "[device-manager] %s matches the boot partition too; %s keeps it\n",
                           rec->desc.canonical_id,
                           other->desc.canonical_id);
            console_write(dup);
            return;
        }
    }
    rec->desc.flags |= VOLUME_DESCRIPTOR_FLAG_BOOT;
}

/* The system volume's uuid, as the kernel published `system.volume` from the
 * command line (docs/architecture/42-system-volumes-and-search-paths.md, "The
 * Bootstrap Set"): the build writes the uuid it formats wasmos.img with.
 *
 * Read once and cached, like boot.partition: it describes this boot.
 * g_system_volume_known stays 0 when the option is absent or does not parse,
 * and then no volume is marked. */
static uint8_t g_system_volume_known;
static uint8_t g_system_volume_uuid[VOLUME_DESCRIPTOR_UUID_MAX];

static void load_system_volume(void) {
    char value[96];
    static const char key[] = "system.volume";
    g_system_volume_known = 0;
    if (wasmos_env_get(key, (int32_t)(sizeof(key) - 1u), value, (int32_t)sizeof(value)) <= 0) {
        console_write("[device-manager] no system.volume; a volume rule cannot select /wasmos\n");
        return;
    }
    if (dm_parse_volume_uuid(value, g_system_volume_uuid) != 0) {
        (void)printf("[device-manager] system.volume=%s is not a volume uuid; ignored\n", value);
        return;
    }
    g_system_volume_known = 1;
}

/* Set VOLUME_DESCRIPTOR_FLAG_SYSTEM when this volume carries the uuid
 * `system.volume` names. Compared over the whole field, as an ATTR{uuid} rule
 * compares it: a short identity is zero-padded, so a 4-byte FAT serial cannot
 * alias the first bytes of a 16-byte WFS uuid. A second volume carrying the
 * same uuid is logged and left unmarked: the first one keeps the mark. */
static void mark_volume_if_system(volume_record_t* rec) {
    if (!rec || !g_system_volume_known ||
        (rec->desc.flags & VOLUME_DESCRIPTOR_FLAG_HAS_UUID) == 0u ||
        !bytes_equal(g_system_volume_uuid, rec->desc.uuid, VOLUME_DESCRIPTOR_UUID_MAX)) {
        return;
    }
    for (dm_record_t* record = dm_record_next(DEVMGR_RECORD_KIND_VOLUME, 0u); record;
         record = dm_record_next(DEVMGR_RECORD_KIND_VOLUME, dm_record_generation(record))) {
        const volume_record_t* other = &record->u.volume;
        if (other != rec && (other->desc.flags & VOLUME_DESCRIPTOR_FLAG_SYSTEM) != 0u) {
            (void)printf("[device-manager] %s carries the system volume uuid too; %s keeps it\n",
                         rec->desc.canonical_id,
                         other->desc.canonical_id);
            return;
        }
    }
    rec->desc.flags |= VOLUME_DESCRIPTOR_FLAG_SYSTEM;
}

static void registry_add_volume(const wasmos_volume_descriptor_t* in, uint32_t publisher) {
    wasmos_volume_descriptor_t desc = *in;
    volume_record_t* rec = 0;
    dm_record_t* record;
    int created = 0;
    int32_t status = WASMOS_OK;
    if (desc.version != VOLUME_DESCRIPTOR_VERSION) {
        console_write("[device-manager] volume descriptor version mismatch\n");
        return;
    }
    /* Untrusted input from a separate process however cooperative it means to
     * be: an unterminated id or label would run past its field into the log. */
    if (desc.canonical_id[sizeof(desc.canonical_id) - 1u] != '\0' || desc.canonical_id[0] == '\0') {
        console_write("[device-manager] volume descriptor has no usable canonical id\n");
        return;
    }
    desc.label[sizeof(desc.label) - 1u] = '\0';
    /* BOOT and SYSTEM are this service's verdicts, not the publisher's claims
     * (abi/constants.yaml): only mark_volume_if_booted and
     * mark_volume_if_system set them. A claimed BOOT would also make the volume
     * the firmware named lose the mark to it. */
    desc.flags &= ~(uint32_t)(VOLUME_DESCRIPTOR_FLAG_BOOT | VOLUME_DESCRIPTOR_FLAG_SYSTEM);
    record = dm_publish(DEVMGR_RECORD_KIND_VOLUME, desc.canonical_id, publisher, &created, &status);
    if (!record) {
        dm_log_unrecorded(desc.canonical_id, status);
        return;
    }
    rec = &record->u.volume;
    rec->desc = desc;
    mark_volume_if_booted(rec);
    mark_volume_if_system(rec);
    dm_sysfs_publish(record);

    char msg[224];
    (void)snprintf(msg,
                   sizeof(msg),
                   "[device-manager] volume add id=%s fstype=%u label=%s sectors=%u\n",
                   rec->desc.canonical_id,
                   (unsigned)rec->desc.fs_type,
                   ((rec->desc.flags & VOLUME_DESCRIPTOR_FLAG_HAS_LABEL) != 0u) ? rec->desc.label
                                                                                : "-",
                   (unsigned)rec->desc.lba_count);
    console_write(msg);

    if (queue_block_fs_rules_for_volume(rec) > 0u) {
        queue_block_fs_rule_spawns();
    }
}

static void registry_add_volume_from_desc(int32_t buffer_id, int32_t offset, int32_t size,
                                          uint32_t publisher) {
    wasmos_volume_descriptor_t desc;
    if (size < (int32_t)sizeof(desc) ||
        wasmos_xfer_buffer_read(buffer_id, &desc, (int32_t)sizeof(desc), offset) != 0) {
        console_write("[device-manager] volume descriptor read failed\n");
        return;
    }
    registry_add_volume(&desc, publisher);
}

static void reset_selected_storage(void) {
    g_dm.selected_storage_has_record = 0;
}

/* Query PROC_IPC_MODULE_META_DESC for one boot module.  The answer lands in a
 * device-manager-owned buffer lent WRITE, because the declared region list is
 * variable-length and cannot be packed into IPC arguments.
 *
 * Reports the module's capability flags and its declared register windows, plus
 * whether it is flagged storage_bootstrap.  Which DEVICE a module drives is not
 * asked here and is not the module's to declare: that binding comes from the
 * pci_match rules (see select_storage_bootstrap).
 *
 * Returns 0 on success, -1 otherwise. */
static int query_driver_module_meta(int32_t module_index, uint8_t* out_storage_bootstrap,
                                    spawn_caps_t* out_caps, wasmos_module_meta_desc_t* out_desc) {
    wasmos_ipc_message_t resp;
    wasmos_module_meta_desc_t desc;
    int rc = -1;

    if (!out_storage_bootstrap || !out_caps) {
        return -1;
    }
    /* One buffer for the life of the service rather than one per query:
     * selection asks about every module in turn. */
    if (dm_pm_buffer() < 0) {
        return -1;
    }
    /* TODO(#1032): a synchronous exchange with the process manager
     * (dm_ipc_call); the device manager serves only its query and sysfs
     * endpoints until it ends. */
    if (dm_ipc_call(g_dm.proc_endpoint,
                    g_dm.reply_endpoint,
                    PROC_IPC_MODULE_META_DESC,
                    g_dm.request_id++,
                    module_index,
                    0,
                    g_dm_meta_bid,
                    0,
                    &resp,
                    128) == 0 &&
        resp.type == PROC_IPC_RESP && resp.arg0 >= (int32_t)sizeof(desc) &&
        wasmos_xfer_buffer_read(g_dm_meta_bid, &desc, (int32_t)sizeof(desc), 0) == 0 &&
        desc.version == WASMOS_MODULE_META_DESC_VERSION) {
        *out_storage_bootstrap = desc.storage_bootstrap;
        out_caps->cap_flags = desc.cap_flags & 0xFFFFu;
        out_caps->io_port_min = 0u;
        out_caps->io_port_max = 0u;
        out_caps->irq_count = 0u;
        if (out_desc) {
            *out_desc = desc;
        }
        rc = 0;
    }
    return rc;
}

/* Default handler for the event loops: messages are routed by registered type,
 * so an opcode nobody registered would otherwise vanish with no handler, no
 * error and no trace.  This one logs it.
 *
 * It logs but MUST NOT reply. Error-replying to an unsolicited or unknown
 * message puts two services into a mutual error ping-pong that pegs a CPU; a
 * service must be able to receive something it does not understand without
 * generating traffic. The name lookup is subsystem-scoped because opcode values
 * are endpoint-scoped and a global lookup would mislabel them. */
static void dm_handle_ipc_default(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!msg) {
        return;
    }
    (void)printf("[device-manager] unhandled opcode 0x%03X (%s) from ep=%d\n",
                 (unsigned)msg->type,
                 wasmos_opcode_name(WASMOS_OPCODE_SUBSYS_DEVICE_MANAGER, (uint32_t)msg->type),
                 (int)msg->source);
}

static int dm_register_ipc_handlers(void) {
    if (wasmos_sys_event_set_default(&g_dm_ipc_loop, dm_handle_ipc_default, 0) != 0) {
        return -1;
    }
    return 0;
}

/* Serve a retire request: read the id out of the caller's buffer and answer.
 *
 * ANSWERED, unlike the publish opcodes. A publisher told nothing simply tried;
 * a caller retiring a device is about to stop serving it, and a refusal --
 * which a mounted filesystem produces -- is the one outcome it must not mistake
 * for success.
 *
 * The buffer belongs to the CALLER, which borrowed it to this endpoint for the
 * request and releases it afterwards (architecture/12-dma-transfers.md). */
static void dm_handle_unpublish(const wasmos_ipc_message_t* msg, int volume) {
    char raw[VOLUME_DESCRIPTOR_ID_MAX];
    char id[VOLUME_DESCRIPTOR_ID_MAX];
    wasmos_error_code_t rc;
    int32_t len = msg->arg2;

    if (len <= 0 || len > (int32_t)sizeof(raw) ||
        wasmos_xfer_buffer_read(msg->arg0, raw, len, msg->arg1) != 0) {
        rc = WASMOS_ERR_DEVMGR_BAD_RECORD_ID;
    } else {
        rc = devmgr_copy_record_id(raw, len, id, (uint32_t)sizeof(id));
    }
    if (rc == WASMOS_ERR_NONE) {
        rc = volume ? registry_remove_volume(id) : registry_remove_block(id);
    }
    (void)wasmos_ipc_send(msg->source,
                          g_dm.inventory_endpoint,
                          DEVMGR_UNPUBLISH_RESP,
                          msg->request_id,
                          (int32_t)rc,
                          0,
                          0,
                          0);
}

/* The inventory capability a record of this type needs from its sender, or -1
 * for a message anyone may send (a mount query).
 *
 * The inventory decides which drivers this service spawns and what hardware it
 * grants them, and devmgr.inv is discoverable by name, so a record is accepted
 * only from a sender that holds the capability for its kind: the bus services
 * (inventory.device) for PCI and ACPI devices and the end of a scan, the block
 * drivers and storage managers (inventory.storage) for block devices and
 * volumes. The sender is the owner of msg->source, which the kernel verified
 * at send. */
static int32_t dm_inventory_cap_for(uint32_t type, const char** out_name) {
    switch (type) {
    case DEVMGR_PUBLISH_DEVICE_DESC:
    case DEVMGR_PUBLISH_ACPI_DEVICE_DESC:
    case DEVMGR_PCI_SCAN_DONE:
    case DEVMGR_ACPI_SCAN_DONE:
        *out_name = "inventory.device";
        return WASMOS_CAP_INVENTORY_DEVICE;
    case DEVMGR_PUBLISH_BLOCK_DEVICE:
    case DEVMGR_PUBLISH_VOLUME:
    case DEVMGR_UNPUBLISH_BLOCK_DEVICE:
    case DEVMGR_UNPUBLISH_VOLUME:
        *out_name = "inventory.storage";
        return WASMOS_CAP_INVENTORY_STORAGE;
    default:
        *out_name = 0;
        return -1;
    }
}

/* 1 when msg's sender may send it, 0 after refusing it: a retirement is
 * answered with WASMOS_ERR_DEVMGR_NOT_PUBLISHER, a publication (which has no
 * reply) is dropped, and either is logged. */
static int dm_inventory_sender_authorized(const wasmos_ipc_message_t* msg) {
    const char* cap_name = 0;
    int32_t cap = dm_inventory_cap_for(msg->type, &cap_name);
    if (cap < 0 || wasmos_ipc_endpoint_has_cap(msg->source, cap) == 1) {
        return 1;
    }
    char line[128];
    (void)snprintf(line,
                   sizeof(line),
                   "[device-manager] refused inventory message type=0x%x from a sender "
                   "without %s\n",
                   (unsigned)msg->type,
                   cap_name);
    console_write(line);
    if (msg->type == DEVMGR_UNPUBLISH_BLOCK_DEVICE || msg->type == DEVMGR_UNPUBLISH_VOLUME) {
        (void)wasmos_ipc_send(msg->source,
                              g_dm.inventory_endpoint,
                              DEVMGR_UNPUBLISH_RESP,
                              msg->request_id,
                              (int32_t)WASMOS_ERR_DEVMGR_NOT_PUBLISHER,
                              0,
                              0,
                              0);
    }
    return 0;
}

static void dm_handle_inventory_message(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!msg || !dm_inventory_sender_authorized(msg)) {
        return;
    }
    if (msg->type == DEVMGR_PUBLISH_BLOCK_DEVICE) {
        registry_add_block_from_desc(msg->arg0, msg->arg1, msg->arg2, dm_sender_context(msg));
        return;
    }
    if (msg->type == DEVMGR_PUBLISH_VOLUME) {
        registry_add_volume_from_desc(msg->arg0, msg->arg1, msg->arg2, dm_sender_context(msg));
        return;
    }
    if (msg->type == DEVMGR_UNPUBLISH_BLOCK_DEVICE) {
        dm_handle_unpublish(msg, 0);
        return;
    }
    if (msg->type == DEVMGR_UNPUBLISH_VOLUME) {
        dm_handle_unpublish(msg, 1);
        return;
    }
    if (msg->type == DEVMGR_PUBLISH_DEVICE_DESC) {
        registry_add_from_desc(msg->arg0, msg->arg1, msg->arg2, dm_sender_context(msg));
        return;
    }
    if (msg->type == DEVMGR_PUBLISH_ACPI_DEVICE_DESC) {
        registry_add_from_acpi_desc(msg->arg0, msg->arg1, msg->arg2, dm_sender_context(msg));
        return;
    }
    if (msg->type == DEVMGR_PCI_SCAN_DONE) {
        g_dm_pci_scan_done = 1;
        return;
    }
    if (msg->type == DEVMGR_ACPI_SCAN_DONE) {
        /* The scan ends whenever acpi-bus finishes evaluating the AML, which
         * bring-up does not wait for. Each record was matched against the
         * rules as it arrived (registry_add_from_acpi_desc); the end of the
         * scan changes nothing but the log. */
        console_write("[device-manager] acpi-bus scan complete\n");
        return;
    }
    if (msg->type == DEVMGR_QUERY_MOUNT_REQ) {
        handle_query_message_fields(msg);
        return;
    }
}

/* The removal a DEVMGR_UNPUBLISH_DEVICE_DESC asks for, or why it is refused:
 * the descriptor in the sender's buffer (arg0=buffer_id arg1=offset
 * arg2=size), checked against the record it names and the sender. Answered
 * from here, before the removed record's drivers have ended
 * (abi/opcodes.yaml). */
static int32_t dm_unpublish_device(const wasmos_ipc_message_t* msg) {
    static wasmos_devmgr_unpublish_desc_t desc;
    int32_t cap;
    dm_record_t* record;
    if (msg->arg2 < (int32_t)sizeof(desc) || msg->arg1 < 0 ||
        wasmos_xfer_buffer_read(msg->arg0, &desc, (int32_t)sizeof(desc), msg->arg1) != 0 ||
        desc.version != DEVMGR_UNPUBLISH_DESC_VERSION) {
        return WASMOS_ERR_DEVMGR_BAD_DESCRIPTOR;
    }
    switch (desc.kind) {
    case DEVMGR_RECORD_KIND_PCI:
    case DEVMGR_RECORD_KIND_ACPI:
        cap = WASMOS_CAP_INVENTORY_DEVICE;
        break;
    case DEVMGR_RECORD_KIND_BLOCK:
    case DEVMGR_RECORD_KIND_VOLUME:
        cap = WASMOS_CAP_INVENTORY_STORAGE;
        break;
    default:
        return WASMOS_ERR_DEVMGR_BAD_DESCRIPTOR;
    }
    if (desc.identity_len == 0u || desc.identity_len >= DEVMGR_IDENTITY_MAX ||
        desc.identity[desc.identity_len] != '\0' || strlen(desc.identity) != desc.identity_len) {
        return WASMOS_ERR_DEVMGR_BAD_RECORD_ID;
    }
    if (wasmos_ipc_endpoint_has_cap(msg->source, cap) != 1) {
        return WASMOS_ERR_DEVMGR_NOT_PUBLISHER;
    }
    record = dm_record_find(desc.kind, desc.identity);
    if (!record) {
        return WASMOS_ERR_DEVMGR_NO_SUCH_RECORD;
    }
    if (desc.generation != 0u && desc.generation != dm_record_generation(record)) {
        return WASMOS_ERR_DEVMGR_STALE_GENERATION;
    }
    if (record->header.owner_context_id != dm_sender_context(msg)) {
        return WASMOS_ERR_DEVMGR_NOT_PUBLISHER;
    }
    dm_remove_record(record, "its publisher removed it");
    return 0;
}

/* DEVMGR_UNPUBLISH_DEVICE_DESC on devmgr.inv: the removal of one device record
 * (docs/architecture/43-device-lifecycle.md, "Publication and Removal"),
 * answered DEVMGR_UNPUBLISH_RESP with 0 or the refusal's code. */
static void dm_handle_unpublish_device(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    const int32_t rc = dm_unpublish_device(msg);
    if (rc != 0) {
        char line[160];
        (void)snprintf(line,
                       sizeof(line),
                       "[device-manager] removal refused: %s\n",
                       wasmos_error_code_name((wasmos_error_code_t)rc));
        console_write(line);
    }
    (void)wasmos_ipc_send(
        msg->source, g_dm.inventory_endpoint, DEVMGR_UNPUBLISH_RESP, msg->request_id, rc, 0, 0, 0);
}

/* DEVMGR_SUBSCRIBE_REQ, DEVMGR_UNSUBSCRIBE_REQ and DEVMGR_LIST_RECORDS_REQ on
 * devmgr.query (docs/architecture/43-device-lifecycle.md, "Events and the
 * Record Listing"), answered so their sender never waits on them.
 * TODO(#719): no record events are published and no listing is written; each
 * request is refused WASMOS_ERR_DEVMGR_UNSUPPORTED_QUERY. */
static void dm_handle_record_query(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)wasmos_ipc_send(msg->source,
                          g_dm.query_endpoint,
                          DEVMGR_IPC_ERROR,
                          msg->request_id,
                          (int32_t)WASMOS_ERR_DEVMGR_UNSUPPORTED_QUERY,
                          0,
                          0,
                          0);
}

static int dm_register_inventory_handlers(void) {
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, DEVMGR_PUBLISH_BLOCK_DEVICE, dm_handle_inventory_message, 0) !=
        0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, DEVMGR_PUBLISH_VOLUME, dm_handle_inventory_message, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, DEVMGR_UNPUBLISH_BLOCK_DEVICE, dm_handle_inventory_message, 0) !=
        0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, DEVMGR_UNPUBLISH_VOLUME, dm_handle_inventory_message, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, DEVMGR_PUBLISH_DEVICE_DESC, dm_handle_inventory_message, 0) !=
        0) {
        return -1;
    }
    if (wasmos_sys_event_register(&g_dm_inventory_loop,
                                  DEVMGR_PUBLISH_ACPI_DEVICE_DESC,
                                  dm_handle_inventory_message,
                                  0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, DEVMGR_PCI_SCAN_DONE, dm_handle_inventory_message, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, DEVMGR_ACPI_SCAN_DONE, dm_handle_inventory_message, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, DEVMGR_UNPUBLISH_DEVICE_DESC, dm_handle_unpublish_device, 0) !=
        0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_inventory_loop, WASMOS_IPC_HANGUP, dm_on_inventory_hangup, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_set_default(&g_dm_inventory_loop, dm_handle_ipc_default, 0) != 0) {
        return -1;
    }
    return 0;
}

static int dm_register_query_handlers(void) {
    if (wasmos_sys_event_register(
            &g_dm_query_loop, DEVMGR_QUERY_MOUNT_REQ, dm_handle_inventory_message, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_register(
            &g_dm_query_loop, DEVMGR_SUBSCRIBE_REQ, dm_handle_record_query, 0) != 0 ||
        wasmos_sys_event_register(
            &g_dm_query_loop, DEVMGR_UNSUBSCRIBE_REQ, dm_handle_record_query, 0) != 0 ||
        wasmos_sys_event_register(
            &g_dm_query_loop, DEVMGR_LIST_RECORDS_REQ, dm_handle_record_query, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_set_default(&g_dm_query_loop, dm_handle_ipc_default, 0) != 0) {
        return -1;
    }
    return 0;
}

static void dm_handle_mount_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (!msg || !g_dm_mount_wait.pending) {
        return;
    }
    if (msg->request_id != g_dm.mount_req_id) {
        return;
    }
    g_dm_mount_wait.msg = *msg;
    g_dm_mount_wait.done = 1;
}

static int dm_register_mount_handlers(void) {
    if (wasmos_sys_event_register(
            &g_dm_mount_loop, FSMGR_IPC_MOUNT_RESP, dm_handle_mount_reply, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_register(&g_dm_mount_loop, FS_IPC_ERROR, dm_handle_mount_reply, 0) != 0) {
        return -1;
    }
    if (wasmos_sys_event_set_default(&g_dm_mount_loop, dm_handle_ipc_default, 0) != 0) {
        return -1;
    }
    return 0;
}

static int dm_register_rules_handlers(void) {
    if (wasmos_sys_event_set_default(&g_dm_rules_loop, dm_handle_ipc_default, 0) != 0) {
        return -1;
    }
    return 0;
}

/* Whether one pci_match rule accepts one enumerated device.  A rule constrains
 * only the fields it names; every field it leaves unset holds the wildcard
 * (MATCH_ANY_U8 / MATCH_ANY_U16), so 0 is a real class or vendor value and not a
 * "don't care". */
static int pci_rule_matches_record(const pci_match_rule_t* rule, const pci_device_record_t* rec) {
    if (!rule || !rec) {
        return 0;
    }
    return (rule->bus == MATCH_ANY_U8 || rec->bus == rule->bus) &&
           (rule->slot == MATCH_ANY_U8 || rec->device == rule->slot) &&
           (rule->function == MATCH_ANY_U8 || rec->function == rule->function) &&
           (rule->class_code == MATCH_ANY_U8 || rec->class_code == rule->class_code) &&
           (rule->subclass == MATCH_ANY_U8 || rec->subclass == rule->subclass) &&
           (rule->prog_if == MATCH_ANY_U8 || rec->prog_if == rule->prog_if) &&
           (rule->vendor_id == MATCH_ANY_U16 || rec->vendor_id == rule->vendor_id) &&
           (rule->device_id == MATCH_ANY_U16 || rec->device_id == rule->device_id);
}

/* Marks a PROC_IPC_MODULE_META_FILE request as describing an ACPI rule; the
 * rest of the tag is the rule's index in its list. */
#define DM_META_TAG_ACPI 0x80000000u

/* The answer to the PROC_IPC_MODULE_META_FILE in flight: the described rule
 * gets its declared windows (or, on a refusal, spawns without them, as a rule
 * with no metadata always has), the buffer is released -- which also revokes
 * the PM's loan -- and the next undescribed rule is asked about. Once none is
 * left, the queue is re-driven, since the rules held back may now be armed. A
 * reply for a rule set that has since been reloaded only releases the buffer. */
static void dm_on_meta_file_reply(void* user, const wasmos_ipc_message_t* msg) {
    uint32_t tag = (uint32_t)(uintptr_t)user;
    uint32_t ri = tag & ~DM_META_TAG_ACPI;
    wasmos_module_meta_file_desc_t desc;
    int ok = msg->type == PROC_IPC_RESP && g_dm.meta_req_bid >= 0 &&
             wasmos_xfer_buffer_read(g_dm.meta_req_bid, &desc, (int32_t)sizeof(desc), 0) == 0 &&
             desc.meta.version == WASMOS_MODULE_META_DESC_VERSION;
    if (g_dm.meta_req_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_dm.meta_req_bid);
        g_dm.meta_req_bid = -1;
    }
    g_dm.meta_req_pending = 0;
    if (g_dm.meta_req_generation == g_dm.meta_generation && (tag & DM_META_TAG_ACPI) != 0u &&
        ri < g_dm.acpi_match_rule_count) {
        acpi_match_rule_t* rule = &g_dm.acpi_match_rules[ri];
        rule->meta_pending = 0;
        if (ok) {
            rule->meta = desc.meta;
            rule->meta_valid = 1;
        } else {
            (void)printf("[device-manager] no metadata for %s (code %d); spawning it without "
                         "DMA\n",
                         rule->spawn_path,
                         (int)msg->arg1);
        }
    } else if (g_dm.meta_req_generation == g_dm.meta_generation && (tag & DM_META_TAG_ACPI) == 0u &&
               ri < g_dm.pci_match_rule_count) {
        pci_match_rule_t* rule = &g_dm.pci_match_rules[ri];
        rule->meta_pending = 0;
        if (ok) {
            rule->meta = desc.meta;
            rule->meta_valid = 1;
        } else {
            (void)printf("[device-manager] no metadata for %s (code %d); spawning it without "
                         "declared windows\n",
                         rule->spawn_path,
                         (int)msg->arg1);
        }
    }
    dm_meta_file_next();
    if (!g_dm.meta_req_pending) {
        queue_block_fs_rule_spawns();
    }
}

/* Asks the process manager to describe the first rule's driver that is not a
 * boot module and still waits for metadata, unless a request is already in
 * flight. The driver is read from where it would be spawned: /wasmos once that
 * is mounted, the initfs before. A request that cannot be sent leaves that rule
 * without metadata and moves on, so no rule waits forever. */
static void dm_meta_file_next(void) {
    static uint8_t req[sizeof(wasmos_module_meta_file_desc_t) + 104];
    wasmos_module_meta_file_desc_t desc;
    char path[104];
    if (g_dm.meta_req_pending) {
        return;
    }
    uint32_t rule_total = g_dm.pci_match_rule_count + g_dm.acpi_match_rule_count;
    for (uint32_t i = 0; i < rule_total; ++i) {
        /* PCI rules first, then ACPI rules; the reply finds its rule by tag. */
        uint32_t tag;
        uint8_t* meta_pending;
        const char* spawn_path;
        if (i < g_dm.pci_match_rule_count) {
            tag = i;
            meta_pending = &g_dm.pci_match_rules[i].meta_pending;
            spawn_path = g_dm.pci_match_rules[i].spawn_path;
        } else {
            uint32_t ri = i - g_dm.pci_match_rule_count;
            tag = ri | DM_META_TAG_ACPI;
            meta_pending = &g_dm.acpi_match_rules[ri].meta_pending;
            spawn_path = g_dm.acpi_match_rules[ri].spawn_path;
        }
        int32_t bid;
        uint32_t path_len;
        if (!*meta_pending) {
            continue;
        }
        path[0] = '\0';
        str_copy(path, sizeof(path), g_dm.system_mount_ready ? DEVMGR_SYSTEM_PREFIX : "/init/");
        wasmos_sys_str_append(path, sizeof(path), spawn_path);
        path_len = (uint32_t)strlen(path);
        memset(&desc, 0, sizeof(desc));
        desc.version = MODULE_META_FILE_DESC_VERSION;
        desc.path_off = (uint32_t)sizeof(desc);
        desc.path_len = path_len;
        memcpy(req, &desc, sizeof(desc));
        memcpy(req + sizeof(desc), path, path_len);
        bid = wasmos_xfer_stage(req, (int32_t)(sizeof(desc) + path_len));
        if (bid >= 0 &&
            wasmos_xfer_buffer_borrow(g_dm.proc_endpoint,
                                      bid,
                                      WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) >= 0 &&
            wasmos_sys_intent_send(&g_dm_spawn_loop,
                                   g_dm.proc_endpoint,
                                   g_dm.spawn_endpoint,
                                   PROC_IPC_MODULE_META_FILE,
                                   bid,
                                   0,
                                   (int32_t)(sizeof(desc) + path_len),
                                   0,
                                   dm_on_meta_file_reply,
                                   (void*)(uintptr_t)tag,
                                   0) == 0) {
            g_dm.meta_req_bid = bid;
            g_dm.meta_req_generation = g_dm.meta_generation;
            g_dm.meta_req_pending = 1;
            return;
        }
        if (bid >= 0) {
            (void)wasmos_xfer_buffer_release(bid);
        }
        *meta_pending = 0;
    }
}

/* Fetch and cache each match rule's driver descriptor -- PCI rules here or
 * deferred, ACPI rules always deferred -- and identify the boot storage
 * controller.
 *
 * A boot module is described here, synchronously: this runs once when the PCI
 * inventory is consumed, which is the only context where a blocking request to
 * process-manager is safe -- the queue walk that consumes this runs inside
 * event-handler dispatch, where the same request would be a nested receive. A
 * driver on a filesystem is described by a deferred PROC_IPC_MODULE_META_FILE
 * instead (dm_meta_file_next), since the PM reads it through fs-manager.
 *
 * The storage controller needs identifying separately because the block records
 * name its units by the controller's PCI address, and only a rule/device pair
 * whose module declares storage_bootstrap supplies it. The first such pair wins,
 * so rule order is the tiebreak. Only boot modules take part: the storage
 * driver brings up the filesystem a non-module driver would be read from. */
static void load_pci_rule_metadata(void) {
    g_dm.pci_rule_meta_dirty = 0;
    g_dm.meta_generation++;
    reset_selected_storage();
    for (uint32_t ri = 0; ri < g_dm.pci_match_rule_count; ++ri) {
        pci_match_rule_t* rule = &g_dm.pci_match_rules[ri];
        uint8_t storage_bootstrap = 0;
        spawn_caps_t caps = {0};
        int32_t module_index = -1;

        rule->meta_valid = 0;
        rule->meta_from_module = 0;
        rule->meta_pending = 0;
        if (!rule->active || rule->spawn_path[0] == '\0') {
            continue;
        }
        module_index = rule_module_index(rule->spawn_path);
        if (module_index < 0) {
            rule->meta_pending = g_dm.spawn_endpoint >= 0 ? 1u : 0u;
            continue;
        }
        if (query_driver_module_meta(module_index, &storage_bootstrap, &caps, &rule->meta) != 0) {
            continue;
        }
        rule->meta_valid = 1;
        rule->meta_from_module = 1;
        if (!storage_bootstrap || g_dm.selected_storage_has_record) {
            continue;
        }
        for (dm_record_t* record = dm_record_next(DEVMGR_RECORD_KIND_PCI, 0u); record;
             record = dm_record_next(DEVMGR_RECORD_KIND_PCI, dm_record_generation(record))) {
            const pci_device_record_t* rec = &record->u.dev;
            if (!pci_rule_matches_record(rule, rec)) {
                continue;
            }
            g_dm.selected_storage_record = *rec;
            g_dm.selected_storage_has_record = 1;
            break;
        }
    }
    /* ACPI rules are described only through the deferred request: none of
     * them drives boot storage, so none needs a blocking query. */
    for (uint32_t ri = 0; ri < g_dm.acpi_match_rule_count; ++ri) {
        acpi_match_rule_t* rule = &g_dm.acpi_match_rules[ri];
        rule->meta_valid = 0;
        rule->meta_pending =
            (rule->active && rule->spawn_path[0] != '\0' && g_dm.spawn_endpoint >= 0) ? 1u : 0u;
    }
    dm_meta_file_next();
}

static void consume_pci_inventory(void) {
    if (g_dm.inventory_endpoint < 0) {
        return;
    }
    g_dm_pci_scan_done = 0;
    console_write("[device-manager] waiting for pci-bus inventory\n");
    while (!g_dm_pci_scan_done) {
        dm_sysfs_poll();
        int32_t handled = wasmos_sys_event_loop_poll(&g_dm_inventory_loop, 16);
        if (handled < 0) {
            console_write("[device-manager] pci inventory recv failed\n");
            break;
        }
        if (handled == 0) {
            (void)wasmos_sched_yield();
        }
    }
    if (g_dm_pci_scan_done) {
        console_write("[device-manager] pci-bus scan complete\n");
    }
    load_pci_rule_metadata();
    queue_block_fs_rule_spawns();
}

/* Retire the rule action that just finished, and re-drive the queue.
 *
 * `ok` says whether the action succeeded: a spawn that the process manager
 * accepted, or a mount fs-manager placed. Both arrive here, because what a
 * completed rule leaves behind -- the rule marked spawned, /boot, /wasmos or
 * /user noted as ready, the armed slot cleared -- does not depend on which of the two the
 * rule asked for.
 *
 * A mount completion is DEFERRED: the request is sent from the spawn phase and
 * this runs later, from poll_mount_request_async, so nothing between the two may
 * assume the armed slot has already been retired. */
/* Why an armed spawn is given up on (give_up_on_active_spawn). */
#define DM_GIVE_UP_FAILED 0       /* it never became ready, retries spent */
#define DM_GIVE_UP_DECLINED 1     /* it ended cleanly before READY */
#define DM_GIVE_UP_KERNEL_OWNED 2 /* the kernel owns the device */

/* Record that the armed spawn will not be retried, and say so. `why` is a
 * DM_GIVE_UP_* reason: the driver failed, ended cleanly before READY
 * (dm_on_child_exited), or was refused because the kernel owns its device
 * (KERNEL_OWNED_DEVICE, dm_on_watch_spawn_reply).
 *
 * A PCI- or ACPI-matched device is marked given up on its rule, which both queue
 * walks skip. Without that mark the next walk re-armed the same device with a
 * fresh retry budget, and since only one spawn is in flight at a time, a driver
 * that could never start held the slot for every rule behind it -- the boot never
 * reached the drivers or the CLI. The other kinds need no mark: a block rule is
 * unqueued below, and an always-spawn rule was unqueued on its first failure. */
static void give_up_on_active_spawn(int why) {
    dm_record_t* record = dm_record_get(g_dm.active_rule_spawn_generation);
    int32_t ri = g_dm.active_rule_spawn_index;
    if (record && ri >= 0) {
        if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH &&
            ri < (int32_t)g_dm.pci_match_rule_count) {
            record->pci_rules_given_up |= 1u << (uint32_t)ri;
        } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ACPI_MATCH &&
                   ri < (int32_t)g_dm.acpi_match_rule_count) {
            record->acpi_rules_given_up |= 1u << (uint32_t)ri;
        }
    }
    char line[160];
    (void)snprintf(line,
                   sizeof(line),
                   why == DM_GIVE_UP_DECLINED
                       ? "[device-manager] %s declined the device: it found nothing to drive\n"
                   : why == DM_GIVE_UP_KERNEL_OWNED
                       ? "[device-manager] not driving the device of %s: it belongs to the "
                         "kernel\n"
                       : "[device-manager] gave up on %s: it never became ready\n",
                   g_dm.rule_spawn_path);
    console_write(line);
}

/* Retires the armed rule without spawning it again: its device is marked given
 * up (give_up_on_active_spawn), the rule's tracking is cleared and the queue is
 * re-driven, as for a spawn that succeeded. */
static void rule_spawn_give_up(int why) {
    give_up_on_active_spawn(why);
    g_dm.rule_spawn_pending = 0;
    if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS) {
        if (g_dm.active_rule_spawn_index >= 0 &&
            g_dm.active_rule_spawn_index < (int32_t)g_dm.block_fs_rule_count) {
            g_dm.block_fs_rules[g_dm.active_rule_spawn_index].queued = 0;
        }
    }
    g_dm.active_rule_spawn_kind = RULE_SPAWN_KIND_NONE;
    g_dm.active_rule_spawn_index = -1;
    g_dm.active_rule_spawn_generation = 0;
    g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
    g_dm.active_rule_fstype[0] = '\0';
    queue_block_fs_rule_spawns();
}

/* Clear the armed PCI or ACPI rule without completing or retrying it, and
 * re-drive the queue: its record has been removed, so the driver has no
 * device. The log reads `<verb> <driver>: <reason>`. */
static void dm_disarm_armed(const char* verb, const char* reason) {
    char line[192];
    (void)snprintf(
        line, sizeof(line), "[device-manager] %s %s: %s\n", verb, g_dm.rule_spawn_path, reason);
    console_write(line);
    g_dm.rule_spawn_pending = 0;
    g_dm.active_rule_spawn_kind = RULE_SPAWN_KIND_NONE;
    g_dm.active_rule_spawn_index = -1;
    g_dm.active_rule_spawn_generation = 0;
    g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
    g_dm.active_rule_fstype[0] = '\0';
    queue_block_fs_rule_spawns();
}

/* Disarm the armed PCI or ACPI rule when the record it was armed for is no
 * longer live: spawning its driver would hand it neither the device's
 * arguments nor, for a rule with ENV{RESTART}, to the supervisor
 * (dm_armed_rule_restart finds no record). Returns 1 when it disarmed. Run
 * before the armed spawn is sent; a spawn already sent is cancelled by the
 * removal (dm_cancel_spawn_for). */
static int dm_disarm_if_armed_record_gone(void) {
    if (!g_dm.rule_spawn_pending ||
        (g_dm.active_rule_spawn_kind != RULE_SPAWN_KIND_PCI_MATCH &&
         g_dm.active_rule_spawn_kind != RULE_SPAWN_KIND_ACPI_MATCH) ||
        dm_record_get(g_dm.active_rule_spawn_generation) != 0) {
        return 0;
    }
    dm_disarm_armed("not spawning", "its device left before the spawn");
    return 1;
}

/* Remember the driver the armed PCI or ACPI rule just started for its record:
 * the child's pid for a spawn of this service's own, or the unit's name for a
 * submission the supervisor accepted. A removal stops what is remembered; a
 * driver that cannot be remembered is logged, and a removal then leaves it
 * running. */
static void dm_remember_armed_driver(uint32_t pid, const char* unit) {
    if ((g_dm.active_rule_spawn_kind != RULE_SPAWN_KIND_PCI_MATCH &&
         g_dm.active_rule_spawn_kind != RULE_SPAWN_KIND_ACPI_MATCH) ||
        !dm_record_get(g_dm.active_rule_spawn_generation)) {
        return;
    }
    int rc = dm_driver_add(g_dm.active_rule_spawn_generation, pid, unit);
    if (rc != WASMOS_OK) {
        (void)printf("[device-manager] %s not remembered (status %d); a removal of its device "
                     "will not stop it\n",
                     g_dm.rule_spawn_path,
                     (int)rc);
    }
}

/* Queue the stop of a driver whose record is already gone: a child or unit a
 * cancelled spawn started after all. */
static void dm_stop_orphan_driver(uint32_t generation, uint32_t pid, const char* unit) {
    if (dm_driver_add(generation, pid, unit) != WASMOS_OK) {
        (void)printf("[device-manager] cannot stop %s for a removed device: no memory\n",
                     unit && unit[0] ? unit : g_dm.rule_spawn_path);
        return;
    }
    for (dm_driver_t* drv = dm_driver_next(generation, DM_DRIVER_LIVE, 0u); drv;
         drv = dm_driver_next(generation, DM_DRIVER_LIVE, 0u)) {
        drv->state = DM_DRIVER_STOP_DUE;
    }
}

/* The answer to one stop: PROC_IPC_KILL or SUPERVISOR_IPC_RETRACT_REQ. `user`
 * is the driver entry's id. The retraction's buffer is released, which revokes
 * its loan, and the entry is forgotten either way: a kill refused NOT_CHILD
 * names a driver that had already ended, and any other refusal is logged and
 * not retried, since the device it drove is gone. */
static void dm_on_stop_reply(void* user, const wasmos_ipc_message_t* msg) {
    dm_driver_t* drv = dm_driver_get((uint32_t)(uintptr_t)user);
    if (!drv) {
        return;
    }
    if (drv->stop_bid >= 0) {
        (void)wasmos_xfer_buffer_release(drv->stop_bid);
    }
    const int refused =
        drv->unit[0] != '\0' ? msg->type != SUPERVISOR_IPC_RESP : msg->type != PROC_IPC_RESP;
    const int32_t code = drv->unit[0] != '\0' ? msg->arg0 : msg->arg1;
    if (refused && !(drv->unit[0] == '\0' && code == WASMOS_ERR_PROC_PM_KILL_NOT_CHILD)) {
        char line[192];
        (void)snprintf(line,
                       sizeof(line),
                       "[device-manager] stopping the driver of a removed device (%s%s) failed: "
                       "%s\n",
                       drv->unit[0] != '\0' ? "unit " : "pid ",
                       drv->unit[0] != '\0' ? drv->unit : "",
                       wasmos_error_code_name((wasmos_error_code_t)code));
        console_write(line);
    }
    dm_driver_forget(drv);
}

/* 1 when `loop` has more than one intent slot free. A stop never takes a
 * loop's last slot: that one is the armed rule's, whose spawn or submission
 * would otherwise fail and burn a retry while a removal's stops drain. */
static int dm_loop_has_spare_intent(const wasmos_sys_event_loop_t* loop) {
    int32_t free_slots = 0;
    for (int32_t k = 0; k < WASMOS_SYS_INTENT_MAX; ++k) {
        free_slots += loop->intents[k].in_use ? 0 : 1;
    }
    return free_slots > 1;
}

/* Send the stop of one driver due to stop. Returns 0 when it was sent, or
 * refused for good (logged, and the entry forgotten), and
 * WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL when it is to be retried: its loop has no
 * spare intent slot, the peer's queue or memory is momentarily full, or, for a
 * unit, the supervisor is not bound yet. The entry then stays due and the pump
 * sends it on a later turn. */
static int32_t dm_send_stop(dm_driver_t* drv) {
    void* user = (void*)(uintptr_t)drv->header.id;
    int32_t rc;
    if (!dm_loop_has_spare_intent(drv->unit[0] == '\0' ? &g_dm_spawn_loop : &g_dm_sv_loop)) {
        return WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL;
    }
    if (drv->unit[0] == '\0') {
        rc = wasmos_sys_intent_send(&g_dm_spawn_loop,
                                    g_dm.proc_endpoint,
                                    g_dm.spawn_endpoint,
                                    PROC_IPC_KILL,
                                    (int32_t)drv->pid,
                                    0,
                                    PROC_EXIT_REASON_DEVICE_GONE,
                                    0,
                                    dm_on_stop_reply,
                                    user,
                                    0);
    } else {
        /* SUPERVISOR_UNIT_FLAG_DEVICE_GONE is refused until #718, so the unit
         * is retracted plainly: killed, not restarted, its end no failure. */
        static wasmos_supervisor_unit_desc_t desc;
        int32_t bid;
        if (g_dm.supervisor_endpoint < 0) {
            return WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL;
        }
        memset(&desc, 0, sizeof(desc));
        desc.version = SUPERVISOR_UNIT_DESC_VERSION;
        desc.name_len = (uint32_t)strlen(drv->unit);
        memcpy(desc.name, drv->unit, desc.name_len + 1u);
        bid = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
        if (bid < 0) {
            rc = WASMOS_NOMEM;
        } else if (wasmos_xfer_buffer_borrow(
                       g_dm.supervisor_endpoint, bid, WASMOS_BUFFER_GRANT_READ) < 0) {
            (void)wasmos_xfer_buffer_release(bid);
            rc = WASMOS_ERR_LIBSYS_BAD_ARGS;
        } else {
            rc = wasmos_sys_intent_send(&g_dm_sv_loop,
                                        g_dm.supervisor_endpoint,
                                        g_dm.sv_endpoint,
                                        SUPERVISOR_IPC_RETRACT_REQ,
                                        bid,
                                        0,
                                        (int32_t)sizeof(desc),
                                        0,
                                        dm_on_stop_reply,
                                        user,
                                        0);
            if (rc != 0) {
                (void)wasmos_xfer_buffer_release(bid);
            } else {
                drv->stop_bid = bid;
            }
        }
    }
    if (rc == WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL || rc == WASMOS_FULL || rc == WASMOS_NOMEM) {
        return WASMOS_ERR_LIBSYS_INTENT_TABLE_FULL;
    }
    if (rc != 0) {
        (void)printf("[device-manager] cannot stop the driver of a removed device (%s): %d\n",
                     drv->unit[0] != '\0' ? drv->unit : "pid",
                     (int)rc);
        dm_driver_forget(drv);
        return 0;
    }
    drv->state = DM_DRIVER_STOP_SENT;
    return 0;
}

/* Send every due stop the loops have room for. */
static void dm_pump_driver_stops(void) {
    uint32_t after = 0;
    for (dm_driver_t* drv = dm_driver_next(0u, DM_DRIVER_STOP_DUE, 0u); drv;
         drv = dm_driver_next(0u, DM_DRIVER_STOP_DUE, after)) {
        after = drv->header.id;
        (void)dm_send_stop(drv);
    }
}

/* Cancel the armed rule's spawn when it is for the record of `generation`
 * (docs/architecture/43-device-lifecycle.md, "Publication and Removal",
 * step 2). Not yet sent, it is disarmed. Sent to the PM, the child is killed
 * with PROC_EXIT_REASON_DEVICE_GONE: now when the PM has named it, otherwise
 * when it answers (dm_on_watch_spawn_reply). Submitted to the supervisor, an
 * accepted unit is retracted when it answers (dm_on_submit_reply). */
static void dm_cancel_spawn_for(uint32_t generation) {
    if (!g_dm.rule_spawn_pending || g_dm.active_rule_spawn_generation != generation ||
        (g_dm.active_rule_spawn_kind != RULE_SPAWN_KIND_PCI_MATCH &&
         g_dm.active_rule_spawn_kind != RULE_SPAWN_KIND_ACPI_MATCH)) {
        return;
    }
    if (g_dm.watch_spawn_pending) {
        if (g_dm.watch_spawn_pid == 0u) {
            g_dm.watch_spawn_cancelled = 1;
            return;
        }
        dm_stop_orphan_driver(generation, g_dm.watch_spawn_pid, 0);
        g_dm.watch_spawn_pending = 0;
        g_dm.watch_spawn_pid = 0;
        dm_disarm_armed("stopping", "its device was removed while it started");
        return;
    }
    if (g_dm.submit_req_pending) {
        g_dm.submit_cancelled = 1;
        return;
    }
    dm_disarm_armed("not spawning", "its device was removed");
}

/* Remove a record (docs/architecture/43-device-lifecycle.md, "Publication and
 * Removal"): its drivers are queued to stop -- a supervised unit retracted, a
 * spawned child killed with PROC_EXIT_REASON_DEVICE_GONE -- the record and its
 * sysfs directory are dropped, and a spawn in flight for it is cancelled.
 * Its rule bookkeeping leaves with it, so the rules that matched it match the
 * next generation of its identity afresh. A block device or volume goes as on
 * its retirement, cancelling the mount rules it armed. The stops are sent
 * before this returns, as far as the loops have room.
 * TODO(#719): DEVMGR_EVENT_REMOVE is not published; no one subscribes yet.
 * TODO(#721): a removed volume's mounts are not force-detached; fs-manager
 * keeps serving them until their I/O fails. */
static void dm_remove_record(dm_record_t* record, const char* why) {
    const uint32_t generation = dm_record_generation(record);
    char identity[DEVMGR_IDENTITY_MAX];
    str_copy(identity, sizeof(identity), record->identity);
    for (dm_driver_t* drv = dm_driver_next(generation, DM_DRIVER_LIVE, 0u); drv;
         drv = dm_driver_next(generation, DM_DRIVER_LIVE, 0u)) {
        drv->state = DM_DRIVER_STOP_DUE;
    }
    if (record->kind == DEVMGR_RECORD_KIND_BLOCK) {
        (void)registry_remove_block(identity);
    } else if (record->kind == DEVMGR_RECORD_KIND_VOLUME) {
        (void)registry_remove_volume(identity);
    } else {
        dm_sysfs_retire(record);
        dm_record_drop(record);
    }
    /* After the drop: cancelling re-drives the rule queue, which would arm a
     * rule for the record again while it was still live. */
    dm_cancel_spawn_for(generation);
    char line[256];
    (void)snprintf(line,
                   sizeof(line),
                   "[device-manager] removed %s (generation %u): %s\n",
                   identity,
                   (unsigned)generation,
                   why);
    console_write(line);
    dm_pump_driver_stops();
}

/* Remove every orphan whose hold has passed, deepest first. */
static void dm_sweep_due_orphans(void) {
    const uint32_t now = (uint32_t)wasmos_sched_ticks();
    for (dm_record_t* record = dm_record_next_due_orphan(now); record;
         record = dm_record_next_due_orphan(now)) {
        dm_remove_record(record, "its publisher ended and did not republish it");
    }
}

/* WASMOS_IPC_HANGUP on devmgr.inv: a context that sent to it has ended
 * (arg1). The records it published are orphaned for WASMOS_BLOCK_HOLD_MS: a
 * publisher restarted within that window republishes and adopts them,
 * unchanged, and the rest are removed (dm_sweep_due_orphans). Messages on one
 * endpoint arrive in order, and the hangup is queued when the context ends, so
 * it precedes any publication of its successor. A context that published
 * nothing -- a mount query's sender -- orphans nothing. */
static void dm_on_inventory_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    const uint32_t deadline =
        (uint32_t)wasmos_sched_ticks() + (WASMOS_BLOCK_HOLD_MS * WASMOS_SCHED_TICK_HZ) / 1000u;
    const uint32_t n = dm_records_orphan((uint32_t)msg->arg1, deadline);
    if (n != 0u) {
        (void)printf("[device-manager] publisher context %u ended; holding its %u record(s) "
                     "for %u ms\n",
                     (unsigned)msg->arg1,
                     (unsigned)n,
                     (unsigned)WASMOS_BLOCK_HOLD_MS);
    }
}

static void rule_spawn_complete(int32_t ok) {
    if (ok) {
        g_dm.rule_spawn_pending = 0;
        if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ALWAYS) {
            if (g_dm.active_rule_spawn_index >= 0 &&
                g_dm.active_rule_spawn_index < (int32_t)g_dm.always_spawn_rule_count) {
                always_spawn_rule_t* rule = &g_dm.always_spawn_rules[g_dm.active_rule_spawn_index];
                rule->spawned = 1;
                rule->queued = 0;
            }
        } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS) {
            if (g_dm.active_rule_spawn_index >= 0 &&
                g_dm.active_rule_spawn_index < (int32_t)g_dm.block_fs_rule_count) {
                block_fs_rule_t* rule = &g_dm.block_fs_rules[g_dm.active_rule_spawn_index];
                rule->spawned = 1;
                rule->queued = 0;
                if (wasmos_sys_streq(rule->mount, "/boot")) {
                    g_dm.boot_mount_ready = 1;
                    queue_always_spawn_rules();
                } else if (wasmos_sys_streq(rule->mount, "/wasmos")) {
                    g_dm.system_mount_ready = 1;
                    queue_always_spawn_rules();
                } else if (wasmos_sys_streq(rule->mount, "/user")) {
                    g_dm.user_mount_ready = 1;
                }
            }
        } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH) {
            dm_record_t* record = dm_record_get(g_dm.active_rule_spawn_generation);
            if (record && g_dm.active_rule_spawn_index >= 0 &&
                g_dm.active_rule_spawn_index < (int32_t)g_dm.pci_match_rule_count) {
                record->pci_rules_spawned |= 1u << (uint32_t)g_dm.active_rule_spawn_index;
            }
        } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ACPI_MATCH) {
            dm_record_t* record = dm_record_get(g_dm.active_rule_spawn_generation);
            if (record && g_dm.active_rule_spawn_index >= 0 &&
                g_dm.active_rule_spawn_index < (int32_t)g_dm.acpi_match_rule_count) {
                record->acpi_rules_spawned |= 1u << (uint32_t)g_dm.active_rule_spawn_index;
            }
        }
        /* Clear the completed spawn's tracking BEFORE re-driving the
         * queue. queue_block_fs_rule_spawns() arms the next rule by
         * writing active_rule_spawn_kind/_index, so re-driving first
         * and clearing afterwards downgrades that freshly armed
         * spawn to kind NONE while leaving rule_spawn_pending set --
         * and a kind-NONE rule spawn takes the no-capability,
         * no-args PROC_IPC_SPAWN_PATH_SYNC path, so the driver
         * starts without the driver=/unit= startup args that tell it
         * which disk it was spawned for. Only the FIRST block_fs
         * rule of a rule set is armed from outside this block, which
         * is why a single-rule set never showed it.
         *
         * The call below is therefore both the reset point and the
         * re-drive: only one spawn is pending at a time, so without
         * it every block_fs rule after the first stays queued
         * forever. */
        g_dm.active_rule_spawn_kind = RULE_SPAWN_KIND_NONE;
        g_dm.active_rule_spawn_index = -1;
        g_dm.active_rule_spawn_generation = 0;
        g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
        g_dm.active_rule_fstype[0] = '\0';
        queue_block_fs_rule_spawns();
    } else {
        /* Spawn failed or timed out; apply retry policy. */
        if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ALWAYS &&
            g_dm.active_rule_spawn_index >= 0 &&
            g_dm.active_rule_spawn_index < (int32_t)g_dm.always_spawn_rule_count) {
            g_dm.always_spawn_rules[g_dm.active_rule_spawn_index].queued = 0;
        }
        /* A block rule whose table was replaced while its request was in
         * flight has no row to retry (dm_rules_load_block_fs): its tracking is
         * cleared and the queue re-driven, which arms the new table's rule
         * for the device if one matches. */
        if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS &&
            g_dm.active_rule_spawn_index < 0) {
            g_dm.rule_spawn_pending = 0;
            g_dm.rule_spawn_retries = 0;
            g_dm.active_rule_spawn_kind = RULE_SPAWN_KIND_NONE;
            g_dm.active_rule_spawn_generation = 0;
            g_dm.active_rule_spawn_caps = (spawn_caps_t){0};
            g_dm.active_rule_fstype[0] = '\0';
            queue_block_fs_rule_spawns();
            return;
        }
        g_dm.rule_spawn_retries++;
        if (g_dm.rule_spawn_retries > 8) {
            rule_spawn_give_up(DM_GIVE_UP_FAILED);
        }
    }
}

/* Ask fs-manager to mount `fstype` at `mount`, WITHOUT waiting for the answer.
 *
 * The device manager does not spawn a filesystem: it decides, from the rules and
 * from what it has enumerated, that one BELONGS at a path, and fs-manager places
 * it. That keeps one owner per mount -- the same service that holds the mount
 * table, answers `mount`, and parents the backend it spawned, which is what makes
 * the mount removable again.
 *
 * Not waiting is required, not a refinement. fs-manager spawns the backend
 * through the process manager, which READS the module through fs-manager; a
 * device manager blocking here would hold its query endpoint shut for the whole
 * bring-up of that driver, and everything it answers is upstream of one.
 *
 * The descriptor is `key=value` text in a buffer this service OWNS and grants
 * fs-manager READ -- the owner-push shape of every buffer-carrying request
 * (docs/architecture/12-dma-transfers.md). The buffer is held until the reply
 * arrives, because fs-manager reads it inside its own handler and nothing here
 * can observe when that finishes.
 *
 * Returns 0 when the request was sent. */
static int dm_mount_request_send(const char* fstype, const char* mount, const char* source_id) {
    char desc[DM_RULE_SPAWN_ARGS_MAX];
    int32_t len;
    int32_t bid;
    int32_t grant;

    if (!fstype || fstype[0] == '\0' || !mount || mount[0] == '\0') {
        return -1;
    }
    if (ensure_fs_endpoint() != 0) {
        return -1;
    }
    desc[0] = '\0';
    str_copy(desc, sizeof(desc), "type=");
    wasmos_sys_str_append(desc, sizeof(desc), fstype);
    wasmos_sys_str_append(desc, sizeof(desc), " mount=");
    wasmos_sys_str_append(desc, sizeof(desc), mount);
    if (source_id && source_id[0] != '\0') {
        wasmos_sys_str_append(desc, sizeof(desc), " source=");
        wasmos_sys_str_append(desc, sizeof(desc), source_id);
    }
    len = wasmos_sys_strlen(desc);
    if (len <= 0 || len >= wasmos_xfer_buffer_size()) {
        return -1;
    }
    bid = wasmos_xfer_buffer_acquire(len);
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_write(bid, desc, len, 0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    grant = wasmos_xfer_buffer_borrow(g_dm.fs_endpoint, bid, WASMOS_BUFFER_GRANT_READ);
    if (grant < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    g_dm.mount_req_id = g_dm.request_id++;
    if (wasmos_ipc_send(g_dm.fs_endpoint,
                        g_dm.mount_reply_endpoint,
                        FSMGR_IPC_MOUNT_REQ,
                        g_dm.mount_req_id,
                        len,
                        0,
                        bid,
                        grant) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    g_dm.mount_req_bid = bid;
    g_dm.mount_req_pending = 1;
    g_dm_mount_wait.pending = 1;
    g_dm_mount_wait.done = 0;
    return 0;
}

static void dm_on_supervisor_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    g_dm.supervisor_endpoint = endpoint;
}

/* The supervisor's answer to the armed rule's submission retires the rule: an
 * accepted unit is the supervisor's to spawn, watch and restart from here on,
 * and a refused one goes through the rule's retry policy like a failed spawn.
 * The supervisor has copied the descriptor before it answers, so the buffer is
 * released here, which also revokes its loan. */
static void dm_on_submit_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    g_dm.submit_req_pending = 0;
    if (g_dm.submit_req_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_dm.submit_req_bid);
        g_dm.submit_req_bid = -1;
    }
    if (g_dm.submit_cancelled) {
        g_dm.submit_cancelled = 0;
        if (msg->type == SUPERVISOR_IPC_RESP) {
            dm_stop_orphan_driver(g_dm.active_rule_spawn_generation, 0u, g_dm.submit_unit);
        }
        dm_disarm_armed("retracting", "its device was removed while it was submitted");
        dm_pump_driver_stops();
        return;
    }
    if (msg->type != SUPERVISOR_IPC_RESP) {
        (void)printf("[device-manager] the supervisor refused %s\n", g_dm.rule_spawn_path);
        rule_spawn_complete(0);
        return;
    }
    dm_remember_armed_driver(0u, g_dm.submit_unit);
    rule_spawn_complete(1);
}

/* The armed rule's ENV{RESTART} policy and the instance key of its device
 * ("acpi:<base of its first window>", "pci:<bus>:<device>.<function>"), or NULL when the rule
 * names no policy and the device manager spawns the driver itself. */
static const char* dm_armed_rule_restart(char* instance, uint32_t cap) {
    const dm_record_t* record = dm_record_get(g_dm.active_rule_spawn_generation);
    const pci_device_record_t* rec;
    const char* restart = 0;
    if (g_dm.active_rule_spawn_index < 0 || !record) {
        return 0;
    }
    rec = &record->u.dev;
    if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ACPI_MATCH &&
        g_dm.active_rule_spawn_index < (int32_t)g_dm.acpi_match_rule_count) {
        restart = g_dm.acpi_match_rules[g_dm.active_rule_spawn_index].restart;
        (void)snprintf(instance,
                       cap,
                       rec->bars[0].kind == WASMOS_PCI_BAR_IO ? "acpi:%04llx" : "acpi:%llx",
                       (unsigned long long)rec->bars[0].base);
    } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH &&
               g_dm.active_rule_spawn_index < (int32_t)g_dm.pci_match_rule_count) {
        restart = g_dm.pci_match_rules[g_dm.active_rule_spawn_index].restart;
        (void)snprintf(instance,
                       cap,
                       "pci:%02x:%02x.%u",
                       (unsigned)rec->bus,
                       (unsigned)rec->device,
                       (unsigned)rec->function);
    }
    return (restart && restart[0] != '\0') ? restart : 0;
}

/* The unit name of a spec dm_unit_spec wrote: its first word, which fits
 * SUPERVISOR_UNIT_NAME_MAX. `out` holds SUPERVISOR_UNIT_NAME_MAX + 1 bytes. */
static void dm_unit_name_of(const char* spec, char* out) {
    uint32_t n = 0;
    while (n < SUPERVISOR_UNIT_NAME_MAX && spec[n] != '\0' && spec[n] != ' ') {
        out[n] = spec[n];
        n++;
    }
    out[n] = '\0';
}

/* TODO(#718): a retraction without SUPERVISOR_UNIT_FLAG_DEVICE_GONE is answered
 * before the instance ends, and the unit keeps its name until then, so a
 * replug submitted meanwhile is refused EXISTS and goes through the retry
 * policy instead of starting at once. */
/* Hands the armed ACPI or PCI rule's driver to the supervisor under the rule's
 * restart policy: the unit is named for the device, and carries the startup
 * args and the grants a direct spawn would -- for a PCI driver including its
 * function, which the kernel quiesces whenever the driver ends. Returns 0 with
 * the submission in flight, or -1 with nothing sent -- the supervisor is not
 * bound yet, or the spec or the caps do not fit. */
static int dm_submit_rule(const char* instance, const char* restart, const char* path,
                          const char* args) {
    static wasmos_supervisor_submit_desc_t desc;
    int32_t spec_len;
    int32_t caps_len;
    int32_t bid;

    if (g_dm.supervisor_endpoint < 0) {
        return -1;
    }
    memset(&desc, 0, sizeof(desc));
    desc.version = SUPERVISOR_SUBMIT_DESC_VERSION;
    spec_len = dm_unit_spec(g_dm.rule_spawn_path,
                            instance,
                            path,
                            restart,
                            args,
                            desc.spec,
                            (uint32_t)sizeof(desc.spec));
    caps_len =
        dm_caps_v2_encode(&g_dm.active_rule_spawn_caps, desc.caps, (uint32_t)sizeof(desc.caps));
    if (spec_len <= 0 || caps_len <= 0) {
        return -1;
    }
    log_spawn_grant(path, &g_dm.active_rule_spawn_caps);
    desc.spec_len = (uint32_t)spec_len;
    desc.caps_len = (uint32_t)caps_len;
    dm_unit_name_of(desc.spec, g_dm.submit_unit);
    bid = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_borrow(g_dm.supervisor_endpoint, bid, WASMOS_BUFFER_GRANT_READ) < 0 ||
        wasmos_sys_intent_send(&g_dm_sv_loop,
                               g_dm.supervisor_endpoint,
                               g_dm.sv_endpoint,
                               SUPERVISOR_IPC_SUBMIT_REQ,
                               bid,
                               0,
                               (int32_t)sizeof(desc),
                               0,
                               dm_on_submit_reply,
                               0,
                               0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    g_dm.submit_req_bid = bid;
    g_dm.submit_req_pending = 1;
    (void)printf("[device-manager] handed to the supervisor: %s\n", desc.spec);
    return 0;
}

/* Follows the "supervisor" name on a loop of its own. The loop's endpoint joins
 * the IDLE select set and the loop drops the select-set its init made, so the
 * IDLE phase pumps it without parking on it (wasmos_sys_event_loop_poll). A
 * failure here leaves sv_endpoint and supervisor_endpoint at -1: nothing
 * follows the supervisor, and every rule then spawns its driver directly. */
static void dm_supervisor_init(void) {
    g_dm.sv_endpoint = wasmos_ipc_create_endpoint();
    if (g_dm.sv_endpoint < 0) {
        console_write("[device-manager] supervisor endpoint create failed\n");
        return;
    }
    wasmos_sys_event_loop_init(&g_dm_sv_loop, g_dm.sv_endpoint, 0xE300);
    if (g_dm_sv_loop.select_id >= 0) {
        (void)wasmos_ipc_select_destroy(g_dm_sv_loop.select_id);
        g_dm_sv_loop.select_id = -1;
    }
    memset(&g_dm_sv_watch, 0, sizeof(g_dm_sv_watch));
    if ((g_dm_idle_select_id >= 0 &&
         wasmos_ipc_select_add(g_dm_idle_select_id, g_dm.sv_endpoint) != 0) ||
        wasmos_sys_event_set_default(&g_dm_sv_loop, dm_handle_ipc_default, 0) != 0 ||
        wasmos_sys_svc_watch_set_init(&g_dm_sv_watches, &g_dm_sv_loop, g_dm.proc_endpoint) != 0 ||
        wasmos_sys_svc_watch_start(
            &g_dm_sv_watches, &g_dm_sv_watch, "supervisor", 0, dm_on_supervisor_bound, 0, 0) != 0) {
        console_write("[device-manager] supervisor watch failed; drivers spawn directly\n");
        g_dm.sv_endpoint = -1;
    }
}

/* Ends the watched spawn of the armed rule: ok retires the rule, otherwise its
 * retry policy applies (rule_spawn_complete). The child's later events no longer
 * match anything and are ignored. */
static void dm_watch_spawn_finish(int32_t ok) {
    if (ok) {
        dm_remember_armed_driver(g_dm.watch_spawn_pid, 0);
    }
    g_dm.watch_spawn_pending = 0;
    g_dm.watch_spawn_pid = 0;
    rule_spawn_complete(ok);
}

/* Logs why a rule's spawn was refused: the cause chain the process manager
 * wrote into the descriptor (wasmos_spawn_watch_desc_t.error_chain), or `code`
 * alone when it wrote none or the buffer is gone. */
static void dm_log_spawn_cause(int32_t code) {
    wasmos_error_t err;
    char chain[256];
    wasmos_error_init(&err);
    if (g_dm.watch_spawn_bid < 0 ||
        wasmos_xfer_buffer_read(g_dm.watch_spawn_bid,
                                &err.flags,
                                (int32_t)sizeof(err.flags),
                                (int32_t)offsetof(wasmos_spawn_watch_desc_t, error_flags)) != 0 ||
        wasmos_xfer_buffer_read(g_dm.watch_spawn_bid,
                                err.chain,
                                (int32_t)sizeof(err.chain),
                                (int32_t)offsetof(wasmos_spawn_watch_desc_t, error_chain)) != 0 ||
        err.chain[0].domain == 0) {
        wasmos_error_set(&err, WASMOS_ERR_DOMAIN_OF(code), WASMOS_ERR_CODE_OF(code), 0u);
    }
    (void)wasmos_error_names_chain(&err, chain, sizeof(chain));
    (void)printf("[device-manager] spawn refused path=%s: %s\n", g_dm.rule_spawn_path, chain);
}

/* The PM's answer to PROC_IPC_SPAWN_WATCHED. It has read the request and written
 * the reply fields -- or, on a refusal, the cause chain -- before answering, so
 * the buffer is read for a refusal's cause and then released, which also
 * revokes its loan. Success names the child, which is still to latch READY; the
 * deadline for that starts now. A refusal because the kernel owns the device
 * gives the rule up at once; any other goes through its retry policy. */
static void dm_on_watch_spawn_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    const int refused = msg->type != PROC_IPC_RESP || msg->arg0 <= 0;
    if (g_dm.watch_spawn_pending && refused) {
        dm_log_spawn_cause(msg->arg1);
    }
    if (g_dm.watch_spawn_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_dm.watch_spawn_bid);
        g_dm.watch_spawn_bid = -1;
    }
    if (!g_dm.watch_spawn_pending) {
        return;
    }
    if (g_dm.watch_spawn_cancelled) {
        g_dm.watch_spawn_cancelled = 0;
        g_dm.watch_spawn_pending = 0;
        if (!refused) {
            dm_stop_orphan_driver(g_dm.active_rule_spawn_generation, (uint32_t)msg->arg0, 0);
        }
        dm_disarm_armed("stopping", "its device was removed while it started");
        dm_pump_driver_stops();
        return;
    }
    if (refused && msg->arg1 == WASMOS_ERR_PROC_SPAWN_KERNEL_OWNED_DEVICE) {
        /* The kernel keeps the device for itself (the diagnosis doorbell
         * UART): a retry would be refused the same way. */
        g_dm.watch_spawn_pending = 0;
        g_dm.watch_spawn_pid = 0;
        rule_spawn_give_up(DM_GIVE_UP_KERNEL_OWNED);
        return;
    }
    if (refused) {
        dm_watch_spawn_finish(0);
        return;
    }
    g_dm.watch_spawn_pid = (uint32_t)msg->arg0;
    g_dm.watch_spawn_deadline =
        (uint32_t)wasmos_sched_ticks() + (DM_SPAWN_TIMEOUT_MS * WASMOS_SCHED_TICK_HZ) / 1000u;
}

static void dm_on_child_ready(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_dm.watch_spawn_pending && g_dm.watch_spawn_pid != 0u &&
        (uint32_t)msg->arg0 == g_dm.watch_spawn_pid) {
        dm_watch_spawn_finish(1);
    }
}

/* A child that exits before READY with a failure status is a failed spawn and
 * goes through the rule's retry policy. One that exits with status 0 has
 * DECLINED the device -- it looked and found nothing to drive, as the ramfb
 * driver does on a machine with fw_cfg but no ramfb -- so the device is retired
 * on its rule like one given up on, without a retry: a retry would find the same
 * nothing. One that exits later is not this service's to restart:
 * a driver that must come back is a supervised unit (ENV{RESTART}). */
static void dm_on_child_exited(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    dm_driver_forget_pid((uint32_t)msg->arg0);
    if (g_dm.watch_spawn_pending && g_dm.watch_spawn_pid != 0u &&
        (uint32_t)msg->arg0 == g_dm.watch_spawn_pid) {
        if (msg->arg1 == 0) {
            g_dm.watch_spawn_pending = 0;
            g_dm.watch_spawn_pid = 0;
            rule_spawn_give_up(DM_GIVE_UP_DECLINED);
            return;
        }
        (void)printf("[device-manager] %s exited before ready status=%d\n",
                     g_dm.rule_spawn_path,
                     (int)msg->arg1);
        dm_watch_spawn_finish(0);
    }
}

/* A child that neither latches READY nor exits within DM_SPAWN_TIMEOUT_MS is
 * still running, so the rule is given up rather than retried: a retry would
 * start a second driver for the same device. */
static void dm_watch_spawn_check_deadline(void) {
    if (!g_dm.watch_spawn_pending || g_dm.watch_spawn_pid == 0u ||
        (int32_t)((uint32_t)wasmos_sched_ticks() - g_dm.watch_spawn_deadline) < 0) {
        return;
    }
    (void)printf("[device-manager] %s (pid %u) never became ready; giving up on the device\n",
                 g_dm.rule_spawn_path,
                 (unsigned)g_dm.watch_spawn_pid);
    /* It keeps running with the device's grants, so a removal stops it. */
    dm_remember_armed_driver(g_dm.watch_spawn_pid, 0);
    g_dm.watch_spawn_pending = 0;
    g_dm.watch_spawn_pid = 0;
    rule_spawn_give_up(DM_GIVE_UP_FAILED);
}

/* Spawns the armed rule's driver from `path` with its startup args and every
 * grant in active_rule_spawn_caps -- windows, IRQ lines and the PCI function --
 * WITHOUT waiting: the outcome arrives on spawn_endpoint and retires the rule
 * (dm_on_watch_spawn_reply, dm_on_child_ready, dm_on_child_exited). The request
 * lives in a buffer this service owns and lends the PM READ|WRITE, the PM
 * writing the child's pid back into it. Returns 0 with the spawn in flight, or
 * -1 with nothing sent. */
static int dm_watch_spawn_send(const char* path, const char* args) {
    int32_t len;
    int32_t bid;
    if (g_dm.spawn_endpoint < 0) {
        return -1;
    }
    len = dm_watch_spawn_encode(path,
                                args,
                                &g_dm.active_rule_spawn_caps,
                                g_dm.spawn_endpoint,
                                g_dm_watch_spawn_req,
                                (uint32_t)sizeof(g_dm_watch_spawn_req));
    if (len < 0) {
        return -1;
    }
    bid = wasmos_xfer_stage(g_dm_watch_spawn_req, len);
    if (bid < 0) {
        return -1;
    }
    if (wasmos_xfer_buffer_borrow(
            g_dm.proc_endpoint, bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) < 0 ||
        wasmos_sys_intent_send(&g_dm_spawn_loop,
                               g_dm.proc_endpoint,
                               g_dm.spawn_endpoint,
                               PROC_IPC_SPAWN_WATCHED,
                               bid,
                               0,
                               len,
                               0,
                               dm_on_watch_spawn_reply,
                               0,
                               0) != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return -1;
    }
    g_dm.watch_spawn_bid = bid;
    g_dm.watch_spawn_pid = 0;
    g_dm.watch_spawn_pending = 1;
    return 0;
}

/* Creates spawn_endpoint and its loop. The endpoint joins the IDLE select set
 * and the loop drops the select-set its init made, as for the supervisor loop.
 * A failure leaves spawn_endpoint at -1, and rule drivers then fall back to the
 * synchronous path spawn, which carries at most one I/O window. */
static void dm_spawn_loop_init(void) {
    int32_t ep = wasmos_ipc_create_endpoint();
    if (ep < 0) {
        console_write("[device-manager] spawn endpoint create failed\n");
        return;
    }
    wasmos_sys_event_loop_init(&g_dm_spawn_loop, ep, 0xE400);
    if (g_dm_spawn_loop.select_id >= 0) {
        (void)wasmos_ipc_select_destroy(g_dm_spawn_loop.select_id);
        g_dm_spawn_loop.select_id = -1;
    }
    if ((g_dm_idle_select_id >= 0 && wasmos_ipc_select_add(g_dm_idle_select_id, ep) != 0) ||
        wasmos_sys_event_set_default(&g_dm_spawn_loop, dm_handle_ipc_default, 0) != 0 ||
        wasmos_sys_event_register(&g_dm_spawn_loop, PROC_IPC_CHILD_READY, dm_on_child_ready, 0) !=
            0 ||
        wasmos_sys_event_register(&g_dm_spawn_loop, PROC_IPC_CHILD_EXITED, dm_on_child_exited, 0) !=
            0) {
        console_write("[device-manager] spawn loop init failed\n");
        return;
    }
    g_dm.spawn_endpoint = ep;
}

/* Whether the per-rule descriptors a rules load invalidated are to be refetched
 * on the next pass of the main loop. */
static int dm_rule_meta_refresh_due(void) {
    return g_dm.pci_rule_meta_dirty && !g_dm.rule_spawn_pending &&
           dm_record_count(DEVMGR_RECORD_KIND_PCI | DEVMGR_RECORD_KIND_ACPI) > 0u;
}

static hw_spawn_target_t next_spawn_target(void) {
    if (g_dm.need_pci_bus) {
        return HW_SPAWN_PCI_BUS;
    }
    if (g_dm.need_acpi_bus) {
        return HW_SPAWN_ACPI_BUS;
    }
    /* A mount request is in flight for the armed rule, which stays armed until
     * fs-manager answers. Re-entering the spawn phase here would send it a
     * second time. */
    if (g_dm.mount_req_pending || g_dm.submit_req_pending || g_dm.watch_spawn_pending) {
        return HW_SPAWN_NONE;
    }
    if (g_dm.rule_spawn_pending &&
        (g_dm.rule_spawn_path[0] != '\0' || g_dm.active_rule_fstype[0] != '\0')) {
        /* While the system rules are due but not loaded yet, no new
         * rule-derived spawn starts. Loading them resets all rule tables
         * (including active_rule_spawn_index), so allowing a spawn to begin
         * before rules_system_loaded=1 creates a window where
         * poll_system_rules_async can corrupt the active spawn's tracking state.
         * Stay in HW_PHASE_IDLE and let load_rules_if_available() complete the
         * async rules fetch before transitioning back to HW_PHASE_SPAWN. */
        if (dm_system_rules_due() && !g_dm.rules_system_loaded) {
            return HW_SPAWN_NONE;
        }
        /* A rule naming a restart policy belongs to the supervisor. While the
         * "supervisor" watch is live but has not bound, the rule waits in the
         * idle phase, which pumps the watch; spawning it directly would leave
         * its driver unrestarted for good. The bootstrap rules fire before the
         * first idle, so without this wait the earliest supervised driver --
         * the storage controller -- always ran unsupervised. The supervisor is
         * critical (its end halts the system), so a live watch binds. */
        if (g_dm.sv_endpoint >= 0 && g_dm.supervisor_endpoint < 0) {
            char instance[24];
            if (dm_armed_rule_restart(instance, sizeof(instance))) {
                return HW_SPAWN_NONE;
            }
        }
        return HW_SPAWN_RULE_PATH;
    }
    return HW_SPAWN_NONE;
}

static void handle_query_message_fields(const wasmos_ipc_message_t* msg) {
    int32_t type = msg ? msg->type : 0;
    int32_t req_id = msg ? msg->request_id : 0;
    int32_t source = msg ? msg->source : 0;
    int32_t index = msg ? msg->arg0 : 0;
    if (type != DEVMGR_QUERY_MOUNT_REQ) {
        /* arg1 echoes the rejected type for diagnostics. */
        (void)wasmos_ipc_send(source,
                              g_dm.query_endpoint,
                              FS_IPC_ERROR,
                              req_id,
                              WASMOS_ERR_DEVMGR_UNSUPPORTED_QUERY,
                              type,
                              0,
                              0);
        return;
    }
    if (index == 0) {
        uint32_t a1 = 0;
        uint32_t a2 = 0;
        uint32_t a3 = 0;
        if (g_dm.selected_storage_has_record) {
            const pci_device_record_t* rec = &g_dm.selected_storage_record;
            a1 = ((uint32_t)rec->bus << 24) | ((uint32_t)rec->device << 16) |
                 ((uint32_t)rec->function << 8) | (uint32_t)rec->class_code;
            a2 = ((uint32_t)rec->subclass << 24) | ((uint32_t)rec->prog_if << 16) |
                 (uint32_t)rec->vendor_id;
            a3 = (uint32_t)rec->device_id | ((uint32_t)1u << 31);
        }
        (void)wasmos_ipc_send(source,
                              g_dm.query_endpoint,
                              DEVMGR_MOUNT_INFO,
                              req_id,
                              0,
                              (int32_t)a1,
                              (int32_t)a2,
                              (int32_t)a3);
        return;
    }
    if (index == 1) {
        if (g_dm.boot_mount_ready) {
            (void)wasmos_ipc_send(
                source, g_dm.query_endpoint, DEVMGR_MOUNT_INFO, req_id, 1, 0, 0, 0);
        } else {
            (void)wasmos_ipc_send(
                source, g_dm.query_endpoint, DEVMGR_QUERY_DONE, req_id, 0, 0, 0, 0);
        }
        return;
    }
    if (index == 2) {
        if (g_dm.user_mount_ready) {
            uint32_t a1 = 0;
            uint32_t a2 = 0;
            uint32_t a3 = 0;
            if (g_dm.selected_storage_has_record) {
                const pci_device_record_t* rec = &g_dm.selected_storage_record;
                a1 = ((uint32_t)rec->bus << 24) | ((uint32_t)rec->device << 16) |
                     ((uint32_t)rec->function << 8) | (uint32_t)rec->class_code;
                a2 = ((uint32_t)rec->subclass << 24) | ((uint32_t)rec->prog_if << 16) |
                     (uint32_t)rec->vendor_id;
                a3 = (uint32_t)rec->device_id | ((uint32_t)1u << 31);
            }
            (void)wasmos_ipc_send(source,
                                  g_dm.query_endpoint,
                                  DEVMGR_MOUNT_INFO,
                                  req_id,
                                  2,
                                  (int32_t)a1,
                                  (int32_t)a2,
                                  (int32_t)a3);
        } else {
            (void)wasmos_ipc_send(
                source, g_dm.query_endpoint, DEVMGR_QUERY_DONE, req_id, 0, 0, 0, 0);
        }
        return;
    }
    (void)wasmos_ipc_send(source, g_dm.query_endpoint, DEVMGR_QUERY_DONE, req_id, 0, 0, 0, 0);
}

/* Complete the mount request in flight once fs-manager has answered.
 *
 * Polled from the IDLE phase rather than waited on: this is the deferred half of
 * dm_mount_request_send, and everything the device manager otherwise does stays
 * served while a backend is coming up.
 *
 * A refusal retires the rule through the same failure path a refused spawn takes,
 * so a filesystem that cannot be placed is retried a bounded number of times and
 * then dropped, instead of re-arming forever.
 *
 * TODO: a WASMOS_ERR_FS_MOUNT_PENDING refusal -- fs-manager already has a mount in flight
 * -- spends one of those retries even though nothing was attempted, and the
 * retries are immediate, so a run of them can exhaust the budget and drop the
 * mount within microseconds. Harmless today: only bring-up rules reach here, and they
 * fire during bring-up before any shell exists to issue a competing `mount`. It
 * stops being harmless when block rules join this path, because a disk can arrive
 * at any time. */
static void poll_mount_request_async(void) {
    int32_t ok;
    if (!g_dm.mount_req_pending) {
        return;
    }
    while (!g_dm_mount_wait.done) {
        if (wasmos_sys_event_loop_poll(&g_dm_mount_loop, 8) <= 0) {
            return;
        }
    }
    g_dm_mount_wait.pending = 0;
    g_dm.mount_req_pending = 0;
    /* Owner-push: fs-manager has unborrowed its grant by the time it replies, so
     * the release succeeds here. */
    if (g_dm.mount_req_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_dm.mount_req_bid);
        g_dm.mount_req_bid = -1;
    }
    ok = (g_dm_mount_wait.msg.type == (int32_t)FSMGR_IPC_MOUNT_RESP &&
          g_dm_mount_wait.msg.arg0 == 0);
    if (!ok) {
        (void)printf("[device-manager] mount refused: %s\n",
                     g_dm.rule_spawn_path[0] != '\0' ? g_dm.rule_spawn_path
                                                     : g_dm.active_rule_fstype);
    }
    rule_spawn_complete(ok);
}

static void handle_query_endpoint_nonblocking(void) {
    for (int32_t i = 0; i < 16; ++i) {
        wasmos_ipc_message_t msg;
        if (g_dm.query_endpoint < 0) {
            return;
        }
        if (wasmos_ipc_try_recv_message(g_dm.query_endpoint, &msg) <= 0) {
            return;
        }
        /* This drain must stay nonblocking (a try-receive, not the libsys
         * event-loop poll, which blocks on an empty select set): device-manager
         * still has to make forward progress on pending spawn targets between
         * queries. */
        handle_query_message_fields(&msg);
    }
}

static void consume_inventory_events_nonblocking(void) {
    for (int32_t i = 0; i < 16; ++i) {
        wasmos_ipc_message_t msg;
        if (g_dm.inventory_endpoint < 0) {
            return;
        }
        if (wasmos_ipc_try_recv_message(g_dm.inventory_endpoint, &msg) <= 0) {
            return;
        }
        dm_handle_inventory_message(0, &msg);
    }
}

static void drain_reply_endpoint_nonblocking(int32_t budget) {
    if (budget <= 0) {
        budget = 1;
    }
    for (int32_t i = 0; i < budget; ++i) {
        wasmos_ipc_message_t msg;
        if (g_dm.reply_endpoint < 0) {
            return;
        }
        if (wasmos_ipc_try_recv_message(g_dm.reply_endpoint, &msg) <= 0) {
            return;
        }
        dm_handle_ipc_default(0, &msg);
    }
}

/* Service entry point.  All four entry args are ignored: the proc endpoint and
 * the initfs module count come from the spawn-info contract and overwrite the
 * corresponding parameters.  The module count bounds the by-name lookup of the
 * boot modules (pci-bus, acpi-bus).
 * Creates five event-loop endpoints (ipc, inventory, query, rule_reply,
 * mount_reply),
 * registers services "devmgr.inv" and "devmgr.query", loads init rules,
 * then runs the hw_phase state machine and never returns.
 * NOTE: system rules (DEVMGR_RULES_SYSTEM_ROOT) must be fully loaded before new
 * rule-driven spawns begin — poll_system_rules_async must not be called while
 * a rule spawn is active or it will corrupt active_rule_spawn_* state. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    int32_t proc_endpoint = wasmos_startup_proc_endpoint();
    int32_t module_count = (int32_t)wasmos_startup_module_count();

    g_dm.reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_dm.reply_endpoint < 0) {
        g_dm.phase = HW_PHASE_FAILED;
        console_write("[device-manager] failed to create reply endpoint\n");
        wasmos_sys_ipc_recv_loop();
    }
    wasmos_sys_event_loop_init(&g_dm_ipc_loop, g_dm.reply_endpoint, 0xD000);
    if (dm_records_init() != WASMOS_OK) {
        console_write("[device-manager] record table unavailable; no device is recorded\n");
    }
    /* Before any volume can be registered: a volume that arrived first would
     * miss its BOOT or SYSTEM mark, and nothing re-examines a registered one. */
    load_boot_partition();
    load_system_volume();
    if (dm_register_ipc_handlers() != 0) {
        g_dm.phase = HW_PHASE_FAILED;
        console_write("[device-manager] ipc handler registration failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    if (proc_endpoint < 0 || module_count <= 0) {
        g_dm.phase = HW_PHASE_FAILED;
        console_write("[device-manager] invalid init args\n");
        wasmos_sys_ipc_recv_loop();
    }
    g_dm.proc_endpoint = proc_endpoint;
    g_dm.module_count = module_count;
    g_dm.inventory_endpoint = wasmos_ipc_create_endpoint();
    if (g_dm.inventory_endpoint < 0) {
        console_write("[device-manager] inventory endpoint create failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    wasmos_sys_event_loop_init(&g_dm_inventory_loop, g_dm.inventory_endpoint, 0xE000);
    if (dm_register_inventory_handlers() != 0) {
        console_write("[device-manager] inventory handler registration failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    if (wasmos_svc_register(g_dm.proc_endpoint, g_dm.inventory_endpoint, "devmgr.inv", 1) != 0) {
        console_write("[device-manager] inventory register failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    g_dm.query_endpoint = wasmos_ipc_create_endpoint();
    if (g_dm.query_endpoint < 0) {
        console_write("[device-manager] query endpoint create failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    wasmos_sys_event_loop_init(&g_dm_query_loop, g_dm.query_endpoint, 0xE200);
    if (dm_register_query_handlers() != 0) {
        console_write("[device-manager] query handler registration failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    if (wasmos_svc_register(g_dm.proc_endpoint, g_dm.query_endpoint, "devmgr.query", 1) != 0) {
        console_write("[device-manager] query register failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    g_dm_call_select_id = wasmos_ipc_select_create();
    if (g_dm_call_select_id < 0 ||
        wasmos_ipc_select_add(g_dm_call_select_id, g_dm.reply_endpoint) != 0 ||
        wasmos_ipc_select_add(g_dm_call_select_id, g_dm.query_endpoint) != 0) {
        console_write("[device-manager] combined select init failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    g_dm.rule_reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_dm.rule_reply_endpoint < 0) {
        console_write("[device-manager] rules reply endpoint create failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    g_dm_idle_select_id = wasmos_ipc_select_create();
    if (g_dm_idle_select_id < 0 ||
        wasmos_ipc_select_add(g_dm_idle_select_id, g_dm.reply_endpoint) != 0 ||
        wasmos_ipc_select_add(g_dm_idle_select_id, g_dm.query_endpoint) != 0 ||
        wasmos_ipc_select_add(g_dm_idle_select_id, g_dm.inventory_endpoint) != 0) {
        console_write("[device-manager] idle select init failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    wasmos_sys_event_loop_init(&g_dm_rules_loop, g_dm.rule_reply_endpoint, 0xE100);
    if (dm_register_rules_handlers() != 0) {
        console_write("[device-manager] rules handler registration failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    /* Its own endpoint, not rule_reply: a rules read and a mount request are
     * both answered by fs-manager and both can come back as FS_IPC_ERROR, so one
     * endpoint would let either reply be dispatched to the other's handler. */
    g_dm.mount_reply_endpoint = wasmos_ipc_create_endpoint();
    if (g_dm.mount_reply_endpoint < 0) {
        console_write("[device-manager] mount reply endpoint create failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    wasmos_sys_event_loop_init(&g_dm_mount_loop, g_dm.mount_reply_endpoint, 0xE200);
    if (dm_register_mount_handlers() != 0) {
        console_write("[device-manager] mount handler registration failed\n");
        wasmos_sys_ipc_recv_loop();
    }
    dm_supervisor_init();
    dm_spawn_loop_init();
    /* Every select set device-manager parks on: a park then wakes for a render,
     * and each of those waits returns to the main loop, which serves it. */
    const int32_t sysfs_waits[] = {g_dm_idle_select_id,
                                   g_dm_call_select_id,
                                   g_dm_inventory_loop.select_id,
                                   g_dm_rules_loop.select_id,
                                   g_dm_mount_loop.select_id};
    dm_sysfs_init(g_dm.proc_endpoint, sysfs_waits, 5u);
    /* READY once every endpoint and handler is set up -- a setup failure above
     * parks before it, so the supervisor's READY deadline still catches it --
     * and before rule loading and enumeration, which take as long as the boot
     * volume does (docs/architecture/03, invariant 5: READY is not a
     * milestone). */
    wasmos_sys_notify_ready(g_dm.proc_endpoint, g_dm.reply_endpoint);
    log_rule_roots_once();
    load_rules_if_available();
    hw_scan_acpi();
    (void)query_module_meta_by_path(
        "system/services/pci_bus.wap", PROC_MODULE_SOURCE_INITFS, &g_dm.pci_bus_index);
    if (g_dm.pci_bus_index < 0) {
        g_dm.pci_bus_index = module_index_by_name("pci-bus");
    }
    (void)query_module_meta_by_path(
        "system/services/acpi_bus.wap", PROC_MODULE_SOURCE_INITFS, &g_dm.acpi_bus_index);
    if (g_dm.acpi_bus_index < 0) {
        g_dm.acpi_bus_index = module_index_by_name("acpi-bus");
    }
    /* Bootstrap policy: always bring up pci-bus when present in initfs.
     * Runtime dedup/restart policy is handled by later lifecycle phases. */
    g_dm.need_pci_bus = (g_dm.pci_bus_index >= 0) ? 1 : 0;
    g_dm.need_acpi_bus = (g_dm.acpi_bus_index >= 0) ? 1 : 0;
    g_dm.phase = HW_PHASE_SPAWN;

    for (;;) {
        handle_query_endpoint_nonblocking();
        dm_sysfs_poll();
        /* Refetch the per-rule module descriptors a rules load invalidated. Only
         * here: the refresh makes blocking requests, and doing that with a rule
         * spawn in flight drains the reply endpoint under it and corrupts
         * active_rule_spawn_* state. This loop is the one context that is
         * neither an event-handler callback nor mid-spawn. */
        if (dm_rule_meta_refresh_due()) {
            load_pci_rule_metadata();
            queue_block_fs_rule_spawns();
        }
        if (g_dm.phase == HW_PHASE_SPAWN) {
            /* acpi-bus publishes while bring-up spawns, and so do the storage
             * drivers: drained here as in the idle phase, the inventory
             * endpoint's queue cannot fill behind a run of synchronous
             * spawns and refuse a record. */
            consume_inventory_events_nonblocking();
            hw_spawn_target_t target = next_spawn_target();
            if (target == HW_SPAWN_NONE) {
                g_dm.idle_logged = 1;
                g_dm.phase = HW_PHASE_IDLE;
                continue;
            }
            g_dm.idle_logged = 0;

            if (target == HW_SPAWN_PCI_BUS) {
                spawn_caps_t pci_caps = {0};
                /* MMIO only: config space is the kernel's (pci.config in
                 * pci-bus's manifest), and an MSI-X table lives in a device
                 * BAR, so programming one is a memory write.
                 * wasmos_mmio_write32 refuses any address overlapping system
                 * RAM, so this grants device access only. */
                pci_caps.cap_flags = DEVMGR_CAP_MMIO_MAP;
                if (hw_spawn_driver_index_caps(g_dm.pci_bus_index, &pci_caps) != 0) {
                    g_dm.phase = HW_PHASE_FAILED;
                    console_write("[device-manager] spawn pci-bus failed\n");
                    wasmos_sys_ipc_recv_loop();
                }
                /* pci-bus is ready; its inventory is already queued. */
                g_dm.need_pci_bus = 0;
                consume_pci_inventory();
                if (g_dm.acpi_bus_index >= 0) {
                    g_dm.need_acpi_bus = 1;
                }
                g_dm.phase = HW_PHASE_SPAWN;
                continue;
            }

            if (target == HW_SPAWN_ACPI_BUS) {
                spawn_caps_t acpi_caps = {0};
                acpi_caps.cap_flags = DEVMGR_CAP_MMIO_MAP;
                if (hw_spawn_driver_index_caps(g_dm.acpi_bus_index, &acpi_caps) != 0) {
                    console_write("[device-manager] acpi-bus spawn failed; continuing\n");
                }
                /* acpi-bus is ready, which means started. Bring-up goes on to
                 * storage, which needs nothing from the ACPI inventory: the
                 * records and DEVMGR_ACPI_SCAN_DONE arrive whenever the AML
                 * evaluation ends, through the idle loop's inventory drain. */
                g_dm.need_acpi_bus = 0;
                g_dm.phase = HW_PHASE_SPAWN;
                continue;
            }

            if (target == HW_SPAWN_RULE_PATH) {
                int rc;
                if (dm_disarm_if_armed_record_gone()) {
                    continue;
                }
                /* An armed rule spawn always carries the kind that armed it.
                 * Kind NONE means something cleared active_rule_spawn_* while
                 * rule_spawn_pending stayed set; the spawn below then degrades
                 * to the no-capability, no-args opcode and the driver comes up
                 * unable to tell which device it is for, with nothing in the log
                 * naming the cause. */
                if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_NONE) {
                    (void)printf("[device-manager] rule spawn armed without a kind: %s\n",
                                 g_dm.rule_spawn_path);
                }
                /* A rule naming a filesystem TYPE is a mount, not a spawn: the
                 * device manager says what belongs where and fs-manager places
                 * it, so one service owns the mount table, the backend process
                 * and the ability to take the mount down again.
                 *
                 * The reply is DEFERRED -- poll_mount_request_async retires the
                 * rule -- so this must not fall through to rule_spawn_complete.
                 *
                 * A block rule additionally names the VOLUME, by the canonical id
                 * of the device that actually matched. That id is the only device
                 * token the filesystem driver is given: the driver resolves its
                 * block server from the id's class instance and reads the backend
                 * and unit off the descriptor it IDENTIFYs, so nothing downstream
                 * has to be told a disk twice and disagree about it. */
                if (g_dm.active_rule_fstype[0] != '\0') {
                    const char* mount = 0;
                    const char* source_id = 0;
                    if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ALWAYS &&
                        g_dm.active_rule_spawn_index >= 0 &&
                        g_dm.active_rule_spawn_index < (int32_t)g_dm.always_spawn_rule_count) {
                        mount = g_dm.always_spawn_rules[g_dm.active_rule_spawn_index].mount;
                    } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS &&
                               g_dm.active_rule_spawn_index >= 0 &&
                               g_dm.active_rule_spawn_index < (int32_t)g_dm.block_fs_rule_count) {
                        const block_fs_rule_t* rule =
                            &g_dm.block_fs_rules[g_dm.active_rule_spawn_index];
                        mount = rule->mount;
                        source_id = rule->matched_id;
                    }
                    if (mount &&
                        dm_mount_request_send(g_dm.active_rule_fstype, mount, source_id) == 0) {
                        g_dm.pending = HW_SPAWN_NONE;
                        g_dm.phase = HW_PHASE_SPAWN;
                        continue;
                    }
                    rule_spawn_complete(0);
                    g_dm.pending = HW_SPAWN_NONE;
                    g_dm.phase = HW_PHASE_SPAWN;
                    continue;
                }
                /* A PCI or ACPI driver is spawned by path with its grants and
                 * startup args, even a grant naming only its PCI function: that
                 * form reports the child, which a removal of its device stops. */
                if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS ||
                    g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ACPI_MATCH ||
                    g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH) {
                    char spawn_path[104];
                    char spawn_args[DM_RULE_SPAWN_ARGS_MAX];
                    const char* args = 0;
                    /* Read the package from where it actually lives. A rule
                     * naming a boot module must spawn from initfs: /wasmos is
                     * the volume the storage driver itself brings up, so
                     * spawning that driver from /wasmos cannot work. For a PCI
                     * rule, meta_from_module already records that its target resolved
                     * to a boot module.
                     *
                     * For a BLOCK_FS rule the question is whether the bootstrap
                     * mounts are in yet (dm_system_rules_due). Until they are,
                     * the rule spawning is a bootstrap rule -- /boot's -- and
                     * its driver is the initfs copy, whichever of /boot and
                     * /wasmos mounts first. After they are, a later filesystem
                     * driver reads from /wasmos and need not be duplicated into
                     * the initfs. Testing the rule KIND instead forced /init/
                     * onto drivers that are not there at all. */
                    int from_initfs = (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS &&
                                       !dm_system_rules_due());
                    if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH &&
                        g_dm.active_rule_spawn_index >= 0 &&
                        g_dm.active_rule_spawn_index < (int32_t)g_dm.pci_match_rule_count &&
                        g_dm.pci_match_rules[g_dm.active_rule_spawn_index].meta_from_module) {
                        from_initfs = 1;
                    }
                    /* An absolute rule path names the package itself. */
                    spawn_path[0] = '\0';
                    if (g_dm.rule_spawn_path[0] != '/') {
                        str_copy(spawn_path,
                                 sizeof(spawn_path),
                                 from_initfs ? "/init/" : DEVMGR_SYSTEM_PREFIX);
                    }
                    wasmos_sys_str_append(spawn_path, sizeof(spawn_path), g_dm.rule_spawn_path);
                    const dm_record_t* armed = dm_record_get(g_dm.active_rule_spawn_generation);
                    if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_PCI_MATCH && armed &&
                        build_pci_spawn_args(&armed->u.dev, spawn_args, sizeof(spawn_args)) > 0) {
                        args = spawn_args;
                    } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ACPI_MATCH && armed &&
                               dm_acpi_spawn_args(&armed->u.dev, spawn_args, sizeof(spawn_args)) >
                                   0) {
                        args = spawn_args;
                    } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_BLOCK_FS &&
                               g_dm.active_rule_spawn_index >= 0 &&
                               g_dm.active_rule_spawn_index < (int32_t)g_dm.block_fs_rule_count &&
                               build_block_fs_spawn_args(
                                   g_dm.block_fs_rules[g_dm.active_rule_spawn_index].matched_id,
                                   g_dm.block_fs_rules[g_dm.active_rule_spawn_index].mount,
                                   spawn_args,
                                   sizeof(spawn_args)) > 0) {
                        args = spawn_args;
                    }
                    /* A rule naming a restart policy hands its driver to the
                     * supervisor, which spawns it with these args and grants
                     * and restarts it by that policy. The reply is DEFERRED,
                     * as for a mount: dm_on_submit_reply retires the rule. */
                    char instance[24];
                    const char* restart = dm_armed_rule_restart(instance, sizeof(instance));
                    if (restart) {
                        if (dm_submit_rule(instance, restart, spawn_path, args) == 0) {
                            g_dm.pending = HW_SPAWN_NONE;
                            g_dm.phase = HW_PHASE_SPAWN;
                            continue;
                        }
                        /* Reached only when the supervisor is not followed
                         * (next_spawn_target holds such a rule until the watch
                         * binds) or the submission could not be sent: the
                         * driver then runs, unrestarted. */
                        (void)printf("[device-manager] supervisor not reachable; spawning %s "
                                     "directly\n",
                                     g_dm.rule_spawn_path);
                    }
                    /* A rule driver is spawned by PATH with a watched spawn:
                     * the one form that carries its startup args AND every
                     * declared window, plus the PCI function the kernel
                     * quiesces when the driver ends. A BLOCK_FS driver holds no
                     * grant (its caps are zeroed where the rule is armed). The
                     * outcome is DEFERRED: the child's READY retires the rule
                     * (dm_on_child_ready). The watched form never takes the
                     * process manager's single ready-gated spawn slot, which
                     * kernel init holds while sysinit starts: /boot's driver
                     * can be spawned in that window, once /wasmos mounted
                     * first, and a _SYNC spawn there is refused PM_BUSY. */
                    if (g_dm.active_rule_spawn_kind != RULE_SPAWN_KIND_BLOCK_FS) {
                        log_spawn_grant(spawn_path, &g_dm.active_rule_spawn_caps);
                    }
                    if (dm_watch_spawn_send(spawn_path, args) == 0) {
                        g_dm.pending = HW_SPAWN_NONE;
                        g_dm.phase = HW_PHASE_SPAWN;
                        continue;
                    }
                    /* No other form carries a grant, and a BLOCK_FS driver
                     * takes no synchronous one (#139): the request goes through
                     * the retry policy. */
                    rule_spawn_complete(0);
                    g_dm.pending = HW_SPAWN_NONE;
                    g_dm.phase = HW_PHASE_SPAWN;
                    continue;
                } else if (g_dm.active_rule_spawn_kind == RULE_SPAWN_KIND_ALWAYS &&
                           g_dm.active_rule_spawn_index >= 0 &&
                           g_dm.active_rule_spawn_index < (int32_t)g_dm.always_spawn_rule_count &&
                           g_dm.always_spawn_rules[g_dm.active_rule_spawn_index].mount[0] != '\0') {
                    /* A boot rule with ENV{MOUNT}: the only thing it has to say is
                     * WHERE the filesystem belongs, which a filesystem with no
                     * backing device cannot work out for itself. */
                    char mount_arg[DM_RULE_SPAWN_ARGS_MAX];
                    char mount_args[DM_RULE_SPAWN_ARGS_MAX];
                    mount_arg[0] = '\0';
                    str_copy(mount_arg, sizeof(mount_arg), "mount=");
                    wasmos_sys_str_append(
                        mount_arg,
                        sizeof(mount_arg),
                        g_dm.always_spawn_rules[g_dm.active_rule_spawn_index].mount);
                    /* One argument, quoted if the path holds a space. */
                    rc = wasmos_args_quote_append(mount_args, sizeof(mount_args), 0u, mount_arg) < 0
                             ? -1
                             : hw_spawn_rule_target_args(g_dm.rule_spawn_path, mount_args);
                } else {
                    rc = hw_spawn_rule_target(g_dm.rule_spawn_path);
                }
                rule_spawn_complete(rc == 0);
                g_dm.pending = HW_SPAWN_NONE;
                g_dm.phase = HW_PHASE_SPAWN;
                continue;
            }
        }

        if (g_dm.phase == HW_PHASE_IDLE) {
            load_rules_if_available();
            poll_mount_request_async();
            (void)wasmos_sys_event_loop_poll(&g_dm_sv_loop, 8);
            (void)wasmos_sys_event_loop_poll(&g_dm_spawn_loop, 8);
            dm_watch_spawn_check_deadline();
            consume_inventory_events_nonblocking();
            drain_reply_endpoint_nonblocking(4);
            dm_sweep_due_orphans();
            dm_pump_driver_stops();
            if (next_spawn_target() != HW_SPAWN_NONE) {
                g_dm.phase = HW_PHASE_SPAWN;
                continue;
            }
            /* A rules load above can leave the descriptor refresh due, and that
             * refresh runs only at the top of this loop. It is work with no
             * message behind it, so no wait below would ever end for it: go
             * round instead of parking. */
            if (dm_rule_meta_refresh_due()) {
                continue;
            }
            /* Block on real events instead of yield-spinning (which pegged a CPU
             * forever once idle).  While boot-time rule loading is still in
             * flight, wake periodically to retry FS reads and poll the async
             * boot-rules read; once everything is loaded and ready, block
             * indefinitely and wake only on a query, inventory, or reply.  The
             * nonblocking drains above already consumed anything queued, and
             * select wakes immediately if a message arrived since — no lost
             * wakeup. */
            /* A mount request in flight is NOT settled: its reply lands on
             * mount_reply_endpoint, which is owned by g_dm_mount_loop and not in
             * the idle select set, so an indefinite block here would never see
             * it. The timed wait polls poll_mount_request_async instead. */
            /* A stop still due waits for an intent slot or the supervisor's
             * bind, both of which arrive as messages, but is retried on the
             * housekeeping tick as well. An orphan's hold ends with no message
             * at all, so the wait ends at the earliest hold instead. */
            int32_t settled =
                g_dm.rules_init_loaded && g_dm.rules_system_loaded && g_dm.system_mount_ready &&
                !dm_rules_read_busy() && !g_dm.mount_req_pending && !g_dm.submit_req_pending &&
                !g_dm.watch_spawn_pending && !dm_driver_next(0u, DM_DRIVER_STOP_DUE, 0u);
            uint32_t hold_end = 0;
            int32_t holding = dm_records_orphan_deadline(&hold_end);
            if (g_dm_idle_select_id >= 0) {
                if (settled && holding) {
                    int32_t left = (int32_t)(hold_end - (uint32_t)wasmos_sched_ticks());
                    uint32_t ms =
                        left > 0 ? ((uint32_t)left * 1000u) / WASMOS_SCHED_TICK_HZ + 1u : 1u;
                    if (!wasmos_sys_wait_parked(
                            wasmos_ipc_select_wait_timeout(g_dm_idle_select_id, (int32_t)ms))) {
                        g_dm_idle_select_id = -1;
                    }
                } else if (settled) {
                    (void)wasmos_ipc_select_wait(g_dm_idle_select_id);
                } else {
                    if (!wasmos_sys_wait_parked(wasmos_ipc_select_wait_timeout(
                            g_dm_idle_select_id, DM_IDLE_HOUSEKEEP_MS))) {
                        /* A failed wait does not block, so this housekeeping
                         * loop would spin instead of idling. */
                        g_dm_idle_select_id = -1;
                    }
                }
            } else {
                wasmos_sched_yield();
            }
            continue;
        }

        console_write("[device-manager] failed\n");
        wasmos_sys_ipc_recv_loop();
    }
}
