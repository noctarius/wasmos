/* Host unit test for the process manager's access to a client's transfer
 * buffer (src/kernel/process_manager_services.c): the descriptor reads and
 * result writes of the SVC_IPC_* handlers, against the real transfer-buffer
 * registry (src/kernel/xfer_buffer/xfer_buffer.c) and the real class and
 * name registries.
 *
 * Physical memory is a host arena: the bump frame allocator of
 * stubs_xfer_buffer_platform.c hands out consecutive pages from
 * STUB_PHYS_FIRST, and xfer_buffer_test_phys_ptr maps a physical address to the
 * arena byte at the same distance. Two buffers acquired one after the other are
 * therefore neighbours in the arena, which is what lets a case see a read or a
 * write that leaves the buffer it was meant for. Every kernel access to the
 * frames goes through xfer_buffer_test_phys_ptr, which records whether all the
 * pages it touches still carry a frame reference at that moment.
 *
 * Each case returns 0 to pass or __LINE__ to fail, and wasmos_test_run_all
 * stops at the first failure (test_shuffle.h). */

#include "ipc.h"
#include "process.h"
#include "process_manager_internal.h"
#include "service_class_registry.h"
#include "service_name_watch.h"
#include "subsystem_registry.h"
#include "xfer_buffer.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_shuffle.h"

uint32_t stub_pfa_refcount(uint64_t phys);
extern uint64_t g_stub_pfa_violations;

#define PAGE 4096u
#define STUB_PHYS_FIRST 0x00100000ULL
#define ARENA_BYTES 0x400000u /* 4 MiB */

/* The process manager's own context and endpoint, the client's, and a second
 * process's. */
#define PM_CTX 50u
#define PM_EP 500u
#define CLIENT_CTX 1u
#define CLIENT_EP 10u
#define OTHER_CTX 2u
#define OTHER_EP 20u
#define PROVIDER_CTX 3u
#define PROVIDER_EP 30u

static uint8_t g_arena[ARENA_BYTES];

/* Kernel accesses to object frames, and whether every one of them found all
 * the pages it touched still allocated. */
static uint32_t g_accesses;
static int g_accesses_saw_live_frames;

/* The copy seam runs once per copy, after the copy is authorized and its
 * frames are referenced and before it touches them. At its g_seam_release_at-th
 * run (counted from 1; 0 never) it releases g_seam_owner -- the owner letting
 * go on another CPU while the kernel works on its buffer. */
static uint32_t g_seam_runs;
static uint32_t g_seam_release_at;
static xfer_buffer_owner_t g_seam_owner;

/* What the subsystem registry was handed: calls made, and whether any string
 * it was given ran to the end of its fixed-size field without a NUL -- a
 * string whose C-string read would leave the field. */
static uint32_t g_registry_calls;
static int g_registry_saw_unterminated;

/* The process manager's replies, as ipc_send_from saw them. */
static uint32_t g_sent;
static ipc_message_t g_last_sent;

pm_state_t g_pm;

void* xfer_buffer_test_phys_ptr(uint64_t phys, uint32_t len) {
    g_accesses++;
    for (uint64_t page = phys & ~0xFFFull; page < phys + len; page += PAGE) {
        if (stub_pfa_refcount(page) == 0u) {
            g_accesses_saw_live_frames = 0;
        }
    }
    if (phys < STUB_PHYS_FIRST || phys - STUB_PHYS_FIRST + len > ARENA_BYTES) {
        printf("[fail] access outside the host arena\n");
        abort();
    }
    return &g_arena[phys - STUB_PHYS_FIRST];
}

void xfer_buffer_test_copy_seam(void) {
    g_seam_runs++;
    if (g_seam_release_at != 0u && g_seam_runs == g_seam_release_at) {
        (void)xfer_buffer_release_owned(&g_seam_owner);
    }
}

int capability_has(uint32_t context_id, uint32_t capability) {
    (void)context_id;
    (void)capability;
    return 1;
}

