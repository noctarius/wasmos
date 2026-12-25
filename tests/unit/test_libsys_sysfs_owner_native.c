/* test_libsys_sysfs_owner_native.c - host tests for the native libsys sysfs
 * owner helper (src/libsys/native/sysfs_owner_native.c, contract in
 * wasmos/libsys_native.h, "sysfs owners"; protocol in
 * docs/architecture/40-sysfs.md). The cases mirror
 * tests/unit/test_libsys_sysfs_owner.c, the WASM helper's suite, wherever the
 * contract carries over (streams do not: the native helper serves LEAF renders
 * only), and add what is the native helper's own: the render buffer reached
 * through a borrowed mapping that is always unmapped, and packed refusal codes.
 *
 * Only the wasmos_driver_api_t table is stubbed; the event loop and the helper
 * are the real sources. The process manager and sysfs are a scripted inbox the
 * case fills with the answers, events and render requests it wants delivered;
 * every outgoing send is recorded; the owner's transfer buffers are byte arrays
 * with their READ grants recorded, and the one render buffer "sysfs" lends the
 * owner is a byte array the stub maps and unmaps.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"

#include "wasmos/libsys_native.h"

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

#define LOOP_EP 40u
#define PROC_EP 2u
#define SYSFS_EP 50u
#define SYSFS2_EP 51u
#define OTHER_EP 60u
#define KERNEL_EP 0xFFFFFFFFu

#define INBOX_MAX 32
static nd_ipc_message_t g_inbox[INBOX_MAX];
static int g_inbox_head, g_inbox_count;

#define SENT_MAX 64
static nd_ipc_message_t g_sent[SENT_MAX];
static int g_sent_count;
/* What api->ipc_send returns: 0, or a status the case makes it fail with. */
static int g_send_status;

/* The owner's transfer buffers: id = slot + 10, at most BUF_BYTES each (the
 * helper's own bound, WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX). Each records the
 * size it was acquired with, whether it is held, and to whom and with which
 * rights it was lent. */
#define BUF_MAX 8
#define BUF_BYTES WASMOS_SYS_NATIVE_SYSFS_BUFFER_MAX
static uint8_t g_buf[BUF_MAX][BUF_BYTES];
static uint32_t g_buf_size[BUF_MAX];
static int g_buf_live[BUF_MAX];
static uint32_t g_buf_lent_to[BUF_MAX];
static uint32_t g_buf_lent_flags[BUF_MAX];
/* Acquires left before api->xfer_buffer_acquire fails; < 0 for no limit. */
static int g_acquires_left;

/* The render buffer sysfs owns and lends the owner: id RENDER_BID, the
 * owner's borrow RENDER_BORROW, lent by g_render_lender with g_render_rights,
 * g_render_size bytes. */
#define RENDER_BID 90u
#define RENDER_BORROW 91u
static uint8_t g_render[512];
static uint32_t g_render_size;
static uint32_t g_render_lender;
static uint32_t g_render_rights;
static int g_render_mapped;
static int g_render_maps;
/* Answers to sysfs sent while a render buffer was still mapped: the contract
 * unmaps before it answers. */
static int g_answers_while_mapped;

static int fake_ipc_send(uint32_t ctx, uint32_t endpoint, const nd_ipc_message_t* m) {
    (void)ctx;
    if (g_render_mapped && (m->type == SYSFS_IPC_RESP || m->type == SYSFS_IPC_ERROR)) {
        g_answers_while_mapped++;
    }
    if (g_sent_count < SENT_MAX) {
        g_sent[g_sent_count] = *m;
        g_sent[g_sent_count].destination = endpoint;
    }
    g_sent_count++;
    return g_send_status;
}

static int fake_ipc_recv(uint32_t ctx, uint32_t endpoint, nd_ipc_message_t* out) {
    (void)ctx;
    (void)endpoint;
    if (g_inbox_count == 0) {
        return 1;
    }
    *out = g_inbox[g_inbox_head];
    g_inbox_head = (g_inbox_head + 1) % INBOX_MAX;
    g_inbox_count--;
    return 0;
}

static uint32_t fake_current_pid(void) {
    return 9u;
}

static int slot_of(uint32_t id) {
    int i = (int)id - 10;
    return (i >= 0 && i < BUF_MAX && g_buf_live[i]) ? i : -1;
}

