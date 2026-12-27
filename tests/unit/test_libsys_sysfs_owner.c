/* test_libsys_sysfs_owner.c - host tests for the WASM libsys sysfs owner
 * helper (the WASM build of src/shared/libsys/sysfs_owner.c, contract in
 * wasmos/libsys.h, "sysfs owners"; protocol in docs/architecture/40-sysfs.md).
 *
 * The helper runs over the real event loop (static inline in libsys.h). Off
 * wasm the host-call import attribute expands to nothing, so this file defines
 * the imports: the process manager and sysfs become a scripted inbox the case
 * fills with the answers, events and render requests it wants delivered, every
 * outgoing send is recorded, and transfer buffers are byte arrays with their
 * READ grants recorded. A buffer "sysfs" lends the owner records the context
 * that lent it and the rights, which wasmos_xfer_buffer_lent_by answers from;
 * an endpoint's owning context is its id plus CONTEXT_OF_EP. Stream requests
 * (40-sysfs.md, "Owner Streams") reach the owner's callback as a value it may
 * answer later, and the answer reports whether it was sent.
 */

/* The libsys headers first: the in-tree string.h must be parsed before any host
 * header that would turn its declarations into fortify macros. */
#include "wasmos/libsys.h"

#include <stdio.h>

#include "test_shuffle.h"
#include "stubs_ipc_message.h"

static int g_failures;
static int g_checks;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            printf("  [FAIL] %s (%s:%d)\n", (msg), __FILE__, __LINE__);                            \
        }                                                                                          \
    } while (0)

/* ------------------------------------------------- scripted kernel side */

#define LOOP_EP 40
#define PROC_EP 2
#define SYSFS_EP 50
#define SYSFS2_EP 51
#define OTHER_EP 60

#define INBOX_MAX 32
static wasmos_ipc_message_t g_inbox[INBOX_MAX];
static int g_inbox_head, g_inbox_count;
static wasmos_ipc_message_t g_last;

#define SENT_MAX 64
static wasmos_ipc_message_t g_sent[SENT_MAX];
static int g_sent_count;
/* What wasmos_ipc_send returns: 0, or a status the case makes it fail with. */
static int32_t g_send_status;

/* Transfer buffers: id = slot + 10. Each holds up to BUF_BYTES, the size it
 * was acquired with, whether it is held, and the endpoint it was lent to. */
#define BUF_MAX 16
#define BUF_BYTES 8192
static uint8_t g_buf[BUF_MAX][BUF_BYTES];
static int32_t g_buf_size[BUF_MAX];
static int g_buf_live[BUF_MAX];
static int32_t g_buf_lent_to[BUF_MAX];
/* The context that lent each buffer to the owner (0: none) and the rights it
 * lent; the owner's own buffers have none. */
static int32_t g_buf_lender[BUF_MAX];
static int32_t g_buf_lender_rights[BUF_MAX];
/* What wasmos_xfer_buffer_size reports: the largest transfer buffer. */
static int32_t g_xfer_limit;

/* The context owning endpoint `ep`. */
#define CONTEXT_OF_EP 1000

static void push(int32_t source, int32_t type, int32_t request_id, int32_t a0, int32_t a1,
                 int32_t a2, int32_t a3) {
    if (g_inbox_count >= INBOX_MAX) {
        return;
    }
    int idx = (g_inbox_head + g_inbox_count) % INBOX_MAX;
    memset(&g_inbox[idx], 0, sizeof(g_inbox[idx]));
    g_inbox[idx].type = type;
    g_inbox[idx].request_id = request_id;
    g_inbox[idx].arg0 = a0;
    g_inbox[idx].arg1 = a1;
    g_inbox[idx].arg2 = a2;
    g_inbox[idx].arg3 = a3;
    g_inbox[idx].source = source;
    g_inbox[idx].destination = LOOP_EP;
    g_inbox_count++;
}

int32_t wasmos_ipc_drain(int32_t endpoint) {
    (void)endpoint;
    if (g_inbox_count == 0) {
        return 0;
    }
    g_last = g_inbox[g_inbox_head];
    g_inbox_head = (g_inbox_head + 1) % INBOX_MAX;
    g_inbox_count--;
    return 1;
}