int ipc_endpoint_owner(uint32_t endpoint, uint32_t* out_context_id) {
    switch (endpoint) {
    case CLIENT_EP:
        *out_context_id = CLIENT_CTX;
        return IPC_OK;
    case OTHER_EP:
        *out_context_id = OTHER_CTX;
        return IPC_OK;
    case PROVIDER_EP:
        *out_context_id = PROVIDER_CTX;
        return IPC_OK;
    case PM_EP:
        *out_context_id = PM_CTX;
        return IPC_OK;
    default:
        return IPC_ERR_INVALID;
    }
}

int ipc_send_from(uint32_t context_id, uint32_t endpoint, const ipc_message_t* message) {
    (void)context_id;
    (void)endpoint;
    g_sent++;
    g_last_sent = *message;
    return IPC_OK;
}

void klog_write(const char* s) {
    (void)s;
}

void klog_printf(const char* fmt, ...) {
    (void)fmt;
}

/* The handlers here run with no reservation held (g_pm.reply is NULL), so
 * pm_reply answers through ipc_send_from above; these complete the link. */
int ipc_reply_reserve(uint32_t destination, uint32_t source, uint32_t request_id,
                      ipc_owed_t** out_owed) {
    (void)destination;
    (void)source;
    (void)request_id;
    *out_owed = 0;
    return IPC_ERR_INVALID;
}

void ipc_reply_post(ipc_owed_t* owed, uint32_t type, uint32_t arg0, uint32_t arg1, uint32_t arg2,
                    uint32_t arg3) {
    (void)owed;
    (void)type;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
}

void ipc_owed_cancel(ipc_owed_t* owed) {
    (void)owed;
}

/* Notes a string field handed to the registry that holds no NUL. */
static void note_field(const char* field, size_t size) {
    if (!memchr(field, 0, size)) {
        g_registry_saw_unterminated = 1;
    }
}

/* One subsystem exists: the broker "WSCRIPT", whose endpoint is the client's.
 * Every other tag is unknown. */
int wasmos_subsystem_registry_find(const char* request_tag,
                                   wasmos_subsystem_registry_entry_t* out) {
    g_registry_calls++;
    note_field(request_tag, WASMOS_SUBSYSTEM_TAG_LEN + 1u);
    if (!memchr(request_tag, 0, WASMOS_SUBSYSTEM_TAG_LEN + 1u) ||
        strcmp(request_tag, "WSCRIPT") != 0) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->kind = WASMOS_SUBSYSTEM_HANDLER_BROKER;
    out->broker_endpoint = CLIENT_EP;
    return 0;
}

int wasmos_subsystem_registry_register_broker(const char* request_tag, const char* runtime_tag,
                                              const char* broker_name, uint32_t broker_endpoint,
                                              uint32_t owner_context_id, uint8_t uses_wasm_payload,
                                              uint8_t needs_runtime_lock,
                                              uint8_t gates_ready_for_services) {
    (void)broker_endpoint;
    (void)owner_context_id;
    (void)uses_wasm_payload;
    (void)needs_runtime_lock;
    (void)gates_ready_for_services;
    g_registry_calls++;
    note_field(request_tag, WASMOS_SUBSYSTEM_TAG_LEN + 1u);
    note_field(runtime_tag, WASMOS_SUBSYSTEM_TAG_LEN + 1u);
    note_field(broker_name, WASMOS_SUBSYSTEM_TAG_LEN + 1u);
    return 0;
}

int wasmos_subsystem_registry_register_exec_handler(const char* handler_name,
                                                    const char* request_tag,
                                                    uint32_t owner_context_id, uint32_t priority,
                                                    uint32_t max_probe_bytes,
                                                    const wasmos_exec_match_node_t* nodes,
                                                    uint32_t node_count, uint32_t root_index) {
    (void)owner_context_id;
    (void)priority;
    (void)max_probe_bytes;
    (void)root_index;
    g_registry_calls++;
    note_field(handler_name, WASMOS_EXEC_HANDLER_NAME_LEN + 1u);
    note_field(request_tag, WASMOS_SUBSYSTEM_TAG_LEN + 1u);
    return node_count == 1u && nodes[0].kind == WASMOS_EXEC_MATCH_PREFIX ? 0 : -1;
}

static process_t g_process;

process_t* process_find_by_context(uint32_t context_id) {
    memset(&g_process, 0, sizeof(g_process));
    g_process.pid = context_id + 100u;
    g_process.context_id = context_id;
    return &g_process;
}

