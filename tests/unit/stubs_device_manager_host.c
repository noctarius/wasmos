/* Host stand-ins for the imports device_manager.c reaches outside its block
 * path, so that translation unit links into test_device_manager_block_rules.
 *
 * Every one is inert and reports the failure its caller treats as "nothing to
 * do": no endpoint, no message, no buffer. The block-rule matcher under test
 * neither sends nor receives -- it queues a rule and reports the match -- and a
 * spawn attempted off the back of a queued rule must therefore fail here
 * rather than pretend to have started a driver. Signatures are copied from
 * abi/generated/c/wasmos_imports.h and must be regenerated with it.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "wasmos/libsys.h"
#include "wasmos_driver_abi.h"
#include "wasmos_opcodes.h"
#include "stubs_ipc_message.h"
#include "device_manager_sysfs.h"
#include "stubs_device_manager_host.h"

/* One file a test serves as fs-manager would, or NULL for none. While it is
 * set, an FS_IPC_READ_PATH_REQ sent through the libsys fs layer's callback
 * form is taken and answered by test_fs_complete with as much of the file as
 * the request's result_max holds -- fs-manager's own clamp (doc 33, "Completion
 * encoding"). Unset, the fs layer refuses every send WASMOS_PEER_GONE. */
const char* g_test_fs_file;
int32_t g_test_fs_file_len;
/* The one fs request taken and not answered yet. */
static struct {
    wasmos_sys_wasm_fs_request_t* request;
    void* dst;
    uint32_t result_max;
    wasmos_sys_wasm_fs_done_fn done;
    void* user;
} g_fs_taken;

/* What the device-record removal tests control and observe: the context and
 * capability every sender has, the scheduler clock, one request descriptor a
 * sender lent (read back from buffer g_test_desc_bid), and every message sent.
 * Sends of a kill, a retraction or an unpublish answer succeed, a watched
 * spawn's while g_test_xfer_ok is set, a QUERY_MOUNTS while g_test_mounts is,
 * and an initfs module lookup while g_test_initfs_holds is; every other send
 * still fails, as above. */
uint32_t g_test_sender_context;
int32_t g_test_sender_has_cap = 1;
uint32_t g_test_ticks;
const void* g_test_desc;
int32_t g_test_desc_len;
int32_t g_test_desc_bid = 77;
test_sent_t g_test_sent[TEST_SENT_MAX];
uint32_t g_test_sent_count;

int32_t wasmos_ipc_endpoint_owner(int32_t endpoint) {
    (void)endpoint;
    return (int32_t)g_test_sender_context;
}

int32_t wasmos_ipc_endpoint_has_cap(int32_t endpoint, int32_t cap) {
    (void)endpoint;
    (void)cap;
    return g_test_sender_has_cap;
}

int32_t wasmos_sched_ticks(void) {
    return (int32_t)g_test_ticks;
}

/* The loops here take no doorbell: a notification endpoint is never
 * raised. */
int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    return 0;
}

/* fs-manager's mount listing (FSMGR_IPC_QUERY_MOUNTS_RESP's text, one
 * "/<name> ..." line per mount), or NULL for none. While it is set, a
 * QUERY_MOUNTS request is taken: the transfer buffer it lends is TEST_XFER_BID,
 * its answer is queued on the request's reply endpoint, the call's select wait
 * names that endpoint, a receive there hands the answer out once, and a read of
 * TEST_XFER_BID returns the listing. */
const char* g_test_mounts;
/* Non-zero: the initfs holds every module asked about, at boot-module index
 * TEST_INITFS_INDEX. A PROC_IPC_MODULE_META_PATH request for the initfs
 * (PROC_MODULE_SOURCE_INITFS) is taken and answered with that index, through
 * the same queued answer as QUERY_MOUNTS. */
int32_t g_test_initfs_holds;
/* The one queued answer, and the last message a receive handed out. */
static wasmos_ipc_message_t g_test_reply;
static int32_t g_test_reply_queued;
static wasmos_ipc_message_t g_test_last;