static void* fake_acquire(uint32_t kind, uint32_t size, uint32_t* out_id) {
    if (kind != ND_BUFFER_KIND_XFER || size == 0u || size > BUF_BYTES || g_acquires_left == 0) {
        return NULL;
    }
    for (int i = 0; i < BUF_MAX; ++i) {
        if (!g_buf_live[i]) {
            if (g_acquires_left > 0) {
                g_acquires_left--;
            }
            g_buf_live[i] = 1;
            g_buf_size[i] = size;
            g_buf_lent_to[i] = KERNEL_EP;
            g_buf_lent_flags[i] = 0;
            memset(g_buf[i], 0xA5, size); /* the helper must not rely on zeroed pages */
            *out_id = (uint32_t)i + 10u;
            return g_buf[i];
        }
    }
    return NULL;
}

static int fake_release(uint32_t id) {
    int i = slot_of(id);
    if (i < 0) {
        return -1;
    }
    g_buf_live[i] = 0;
    return 0;
}

static int fake_borrow(uint32_t grantee, uint32_t id, uint32_t flags) {
    int i = slot_of(id);
    if (i < 0) {
        return -1;
    }
    g_buf_lent_to[i] = grantee;
    g_buf_lent_flags[i] = flags;
    return 200 + i;
}

static int fake_lent_borrow(uint32_t id, uint32_t lender, uint32_t flags) {
    if (id != RENDER_BID || lender != g_render_lender || (flags & ~g_render_rights) != 0u) {
        return WASMOS_ERR_XFER_BUFFER_NOT_LENDER;
    }
    return (int)RENDER_BORROW;
}

static void* fake_map_borrowed(uint32_t kind, uint32_t id, uint32_t borrow) {
    if (kind != ND_BUFFER_KIND_XFER || id != RENDER_BID || borrow != RENDER_BORROW ||
        g_render_mapped) {
        return NULL;
    }
    g_render_mapped = 1;
    g_render_maps++;
    return g_render;
}

static int fake_unmap_borrowed(uint32_t borrow) {
    if (borrow != RENDER_BORROW || !g_render_mapped) {
        return -1;
    }
    g_render_mapped = 0;
    return 0;
}

static uint32_t fake_borrowed_size(uint32_t borrow) {
    return borrow == RENDER_BORROW && g_render_mapped ? g_render_size : 0u;
}

static void push(uint32_t source, uint32_t type, uint32_t request_id, uint32_t a0, uint32_t a1,
                 uint32_t a2, uint32_t a3) {
    if (g_inbox_count >= INBOX_MAX) {
        return;
    }
    int idx = (g_inbox_head + g_inbox_count) % INBOX_MAX;
    g_inbox[idx] = (nd_ipc_message_t){.type = type,
                                      .source = source,
                                      .destination = LOOP_EP,
                                      .request_id = request_id,
                                      .arg0 = a0,
                                      .arg1 = a1,
                                      .arg2 = a2,
                                      .arg3 = a3};
    g_inbox_count++;
}

/* The kernel's report of `dead`'s end (WASMOS_IPC_HANGUP, arg0 = the endpoint). */
static void push_hangup(uint32_t dead) {
    push(KERNEL_EP, WASMOS_IPC_HANGUP, 0, dead, 0, 0, 0);
}

/* ------------------------------------------------------------- fixture */

static wasmos_driver_api_t g_api;
static wasmos_sys_native_event_loop_t g_loop;
static wasmos_sys_native_sysfs_owner_t g_owner;

/* What the owner adds on each replay: `g_tree` entries named n0, n1, ...
 * under a directory "test", token = index + 1 (the directory is token 1). */
static int g_tree;
static int g_replays;
static int g_refusals;
static int32_t g_refused_status;
static int32_t g_refused_index;