int32_t wasmos_ipc_last_field(int32_t field) {
    switch (field) {
    case 0:
        return g_last.type;
    case 1:
        return g_last.request_id;
    case 2:
        return g_last.arg0;
    case 3:
        return g_last.arg1;
    case 4:
        return g_last.source;
    case 5:
        return g_last.destination;
    case 6:
        return g_last.arg2;
    default:
        return g_last.arg3;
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

int32_t wasmos_ipc_send(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                        int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    if (g_sent_count < SENT_MAX) {
        wasmos_ipc_message_t* m = &g_sent[g_sent_count];
        memset(m, 0, sizeof(*m));
        m->destination = destination;
        m->source = source;
        m->type = type;
        m->request_id = request_id;
        m->arg0 = arg0;
        m->arg1 = arg1;
        m->arg2 = arg2;
        m->arg3 = arg3;
    }
    g_sent_count++;
    return g_send_status;
}

/* No select set, so poll() never parks: it drains what the case queued. */
/* The loop here takes no doorbell and arms no timer: a notification endpoint
 * is never raised and the clock never has to move. */
int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_sched_ticks(void) {
    return 0;
}
int32_t wasmos_ipc_select_create(void) {
    return -1;
}
int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    (void)sel;
    (void)endpoint;
    return -1;
}
int32_t wasmos_ipc_select_destroy(int32_t sel) {
    (void)sel;
    return 0;
}
int32_t wasmos_ipc_select_wait(int32_t sel) {
    (void)sel;
    return 0;
}
int32_t wasmos_ipc_select_wait_timeout(int32_t sel, int32_t timeout_ms) {
    (void)sel;
    (void)timeout_ms;
    return WASMOS_TIMEOUT;
}

static int slot_of(int32_t id) {
    int i = id - 10;
    return (i >= 0 && i < BUF_MAX && g_buf_live[i]) ? i : -1;
}

int32_t wasmos_xfer_buffer_size(void) {
    return g_xfer_limit;
}
int32_t wasmos_xfer_buffer_acquire(int32_t size) {
    if (size <= 0 || size > g_xfer_limit || size > BUF_BYTES) {
        return -1;
    }
    for (int i = 0; i < BUF_MAX; ++i) {
        if (!g_buf_live[i]) {
            g_buf_live[i] = 1;
            g_buf_size[i] = size;
            g_buf_lent_to[i] = -1;
            g_buf_lender[i] = 0;
            g_buf_lender_rights[i] = 0;
            memset(g_buf[i], 0, sizeof(g_buf[i]));
            return i + 10;
        }
    }
    return -1;
}
int32_t wasmos_xfer_buffer_write(int32_t id, const void* src, int32_t len, int32_t offset) {
    int i = slot_of(id);
    if (i < 0 || offset < 0 || len < 0 || offset + len > g_buf_size[i]) {
        return -1;
    }
    memcpy(&g_buf[i][offset], src, (size_t)len);
    return 0;
}
int32_t wasmos_xfer_buffer_read(int32_t id, void* dst, int32_t len, int32_t offset) {
    int i = slot_of(id);
    if (i < 0 || offset < 0 || len < 0 || offset + len > g_buf_size[i]) {
        return -1;
    }
    memcpy(dst, &g_buf[i][offset], (size_t)len);
    return 0;
}
int32_t wasmos_xfer_buffer_borrow(int32_t endpoint, int32_t id, int32_t rights) {
    int i = slot_of(id);
    if (i < 0 || rights != WASMOS_BUFFER_GRANT_READ) {
        return -1;
    }
    g_buf_lent_to[i] = endpoint;
    return 0;
}
int32_t wasmos_ipc_endpoint_owner(int32_t endpoint) {
    return endpoint >= 0 ? endpoint + CONTEXT_OF_EP : -1;
}
/* As the kernel answers it: owning a buffer is not holding a borrow on it. */
int32_t wasmos_xfer_buffer_lent_by(int32_t id, int32_t lender_context, int32_t flags) {
    int i = slot_of(id);
    if (i < 0) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    if (g_buf_lender[i] == 0) {
        return WASMOS_ERR_XFER_BUFFER_NO_ACCESS;
    }
    if (g_buf_lender[i] != lender_context) {
        return WASMOS_ERR_XFER_BUFFER_NOT_LENDER;
    }
    return (flags & ~g_buf_lender_rights[i]) != 0 ? WASMOS_ERR_XFER_BUFFER_INSUFFICIENT_RIGHTS : 0;
}
/* Record buffer `id` as lent to the owner by the process owning `ep`. */
static void lend_to_owner(int32_t id, int32_t ep, int32_t rights) {
    int i = slot_of(id);
    if (i >= 0) {
        g_buf_lender[i] = ep + CONTEXT_OF_EP;
        g_buf_lender_rights[i] = rights;
    }
}
int32_t wasmos_xfer_buffer_release(int32_t id) {
    int i = slot_of(id);
    if (i < 0) {
        return -1;
    }
    g_buf_live[i] = 0;
    return 0;
}

/* ------------------------------------------------------------- fixture */

static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_sysfs_owner_t g_owner;

/* What the owner adds on each replay: `g_tree` entries named n0, n1, ...
 * under a directory "test", token = index + 1 (the directory is token 1). */
static int g_tree;
static int g_replays;
static int g_refusals;
static int32_t g_refused_status;
static int32_t g_refused_index;

static void on_replay(void* user, wasmos_sys_sysfs_owner_t* owner) {
    (void)user;
    g_replays++;
    (void)wasmos_sys_sysfs_owner_add(owner, 0, 1, SYSFS_NODE_DIR, "test", 0);
    for (int i = 1; i < g_tree; ++i) {
        char name[16];
        (void)snprintf(name, sizeof(name), "n%d", i);
        (void)wasmos_sys_sysfs_owner_add(owner, 1, (uint64_t)i + 1u, SYSFS_NODE_LEAF, name, 0);
    }
}

static int32_t on_render(void* user, uint64_t token, char* out, uint32_t cap) {
    (void)user;
    if (token == 0x1234000000000002ull) {
        if (cap < 6u) {
            return WASMOS_ERR_SYSFS_BAD_REQUEST;
        }
        /* A value is counted by its length and carries no terminator. */
        memcpy(out, "value\n", 6); // NOLINT(bugprone-not-null-terminated-result)
        return 6;
    }
    return WASMOS_ERR_SYSFS_NODE_GONE;
}

static void on_refused(void* user, int32_t status, int32_t index) {
    (void)user;
    g_refusals++;
    g_refused_status = status;
    g_refused_index = index;
}

static void fresh(void) {
    memset(g_inbox, 0, sizeof(g_inbox));
    g_inbox_head = g_inbox_count = 0;
    g_sent_count = 0;
    g_send_status = 0;
    memset(g_buf_live, 0, sizeof(g_buf_live));
    g_xfer_limit = BUF_BYTES;
    g_tree = 3;
    g_replays = 0;
    g_refusals = 0;
    g_refused_status = 0;
    g_refused_index = -1;
    wasmos_sys_event_loop_init(&g_loop, LOOP_EP, 100);
}

static int live_buffers(void) {
    int n = 0;
    for (int i = 0; i < BUF_MAX; ++i) {
        n += g_buf_live[i];
    }
    return n;
}

/* Index of the n-th sent message of `type` (0-based), or -1. */
static int sent_of(int32_t type, int nth) {
    for (int i = 0; i < g_sent_count && i < SENT_MAX; ++i) {
        if (g_sent[i].type == type && nth-- == 0) {
            return i;
        }
    }
    return -1;
}

static int count_of(int32_t type) {
    int n = 0;
    for (int i = 0; i < g_sent_count && i < SENT_MAX; ++i) {
        n += g_sent[i].type == type;
    }
    return n;
}

static void poll_all(void) {
    while (g_inbox_count > 0) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 16);
    }
}