/* Queue the answer `server` sends to a request from `client`. */
static void stub_queue_reply(int32_t server, int32_t client, int32_t type, int32_t request_id,
                             int32_t arg0) {
    g_test_reply = (wasmos_ipc_message_t){0};
    g_test_reply.type = type;
    g_test_reply.request_id = request_id;
    g_test_reply.arg0 = arg0;
    g_test_reply.source = server;
    g_test_reply.destination = client;
    g_test_reply_queued = 1;
}

int32_t wasmos_ipc_drain(int32_t endpoint) {
    if (g_test_reply_queued && endpoint == g_test_reply.destination) {
        g_test_reply_queued = 0;
        g_test_last = g_test_reply;
        return 1;
    }
    return 0;
}

/* WASMOS_IPC_FIELD_* order: type 0, request_id 1, arg0 2, arg1 3, source 4,
 * destination 5, arg2 6, arg3 7. */
int32_t wasmos_ipc_last_field(int32_t field) {
    switch (field) {
    case 0:
        return g_test_last.type;
    case 1:
        return g_test_last.request_id;
    case 2:
        return g_test_last.arg0;
    case 3:
        return g_test_last.arg1;
    case 4:
        return g_test_last.source;
    case 5:
        return g_test_last.destination;
    case 6:
        return g_test_last.arg2;
    case 7:
        return g_test_last.arg3;
    default:
        return 0;
    }
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}
int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    (void)len;
    const int32_t queued = stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
    if (queued != 0) {
        return queued; /* the kernel's wait returns at once on a queued message */
    }
    const int32_t waited = timeout_ms > 0 ? wasmos_ipc_select_wait_timeout(sel, timeout_ms)
                                          : wasmos_ipc_select_wait(sel);
    return waited < 0 ? waited : stub_ipc_message_take(wasmos_ipc_drain(endpoint), out);
}

int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_select_one(endpoint), out);
}

int32_t wasmos_ipc_last_message(wasmos_ipc_message_t* out) {
    stub_ipc_message_from_last_field(out);
    return 0;
}

/* wasmos_ipc_call registers an await on its server before sending; every
 * server here lives, so the await is always taken. */
int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    (void)awaited;
    return 0;
}
int32_t wasmos_ipc_select_one(int32_t endpoint) {
    (void)endpoint;
    return -1;
}

/* The libsys fs layer's callback form (wasmos/libsys.h, "The libsys fs
 * layer"), as device_manager.c's rules read uses it: a send is taken while
 * g_test_fs_file is set and the request is a READ_PATH, and its callback runs
 * from test_fs_complete, never inside the send. */
int32_t wasmos_sys_wasm_fs_path_send_cb(wasmos_sys_event_loop_t* loop,
                                        wasmos_sys_wasm_fs_request_t* request, int32_t fs_endpoint,
                                        uint32_t opcode, const char* path, int32_t flags, void* dst,
                                        uint32_t result_max, wasmos_sys_wasm_fs_done_fn done,
                                        void* user) {
    (void)loop;
    (void)fs_endpoint;
    (void)path;
    (void)flags;
    if (!g_test_fs_file || opcode != FS_IPC_READ_PATH_REQ || g_fs_taken.request) {
        return WASMOS_PEER_GONE;
    }
    if (!request || !done || request->state != WASMOS_SYS_FS_REQUEST_IDLE || (result_max && !dst)) {
        return WASMOS_ERR_FS_BAD_ARGS;
    }
    request->state = WASMOS_SYS_FS_REQUEST_SUBMITTED;
    g_fs_taken.request = request;
    g_fs_taken.dst = dst;
    g_fs_taken.result_max = result_max;
    g_fs_taken.done = done;
    g_fs_taken.user = user;
    return 0;
}