static void on_replay(void* user, wasmos_sys_native_sysfs_owner_t* owner) {
    (void)user;
    g_replays++;
    (void)wasmos_sys_native_sysfs_owner_add(owner, 0, 1, SYSFS_NODE_DIR, "test", 0);
    for (int i = 1; i < g_tree; ++i) {
        char name[16];
        (void)snprintf(name, sizeof(name), "n%d", i);
        (void)wasmos_sys_native_sysfs_owner_add(
            owner, 1, (uint64_t)i + 1u, SYSFS_NODE_LEAF, name, 0);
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
    if (token == 0x1234000000000003ull) {
        /* An owner that claims more than it was given room for. */
        return (int32_t)cap + 1;
    }
    return WASMOS_ERR_SYSFS_NODE_GONE;
}

/* A handler of the service's own, for filling the loop's handler table. */
static void on_other(void* user, const nd_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

static void on_refused(void* user, int32_t status, int32_t index) {
    (void)user;
    g_refusals++;
    g_refused_status = status;
    g_refused_index = index;
}

static void fresh(void) {
    g_inbox_head = g_inbox_count = 0;
    g_sent_count = 0;
    g_send_status = 0;
    memset(g_buf_live, 0, sizeof(g_buf_live));
    g_acquires_left = -1;
    g_render_size = sizeof(g_render);
    g_render_lender = SYSFS_EP;
    g_render_rights = ND_BUFFER_BORROW_READ | ND_BUFFER_BORROW_WRITE;
    g_render_mapped = 0;
    g_answers_while_mapped = 0;
    g_render_maps = 0;
    memset(g_render, 0, sizeof(g_render));
    g_tree = 3;
    g_replays = 0;
    g_refusals = 0;
    g_refused_status = 0;
    g_refused_index = -1;
    g_api = (wasmos_driver_api_t){0};
    g_api.ipc_send = fake_ipc_send;
    g_api.ipc_recv = fake_ipc_recv;
    g_api.sched_current_pid = fake_current_pid;
    g_api.xfer_buffer_acquire = fake_acquire;
    g_api.xfer_buffer_release = fake_release;
    g_api.xfer_buffer_borrow = fake_borrow;
    g_api.xfer_buffer_lent_borrow = fake_lent_borrow;
    g_api.xfer_buffer_map_borrowed = fake_map_borrowed;
    g_api.xfer_buffer_unmap_borrowed = fake_unmap_borrowed;
    g_api.xfer_buffer_borrowed_size = fake_borrowed_size;
    wasmos_sys_native_event_loop_init(&g_loop, &g_api, LOOP_EP, 100u);
}

static int live_buffers(void) {
    int n = 0;
    for (int i = 0; i < BUF_MAX; ++i) {
        n += g_buf_live[i];
    }
    return n;
}

/* Index of the n-th sent message of `type` (0-based), or -1. */
static int sent_of(uint32_t type, int nth) {
    for (int i = 0; i < g_sent_count && i < SENT_MAX; ++i) {
        if (g_sent[i].type == type && nth-- == 0) {
            return i;
        }
    }
    return -1;
}

static int count_of(uint32_t type) {
    int n = 0;
    for (int i = 0; i < g_sent_count && i < SENT_MAX; ++i) {
        n += g_sent[i].type == type;
    }
    return n;
}

static void poll_all(void) {
    while (g_inbox_count > 0) {
        (void)wasmos_sys_native_event_loop_poll(&g_loop, 16u);
    }
}

static int32_t init_owner(void) {
    return wasmos_sys_native_sysfs_owner_init(
        &g_owner, &g_loop, PROC_EP, on_render, on_replay, on_refused, 0);
}

/* Init, answer the subscription, and answer the lookup with sysfs at
 * `endpoint` (KERNEL_EP: no provider). */
static void start(uint32_t endpoint) {
    CHECK(init_owner() == 0, "init");
    int s = sent_of(SVC_IPC_SUBSCRIBE_CLASS_REQ, 0);
    CHECK(s >= 0 && g_sent[s].destination == PROC_EP && g_sent[s].arg0 == LOOP_EP,
          "subscribe sent to the process manager, events to the owner's endpoint");
    if (s < 0) {
        return;
    }
    int cs = slot_of(g_sent[s].arg1);
    CHECK(cs >= 0 && strcmp((const char*)g_buf[cs], "sysfs") == 0,
          "the subscription names the class");
    push(PROC_EP, SVC_IPC_SUBSCRIBE_CLASS_RESP, g_sent[s].request_id, 0, 0, 0, 0);
    poll_all();
    int l = sent_of(SVC_IPC_LOOKUP_CLASS_REQ, 0);
    CHECK(l >= 0, "lookup sent after the subscription is answered");
    if (l < 0) {
        return;
    }
    int bslot = slot_of(g_sent[l].arg0);
    CHECK(bslot >= 0 && g_sent[l].arg1 == 1u, "the lookup asks for one entry");
    if (endpoint != KERNEL_EP && bslot >= 0) {
        svc_class_entry_t e = {7u, endpoint, 9u};
        memcpy(g_buf[bslot], &e, sizeof(e));
    }
    push(PROC_EP,
         SVC_IPC_LOOKUP_CLASS_RESP,
         g_sent[l].request_id,
         endpoint != KERNEL_EP ? 1u : 0u,
         0,
         0,
         0);
    poll_all();
}

/* The entries of the REGISTER descriptor the n-th REGISTER lent: its count,
 * and the token and name of entry `idx`. Returns the count, or -1. */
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
    if (head.version != WASMOS_SYSFS_REGISTER_VERSION) {
        return -1;
    }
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
static void answer_last(uint32_t type, int32_t code, uint32_t a1) {
    for (int i = g_sent_count - 1; i >= 0; --i) {
        if (g_sent[i].type == SYSFS_REGISTER_REQ || g_sent[i].type == SYSFS_UNREGISTER_REQ) {
            push(g_sent[i].destination, type, g_sent[i].request_id, (uint32_t)code, a1, 0, 0);
            poll_all();
            return;
        }
    }
}

/* Lend the owner a render request for `token`, as sysfs does: the record at
 * offset 0 of the render buffer, arg0 = the buffer, arg2 = its size. */
static void push_render(uint32_t source, uint32_t type, uint32_t request_id, uint64_t token,
                        uint32_t out_offset, uint32_t out_cap) {
    wasmos_sysfs_request_t req;
    memset(&req, 0, sizeof(req));
    req.version = WASMOS_SYSFS_REQUEST_VERSION;
    req.token = token;
    req.out_offset = out_offset;
    req.out_cap = out_cap;
    memcpy(g_render, &req, sizeof(req));
    push(source, type, request_id, RENDER_BID, 0, g_render_size, 0);
}

/* ------------------------------------------------------------- cases */

static void test_found_sysfs_gets_the_whole_tree_as_one_register(void) {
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
        return;
    }
    CHECK(g_buf_lent_to[i] == SYSFS_EP && g_buf_lent_flags[i] == ND_BUFFER_BORROW_READ,
          "the descriptor is lent READ, and only READ, to sysfs");
    CHECK(g_sent[r].arg1 == 0u && g_sent[r].arg2 == g_buf_size[i],
          "offset 0, size the descriptor's");
    answer_last(SYSFS_IPC_RESP, 0, 3);
    CHECK(live_buffers() == 0, "the descriptor is released on the answer");
}

static void test_requests_go_one_at_a_time_in_order(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 1, "the replay's REGISTER is in flight");
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0);
    wasmos_sys_native_sysfs_owner_flush(&g_owner);
    (void)wasmos_sys_native_sysfs_owner_unregister(&g_owner, 0x1122334455667788ull);
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 11, SYSFS_NODE_LEAF, "b", 0);
    wasmos_sys_native_sysfs_owner_flush(&g_owner);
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
    CHECK(u >= 0 && g_sent[u].arg0 == 0x55667788u && g_sent[u].arg1 == 0x11223344u &&
              g_sent[u].destination == SYSFS_EP,
          "then the unregister, the token split low/high");
    CHECK(count_of(SYSFS_REGISTER_REQ) == 2, "the add after it waits");

    answer_last(SYSFS_IPC_RESP, 0, 0);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 3 &&
              register_entry(2, 0, &token, name, sizeof(name)) == 1 && token == 11u,
          "and last the add made after the unregister");
    answer_last(SYSFS_IPC_RESP, 0, 1);
    CHECK(live_buffers() == 0, "every buffer released once the queue is empty");
}