/* Init, answer the subscription, and answer the lookup with sysfs at
 * `endpoint` (< 0: no provider). */
static void start(int32_t endpoint) {
    CHECK(wasmos_sys_sysfs_owner_init(
              &g_owner, &g_loop, PROC_EP, on_render, on_replay, on_refused, 0) == 0,
          "init");
    int s = sent_of(SVC_IPC_SUBSCRIBE_CLASS_REQ, 0);
    CHECK(s >= 0, "subscribe sent");
    if (s < 0) {
        return;
    }
    push(PROC_EP, SVC_IPC_SUBSCRIBE_CLASS_RESP, g_sent[s].request_id, 0, 0, 0, 0);
    poll_all();
    int l = sent_of(SVC_IPC_LOOKUP_CLASS_REQ, 0);
    CHECK(l >= 0, "lookup sent after the subscription is answered");
    if (l < 0) {
        return;
    }
    int bslot = slot_of(g_sent[l].arg0);
    if (endpoint >= 0 && bslot >= 0) {
        svc_class_entry_t e = {7u, (uint32_t)endpoint, 9u};
        memcpy(g_buf[bslot], &e, sizeof(e));
    }
    push(PROC_EP, SVC_IPC_LOOKUP_CLASS_RESP, g_sent[l].request_id, endpoint >= 0 ? 1 : 0, 0, 0, 0);
    poll_all();
}

/* The entries of the REGISTER descriptor the n-th REGISTER lent: its count,
 * and the token of entry `idx` through *token. Returns the count, or -1. */
static int register_entry(int nth, uint32_t idx, uint64_t* token, char* name, uint32_t name_cap) {
    int r = sent_of(SYSFS_REGISTER_REQ, nth);
    if (r < 0) {
        return -1;
    }
    int i = slot_of(g_sent[r].arg0);
    if (i < 0) {
        return -1;
    }
    wasmos_sysfs_register_header_t head;
    memcpy(&head, g_buf[i], sizeof(head));
    uint32_t at = (uint32_t)sizeof(head);
    for (uint32_t k = 0; k < head.count; ++k) {
        wasmos_sysfs_entry_t e;
        memcpy(&e, &g_buf[i][at], sizeof(e));
        if (k == idx) {
            *token = e.token;
            uint32_t n = e.name_len < name_cap - 1u ? e.name_len : name_cap - 1u;
            memcpy(name, &g_buf[i][at + sizeof(e)], n);
            name[n] = '\0';
        }
        at += (uint32_t)sizeof(e) + e.name_len + e.target_len;
    }
    return (int)head.count;
}

/* Answer the request in flight (the last REGISTER or UNREGISTER sent). */
static void answer_last(int32_t type, int32_t code, int32_t a1) {
    for (int i = g_sent_count - 1; i >= 0; --i) {
        if (g_sent[i].type == SYSFS_REGISTER_REQ || g_sent[i].type == SYSFS_UNREGISTER_REQ) {
            push(g_sent[i].destination, type, g_sent[i].request_id, code, a1, 0, 0);
            poll_all();
            return;
        }
    }
}

/* ------------------------------------------------------------- cases */

static int test_found_sysfs_gets_the_whole_tree_as_one_register(void) {
    fresh();
    start(SYSFS_EP);
    CHECK(g_replays == 1, "one replay for the sysfs the lookup found");
    int r = sent_of(SYSFS_REGISTER_REQ, 0);
    CHECK(r >= 0 && g_sent[r].destination == SYSFS_EP, "REGISTER goes to sysfs");
    CHECK(r >= 0 && g_sent[r].source == LOOP_EP, "from the owner's endpoint");
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(0, 0, &token, name, sizeof(name)) == 3, "three entries in one request");
    CHECK(token == 1u && strcmp(name, "test") == 0, "the directory first");
    CHECK(register_entry(0, 2, &token, name, sizeof(name)) == 3 && token == 3u &&
              strcmp(name, "n2") == 0,
          "entries in the order added");
    int i = r >= 0 ? slot_of(g_sent[r].arg0) : -1;
    CHECK(i >= 0, "the descriptor is held");
    if (i < 0) {
        return 0;
    }
    CHECK(g_buf_lent_to[i] == SYSFS_EP, "the descriptor is lent READ to sysfs");
    CHECK(g_sent[r].arg1 == 0 && g_sent[r].arg2 == g_buf_size[i],
          "offset 0, size the descriptor's");
    answer_last(SYSFS_IPC_RESP, 0, 3);
    CHECK(live_buffers() == 0, "the descriptor is released on the answer");
    return 0;
}