void wasmos_sys_wasm_fs_request_cancel(wasmos_sys_wasm_fs_request_t* request) {
    if (!request || request != g_fs_taken.request) {
        return;
    }
    g_fs_taken.request = 0;
    request->state = WASMOS_SYS_FS_REQUEST_IDLE;
    g_fs_taken.done(g_fs_taken.user, request, WASMOS_ERR_CHAN_CANCELLED);
}

int test_fs_complete(void) {
    wasmos_sys_wasm_fs_request_t* request = g_fs_taken.request;
    if (!request) {
        return 0;
    }
    const uint32_t n = (uint32_t)g_test_fs_file_len < g_fs_taken.result_max
                           ? (uint32_t)g_test_fs_file_len
                           : g_fs_taken.result_max;
    memcpy(g_fs_taken.dst, g_test_fs_file, n);
    g_fs_taken.request = 0;
    request->state = WASMOS_SYS_FS_REQUEST_IDLE;
    memset(&request->reply, 0, sizeof(request->reply));
    request->reply.type = FS_IPC_RESP;
    request->reply.arg0 = (int32_t)n;
    g_fs_taken.done(g_fs_taken.user, request, 0);
    return 1;
}

int32_t wasmos_ipc_select_wait(int32_t sel) {
    (void)sel;
    return g_test_reply_queued ? g_test_reply.destination : -1;
}

int32_t wasmos_ipc_select_wait_timeout(int32_t sel, int32_t timeout_ms) {
    (void)sel;
    (void)timeout_ms;
    return -1;
}

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t arg0,
                        int32_t arg1, int32_t arg2, int32_t arg3) {
    (void)src;
    if (g_test_sent_count < TEST_SENT_MAX) {
        g_test_sent[g_test_sent_count++] =
            (test_sent_t){dest, type, request_id, arg0, arg1, arg2, arg3};
    }
    if (g_test_mounts && type == (int32_t)FSMGR_IPC_QUERY_MOUNTS_REQ) {
        stub_queue_reply(dest,
                         src,
                         (int32_t)FSMGR_IPC_QUERY_MOUNTS_RESP,
                         request_id,
                         (int32_t)strlen(g_test_mounts));
        return 0;
    }
    if (g_test_initfs_holds && type == (int32_t)PROC_IPC_MODULE_META_PATH &&
        arg2 == (int32_t)PROC_MODULE_SOURCE_INITFS) {
        stub_queue_reply(dest, src, (int32_t)PROC_IPC_RESP, request_id, TEST_INITFS_INDEX);
        return 0;
    }
    if (type == (int32_t)PROC_IPC_KILL || type == (int32_t)SUPERVISOR_IPC_RETRACT_REQ ||
        type == (int32_t)DEVMGR_UNPUBLISH_RESP ||
        (g_test_xfer_ok && type == (int32_t)PROC_IPC_SPAWN_WATCHED)) {
        return 0;
    }
    return -1;
}

int32_t wasmos_sched_yield(void) {
    return 0;
}

/* Transfer buffers fail unless g_test_xfer_ok is set; then every acquire is
 * TEST_XFER_BID, every write and loan succeeds, and a watched spawn's send is
 * taken. */
int32_t g_test_xfer_ok;

int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    return g_test_xfer_ok || g_test_mounts ? TEST_XFER_BID : -1;
}

int32_t wasmos_xfer_buffer_size(void) {
    return 65536;
}

int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    (void)grantee;
    (void)flags;
    return (g_test_xfer_ok || g_test_mounts) && buffer_id == TEST_XFER_BID ? 0 : -1;
}

/* Reads back the request descriptor a sender lent (g_test_desc), or the mount
 * listing a QUERY_MOUNTS answer wrote (g_test_mounts). */
int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    if (g_test_mounts && buffer_id == TEST_XFER_BID) {
        const int32_t n = (int32_t)strlen(g_test_mounts);
        if (offset < 0 || len < 0 || offset + len > n) {
            return -1;
        }
        memcpy(dst, g_test_mounts + offset, (size_t)len);
        return 0;
    }
    if (g_test_desc && buffer_id == g_test_desc_bid) {
        if (offset < 0 || len < 0 || offset + len > g_test_desc_len) {
            return -1;
        }
        memcpy(dst, (const char*)g_test_desc + offset, (size_t)len);
        return 0;
    }
    return -1;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    return 0;
}