static void test_a_refusal_is_reported_and_the_queue_moves_on(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0);
    wasmos_sys_native_sysfs_owner_flush(&g_owner);
    answer_last(SYSFS_IPC_ERROR, WASMOS_ERR_SYSFS_NAME_TAKEN, 0);
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_ERR_SYSFS_NAME_TAKEN &&
              g_refused_index == 0,
          "on_refused gets the code and the entry index");
    CHECK(count_of(SYSFS_REGISTER_REQ) == 2, "the next request is still sent");
}

static void test_a_queue_larger_than_its_first_buffer_grows(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    /* One subtree -- a directory and 100 children, ~40 bytes each -- outgrows
     * the 1 KiB first queue while the replay is in flight. */
    CHECK(wasmos_sys_native_sysfs_owner_add(&g_owner, 0, 2, SYSFS_NODE_DIR, "big", 0) == 0, "dir");
    for (int i = 0; i < 100; ++i) {
        char name[16];
        (void)snprintf(name, sizeof(name), "entry%03d", i);
        CHECK(wasmos_sys_native_sysfs_owner_add(
                  &g_owner, 2, (uint64_t)i + 100u, SYSFS_NODE_LEAF, name, 0) == 0,
              "add while the replay is in flight");
    }
    answer_last(SYSFS_IPC_RESP, 0, 1);
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(1, 100, &token, name, sizeof(name)) == 101 && token == 199u &&
              strcmp(name, "entry099") == 0,
          "the subtree goes out as one REGISTER, none lost in the move");
}