static int test_requests_go_one_at_a_time_in_order(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 1, "the replay's REGISTER is in flight");
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0);
    wasmos_sys_sysfs_owner_flush(&g_owner);
    (void)wasmos_sys_sysfs_owner_unregister(&g_owner, 0x1122334455667788ull);
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 11, SYSFS_NODE_LEAF, "b", 0);
    wasmos_sys_sysfs_owner_flush(&g_owner);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 1 && count_of(SYSFS_UNREGISTER_REQ) == 0,
          "nothing more is sent while a request is in flight");

    answer_last(SYSFS_IPC_RESP, 0, 1);
    uint64_t token = 0;
    char name[16];
    CHECK(count_of(SYSFS_REGISTER_REQ) == 2 &&
              register_entry(1, 0, &token, name, sizeof(name)) == 1 && token == 10u,
          "then the add made before the unregister, alone");
    CHECK(count_of(SYSFS_UNREGISTER_REQ) == 0, "the unregister waits for it");

    answer_last(SYSFS_IPC_RESP, 0, 1);
    int u = sent_of(SYSFS_UNREGISTER_REQ, 0);
    CHECK(u >= 0 && g_sent[u].arg0 == (int32_t)0x55667788u && g_sent[u].arg1 == 0x11223344,
          "then the unregister, the token split low/high");
    CHECK(count_of(SYSFS_REGISTER_REQ) == 2, "the add after it waits");

    answer_last(SYSFS_IPC_RESP, 0, 0);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 3 &&
              register_entry(2, 0, &token, name, sizeof(name)) == 1 && token == 11u,
          "and last the add made after the unregister");
    answer_last(SYSFS_IPC_RESP, 0, 1);
    CHECK(live_buffers() == 0, "every buffer released once the queue is empty");
    return 0;
}

static int test_a_refusal_is_reported_and_the_queue_moves_on(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0);
    wasmos_sys_sysfs_owner_flush(&g_owner);
    answer_last(SYSFS_IPC_ERROR, WASMOS_ERR_SYSFS_NAME_TAKEN, 0);
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_ERR_SYSFS_NAME_TAKEN &&
              g_refused_index == 0,
          "on_refused gets the code and the entry index");
    CHECK(count_of(SYSFS_REGISTER_REQ) == 2, "the next request is still sent");
    return 0;
}

static int test_a_queue_larger_than_its_first_buffer_grows(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    /* One subtree -- a directory and 100 children, ~40 bytes each -- outgrows
     * the 1 KiB first queue while the replay is in flight. */
    CHECK(wasmos_sys_sysfs_owner_add(&g_owner, 0, 2, SYSFS_NODE_DIR, "big", 0) == 0, "dir");
    for (int i = 0; i < 100; ++i) {
        char name[16];
        (void)snprintf(name, sizeof(name), "entry%03d", i);
        CHECK(wasmos_sys_sysfs_owner_add(
                  &g_owner, 2, (uint64_t)i + 100u, SYSFS_NODE_LEAF, name, 0) == 0,
              "add while the replay is in flight");
    }
    answer_last(SYSFS_IPC_RESP, 0, 1);
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(1, 100, &token, name, sizeof(name)) == 101 && token == 199u &&
              strcmp(name, "entry099") == 0,
          "the subtree goes out as one REGISTER, none lost in the move");
    return 0;
}

static int test_each_subtree_is_its_own_request(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    /* Two records under the directory the replay registered, each with an
     * attribute: a refusal of the first must not take the second with it. */
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_DIR, "r1", 0);
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 10, 11, SYSFS_NODE_LEAF, "a", 0);
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 20, SYSFS_NODE_DIR, "r2", 0);
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 20, 21, SYSFS_NODE_LEAF, "a", 0);
    wasmos_sys_sysfs_owner_flush(&g_owner);
    answer_last(SYSFS_IPC_RESP, 0, 1);
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(1, 1, &token, name, sizeof(name)) == 2 && token == 11u,
          "the first record and its attribute");
    answer_last(SYSFS_IPC_ERROR, WASMOS_ERR_SYSFS_NAME_TAKEN, 0);
    CHECK(g_refusals == 1, "its refusal is reported");
    CHECK(register_entry(2, 0, &token, name, sizeof(name)) == 2 && token == 20u,
          "the second record still goes, in a request of its own");
    return 0;
}

static int test_an_entitlement_timeout_replays(void) {
    fresh();
    start(SYSFS_EP);
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "late", 0);
    answer_last(SYSFS_IPC_ERROR, WASMOS_TIMEOUT, 0);
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_TIMEOUT, "reported");
    CHECK(g_replays == 2, "and the tree is stated again");
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(1, 0, &token, name, sizeof(name)) == 3 && token == 1u,
          "starting from the directory, the queued add dropped with the rest");
    answer_last(SYSFS_IPC_RESP, 0, 3);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 2 && live_buffers() == 0, "and nothing else is left");
    return 0;
}