/* libc pieces the wasm build supplies in its own objects. str_copy's contract
 * (src/libc/include/string.h) is a NUL-terminating bounded copy returning the
 * number of bytes written, not the source length. */
size_t str_copy(char* dst, size_t dst_len, const char* src) {
    if (!dst || dst_len == 0u) {
        return 0u;
    }
    size_t i = 0u;
    if (src) {
        for (; src[i] != '\0' && i + 1u < dst_len; ++i) {
            dst[i] = src[i];
        }
    }
    dst[i] = '\0';
    return i;
}

int putsn(const char* s, size_t len) {
    if (!s) {
        return 0;
    }
    extern long write(int fd, const void* buf, unsigned long count);
    return (int)write(2, s, (unsigned long)len);
}

/* The kernel environment, as a test drives it.
 *
 * Not inert like the rest: `boot.partition` and `system.volume` are INPUTS to
 * the block path under test. They decide which volume carries
 * VOLUME_DESCRIPTOR_FLAG_BOOT and VOLUME_DESCRIPTOR_FLAG_SYSTEM, and so which
 * one an ATTR{boot} or ATTR{system} rule selects. A test sets
 * g_test_env_boot_partition / g_test_env_system_volume to the string the kernel
 * would have published, or leaves it empty for a boot whose command line or
 * firmware named none -- which is a distinct case, not an absent one. */
char g_test_env_boot_partition[64];
char g_test_env_system_volume[64];

static int env_key_is(const char* name, int32_t name_len, const char* key) {
    int32_t len = (int32_t)strlen(key);
    return name_len == len && strncmp(name, key, (size_t)len) == 0;
}

int32_t wasmos_env_get(const char* name, int32_t name_len, char* buf, int32_t buf_len) {
    const char* value = 0;
    int32_t n = 0;
    if (!name || !buf || buf_len <= 0) {
        return -1;
    }
    if (env_key_is(name, name_len, "boot.partition")) {
        value = g_test_env_boot_partition;
    } else if (env_key_is(name, name_len, "system.volume")) {
        value = g_test_env_system_volume;
    } else {
        return -1;
    }
    if (value[0] == '\0') {
        return -1;
    }
    while (value[n] != '\0' && n + 1 < buf_len) {
        buf[n] = value[n];
        ++n;
    }
    buf[n] = '\0';
    return n;
}

/* Reached by the module-descriptor refetch (load_pci_rule_metadata), which a
 * rules load schedules. No module resolves here, so a refetched rule is left
 * without declared windows. */
int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)src;
    (void)len;
    (void)offset;
    return g_test_fs_file || (g_test_xfer_ok && buffer_id == TEST_XFER_BID) ? 0 : -1;
}

int32_t wasmos_boot_module_name(int32_t index, int32_t out, int32_t out_len) {
    (void)index;
    (void)out;
    (void)out_len;
    return -1;
}

int32_t wasmos_sync_user_read(int32_t ptr, int32_t len) {
    (void)ptr;
    (void)len;
    return 0;
}

/* device_manager_sysfs.c is not linked: the block-rule matcher registers
 * nothing in /sys. No owner endpoint, and every publish or retire is a no-op. */
int32_t dm_sysfs_endpoint(void) {
    return -1;
}
void dm_sysfs_poll(void) {}
void dm_sysfs_publish(const dm_record_t* record) {
    (void)record;
}
void dm_sysfs_retire(const dm_record_t* record) {
    (void)record;
}
void dm_sysfs_init(int32_t proc_endpoint, const int32_t* select_ids, uint32_t count) {
    (void)proc_endpoint;
    (void)select_ids;
    (void)count;
}