static void test_each_subtree_is_its_own_request(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    /* Two records under the directory the replay registered, each with an
     * attribute: a refusal of the first must not take the second with it. */
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_DIR, "r1", 0);
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 10, 11, SYSFS_NODE_LEAF, "a", 0);
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 20, SYSFS_NODE_DIR, "r2", 0);
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 20, 21, SYSFS_NODE_LINK, "l", "/sys/x");
    wasmos_sys_native_sysfs_owner_flush(&g_owner);
    answer_last(SYSFS_IPC_RESP, 0, 1);
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(1, 1, &token, name, sizeof(name)) == 2 && token == 11u,
          "the first record and its attribute");
    answer_last(SYSFS_IPC_ERROR, WASMOS_ERR_SYSFS_NAME_TAKEN, 0);
    CHECK(g_refusals == 1, "its refusal is reported");
    CHECK(register_entry(2, 0, &token, name, sizeof(name)) == 2 && token == 20u,
          "the second record still goes, in a request of its own");
    CHECK(register_entry(2, 1, &token, name, sizeof(name)) == 2 && token == 21u &&
              strcmp(name, "l") == 0,
          "with its link");
}

static void test_an_entitlement_timeout_replays(void) {
    fresh();
    start(SYSFS_EP);
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "late", 0);
    answer_last(SYSFS_IPC_ERROR, WASMOS_TIMEOUT, 0);
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_TIMEOUT, "reported");
    CHECK(g_replays == 2, "and the tree is stated again");
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(1, 0, &token, name, sizeof(name)) == 3 && token == 1u,
          "starting from the directory, the queued add dropped with the rest");
    answer_last(SYSFS_IPC_RESP, 0, 3);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 2 && live_buffers() == 0, "and nothing else is left");
}

static void test_the_queue_moves_while_partly_sent(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "x", 0);
    (void)wasmos_sys_native_sysfs_owner_unregister(&g_owner, 77);
    answer_last(SYSFS_IPC_RESP, 0, 1);
    /* "x" is in flight; the unregister waits at a non-zero head. Growing the
     * queue now moves it to the front of a larger buffer. */
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 0, 2, SYSFS_NODE_DIR, "big", 0);
    for (int i = 0; i < 60; ++i) {
        char name[16];
        (void)snprintf(name, sizeof(name), "entry%03d", i);
        (void)wasmos_sys_native_sysfs_owner_add(
            &g_owner, 2, (uint64_t)i + 100u, SYSFS_NODE_LEAF, name, 0);
    }
    answer_last(SYSFS_IPC_RESP, 0, 1);
    int u = sent_of(SYSFS_UNREGISTER_REQ, 0);
    CHECK(u >= 0 && g_sent[u].arg0 == 77u && g_sent[u].arg1 == 0u,
          "the unregister survives the move, next in line");
    answer_last(SYSFS_IPC_RESP, 0, 0);
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(2, 60, &token, name, sizeof(name)) == 61 && token == 159u,
          "then the subtree added after it");
}

static void test_render_writes_the_value_and_answers_its_length(void) {
    fresh();
    start(SYSFS_EP);
    int before = g_sent_count;
    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 77, 0x1234000000000002ull, 64, 128);
    poll_all();
    CHECK(g_sent_count == before + 1, "one answer");
    CHECK(g_sent[before].type == SYSFS_IPC_RESP && g_sent[before].request_id == 77u &&
              g_sent[before].destination == SYSFS_EP && g_sent[before].source == LOOP_EP &&
              g_sent[before].arg0 == 0u && g_sent[before].arg1 == 6u,
          "RESP with the value's length, to sysfs, under its request id");
    CHECK(memcmp(&g_render[64], "value\n", 6) == 0, "the value is in the answer region");
    CHECK(g_render_maps == 1 && !g_render_mapped, "the buffer was mapped and is unmapped");
    CHECK(g_answers_while_mapped == 0, "before the answer was sent");

    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 78, 99u, 64, 128);
    poll_all();
    CHECK(g_sent[before + 1].type == SYSFS_IPC_ERROR &&
              g_sent[before + 1].arg0 == (uint32_t)WASMOS_ERR_SYSFS_NODE_GONE &&
              g_sent[before + 1].arg1 == 0u,
          "an unknown token answers NODE_GONE");
    CHECK(!g_render_mapped, "and the buffer is unmapped");

    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 79, 0x1234000000000002ull, 64, 3);
    poll_all();
    CHECK(g_sent[before + 2].type == SYSFS_IPC_ERROR, "a value larger than the region is refused");

    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 80, 0x1234000000000003ull, 64, 128);
    poll_all();
    CHECK(g_sent[before + 3].type == SYSFS_IPC_ERROR &&
              g_sent[before + 3].arg0 == (uint32_t)WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a length past the room on_render was given is refused");

    int maps = g_render_maps;
    push_render(SYSFS_EP, SYSFS_LIST_REQ, 81, 1u, 64, 128);
    push_render(SYSFS_EP, SYSFS_LOOKUP_REQ, 82, 1u, 64, 128);
    poll_all();
    CHECK(g_sent[before + 4].type == SYSFS_IPC_ERROR &&
              g_sent[before + 4].arg0 == (uint32_t)WASMOS_ERR_SYSFS_BAD_REQUEST &&
              g_sent[before + 4].request_id == 81u,
          "LIST is refused");
    CHECK(g_sent[before + 5].type == SYSFS_IPC_ERROR &&
              g_sent[before + 5].arg0 == (uint32_t)WASMOS_ERR_SYSFS_BAD_REQUEST &&
              g_sent[before + 5].request_id == 82u,
          "LOOKUP is refused");
    CHECK(g_render_maps == maps, "without mapping the buffer");

    push_render(OTHER_EP, SYSFS_RENDER_REQ, 83, 0x1234000000000002ull, 64, 128);
    poll_all();
    CHECK(g_sent_count == before + 6, "a render from anyone but the sysfs in use is ignored");
    CHECK(!g_render_mapped, "nothing is left mapped");
}