static int test_the_queue_moves_while_partly_sent(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "x", 0);
    (void)wasmos_sys_sysfs_owner_unregister(&g_owner, 77);
    answer_last(SYSFS_IPC_RESP, 0, 1);
    /* "x" is in flight; the unregister waits at a non-zero head. Growing the
     * queue now moves it to the front of a larger buffer. */
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 0, 2, SYSFS_NODE_DIR, "big", 0);
    for (int i = 0; i < 60; ++i) {
        char name[16];
        (void)snprintf(name, sizeof(name), "entry%03d", i);
        (void)wasmos_sys_sysfs_owner_add(&g_owner, 2, (uint64_t)i + 100u, SYSFS_NODE_LEAF, name, 0);
    }
    answer_last(SYSFS_IPC_RESP, 0, 1);
    int u = sent_of(SYSFS_UNREGISTER_REQ, 0);
    CHECK(u >= 0 && g_sent[u].arg0 == 77, "the unregister survives the move, next in line");
    answer_last(SYSFS_IPC_RESP, 0, 0);
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(2, 60, &token, name, sizeof(name)) == 61 && token == 159u,
          "then the subtree added after it");
    return 0;
}

static int test_render_writes_the_value_and_answers_its_length(void) {
    fresh();
    start(SYSFS_EP);
    int32_t bid = wasmos_xfer_buffer_acquire(256);
    int i = slot_of(bid);
    CHECK(i >= 0, "a request buffer");
    if (i < 0) {
        return 0;
    }
    wasmos_sysfs_request_t req;
    memset(&req, 0, sizeof(req));
    req.version = WASMOS_SYSFS_REQUEST_VERSION;
    req.token = 0x1234000000000002ull;
    req.out_offset = 64;
    req.out_cap = 128;
    memcpy(g_buf[i], &req, sizeof(req));
    lend_to_owner(bid, SYSFS_EP, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    int before = g_sent_count;
    push(SYSFS_EP, SYSFS_RENDER_REQ, 77, bid, 0, 0, 0);
    poll_all();
    CHECK(g_sent_count == before + 1, "one answer");
    CHECK(g_sent[before].type == SYSFS_IPC_RESP && g_sent[before].request_id == 77 &&
              g_sent[before].destination == SYSFS_EP && g_sent[before].arg0 == 0 &&
              g_sent[before].arg1 == 6,
          "RESP with the value's length, to sysfs, under its request id");
    CHECK(memcmp(&g_buf[i][64], "value\n", 6) == 0, "the value is in the answer region");

    req.token = 99u;
    memcpy(g_buf[i], &req, sizeof(req));
    push(SYSFS_EP, SYSFS_RENDER_REQ, 78, bid, 0, 0, 0);
    poll_all();
    CHECK(g_sent[before + 1].type == SYSFS_IPC_ERROR &&
              g_sent[before + 1].arg0 == WASMOS_ERR_SYSFS_NODE_GONE,
          "an unknown token answers NODE_GONE");

    req.token = 0x1234000000000002ull;
    req.out_cap = 3;
    memcpy(g_buf[i], &req, sizeof(req));
    push(SYSFS_EP, SYSFS_RENDER_REQ, 79, bid, 0, 0, 0);
    poll_all();
    CHECK(g_sent[before + 2].type == SYSFS_IPC_ERROR, "a value larger than the region is refused");

    push(SYSFS_EP, SYSFS_LIST_REQ, 80, bid, 0, 0, 0);
    poll_all();
    CHECK(g_sent[before + 3].type == SYSFS_IPC_ERROR &&
              g_sent[before + 3].arg0 == WASMOS_ERR_SYSFS_BAD_REQUEST,
          "LIST is refused");

    push(OTHER_EP, SYSFS_RENDER_REQ, 81, bid, 0, 0, 0);
    poll_all();
    CHECK(g_sent_count == before + 4, "a render from anyone but the sysfs in use is ignored");
    return 0;
}

static int test_a_new_sysfs_drops_the_queue_and_replays(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0);
    wasmos_sys_sysfs_owner_flush(&g_owner);
    int r0 = sent_of(SYSFS_REGISTER_REQ, 0);
    int32_t old_request = r0 >= 0 ? g_sent[r0].request_id : 0;
    push(PROC_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_ADD, 8, SYSFS2_EP, 10);
    poll_all();
    CHECK(g_replays == 2, "a new sysfs is replayed");
    int r = sent_of(SYSFS_REGISTER_REQ, 1);
    CHECK(r >= 0 && g_sent[r].destination == SYSFS2_EP, "to the new endpoint, at once");
    CHECK(live_buffers() == 1, "the old sysfs's descriptor and the queue are released");
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(1, 0, &token, name, sizeof(name)) == 1 && token == 1u,
          "the queued add is dropped: the replay restates the tree");

    push(SYSFS_EP, SYSFS_IPC_RESP, old_request, 0, 1, 0, 0);
    poll_all();
    CHECK(count_of(SYSFS_REGISTER_REQ) == 2, "a late answer from the old sysfs moves nothing");

    push(PROC_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_ADD, 8, SYSFS2_EP, 10);
    poll_all();
    CHECK(g_replays == 2, "an ADD for the sysfs already in use is no replay");
    return 0;
}

