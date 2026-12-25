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
#define ARENA_BYTES (4u * 1024u * 1024u)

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

/* What xfer_buffer_test_copy_seam does at its next run: nothing, or release
 * g_seam_owner -- the owner letting go on another CPU while the kernel works
 * on its buffer. */
static int g_seam_release;
static xfer_buffer_owner_t g_seam_owner;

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
    if (g_seam_release) {
        g_seam_release = 0;
        (void)xfer_buffer_release_owned(&g_seam_owner);
    }
}

/* The resolve pm_foreign_xfer_ptr makes (xfer_buffer_describe, then
 * xfer_buffer_object_phys and the kernel alias of the frames), with the window
 * a release on another CPU has between that resolve and the handler's access
 * marked by the copy seam. */
const uint8_t* pm_foreign_xfer_ptr(uint32_t buffer_id, uint32_t owner_context, uint32_t* out_size) {
    xfer_buffer_t desc = {0};
    uint64_t phys;
    if (xfer_buffer_describe(buffer_id, BUFFER_KIND_TRANSFER, owner_context, &desc) !=
        WASMOS_ERR_NONE) {
        return 0;
    }
    phys = xfer_buffer_object_phys(&desc);
    if (phys == 0u) {
        return 0;
    }
    if (out_size) {
        *out_size = desc.size_bytes;
    }
    xfer_buffer_test_copy_seam();
    return (const uint8_t*)xfer_buffer_test_phys_ptr(phys, desc.size_bytes);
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

/* No subsystem is registered: the broker and exec-handler handlers are not
 * driven here. */
int wasmos_subsystem_registry_find(const char* request_tag,
                                   wasmos_subsystem_registry_entry_t* out) {
    (void)request_tag;
    (void)out;
    return -1;
}

int wasmos_subsystem_registry_register_broker(const char* request_tag, const char* runtime_tag,
                                              const char* broker_name, uint32_t broker_endpoint,
                                              uint32_t owner_context_id, uint8_t uses_wasm_payload,
                                              uint8_t needs_runtime_lock,
                                              uint8_t gates_ready_for_services) {
    (void)request_tag;
    (void)runtime_tag;
    (void)broker_name;
    (void)broker_endpoint;
    (void)owner_context_id;
    (void)uses_wasm_payload;
    (void)needs_runtime_lock;
    (void)gates_ready_for_services;
    return -1;
}

int wasmos_subsystem_registry_register_exec_handler(const char* handler_name,
                                                    const char* request_tag,
                                                    uint32_t owner_context_id, uint32_t priority,
                                                    uint32_t max_probe_bytes,
                                                    const wasmos_exec_match_node_t* nodes,
                                                    uint32_t node_count, uint32_t root_index) {
    (void)handler_name;
    (void)request_tag;
    (void)owner_context_id;
    (void)priority;
    (void)max_probe_bytes;
    (void)nodes;
    (void)node_count;
    (void)root_index;
    return -1;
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
    service_class_registry_reset();
    service_name_watch_reset();
    g_pm.proc_endpoint = PM_EP;
    g_sent = 0;
    memset(&g_last_sent, 0, sizeof(g_last_sent));
    g_accesses = 0;
    g_accesses_saw_live_frames = 1;
    g_seam_release = 0;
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
    g_seam_release = 1;
    (void)pm_handle_name_subscribe(PM_CTX, &msg);
    if (g_accesses == 0u || g_seam_release) {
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
 * the kernel write the entries into frames the allocator had taken back. */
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
    g_seam_release = 1;
    (void)pm_handle_service_lookup_class(PM_CTX, &msg);
    if (g_accesses == 0u || g_seam_release) {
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

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_name_subscribe_past_a_one_page_buffer_is_refused),
        WASMOS_TEST_CASE(test_name_subscribe_inside_the_buffer_subscribes),
        WASMOS_TEST_CASE(test_name_subscribe_with_another_process_buffer_is_refused),
        WASMOS_TEST_CASE(test_lookup_class_writes_only_what_fits_the_buffer),
        WASMOS_TEST_CASE(test_lookup_class_honours_a_smaller_max_entries),
        WASMOS_TEST_CASE(test_name_subscribe_reads_no_freed_frame),
        WASMOS_TEST_CASE(test_lookup_class_touches_no_freed_frame),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_pm_client_buffers: ok\n");
    return 0;
}