static void test_render_stays_inside_what_sysfs_lent(void) {
    fresh();
    start(SYSFS_EP);
    int before = g_sent_count;

    /* An answer region past the end of the buffer: nothing is written. */
    g_render_size = 128;
    memset(&g_render[64], 0, 64);
    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 70, 0x1234000000000002ull, 200, 128);
    poll_all();
    CHECK(g_sent[before].type == SYSFS_IPC_ERROR &&
              g_sent[before].arg0 == (uint32_t)WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a region outside the buffer is refused");

    /* A region claimed larger than the buffer is cut to it. */
    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 71, 0x1234000000000002ull, 124, 128);
    poll_all();
    CHECK(g_sent[before + 1].type == SYSFS_IPC_ERROR,
          "a value that fits the claim but not the buffer is refused");
    CHECK(g_render[124] == 0u && g_render[127] == 0u, "and nothing is written at its end");

    /* A buffer sysfs lent without WRITE is not the render buffer sysfs lends. */
    g_render_size = sizeof(g_render);
    g_render_rights = ND_BUFFER_BORROW_READ;
    int maps = g_render_maps;
    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 72, 0x1234000000000002ull, 64, 128);
    poll_all();
    CHECK(g_sent[before + 2].type == SYSFS_IPC_ERROR &&
              g_sent[before + 2].arg0 == (uint32_t)WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a buffer lent without WRITE is refused as a bad request, as the WASM helper does");
    CHECK(g_render_maps == maps, "and never mapped");

    /* A buffer another endpoint lent is not the requesting sysfs's. */
    g_render_rights = ND_BUFFER_BORROW_READ | ND_BUFFER_BORROW_WRITE;
    g_render_lender = SYSFS_EP + 1u;
    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 74, 0x1234000000000002ull, 64, 128);
    poll_all();
    CHECK(g_sent[before + 3].type == SYSFS_IPC_ERROR &&
              g_sent[before + 3].arg0 == (uint32_t)WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a buffer lent by another endpoint is refused");
    CHECK(g_render_maps == maps, "and never mapped");
    g_render_lender = SYSFS_EP;

    /* A request record of another version is refused, the buffer unmapped. */
    g_render_rights = ND_BUFFER_BORROW_READ | ND_BUFFER_BORROW_WRITE;
    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 75, 0x1234000000000002ull, 64, 128);
    ((wasmos_sysfs_request_t*)(void*)g_render)->version = WASMOS_SYSFS_REQUEST_VERSION + 1u;
    poll_all();
    CHECK(g_sent[before + 4].type == SYSFS_IPC_ERROR &&
              g_sent[before + 4].arg0 == (uint32_t)WASMOS_ERR_SYSFS_BAD_REQUEST,
          "a record of another version is refused");
    CHECK(!g_render_mapped, "the buffer is unmapped on every path");
    CHECK(g_answers_while_mapped == 0, "and before every answer");
}

static void test_a_new_sysfs_drops_the_queue_and_replays(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0);
    wasmos_sys_native_sysfs_owner_flush(&g_owner);
    int r0 = sent_of(SYSFS_REGISTER_REQ, 0);
    uint32_t old_request = r0 >= 0 ? g_sent[r0].request_id : 0u;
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
}

static void test_a_removed_sysfs_releases_and_adds_are_dropped(void) {
    fresh();
    start(SYSFS_EP);
    push(PROC_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_REMOVE, 7, SYSFS_EP, 9);
    poll_all();
    CHECK(live_buffers() == 0, "what was lent to it is released");
    int before = g_sent_count;
    CHECK(wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0) == 0,
          "an add with no sysfs succeeds");
    wasmos_sys_native_sysfs_owner_flush(&g_owner);
    CHECK(g_sent_count == before && live_buffers() == 0, "and is dropped");

    push_render(SYSFS_EP, SYSFS_RENDER_REQ, 5, 0x1234000000000002ull, 64, 128);
    poll_all();
    CHECK(g_sent_count == before, "a render from the removed sysfs is ignored");

    push(OTHER_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_ADD, 7, SYSFS2_EP, 9);
    poll_all();
    CHECK(g_replays == 1, "a class event not from the process manager is ignored");
}