static int test_a_removed_sysfs_releases_and_adds_are_dropped(void) {
    fresh();
    start(SYSFS_EP);
    push(PROC_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_REMOVE, 7, SYSFS_EP, 9);
    poll_all();
    CHECK(live_buffers() == 0, "what was lent to it is released");
    int before = g_sent_count;
    CHECK(wasmos_sys_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0) == 0,
          "an add with no sysfs succeeds");
    wasmos_sys_sysfs_owner_flush(&g_owner);
    CHECK(g_sent_count == before && live_buffers() == 0, "and is dropped");

    push(OTHER_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_ADD, 7, SYSFS2_EP, 9);
    poll_all();
    CHECK(g_replays == 1, "a class event not from the process manager is ignored");
    return 0;
}

static int test_no_provider_waits_for_the_add(void) {
    fresh();
    start(-1);
    CHECK(g_replays == 0 && count_of(SYSFS_REGISTER_REQ) == 0, "no sysfs, no registration");
    CHECK(live_buffers() == 0, "the class-name buffers are released");
    push(PROC_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_ADD, 7, SYSFS_EP, 9);
    poll_all();
    CHECK(g_replays == 1 && count_of(SYSFS_REGISTER_REQ) == 1, "the ADD brings the replay");
    return 0;
}

/* The kernel's report of `dead`'s end (WASMOS_IPC_HANGUP, arg0 = the endpoint). */
static void push_hangup(int32_t dead) {
    push((int32_t)0xFFFFFFFFu, WASMOS_IPC_HANGUP, 0, dead, 0, 0, 0);
}

/* Regression: #798. The process manager ends with the class subscription
 * outstanding: its answer cannot come, so the staged class name is released
 * and the failure is reported with WASMOS_PEER_GONE. */
static int test_the_pms_end_fails_a_pending_subscription(void) {
    fresh();
    CHECK(wasmos_sys_sysfs_owner_init(
              &g_owner, &g_loop, PROC_EP, on_render, on_replay, on_refused, 0) == 0,
          "init");
    CHECK(live_buffers() == 1, "the subscription's class name is staged");
    push_hangup(PROC_EP);
    poll_all();
    CHECK(live_buffers() == 0, "the class name is released");
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_PEER_GONE && g_refused_index == 0,
          "the failure is reported as WASMOS_PEER_GONE");
    return 0;
}

/* Regression: #798. The same while the class lookup is outstanding. */
static int test_the_pms_end_fails_a_pending_lookup(void) {
    fresh();
    CHECK(wasmos_sys_sysfs_owner_init(
              &g_owner, &g_loop, PROC_EP, on_render, on_replay, on_refused, 0) == 0,
          "init");
    int s = sent_of(SVC_IPC_SUBSCRIBE_CLASS_REQ, 0);
    if (s >= 0) {
        push(PROC_EP, SVC_IPC_SUBSCRIBE_CLASS_RESP, g_sent[s].request_id, 0, 0, 0, 0);
    }
    poll_all();
    CHECK(sent_of(SVC_IPC_LOOKUP_CLASS_REQ, 0) >= 0 && live_buffers() == 1,
          "the lookup is outstanding with its buffer");
    push_hangup(PROC_EP);
    poll_all();
    CHECK(live_buffers() == 0, "the lookup's buffer is released");
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_PEER_GONE,
          "the failure is reported as WASMOS_PEER_GONE");
    return 0;
}

/* Regression: #798. sysfs ends with a REGISTER outstanding: the descriptor
 * lent to it and the queue are released, the request is reported refused with
 * WASMOS_PEER_GONE, and adds are dropped until a sysfs appears again, which is
 * replayed. */
static int test_sysfs_ending_fails_the_request_in_flight(void) {
    fresh();
    start(SYSFS_EP);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 1, "the replay's REGISTER is in flight");
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0);
    push_hangup(SYSFS_EP);
    poll_all();
    CHECK(live_buffers() == 0, "the descriptor and the queue are released");
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_PEER_GONE,
          "the request is reported refused with WASMOS_PEER_GONE");
    int before = g_sent_count;
    (void)wasmos_sys_sysfs_owner_add(&g_owner, 1, 11, SYSFS_NODE_LEAF, "b", 0);
    wasmos_sys_sysfs_owner_flush(&g_owner);
    CHECK(g_sent_count == before, "nothing is sent to the ended sysfs");
    push(PROC_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_ADD, 8, SYSFS2_EP, 10);
    poll_all();
    CHECK(g_replays == 2 && count_of(SYSFS_REGISTER_REQ) == 2, "a new sysfs is replayed");
    return 0;
}