/* Every process is alive: no exit status is available. */
int process_get_exit_status(uint32_t pid, int32_t* out_status) {
    (void)pid;
    (void)out_status;
    return -1;
}

static void reset(void) {
    /* The service name table, initialized once as the PM's start does
     * (process_manager.cpp); names persist across cases, so each case
     * registers its own. */
    static int services_ready;
    if (!services_ready) {
        if (list_init(&g_pm.services, sizeof(pm_service_entry_t), LIST_IMPL_LINKED, 0u) != 0) {
            abort();
        }
        services_ready = 1;
    }
    service_class_registry_reset();
    service_name_watch_reset();
    g_pm.proc_endpoint = PM_EP;
    g_sent = 0;
    memset(&g_last_sent, 0, sizeof(g_last_sent));
    g_accesses = 0;
    g_accesses_saw_live_frames = 1;
    g_seam_runs = 0;
    g_seam_release_at = 0;
    g_registry_calls = 0;
    g_registry_saw_unterminated = 0;
}

/* A one-page transfer buffer `context` owns, and the arena bytes behind it. */
static uint8_t* acquire_page(uint32_t context, xfer_buffer_owner_t* out) {
    uint64_t phys;
    if (xfer_buffer_acquire(BUFFER_KIND_TRANSFER, context, PAGE, out) != WASMOS_ERR_NONE ||
        out->buffer.size_bytes != PAGE) {
        return 0;
    }
    phys = xfer_buffer_object_phys(&out->buffer);
    return phys ? &g_arena[phys - STUB_PHYS_FIRST] : 0;
}

/* Two one-page buffers whose frames are neighbours: `first` owned by the
 * client, `second` by another process. */
static int acquire_neighbours(xfer_buffer_owner_t* first, uint8_t** first_bytes,
                              xfer_buffer_owner_t* second, uint8_t** second_bytes) {
    *first_bytes = acquire_page(CLIENT_CTX, first);
    *second_bytes = acquire_page(OTHER_CTX, second);
    if (!*first_bytes || !*second_bytes || *second_bytes != *first_bytes + PAGE) {
        printf("[fail] the two buffers are not neighbours in the arena\n");
        return -1;
    }
    return 0;
}

static void put_name_desc(uint8_t* at, const char* name, uint32_t notify_endpoint) {
    svc_name_subscribe_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_NAME_SUBSCRIBE_DESC_VERSION;
    desc.notify_endpoint = notify_endpoint;
    desc.cookie = 7u;
    strncpy(desc.name, name, sizeof(desc.name) - 1u);
    memcpy(at, &desc, sizeof(desc));
}

static ipc_message_t request(uint32_t type, uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    ipc_message_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = type;
    msg.source = CLIENT_EP;
    msg.destination = PM_EP;
    msg.request_id = 1u;
    msg.arg0 = arg0;
    msg.arg1 = arg1;
    msg.arg2 = arg2;
    return msg;
}

/* Regression: #852 -- the handler bounded the descriptor's offset by the
 * 2 MiB default transfer capacity rather than by the buffer's own size, so a
 * client naming its one-page buffer with an offset past that page had the
 * kernel read whatever lay beyond it -- here a neighbour's buffer holding a
 * well-formed descriptor -- and subscribe on the strength of bytes the client
 * does not own. */
static int test_name_subscribe_past_a_one_page_buffer_is_refused(void) {
    xfer_buffer_owner_t mine;
    xfer_buffer_owner_t theirs;
    uint8_t* mine_bytes;
    uint8_t* theirs_bytes;
    ipc_message_t msg;
    int rc;

    reset();
    if (acquire_neighbours(&mine, &mine_bytes, &theirs, &theirs_bytes) != 0) {
        return __LINE__;
    }
    put_name_desc(theirs_bytes, "victim", CLIENT_EP);
    msg = request(SVC_IPC_SUBSCRIBE_NAME_REQ,
                  mine.buffer.buffer_id,
                  PAGE,
                  (uint32_t)sizeof(svc_name_subscribe_desc_t));
    rc = pm_handle_name_subscribe(PM_CTX, &msg);
    if (service_name_watch_count() != 0u) {
        printf(
            "[fail] name-subscribe read a descriptor %u bytes into a %u-byte buffer\n", PAGE, PAGE);
        return __LINE__;
    }
    if (rc != WASMOS_ERR_PROC_PM_CALLER_FSBUF || g_sent != 0u) {
        printf("[fail] name-subscribe past the buffer answered %d\n", rc);
        return __LINE__;
    }
    return 0;
}