static void test_no_provider_waits_for_the_add(void) {
    fresh();
    start(KERNEL_EP);
    CHECK(g_replays == 0 && count_of(SYSFS_REGISTER_REQ) == 0, "no sysfs, no registration");
    CHECK(live_buffers() == 0, "the class-name buffers are released");
    push(PROC_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_ADD, 7, SYSFS_EP, 9);
    poll_all();
    CHECK(g_replays == 1 && count_of(SYSFS_REGISTER_REQ) == 1, "the ADD brings the replay");
}

/* The process manager ends with the class subscription outstanding: its
 * answer cannot come, so the staged class name is released and the failure is
 * reported with WASMOS_PEER_GONE (the WASM helper's #798 case). */
static void test_the_pms_end_fails_a_pending_subscription(void) {
    fresh();
    CHECK(init_owner() == 0, "init");
    CHECK(live_buffers() == 1, "the subscription's class name is staged");
    push_hangup(PROC_EP);
    poll_all();
    CHECK(live_buffers() == 0, "the class name is released");
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_PEER_GONE && g_refused_index == 0,
          "the failure is reported as WASMOS_PEER_GONE");
}

/* The same while the class lookup is outstanding. */
static void test_the_pms_end_fails_a_pending_lookup(void) {
    fresh();
    CHECK(init_owner() == 0, "init");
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
}

/* sysfs ends with a REGISTER outstanding: the descriptor lent to it and the
 * queue are released, the request is reported refused with WASMOS_PEER_GONE,
 * and adds are dropped until a sysfs appears again, which is replayed. */
static void test_sysfs_ending_fails_the_request_in_flight(void) {
    fresh();
    start(SYSFS_EP);
    CHECK(count_of(SYSFS_REGISTER_REQ) == 1, "the replay's REGISTER is in flight");
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0);
    push_hangup(SYSFS_EP);
    poll_all();
    CHECK(live_buffers() == 0, "the descriptor and the queue are released");
    CHECK(g_refusals == 1 && g_refused_status == WASMOS_PEER_GONE,
          "the request is reported refused with WASMOS_PEER_GONE");
    int before = g_sent_count;
    (void)wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 11, SYSFS_NODE_LEAF, "b", 0);
    wasmos_sys_native_sysfs_owner_flush(&g_owner);
    CHECK(g_sent_count == before, "nothing is sent to the ended sysfs");
    push(PROC_EP, SVC_IPC_CLASS_EVENT, 0, SVC_CLASS_EVENT_ADD, 8, SYSFS2_EP, 10);
    poll_all();
    CHECK(g_replays == 2 && count_of(SYSFS_REGISTER_REQ) == 2, "a new sysfs is replayed");
}