static int test_malformed_adds_are_refused(void) {
    fresh();
    start(SYSFS_EP);
    CHECK(wasmos_sys_sysfs_owner_add(&g_owner, 1, 0, SYSFS_NODE_LEAF, "a", 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "token 0");
    CHECK(wasmos_sys_sysfs_owner_add(&g_owner, 1, 5, SYSFS_NODE_LEAF, "", 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "empty name");
    CHECK(wasmos_sys_sysfs_owner_add(&g_owner, 1, 5, SYSFS_NODE_LINK, "l", 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a link without a target");
    CHECK(wasmos_sys_sysfs_owner_add(&g_owner, 1, 5, SYSFS_NODE_LEAF, "x", "/t") ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a target on a leaf");
    CHECK(wasmos_sys_sysfs_owner_unregister(&g_owner, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "unregister of token 0");
    return 0;
}

static int g_streams;
static wasmos_sys_sysfs_stream_t g_stream;

static void on_stream(void* user, const wasmos_sys_sysfs_stream_t* req) {
    (void)user;
    g_streams++;
    g_stream = *req;
}

/* Send the owner a stream request for `token` from `source` in a buffer
 * `lender` lent it READ: the record at offset 0, arg0 = the buffer, arg2 = its
 * size. */
static void push_stream_lent_by(int32_t source, int32_t lender, int32_t type, int32_t request_id,
                                uint32_t version, uint64_t token) {
    wasmos_sysfs_stream_request_t req;
    int32_t bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(req));
    memset(&req, 0, sizeof(req));
    req.version = version;
    req.stream = 9u;
    req.token = token;
    req.opener_context = 33u;
    req.flags = 2u;
    req.data_buffer = 70;
    req.len = 64u;
    (void)wasmos_xfer_buffer_write(bid, &req, (int32_t)sizeof(req), 0);
    lend_to_owner(bid, lender, WASMOS_BUFFER_GRANT_READ);
    push(source, type, request_id, bid, 0, (int32_t)sizeof(req), 0);
}

/* Lend the owner a stream request for `token`, as sysfs does. */
static void push_stream(int32_t source, int32_t type, int32_t request_id, uint32_t version,
                        uint64_t token) {
    push_stream_lent_by(source, source, type, request_id, version, token);
}

static int test_a_stream_request_reaches_the_owner_and_is_answered_later(void) {
    fresh();
    start(SYSFS_EP);
    g_streams = 0;
    CHECK(wasmos_sys_sysfs_owner_serve_streams(&g_owner, on_stream) == 0, "serve streams");
    push_stream(SYSFS_EP, SYSFS_STREAM_READ_REQ, 77, WASMOS_SYSFS_STREAM_REQUEST_VERSION, 5u);
    poll_all();
    CHECK(g_streams == 1, "on_stream is called");
    CHECK(g_stream.type == SYSFS_STREAM_READ_REQ && g_stream.source == SYSFS_EP &&
              g_stream.request_id == 77,
          "with the request's opcode and reply route");
    CHECK(g_stream.token == 5u && g_stream.stream == 9u && g_stream.opener_context == 33u &&
              g_stream.flags == 2u && g_stream.data_buffer == 70 && g_stream.len == 64u,
          "and the record's fields");
    CHECK(count_of(SYSFS_IPC_RESP) == 0 && count_of(SYSFS_IPC_ERROR) == 0,
          "nothing is answered for the owner");

    wasmos_sys_sysfs_stream_t held = g_stream;
    CHECK(wasmos_sys_sysfs_stream_answer(&g_owner, &held, 0, 5u) == 0, "a later answer is sent");
    int a = sent_of(SYSFS_IPC_RESP, 0);
    CHECK(a >= 0 && g_sent[a].destination == SYSFS_EP && g_sent[a].source == LOOP_EP &&
              g_sent[a].request_id == 77 && g_sent[a].arg0 == 0 && g_sent[a].arg1 == 5,
          "to sysfs, from the owner endpoint, with the count in arg1");
    CHECK(wasmos_sys_sysfs_stream_answer(&g_owner, &held, WASMOS_ERR_FS_BUSY, 5u) == 0,
          "a refusal is sent");
    int e = sent_of(SYSFS_IPC_ERROR, 0);
    CHECK(e >= 0 && g_sent[e].arg0 == WASMOS_ERR_FS_BUSY && g_sent[e].arg1 == 0,
          "as SYSFS_IPC_ERROR with the code and no count");
    g_send_status = WASMOS_FULL;
    CHECK(wasmos_sys_sysfs_stream_answer(&g_owner, &held, 0, 1u) == WASMOS_FULL,
          "an answer that could not be sent says so");
    return 0;
}

static int test_stream_requests_are_checked_before_the_owner_sees_them(void) {
    fresh();
    start(SYSFS_EP);
    g_streams = 0;
    CHECK(wasmos_sys_sysfs_owner_serve_streams(&g_owner, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL callback is refused");
    push_stream(SYSFS_EP, SYSFS_STREAM_OPEN_REQ, 3, WASMOS_SYSFS_STREAM_REQUEST_VERSION, 5u);
    poll_all();
    CHECK(g_streams == 0 && count_of(SYSFS_IPC_ERROR) == 0 && count_of(SYSFS_IPC_RESP) == 0,
          "an owner that serves no streams installs no handler for them");

    CHECK(wasmos_sys_sysfs_owner_serve_streams(&g_owner, on_stream) == 0, "serve streams");
    push_stream(OTHER_EP, SYSFS_STREAM_OPEN_REQ, 4, WASMOS_SYSFS_STREAM_REQUEST_VERSION, 5u);
    poll_all();
    CHECK(g_streams == 0 && count_of(SYSFS_IPC_ERROR) == 0, "one not from sysfs is ignored");
    push_stream(SYSFS_EP, SYSFS_STREAM_OPEN_REQ, 5, WASMOS_SYSFS_STREAM_REQUEST_VERSION + 1u, 5u);
    poll_all();
    int e = sent_of(SYSFS_IPC_ERROR, 0);
    CHECK(g_streams == 0 && e >= 0 && g_sent[e].request_id == 5 &&
              g_sent[e].arg0 == WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a record of another version is refused");
    return 0;
}

/* Regression: #1140 -- the helper read the request record from, and wrote the
 * value into, whatever buffer a render named, so a render naming one of the
 * owner's own buffers or a buffer another process lent the owner had the owner
 * write into it. Only the requesting sysfs's own READ|WRITE lend is a render
 * buffer; anything else is refused WASMOS_ERR_SYSFS_BAD_REQUEST, untouched, as
 * the native helper refuses it. */
static int test_a_render_reaches_only_the_buffer_sysfs_lent(void) {
    fresh();
    start(SYSFS_EP);
    int32_t bid = wasmos_xfer_buffer_acquire(256);
    int i = slot_of(bid);
    CHECK(i >= 0, "a request buffer");
    if (i < 0) {
        return 0;
    }
    wasmos_sysfs_request_t req;
    memset(&req, 0, sizeof(req));
    req.version = WASMOS_SYSFS_REQUEST_VERSION;
    req.token = 0x1234000000000002ull;
    req.out_offset = 64;
    req.out_cap = 128;
    memcpy(g_buf[i], &req, sizeof(req));

    /* A buffer of the owner's own, which nobody lent it. */
    push(SYSFS_EP, SYSFS_RENDER_REQ, 90, bid, 0, 0, 0);
    poll_all();
    int e = sent_of(SYSFS_IPC_ERROR, 0);
    CHECK(e >= 0 && g_sent[e].request_id == 90 && g_sent[e].arg0 == WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a buffer sysfs did not lend is refused as a bad request");
    CHECK(g_buf[i][64] == 0u, "and nothing is written into it");

    /* A buffer another process lent the owner. */
    lend_to_owner(bid, OTHER_EP, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    push(SYSFS_EP, SYSFS_RENDER_REQ, 91, bid, 0, 0, 0);
    poll_all();
    e = sent_of(SYSFS_IPC_ERROR, 1);
    CHECK(e >= 0 && g_sent[e].request_id == 91 && g_sent[e].arg0 == WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a buffer another process lent is refused");
    CHECK(g_buf[i][64] == 0u, "and nothing is written into it");

    /* sysfs's own lend, without WRITE. */
    lend_to_owner(bid, SYSFS_EP, WASMOS_BUFFER_GRANT_READ);
    push(SYSFS_EP, SYSFS_RENDER_REQ, 92, bid, 0, 0, 0);
    poll_all();
    e = sent_of(SYSFS_IPC_ERROR, 2);
    CHECK(e >= 0 && g_sent[e].request_id == 92 && g_sent[e].arg0 == WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a buffer sysfs lent without WRITE is refused");
    CHECK(count_of(SYSFS_IPC_RESP) == 0, "and none of the three is rendered");
    CHECK(g_buf[i][64] == 0u, "and nothing is written into it");

    /* A stream request in a buffer sysfs did not lend never reaches the owner. */
    g_streams = 0;
    CHECK(wasmos_sys_sysfs_owner_serve_streams(&g_owner, on_stream) == 0, "serve streams");
    push_stream_lent_by(
        SYSFS_EP, OTHER_EP, SYSFS_STREAM_OPEN_REQ, 93, WASMOS_SYSFS_STREAM_REQUEST_VERSION, 5u);
    poll_all();
    e = sent_of(SYSFS_IPC_ERROR, 3);
    CHECK(g_streams == 0 && e >= 0 && g_sent[e].request_id == 93 &&
              g_sent[e].arg0 == WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a stream request in a buffer sysfs did not lend is refused");
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_found_sysfs_gets_the_whole_tree_as_one_register),
        WASMOS_TEST_CASE(test_requests_go_one_at_a_time_in_order),
        WASMOS_TEST_CASE(test_a_refusal_is_reported_and_the_queue_moves_on),
        WASMOS_TEST_CASE(test_a_queue_larger_than_its_first_buffer_grows),
        WASMOS_TEST_CASE(test_each_subtree_is_its_own_request),
        WASMOS_TEST_CASE(test_an_entitlement_timeout_replays),
        WASMOS_TEST_CASE(test_the_queue_moves_while_partly_sent),
        WASMOS_TEST_CASE(test_render_writes_the_value_and_answers_its_length),
        WASMOS_TEST_CASE(test_a_render_reaches_only_the_buffer_sysfs_lent),
        WASMOS_TEST_CASE(test_a_new_sysfs_drops_the_queue_and_replays),
        WASMOS_TEST_CASE(test_a_removed_sysfs_releases_and_adds_are_dropped),
        WASMOS_TEST_CASE(test_no_provider_waits_for_the_add),
        WASMOS_TEST_CASE(test_malformed_adds_are_refused),
        WASMOS_TEST_CASE(test_a_stream_request_reaches_the_owner_and_is_answered_later),
        WASMOS_TEST_CASE(test_stream_requests_are_checked_before_the_owner_sees_them),
        WASMOS_TEST_CASE(test_the_pms_end_fails_a_pending_subscription),
        WASMOS_TEST_CASE(test_the_pms_end_fails_a_pending_lookup),
        WASMOS_TEST_CASE(test_sysfs_ending_fails_the_request_in_flight),
    };
    const int groups = (int)(sizeof(cases) / sizeof(cases[0]));
    (void)wasmos_test_run_all(cases, groups);
    printf("test_libsys_sysfs_owner: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