/* A descriptor inside the buffer, at an offset, still subscribes. */
static int test_name_subscribe_inside_the_buffer_subscribes(void) {
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    ipc_message_t msg;

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    put_name_desc(bytes + 64u, "storage", CLIENT_EP);
    msg = request(SVC_IPC_SUBSCRIBE_NAME_REQ,
                  mine.buffer.buffer_id,
                  64u,
                  (uint32_t)sizeof(svc_name_subscribe_desc_t));
    if (pm_handle_name_subscribe(PM_CTX, &msg) != 0 || service_name_watch_count() != 1u ||
        g_sent != 1u || g_last_sent.type != SVC_IPC_SUBSCRIBE_NAME_RESP) {
        return __LINE__;
    }
    return 0;
}

/* A buffer the client neither owns nor borrows is not read. */
static int test_name_subscribe_with_another_process_buffer_is_refused(void) {
    xfer_buffer_owner_t theirs;
    uint8_t* bytes;
    ipc_message_t msg;

    reset();
    bytes = acquire_page(OTHER_CTX, &theirs);
    if (!bytes) {
        return __LINE__;
    }
    put_name_desc(bytes, "victim", CLIENT_EP);
    msg = request(SVC_IPC_SUBSCRIBE_NAME_REQ,
                  theirs.buffer.buffer_id,
                  0u,
                  (uint32_t)sizeof(svc_name_subscribe_desc_t));
    if (pm_handle_name_subscribe(PM_CTX, &msg) != WASMOS_ERR_PROC_PM_CALLER_FSBUF ||
        service_name_watch_count() != 0u || g_accesses != 0u) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #852 -- the class lookup capped the entries it wrote by the
 * 2 MiB default transfer capacity, not by the client's buffer, so a class with
 * more providers than a one-page buffer holds (4096 / 12 = 341) had the kernel
 * write the rest of the array over the neighbouring buffer. */
static int test_lookup_class_writes_only_what_fits_the_buffer(void) {
    enum { PROVIDERS = 400, FITS = PAGE / sizeof(svc_class_entry_t) };
    xfer_buffer_owner_t mine;
    xfer_buffer_owner_t theirs;
    uint8_t* mine_bytes;
    uint8_t* theirs_bytes;
    svc_class_entry_t entry;
    ipc_message_t msg;

    reset();
    if (acquire_neighbours(&mine, &mine_bytes, &theirs, &theirs_bytes) != 0) {
        return __LINE__;
    }
    for (uint32_t i = 0; i < PROVIDERS; ++i) {
        if (service_class_registry_add("blk", i, PROVIDER_EP, PROVIDER_CTX, 7u) != 0) {
            return __LINE__;
        }
    }
    memset(theirs_bytes, 0xA5, PAGE);
    memcpy(mine_bytes, "blk", 4u);
    msg = request(SVC_IPC_LOOKUP_CLASS_REQ, mine.buffer.buffer_id, 1000u, 0u);
    if (pm_handle_service_lookup_class(PM_CTX, &msg) != 0) {
        return __LINE__;
    }
    for (uint32_t i = 0; i < PAGE; ++i) {
        if (theirs_bytes[i] != 0xA5u) {
            printf("[fail] the class lookup wrote %u bytes past a one-page buffer\n",
                   (unsigned)(PROVIDERS * sizeof(svc_class_entry_t) - PAGE));
            return __LINE__;
        }
    }
    if (g_sent != 1u || g_last_sent.type != SVC_IPC_LOOKUP_CLASS_RESP ||
        g_last_sent.arg0 != PROVIDERS) {
        return __LINE__;
    }
    for (uint32_t i = 0; i < FITS; ++i) {
        memcpy(&entry, mine_bytes + i * sizeof(entry), sizeof(entry));
        if (entry.instance != i || entry.endpoint != PROVIDER_EP || entry.pid != 7u) {
            return __LINE__;
        }
    }
    return 0;
}

/* A lookup asking for fewer entries than the buffer holds writes only those. */
static int test_lookup_class_honours_a_smaller_max_entries(void) {
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    svc_class_entry_t entry;
    ipc_message_t msg;

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    for (uint32_t i = 0; i < 5u; ++i) {
        if (service_class_registry_add("net", i + 1u, PROVIDER_EP, PROVIDER_CTX, 9u) != 0) {
            return __LINE__;
        }
    }
    memset(bytes, 0x5A, PAGE);
    memcpy(bytes, "net", 4u);
    msg = request(SVC_IPC_LOOKUP_CLASS_REQ, mine.buffer.buffer_id, 2u, 0u);
    if (pm_handle_service_lookup_class(PM_CTX, &msg) != 0 || g_last_sent.arg0 != 5u) {
        return __LINE__;
    }
    memcpy(&entry, bytes + sizeof(entry), sizeof(entry));
    if (entry.instance != 2u) {
        return __LINE__;
    }
    for (uint32_t i = 2u * (uint32_t)sizeof(entry); i < PAGE; ++i) {
        if (bytes[i] != 0x5Au) {
            return __LINE__;
        }
    }
    return 0;
}

/* Regression: #852 -- the handler resolved the client's buffer to a kernel
 * pointer without taking a frame reference, so an owner releasing the buffer
 * on another CPU between that resolve and the read freed the frames under it:
 * the kernel then read pages the allocator had taken back. */
static int test_name_subscribe_reads_no_freed_frame(void) {
    uint8_t* bytes;
    ipc_message_t msg;
    uint64_t phys;
    uint64_t violations = g_stub_pfa_violations;

    reset();
    bytes = acquire_page(CLIENT_CTX, &g_seam_owner);
    if (!bytes) {
        return __LINE__;
    }
    phys = xfer_buffer_object_phys(&g_seam_owner.buffer);
    put_name_desc(bytes, "storage", CLIENT_EP);
    msg = request(SVC_IPC_SUBSCRIBE_NAME_REQ,
                  g_seam_owner.buffer.buffer_id,
                  0u,
                  (uint32_t)sizeof(svc_name_subscribe_desc_t));
    g_seam_release_at = 1u;
    (void)pm_handle_name_subscribe(PM_CTX, &msg);
    if (g_accesses == 0u || g_seam_runs == 0u) {
        return __LINE__;
    }
    if (!g_accesses_saw_live_frames) {
        printf("[fail] name-subscribe read frames the allocator had already taken back\n");
        return __LINE__;
    }
    if (stub_pfa_refcount(phys) != 0u || g_stub_pfa_violations != violations) {
        printf("[fail] the released buffer's frame kept a reference after the request\n");
        return __LINE__;
    }
    return 0;
}

/* Regression: #852 -- the class lookup wrote its result through the same
 * unreferenced pointer, so a release between the resolve and the write had
 * the kernel write the entries into frames the allocator had taken back. The
 * release lands on the second copy -- the write of the entries, after the
 * class-name read -- once that copy holds its frames: the write completes on
 * frames that are still allocated, and they are freed when it ends. */
static int test_lookup_class_touches_no_freed_frame(void) {
    uint8_t* bytes;
    ipc_message_t msg;
    uint64_t phys;
    uint64_t violations = g_stub_pfa_violations;

    reset();
    bytes = acquire_page(CLIENT_CTX, &g_seam_owner);
    if (!bytes) {
        return __LINE__;
    }
    phys = xfer_buffer_object_phys(&g_seam_owner.buffer);
    for (uint32_t i = 0; i < 3u; ++i) {
        if (service_class_registry_add("blk", i, PROVIDER_EP, PROVIDER_CTX, 7u) != 0) {
            return __LINE__;
        }
    }
    memcpy(bytes, "blk", 4u);
    msg = request(SVC_IPC_LOOKUP_CLASS_REQ, g_seam_owner.buffer.buffer_id, 16u, 0u);
    g_seam_release_at = 2u;
    if (pm_handle_service_lookup_class(PM_CTX, &msg) != 0 || g_seam_runs != 2u ||
        g_accesses != 2u) {
        printf("[fail] the release did not land on the class lookup's write\n");
        return __LINE__;
    }
    if (!g_accesses_saw_live_frames) {
        printf("[fail] the class lookup touched frames the allocator had already taken back\n");
        return __LINE__;
    }
    if (stub_pfa_refcount(phys) != 0u || g_stub_pfa_violations != violations) {
        printf("[fail] the released buffer's frame kept a reference after the request\n");
        return __LINE__;
    }
    return 0;
}

/* A one-node exec-handler registration for the "WSCRIPT" broker, whose
 * endpoint is the client's, at offset 0 of `bytes`; its length. */
static uint32_t put_exec_handler(uint8_t* bytes, const char* handler_name, size_t name_len) {
    wasmos_exec_handler_register_desc_t desc;
    wasmos_exec_match_node_t node;
    memset(&desc, 0, sizeof(desc));
    memset(&node, 0, sizeof(node));
    desc.version = WASMOS_EXEC_HANDLER_REGISTER_DESC_VERSION;
    desc.priority = 100u;
    desc.max_probe_bytes = 2u;
    desc.node_count = 1u;
    memcpy(desc.request_tag, "WSCRIPT", 8u);
    memcpy(desc.handler_name, handler_name, name_len);
    node.kind = WASMOS_EXEC_MATCH_PREFIX;
    node.value_len = 2u;
    memcpy(node.value.prefix, "#!", 2u);
    memcpy(bytes, &desc, sizeof(desc));
    memcpy(bytes + sizeof(desc), &node, sizeof(node));
    return (uint32_t)(sizeof(desc) + sizeof(node));
}

/* Regression: #852 -- the exec-handler descriptor is copied into a local, and
 * a handler_name filling all of its field with no NUL went on to the registry,
 * whose strlen ran off the end of the local onto the process manager's stack.
 * Such a name is refused before any registry call. */
static int test_exec_handler_with_an_unterminated_name_is_refused(void) {
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    char name[WASMOS_EXEC_HANDLER_NAME_LEN + 1u];
    ipc_message_t msg;
    uint32_t len;
    int rc;

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    memset(name, 'A', sizeof(name));
    len = put_exec_handler(bytes, name, sizeof(name));
    msg = request(PROC_IPC_EXEC_HANDLER_REGISTER, 0u, len, mine.buffer.buffer_id);
    rc = pm_handle_exec_handler_register(PM_CTX, &msg);
    if (g_registry_saw_unterminated) {
        printf("[fail] an exec-handler name with no NUL reached the registry\n");
        return __LINE__;
    }
    if (rc != WASMOS_ERR_PROC_PM_BAD_HANDLER || g_sent != 0u) {
        return __LINE__;
    }
    return 0;
}

/* A well-formed exec handler registers from PM's copy of the buffer. */
static int test_exec_handler_registers(void) {
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    ipc_message_t msg;
    uint32_t len;

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    len = put_exec_handler(bytes, "shebang-script", 14u);
    msg = request(PROC_IPC_EXEC_HANDLER_REGISTER, 0u, len, mine.buffer.buffer_id);
    if (pm_handle_exec_handler_register(PM_CTX, &msg) != 0 || g_registry_calls != 2u ||
        g_registry_saw_unterminated || g_sent != 1u || g_last_sent.type != PROC_IPC_RESP) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #852 -- as the exec handler: a broker tag with no NUL in its
 * field is refused before the registry reads it as a C string. */
static int test_broker_with_an_unterminated_tag_is_refused(void) {
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    wasmos_subsystem_broker_register_desc_t desc;
    ipc_message_t msg;
    int rc;

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SUBSYSTEM_REGISTER_BROKER_DESC_VERSION;
    desc.broker_endpoint = CLIENT_EP;
    memcpy(desc.request_tag, "WSCRIPT", 8u);
    memcpy(desc.runtime_tag, "WSCRIPT", 8u);
    memset(desc.broker_name, 'B', sizeof(desc.broker_name));
    memcpy(bytes, &desc, sizeof(desc));
    msg = request(
        PROC_IPC_SUBSYSTEM_REGISTER_BROKER, 0u, (uint32_t)sizeof(desc), mine.buffer.buffer_id);
    rc = pm_handle_subsystem_register_broker(PM_CTX, &msg);
    if (g_registry_saw_unterminated) {
        printf("[fail] a broker name with no NUL reached the registry\n");
        return __LINE__;
    }
    if (rc != WASMOS_ERR_PROC_PM_BAD_BROKER || g_registry_calls != 0u) {
        return __LINE__;
    }
    return 0;
}

/* A register descriptor of `len` bytes at offset 0, for `name` on the client's
 * endpoint, with a class when `class_name` is not NULL. */
static void put_register_desc(uint8_t* bytes, const char* name, const char* class_name) {
    svc_register_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = class_name ? 2u : 1u;
    desc.service_endpoint = CLIENT_EP;
    strncpy(desc.name, name, sizeof(desc.name) - 1u);
    if (class_name) {
        desc.instance = 4u;
        strncpy(desc.class_name, class_name, sizeof(desc.class_name) - 1u);
    }
    memcpy(bytes, &desc, sizeof(desc));
}

/* A v1 descriptor (48 bytes) registers the name and no class, even with v2
 * bytes after it in the buffer; a v2 descriptor (68 bytes) registers both. */
static int test_register_desc_v1_and_v2_lengths(void) {
    service_class_provider_t provider;
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    ipc_message_t msg;

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    put_register_desc(bytes, "reg.v1", "cls.v1");
    msg = request(
        SVC_IPC_REGISTER_DESC_REQ, 0u, WASMOS_SVC_REGISTER_DESC_V1_BYTES, mine.buffer.buffer_id);
    if (pm_handle_service_register_desc(PM_CTX, &msg) != 0 ||
        g_last_sent.type != SVC_IPC_REGISTER_RESP || pm_service_lookup("reg.v1") != CLIENT_EP ||
        service_class_registry_lookup("cls.v1", &provider, 1u) != 0u) {
        return __LINE__;
    }
    put_register_desc(bytes, "reg.v2", "cls.v2");
    msg = request(SVC_IPC_REGISTER_DESC_REQ,
                  0u,
                  (uint32_t)sizeof(svc_register_desc_t),
                  mine.buffer.buffer_id);
    if (pm_handle_service_register_desc(PM_CTX, &msg) != 0 ||
        pm_service_lookup("reg.v2") != CLIENT_EP ||
        service_class_registry_lookup("cls.v2", &provider, 1u) != 1u || provider.instance != 4u) {
        return __LINE__;
    }
    return 0;
}

/* A descriptor length past the end of the buffer is refused unread. */
static int test_register_desc_longer_than_the_buffer_is_refused(void) {
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    ipc_message_t msg;

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    put_register_desc(bytes, "reg.long", 0);
    msg = request(SVC_IPC_REGISTER_DESC_REQ, 0u, PAGE + 1u, mine.buffer.buffer_id);
    if (pm_handle_service_register_desc(PM_CTX, &msg) != WASMOS_ERR_PROC_PM_CALLER_FSBUF ||
        g_accesses != 0u || pm_service_lookup("reg.long") != IPC_ENDPOINT_NONE) {
        return __LINE__;
    }
    return 0;
}

/* The largest payload pm_caps_from_v2 accepts -- every tail at its limit -- is
 * read and parsed; one byte more is refused without reading the buffer. */
static int test_caps_v2_at_and_past_the_largest_payload(void) {
    enum {
        MAX = WASMOS_SPAWN_CAPS_V2_SIZE(
            WASMOS_REGION_LIMIT, PM_DMA_WINDOW_LIMIT, WASMOS_IRQ_GRANT_LIMIT)
    };
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    wasmos_spawn_caps_v2_t hdr;
    pm_spawn_caps_t caps;
    size_t off = sizeof(hdr);

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.cap_flags = DEVMGR_CAP_IO_PORT | DEVMGR_CAP_IRQ | DEVMGR_CAP_DMA;
    hdr.region_count = WASMOS_REGION_LIMIT;
    hdr.irq_count = WASMOS_IRQ_GRANT_LIMIT;
    hdr.dma.direction_flags = WASMOS_DMA_DIR_BIDIR;
    hdr.dma.max_bytes = PAGE;
    hdr.dma.window_count = PM_DMA_WINDOW_LIMIT;
    memcpy(bytes, &hdr, sizeof(hdr));
    for (uint32_t i = 0; i < WASMOS_REGION_LIMIT; ++i) {
        const wasmos_region_grant_t g = {WASMOS_REGION_GRANT_IO, 4u, 0x100u + (uint64_t)16u * i};
        memcpy(bytes + off, &g, sizeof(g));
        off += sizeof(g);
    }
    for (uint32_t i = 0; i < PM_DMA_WINDOW_LIMIT; ++i) {
        const wasmos_dma_window_t w = {0x100000u + 0x10000u * (uint64_t)i, 0x10000u};
        memcpy(bytes + off, &w, sizeof(w));
        off += sizeof(w);
    }
    for (uint32_t i = 0; i < WASMOS_IRQ_GRANT_LIMIT; ++i) {
        const uint32_t irq = 33u + i;
        memcpy(bytes + off, &irq, sizeof(irq));
        off += sizeof(irq);
    }
    if (off != (size_t)MAX) {
        return __LINE__;
    }
    if (pm_client_buffer_read_caps_v2(CLIENT_CTX, mine.buffer.buffer_id, MAX, &caps) != 0 ||
        caps.region_count != WASMOS_REGION_LIMIT || caps.dma_window_count != PM_DMA_WINDOW_LIMIT ||
        caps.irq_count != WASMOS_IRQ_GRANT_LIMIT || caps.irqs[3] != 36u) {
        return __LINE__;
    }
    g_accesses = 0;
    if (pm_client_buffer_read_caps_v2(CLIENT_CTX, mine.buffer.buffer_id, MAX + 1u, &caps) !=
            WASMOS_ERR_PROC_PM_BAD_CAPS ||
        g_accesses != 0u) {
        return __LINE__;
    }
    return 0;
}

/* A read reaching past the buffer's end -- the spawn path's arguments one byte
 * past a path at the end of the page -- is a RANGE refusal that touches
 * nothing; the same read inside the buffer succeeds. */
static int test_a_read_past_the_buffer_end_is_a_range_refusal(void) {
    xfer_buffer_owner_t mine;
    uint8_t* bytes;
    char args[16];

    reset();
    bytes = acquire_page(CLIENT_CTX, &mine);
    if (!bytes) {
        return __LINE__;
    }
    memcpy(bytes + PAGE - 8u, "argument", 8u);
    if (pm_client_buffer_read(CLIENT_CTX, mine.buffer.buffer_id, PAGE - 8u, 9u, args) !=
            WASMOS_ERR_XFER_BUFFER_RANGE ||
        g_accesses != 0u) {
        return __LINE__;
    }
    if (pm_client_buffer_read(CLIENT_CTX, mine.buffer.buffer_id, PAGE - 8u, 8u, args) !=
            WASMOS_ERR_NONE ||
        memcmp(args, "argument", 8u) != 0) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_name_subscribe_past_a_one_page_buffer_is_refused),
        WASMOS_TEST_CASE(test_name_subscribe_inside_the_buffer_subscribes),
        WASMOS_TEST_CASE(test_name_subscribe_with_another_process_buffer_is_refused),
        WASMOS_TEST_CASE(test_lookup_class_writes_only_what_fits_the_buffer),
        WASMOS_TEST_CASE(test_lookup_class_honours_a_smaller_max_entries),
        WASMOS_TEST_CASE(test_name_subscribe_reads_no_freed_frame),
        WASMOS_TEST_CASE(test_lookup_class_touches_no_freed_frame),
        WASMOS_TEST_CASE(test_exec_handler_with_an_unterminated_name_is_refused),
        WASMOS_TEST_CASE(test_exec_handler_registers),
        WASMOS_TEST_CASE(test_broker_with_an_unterminated_tag_is_refused),
        WASMOS_TEST_CASE(test_register_desc_v1_and_v2_lengths),
        WASMOS_TEST_CASE(test_register_desc_longer_than_the_buffer_is_refused),
        WASMOS_TEST_CASE(test_caps_v2_at_and_past_the_largest_payload),
        WASMOS_TEST_CASE(test_a_read_past_the_buffer_end_is_a_range_refusal),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_pm_client_buffers: ok\n");
    return 0;
}