static void test_malformed_adds_are_refused_with_a_packed_code(void) {
    fresh();
    start(SYSFS_EP);
    CHECK(wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 0, SYSFS_NODE_LEAF, "a", 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "token 0");
    CHECK(wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 5, SYSFS_NODE_LEAF, "", 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "empty name");
    CHECK(wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 5, SYSFS_NODE_LINK, "l", 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a link without a target");
    CHECK(wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 5, SYSFS_NODE_LEAF, "x", "/t") ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a target on a leaf");
    CHECK(wasmos_sys_native_sysfs_owner_add(0, 1, 5, SYSFS_NODE_LEAF, "x", 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL owner");
    CHECK(wasmos_sys_native_sysfs_owner_unregister(&g_owner, 0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "unregister of token 0");
}

static void test_init_refusals_are_packed_codes(void) {
    fresh();
    CHECK(wasmos_sys_native_sysfs_owner_init(
              0, &g_loop, PROC_EP, on_render, on_replay, on_refused, 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL owner");
    CHECK(wasmos_sys_native_sysfs_owner_init(
              &g_owner, &g_loop, PROC_EP, 0, on_replay, on_refused, 0) ==
              WASMOS_ERR_LIBSYS_BAD_ARGS,
          "a NULL render function");
    CHECK(wasmos_sys_native_sysfs_owner_init(&g_owner,
                                             &g_loop,
                                             WASMOS_SYS_NATIVE_ENDPOINT_NONE,
                                             on_render,
                                             on_replay,
                                             on_refused,
                                             0) == WASMOS_ERR_LIBSYS_BAD_ARGS,
          "no process-manager endpoint");
    g_api.xfer_buffer_borrow = 0;
    CHECK(init_owner() == WASMOS_ERR_LIBSYS_BAD_ARGS, "an api table without borrow");
    CHECK(g_sent_count == 0, "nothing is sent for a refused init");

    /* Every entry a render calls is required too: without one, every render
     * would be refused and nothing would say why. */
    fresh();
    g_api.xfer_buffer_map_borrowed = 0;
    CHECK(init_owner() == WASMOS_ERR_LIBSYS_BAD_ARGS, "an api table without map_borrowed");
    fresh();
    g_api.xfer_buffer_lent_borrow = 0;
    CHECK(init_owner() == WASMOS_ERR_LIBSYS_BAD_ARGS, "an api table without lent_borrow");
    CHECK(g_sent_count == 0, "nothing is sent for either");

    fresh();
    g_acquires_left = 0;
    CHECK(init_owner() == WASMOS_NOMEM, "no buffer for the class name");
    CHECK(g_sent_count == 0, "and no subscription");

    fresh();
    g_send_status = WASMOS_FULL;
    CHECK(init_owner() == WASMOS_FULL, "a subscription not sent reports the send's status");
    CHECK(live_buffers() == 0, "and releases the class name");

    fresh();
    for (uint32_t t = 0; t < WASMOS_SYS_NATIVE_HANDLER_MAX; ++t) {
        (void)wasmos_sys_native_event_register(&g_loop, 0x7000u + t, on_other, 0);
    }
    CHECK(init_owner() == WASMOS_ERR_LIBSYS_HANDLER_TABLE_FULL, "a full handler table");
}

static void test_a_queue_that_cannot_grow_says_so(void) {
    fresh();
    g_tree = 1;
    start(SYSFS_EP);
    /* The replay's descriptor is in flight; the queue was dropped once it was
     * sent, so the next add needs a buffer of its own. */
    g_acquires_left = 0;
    CHECK(wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 10, SYSFS_NODE_LEAF, "a", 0) ==
              WASMOS_NOMEM,
          "an add with no queue buffer to be had is refused with WASMOS_NOMEM");
    g_acquires_left = -1;
    CHECK(wasmos_sys_native_sysfs_owner_add(&g_owner, 1, 11, SYSFS_NODE_LEAF, "b", 0) == 0,
          "the next add succeeds once a buffer can be had");
    answer_last(SYSFS_IPC_RESP, 0, 1);
    uint64_t token = 0;
    char name[16];
    CHECK(register_entry(1, 0, &token, name, sizeof(name)) == 1 && token == 11u,
          "and only that add is sent");
}

int main(void) {
    static const wasmos_test_void_case_t cases[] = {
        WASMOS_TEST_CASE(test_found_sysfs_gets_the_whole_tree_as_one_register),
        WASMOS_TEST_CASE(test_requests_go_one_at_a_time_in_order),
        WASMOS_TEST_CASE(test_a_refusal_is_reported_and_the_queue_moves_on),
        WASMOS_TEST_CASE(test_a_queue_larger_than_its_first_buffer_grows),
        WASMOS_TEST_CASE(test_each_subtree_is_its_own_request),
        WASMOS_TEST_CASE(test_an_entitlement_timeout_replays),
        WASMOS_TEST_CASE(test_the_queue_moves_while_partly_sent),
        WASMOS_TEST_CASE(test_render_writes_the_value_and_answers_its_length),
        WASMOS_TEST_CASE(test_render_stays_inside_what_sysfs_lent),
        WASMOS_TEST_CASE(test_a_new_sysfs_drops_the_queue_and_replays),
        WASMOS_TEST_CASE(test_a_removed_sysfs_releases_and_adds_are_dropped),
        WASMOS_TEST_CASE(test_no_provider_waits_for_the_add),
        WASMOS_TEST_CASE(test_the_pms_end_fails_a_pending_subscription),
        WASMOS_TEST_CASE(test_the_pms_end_fails_a_pending_lookup),
        WASMOS_TEST_CASE(test_sysfs_ending_fails_the_request_in_flight),
        WASMOS_TEST_CASE(test_malformed_adds_are_refused_with_a_packed_code),
        WASMOS_TEST_CASE(test_init_refusals_are_packed_codes),
        WASMOS_TEST_CASE(test_a_queue_that_cannot_grow_says_so),
    };
    const int count = (int)(sizeof(cases) / sizeof(cases[0]));
    uint64_t seed = wasmos_test_run_all_void(cases, count);
    printf("test_libsys_sysfs_owner_native: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures) {
        wasmos_test_report_seed(seed);
    }
    return g_failures == 0 ? 0 : 1;
}
