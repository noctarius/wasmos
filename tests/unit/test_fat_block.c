/* Host unit test for fs-fat's block layer (src/drivers/fs/fat/fat_block.c):
 * how it finds its block server, what it sends it, and what it does when that
 * server ends.
 *
 * The IPC hostcalls the layer reaches the server through are defined here --
 * WASMOS_WASM_IMPORT expands to nothing off wasm, so these definitions link. A
 * send is recorded rather than answered; a case answers it, or ends the server,
 * by queueing what the kernel and the registry would deliver on the layer's
 * endpoints.
 */
#include <stdio.h>
#include <string.h>

#include "fat_block.h"
#include "wasmos/api.h"
#include "wasmos/libsys.h"
#include "wasmos_driver_abi.h"
#include "wasmos_status.h"
#include "stubs_ipc_message.h"

static int g_failures;
static int g_checks;

static void expect(int cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("[fail] %s\n", what);
    }
}

/* --- the stubbed kernel ---------------------------------------------------- */

#define REPLY_EP 20
#define FOLLOW_EP 21
#define PROC_EP 5
#define SERVER_EP 30
#define SUCCESSOR_EP 31
#define TARGET 0x1234u
#define QUEUE_MAX 8

typedef struct {
    int32_t endpoint;
    wasmos_ipc_message_t msg;
} queued_t;

static queued_t g_queue[QUEUE_MAX];
static int g_queued;
static wasmos_ipc_message_t g_last;

/* Every send, in order. */
static wasmos_ipc_message_t g_sent[QUEUE_MAX];
static int g_sent_count;

/* The endpoint a live server owns; -1 when its owner has ended. */
static int32_t g_live_server = SERVER_EP;
/* Grants, in order: the grantee endpoint and the buffer lent. */
static int32_t g_grants[QUEUE_MAX];
static int32_t g_grant_buffers[QUEUE_MAX];
static int g_grant_count;

/* Transfer buffers: ids FIRST_BUFFER.. in acquisition order. */
#define FIRST_BUFFER 7
#define BUFFER_MAX 16
static int g_buffer_live[BUFFER_MAX];
static int g_buffer_count;

static int buffer_live(int32_t id) {
    return id >= FIRST_BUFFER && id < FIRST_BUFFER + g_buffer_count &&
           g_buffer_live[id - FIRST_BUFFER];
}

static int live_buffers(void) {
    int n = 0;
    for (int i = 0; i < g_buffer_count; ++i) {
        n += g_buffer_live[i];
    }
    return n;
}

/* 1 when `buffer` was lent to `endpoint` by the most recent grant of it. */
static int lent_to(int32_t buffer, int32_t endpoint) {
    for (int i = g_grant_count - 1; i >= 0; --i) {
        if (g_grant_buffers[i] == buffer) {
            return g_grants[i] == endpoint;
        }
    }
    return 0;
}

/* What a server and the process manager write into a buffer lent to them: the
 * descriptor an IDENTIFY answers with, and the `block` class's providers. */
static wasmos_block_descriptor_t g_identity;
static svc_class_entry_t g_providers[4];
static int g_provider_count;

static void queue(int32_t endpoint, int32_t type, int32_t request_id, int32_t source, int32_t arg0,
                  int32_t arg1, int32_t arg2) {
    wasmos_ipc_message_t m = {0};
    m.type = (uint32_t)type;
    m.request_id = (uint32_t)request_id;
    m.source = (uint32_t)source;
    m.destination = (uint32_t)endpoint;
    m.arg0 = (uint32_t)arg0;
    m.arg1 = (uint32_t)arg1;
    m.arg2 = (uint32_t)arg2;
    g_queue[g_queued].endpoint = endpoint;
    g_queue[g_queued].msg = m;
    g_queued++;
}

static int take(int32_t endpoint) {
    for (int i = 0; i < g_queued; ++i) {
        if (g_queue[i].endpoint != endpoint) {
            continue;
        }
        g_last = g_queue[i].msg;
        memmove(&g_queue[i], &g_queue[i + 1], (size_t)(g_queued - i - 1) * sizeof(g_queue[0]));
        g_queued--;
        return 1;
    }
    return 0;
}

int32_t wasmos_ipc_select_one(int32_t endpoint) {
    return take(endpoint) ? endpoint : WASMOS_NOENT;
}

int32_t wasmos_ipc_try_recv(int32_t endpoint) {
    return take(endpoint) ? 1 : 0;
}

int32_t wasmos_ipc_last_field(int32_t field) {
    switch (field) {
    case WASMOS_IPC_FIELD_TYPE:
        return (int32_t)g_last.type;
    case WASMOS_IPC_FIELD_REQUEST_ID:
        return (int32_t)g_last.request_id;
    case WASMOS_IPC_FIELD_ARG0:
        return (int32_t)g_last.arg0;
    case WASMOS_IPC_FIELD_ARG1:
        return (int32_t)g_last.arg1;
    case WASMOS_IPC_FIELD_SOURCE:
        return (int32_t)g_last.source;
    case WASMOS_IPC_FIELD_DESTINATION:
        return (int32_t)g_last.destination;
    case WASMOS_IPC_FIELD_ARG2:
        return (int32_t)g_last.arg2;
    case WASMOS_IPC_FIELD_ARG3:
        return (int32_t)g_last.arg3;
    default:
        return 0;
    }
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_try_recv(endpoint), out);
}

int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return stub_ipc_message_take(wasmos_ipc_select_one(endpoint), out);
}

int32_t wasmos_ipc_send(int32_t destination, int32_t source, int32_t type, int32_t request_id,
                        int32_t arg0, int32_t arg1, int32_t arg2, int32_t arg3) {
    wasmos_ipc_message_t m = {0};
    m.type = (uint32_t)type;
    m.request_id = (uint32_t)request_id;
    m.source = (uint32_t)source;
    m.destination = (uint32_t)destination;
    m.arg0 = (uint32_t)arg0;
    m.arg1 = (uint32_t)arg1;
    m.arg2 = (uint32_t)arg2;
    m.arg3 = (uint32_t)arg3;
    if (g_sent_count < QUEUE_MAX) {
        g_sent[g_sent_count++] = m;
    }
    return 0;
}

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    return awaited == g_live_server ? 0 : WASMOS_NOENT;
}

int32_t wasmos_xfer_buffer_size(void) {
    return 4096;
}

int32_t wasmos_xfer_buffer_acquire(int32_t size) {
    (void)size;
    if (g_buffer_count >= BUFFER_MAX) {
        return WASMOS_FULL;
    }
    g_buffer_live[g_buffer_count] = 1;
    return FIRST_BUFFER + g_buffer_count++;
}

int32_t wasmos_xfer_buffer_borrow(int32_t endpoint, int32_t buffer, int32_t flags) {
    (void)flags;
    if (g_grant_count < QUEUE_MAX) {
        g_grant_buffers[g_grant_count] = buffer;
        g_grants[g_grant_count++] = endpoint;
    }
    return 100 + g_grant_count;
}

int32_t wasmos_xfer_buffer_unborrow(int32_t borrow) {
    (void)borrow;
    return 0;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer) {
    if (!buffer_live(buffer)) {
        return WASMOS_INVAL;
    }
    g_buffer_live[buffer - FIRST_BUFFER] = 0;
    return 0;
}

/* The layer under test, defined with the fixture below. */
static fat_block_t g_blk;

int32_t wasmos_xfer_buffer_read(int32_t buffer, void* dst, int32_t len, int32_t offset) {
    if (!buffer_live(buffer)) {
        return WASMOS_INVAL;
    }
    /* The staging buffer: what a server landed a read in. The cases assert on
     * the protocol, not the data, so it holds zeros. */
    if (buffer == g_blk.stage_bid && len > 0 && offset == 0) {
        memset(dst, 0, (size_t)len);
        return 0;
    }
    if (len == (int32_t)sizeof(g_identity) && offset == 0) {
        memcpy(dst, &g_identity, sizeof(g_identity));
        return 0;
    }
    if (len == (int32_t)sizeof(g_providers[0]) && offset / len < g_provider_count) {
        memcpy(dst, &g_providers[offset / len], sizeof(g_providers[0]));
        return 0;
    }
    return WASMOS_INVAL;
}

/* The descriptor last staged in the request buffer: what the server reads when
 * it reaches the message. */
static wasmos_block_request_t g_desc;

int32_t wasmos_xfer_buffer_write(int32_t buffer, const void* ptr, int32_t len, int32_t offset) {
    (void)buffer;
    if (offset == 0 && len == (int32_t)sizeof(g_desc)) {
        memcpy(&g_desc, ptr, sizeof(g_desc));
    }
    return 0;
}

/* Reborrows of a client buffer, by grantee endpoint; each gets a fresh id. */
static int32_t g_reborrow_grantee;
static int g_reborrow_count;

int32_t wasmos_xfer_buffer_reborrow(int32_t endpoint, int32_t borrow, int32_t flags) {
    (void)borrow, (void)flags;
    g_reborrow_grantee = endpoint;
    g_reborrow_count++;
    return 500 + g_reborrow_count;
}

/* The scheduler clock, advanced by the cases. */
static uint32_t g_ticks;

int32_t wasmos_sched_ticks(void) {
    return (int32_t)g_ticks;
}

/* Ticks in the hold window, rounded up as the layer rounds it. */
#define HOLD_TICKS                                                                                 \
    ((uint32_t)(((uint64_t)WASMOS_BLOCK_HOLD_MS * WASMOS_SCHED_TICK_HZ + 999u) / 1000u))

/* --- fixture --------------------------------------------------------------- */

static fat_block_t g_blk;
static fat_op_ctx_t g_op;

static void fixture(void) {
    memset(&g_blk, 0, sizeof(g_blk));
    memset(&g_op, 0, sizeof(g_op));
    g_queued = 0;
    g_sent_count = 0;
    g_grant_count = 0;
    g_buffer_count = 0;
    memset(g_buffer_live, 0, sizeof(g_buffer_live));
    memset(&g_identity, 0, sizeof(g_identity));
    g_identity.version = BLOCK_DESCRIPTOR_VERSION;
    g_identity.unit = 3u;
    g_identity.partition = 2u;
    g_identity.lba_count = 4096u;
    g_providers[0].instance = TARGET;
    g_providers[0].endpoint = SERVER_EP;
    g_providers[0].pid = 9u;
    g_provider_count = 1;
    g_reborrow_count = 0;
    g_reborrow_grantee = -1;
    memset(&g_desc, 0, sizeof(g_desc));
    /* Near the wrap, so a deadline compared without wrap arithmetic fails. */
    g_ticks = 0xFFFFFF00u;
    g_live_server = SERVER_EP;
    fat_block_configure(&g_blk, SERVER_EP, REPLY_EP, TARGET);
    expect(fat_block_setup(&g_blk) == 0, "the block layer sets up");
    fat_block_set_owner(&g_blk, &g_op);
}

/* --- cases ----------------------------------------------------------------- */

static void test_a_read_is_sent_to_the_server_and_completes(void) {
    int ok = 0;
    fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    expect(g_sent_count == 1 && (int32_t)g_sent[0].destination == SERVER_EP,
           "the read goes to the server");
    queue(REPLY_EP, BLOCK_IPC_READ_RESP, (int32_t)g_sent[0].request_id, SERVER_EP, 0, 1, 0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes it");
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_DONE, "the sector is cached");
}

/* Regression: 2026-11-21-fat-hangs-on-a-dead-block-driver -- fs-fat on a whole
 * disk looked its disk's driver up once, at mount. A driver that ended holding
 * a read never answered it, and the kernel's hangup for it was dropped as an
 * unmatched reply, so the operation waiting on the read never finished: fs-fat
 * stopped serving, and fs-manager's synchronous forward stalled behind it --
 * the path a supervised driver's restart reads its own module through.
 *
 * This layer does not follow its server, so no successor can be learned of and
 * the read is failed rather than held. */
static void test_a_read_in_flight_when_its_server_ends_fails_gone(void) {
    int ok = 1;
    fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    g_live_server = -1;
    queue(REPLY_EP, WASMOS_IPC_HANGUP, 0, 0, SERVER_EP, 0, 0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op, "the hangup completes the waiting op");
    expect(ok == 0, "...as a failure");
    expect(g_op.err == WASMOS_ERR_BLOCK_DEV_GONE, "...that names the server's end");
    expect(fat_block_idle(&g_blk), "nothing is left outstanding");
}

/* Regression: 2026-11-21-fat-hangs-on-a-dead-block-driver -- after its driver
 * ended, fs-fat went on sending to the endpoint id the driver had owned, which
 * the next process to take that id would receive. */
static void test_a_read_after_its_server_ended_is_not_sent(void) {
    fixture();
    g_live_server = -1;
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_ERR, "the read fails at once");
    expect(g_op.err == WASMOS_ERR_BLOCK_DEV_GONE, "...naming the server's end");
    expect(g_sent_count == 0, "...and nothing is sent to the ended server's endpoint");
}

/* Regression: 2026-11-21-fat-write-latch-survives-a-failed-write -- a write
 * that failed left fat_block_write's yield-once latch set, because releasing
 * the op cleared only the direct-read latches. The next op's first write then
 * reported completion without being sent, and a FAT or directory sector the
 * filesystem believed written never reached the disk. */
static void test_a_failed_write_leaves_the_next_write_to_be_sent(void) {
    int ok = 1;
    fat_op_ctx_t next;
    fixture();
    expect(fat_block_write(&g_blk, 9u) == FAT_R_WAIT, "a write is submitted");
    queue(REPLY_EP,
          BLOCK_IPC_ERROR,
          (int32_t)g_sent[0].request_id,
          SERVER_EP,
          WASMOS_ERR_BLOCK_DEV_WRITE_FAILED,
          0,
          0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 0, "the write fails");
    fat_block_release(&g_blk, &g_op);

    memset(&next, 0, sizeof(next));
    fat_block_set_owner(&g_blk, &next);
    expect(fat_block_write(&g_blk, 10u) == FAT_R_WAIT, "the next op's write is submitted");
    expect(g_sent_count == 2, "...and sent");
}

/* Send the layer's subscription and enumeration, and check their shape. */
static void follow(void) {
    expect(fat_block_follow(&g_blk, PROC_EP, FOLLOW_EP) == 0, "the layer starts following");
    expect(g_sent_count == 2 && (int32_t)g_sent[0].destination == PROC_EP &&
               g_sent[0].type == SVC_IPC_SUBSCRIBE_CLASS_REQ &&
               (int32_t)g_sent[0].arg0 == FOLLOW_EP,
           "it subscribes at the process manager, naming the follow endpoint for its events");
    expect(g_sent_count == 2 && (int32_t)g_sent[1].destination == PROC_EP &&
               g_sent[1].type == SVC_IPC_LOOKUP_CLASS_REQ && (int32_t)g_sent[1].source == FOLLOW_EP,
           "...and then enumerates the class, answered on the follow endpoint");
}

/* The process manager's answers to what follow() sent: the subscription
 * accepted, and the providers in g_providers. */
static void pm_answers_follow(void) {
    queue(FOLLOW_EP, SVC_IPC_SUBSCRIBE_CLASS_RESP, (int32_t)g_sent[0].request_id, PROC_EP, 0, 0, 0);
    queue(FOLLOW_EP,
          SVC_IPC_LOOKUP_CLASS_RESP,
          (int32_t)g_sent[1].request_id,
          PROC_EP,
          g_provider_count,
          0,
          0);
}

/* The fixture, following its server. */
static void following_fixture(void) {
    int ok = 0;
    fixture();
    follow();
    pm_answers_follow();
    expect(fat_block_event(&g_blk, &ok) == 0, "the subscription's answer fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does an enumeration naming the bound server");
    expect(g_sent_count == 2 && g_grant_count == 2, "...which changes nothing");
    expect(live_buffers() == 2, "only the request and staging buffers are kept");
    g_sent_count = 0;
}

/* A layer configured without a server, as the driver starts: it has the
 * request buffer and nobody to lend it to. */
static void unbound_fixture(void) {
    fixture();
    memset(&g_blk, 0, sizeof(g_blk));
    g_buffer_count = 0;
    g_grant_count = 0;
    fat_block_configure(&g_blk, -1, REPLY_EP, TARGET);
    expect(fat_block_setup(&g_blk) == 0, "a layer without a server sets up");
    expect(g_grant_count == 0, "...lending its request and staging buffers to nobody");
    fat_block_set_owner(&g_blk, &g_op);
    follow();
}

static void server_ends(int with_hangup) {
    g_live_server = -1;
    if (with_hangup) {
        queue(REPLY_EP, WASMOS_IPC_HANGUP, 0, 0, SERVER_EP, 0, 0);
    }
    queue(FOLLOW_EP,
          SVC_IPC_CLASS_EVENT,
          0,
          PROC_EP,
          SVC_CLASS_EVENT_REMOVE,
          (int32_t)TARGET,
          SERVER_EP);
}

static void successor_registers(void) {
    g_live_server = SUCCESSOR_EP;
    queue(FOLLOW_EP,
          SVC_IPC_CLASS_EVENT,
          0,
          PROC_EP,
          SVC_CLASS_EVENT_ADD,
          (int32_t)TARGET,
          SUCCESSOR_EP);
}

static void test_the_successor_is_lent_the_request_buffer_and_served(void) {
    int ok = 1;
    following_fixture();
    server_ends(0);
    expect(fat_block_event(&g_blk, &ok) == 0, "a REMOVE with nothing in flight fails nothing");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "the successor's ADD fails nothing");
    expect(g_grant_count == 4 && lent_to(FIRST_BUFFER, SUCCESSOR_EP) &&
               lent_to(FIRST_BUFFER + 1, SUCCESSOR_EP),
           "the successor is lent the request and staging buffers");
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    expect(g_sent_count == 1 && (int32_t)g_sent[0].destination == SUCCESSOR_EP,
           "...to the successor");
}

static void test_a_read_drains_queued_events_before_failing(void) {
    following_fixture();
    server_ends(0);
    successor_registers();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT,
           "a read issued with the successor's ADD still queued is submitted");
    expect(g_sent_count == 1 && (int32_t)g_sent[0].destination == SUCCESSOR_EP,
           "...to the successor");
}

/* The reply to the transfer last sent, from `server`. */
static void answer_last(int32_t type, int32_t server) {
    queue(REPLY_EP, type, (int32_t)g_sent[g_sent_count - 1].request_id, server, 0, 1, 0);
}

/* Regression: 2026-11-22-block-transfer-lost-across-a-driver-restart -- a
 * transfer the ended driver held, or one begun before its successor
 * registered, failed with WASMOS_ERR_BLOCK_DEV_GONE although the disk was
 * the same disk a moment later. Every restart of a supervised disk driver
 * surfaced to the applications reading the volume as an I/O error. */
static void test_a_read_in_flight_when_its_server_ends_is_resent_to_the_successor(void) {
    int ok = 0;
    following_fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    int32_t first = (int32_t)g_sent[0].request_id;
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does the REMOVE behind it");
    expect(!fat_block_idle(&g_blk), "the read is held");
    expect(g_sent_count == 1, "...and not sent anywhere while no server runs");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "the successor's ADD fails nothing");
    expect(g_sent_count == 2 && (int32_t)g_sent[1].destination == SUCCESSOR_EP &&
               g_sent[1].type == BLOCK_IPC_READ_REQ,
           "the held read is resent to the successor");
    expect((int32_t)g_sent[1].request_id != first, "...under a new request id");
    expect(g_desc.lba == 5u && g_desc.target == TARGET, "...for the same sector of the same disk");
    answer_last(BLOCK_IPC_READ_RESP, SUCCESSOR_EP);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes the op");
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_DONE, "and the sector is cached");
}

/* Regression: 2026-11-22-block-transfer-lost-across-a-driver-restart */
static void test_a_read_with_no_successor_yet_is_held_until_one_registers(void) {
    int ok = 0;
    following_fixture();
    server_ends(0);
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read with no live server waits");
    expect(g_sent_count == 0, "...and is not sent");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "the successor's ADD fails nothing");
    expect(g_sent_count == 1 && (int32_t)g_sent[0].destination == SUCCESSOR_EP,
           "the read is sent to the successor");
    answer_last(BLOCK_IPC_READ_RESP, SUCCESSOR_EP);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes the op");
}

/* Regression: 2026-11-22-block-transfer-lost-across-a-driver-restart */
static void test_a_remove_holds_a_read_in_flight(void) {
    int ok = 1;
    following_fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    server_ends(0);
    expect(fat_block_event(&g_blk, &ok) == 0, "the REMOVE fails nothing");
    expect(!fat_block_idle(&g_blk), "the read is held");
    expect(fat_block_holding(&g_blk), "...and the layer says so");
}

static void test_the_hangup_and_the_remove_hold_a_read_once(void) {
    int ok = 1;
    following_fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup holds the read");
    expect(fat_block_event(&g_blk, &ok) == 0, "the REMOVE behind it changes nothing");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "the successor's ADD fails nothing");
    expect(g_sent_count == 2, "the read is resent exactly once");
}

/* An ADD on another endpoint, with no REMOVE before it, is the successor too:
 * the ended instance's transfer moves to it, and a late reply from the ended
 * instance is not taken for the successor's. */
static void test_a_stale_reply_after_a_rebind_is_dropped(void) {
    int ok = 1;
    following_fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    int32_t first = (int32_t)g_sent[0].request_id;
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "an ADD on another endpoint fails nothing");
    expect(g_sent_count == 2 && (int32_t)g_sent[1].destination == SUCCESSOR_EP,
           "...and moves the read to the successor");
    queue(REPLY_EP, BLOCK_IPC_READ_RESP, first, SERVER_EP, 0, 1, 0);
    expect(fat_block_complete(&g_blk, &ok) == 0, "a late reply to the old send completes nothing");
    answer_last(BLOCK_IPC_READ_RESP, SUCCESSOR_EP);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "the successor's reply does");
}

/* Regression: 2026-11-22-block-transfer-lost-across-a-driver-restart -- a
 * direct read names a grant of the client's buffer to the server. The ended
 * instance's grant ended with it, so a resend must carry a grant to the
 * successor, or the successor cannot write the client's pages. */
static void test_a_held_direct_read_is_resent_with_a_grant_to_the_successor(void) {
    int ok = 0;
    following_fixture();
    g_op.arg3 = 42; /* the borrow fs-manager lent this backend */
    g_op.zc_borrow = 77;
    expect(fat_block_read_direct(&g_blk, 8u, 4u, 9, 77, 0u) == FAT_R_WAIT,
           "a direct read is submitted");
    expect(g_desc.dst_borrow_id == 77, "...naming the grant to the server");
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup holds it");
    expect(fat_block_event(&g_blk, &ok) == 0, "the REMOVE behind it fails nothing");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "the successor's ADD fails nothing");
    expect(g_reborrow_count == 1 && g_reborrow_grantee == SUCCESSOR_EP,
           "the client's buffer is reborrowed to the successor");
    expect(g_op.zc_borrow > 0 && g_op.zc_borrow != 77, "...and the op keeps the new grant");
    expect(g_sent_count == 2 && (int32_t)g_sent[1].destination == SUCCESSOR_EP,
           "the read is resent to the successor");
    expect(g_desc.dst_kind == BLOCK_DST_XFER_BUFFER && g_desc.dst_borrow_id == g_op.zc_borrow &&
               g_desc.lba == 8u && g_desc.sector_count == 4u,
           "...naming the new grant, for the same sectors");
    queue(REPLY_EP, BLOCK_IPC_READ_RESP, (int32_t)g_sent[1].request_id, SUCCESSOR_EP, 0, 4, 0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes the op");
    expect(fat_block_direct_sectors(&g_blk) == 4u, "...with what the successor moved");
}

/* Regression: #1105 -- a direct read the server refused (its destination, the
 * client's buffer, not the blocks) or that moved nothing failed the waiting op,
 * so fs-fat answered the READ with WASMOS_ERR_FS_IO although the same blocks
 * read through the staging buffer. The refusal completes the request with
 * nothing moved; the op decides to stage (fat_op_read). */
static void test_a_refused_direct_read_completes_moving_nothing(void) {
    static const struct {
        int32_t type;
        int32_t status;
        const char* what;
    } refusals[] = {
        {BLOCK_IPC_ERROR, WASMOS_ERR_BLOCK_DEV_DESTINATION_KIND, "an error reply"},
        {BLOCK_IPC_READ_RESP, WASMOS_ERR_BLOCK_DEV_NOT_LENT, "a failed read reply"},
        {BLOCK_IPC_READ_RESP, 0, "a reply that moved no sector"},
    };
    for (size_t i = 0; i < sizeof(refusals) / sizeof(refusals[0]); ++i) {
        int ok = 0;
        fixture();
        g_op.arg3 = 42;
        g_op.zc_borrow = 77;
        expect(fat_block_read_direct(&g_blk, 8u, 4u, 9, 77, 0u) == FAT_R_WAIT,
               "a direct read is submitted");
        queue(REPLY_EP,
              refusals[i].type,
              (int32_t)g_sent[0].request_id,
              SERVER_EP,
              refusals[i].status,
              0,
              0);
        expect(fat_block_complete(&g_blk, &ok) == &g_op, refusals[i].what);
        expect(ok == 1, "...completes the request rather than failing the op");
        expect(fat_block_direct_sectors(&g_blk) == 0u, "...with no sector moved");
        expect(g_op.err == 0, "...and names no error for the op");
        expect(fat_block_read_direct(&g_blk, 8u, 4u, 9, 77, 0u) == FAT_R_DONE,
               "the resumed direct read reports completion");
        expect(fat_block_idle(&g_blk), "nothing is left outstanding");
    }
}

/* Regression: 2026-11-22-block-transfer-lost-across-a-driver-restart */
static void test_a_held_write_is_resent_and_completes_once(void) {
    int ok = 0;
    following_fixture();
    expect(fat_block_write(&g_blk, 9u) == FAT_R_WAIT, "a write is submitted");
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup holds it");
    expect(fat_block_event(&g_blk, &ok) == 0, "the REMOVE behind it fails nothing");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "the successor's ADD fails nothing");
    expect(g_sent_count == 2 && g_sent[1].type == BLOCK_IPC_WRITE_REQ &&
               (int32_t)g_sent[1].destination == SUCCESSOR_EP && g_desc.lba == 9u,
           "the write is resent to the successor");
    answer_last(BLOCK_IPC_WRITE_RESP, SUCCESSOR_EP);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes the op");
    expect(fat_block_write(&g_blk, 9u) == FAT_R_DONE, "the op's resume sees one completed write");
}

/* A driver that does not come back -- its supervisor gave up -- must not hold
 * the filesystem for ever. Once the window closes the held transfer fails, and
 * so does every later one at once, until a driver serves the disk again. */
static void test_a_hold_with_no_successor_ends_gone(void) {
    int ok = 1;
    following_fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup holds it");
    g_ticks += HOLD_TICKS - 1u;
    expect(fat_block_expire(&g_blk, &ok) == 0, "inside the window nothing fails");
    expect(fat_block_holding(&g_blk), "...and the read is still held");
    g_ticks += 1u;
    expect(fat_block_expire(&g_blk, &ok) == &g_op && ok == 0, "the closed window fails the read");
    expect(g_op.err == WASMOS_ERR_BLOCK_DEV_GONE, "...naming the server's end");
    expect(fat_block_idle(&g_blk) && !fat_block_holding(&g_blk), "nothing is left outstanding");
    g_op.err = 0;
    expect(fat_need_sector(&g_blk, 6u) == FAT_R_ERR, "a later read fails at once");
    expect(g_op.err == WASMOS_ERR_BLOCK_DEV_GONE, "...naming the server's end");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "a driver that returns after all fails nothing");
    expect(fat_need_sector(&g_blk, 6u) == FAT_R_WAIT, "and the next read is submitted");
    expect((int32_t)g_sent[g_sent_count - 1].destination == SUCCESSOR_EP, "...to it");
}

/* A flush is the quiesce's barrier: it names the disk and nothing else, and
 * completes on FLUSH_RESP without disturbing the staged sector. */
static void test_a_flush_names_the_disk_and_keeps_the_cached_sector(void) {
    int ok = 0;
    fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    answer_last(BLOCK_IPC_READ_RESP, SERVER_EP);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "...and completes");

    expect(fat_block_flush(&g_blk) == FAT_R_WAIT, "a flush is submitted");
    expect(g_sent_count == 2 && g_sent[1].type == BLOCK_IPC_FLUSH_REQ &&
               (int32_t)g_sent[1].destination == SERVER_EP,
           "...as BLOCK_IPC_FLUSH_REQ to the server");
    expect(g_desc.version == BLOCK_REQUEST_VERSION && g_desc.target == TARGET &&
               g_desc.sector_count == 0u && g_desc.lba == 0u,
           "...naming the disk and no sectors");
    answer_last(BLOCK_IPC_FLUSH_RESP, SERVER_EP);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes the op");
    expect(fat_block_flush(&g_blk) == FAT_R_DONE, "the op's resume sees one completed flush");
    expect(g_sent_count == 2, "...without sending another");
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_DONE, "the staged sector is still cached");
}

/* A refused flush fails the op with the server's code, and releasing the op
 * leaves the next flush to be sent rather than reported complete. */
static void test_a_failed_flush_leaves_the_next_flush_to_be_sent(void) {
    int ok = 1;
    fat_op_ctx_t next;
    fixture();
    expect(fat_block_flush(&g_blk) == FAT_R_WAIT, "a flush is submitted");
    queue(REPLY_EP,
          BLOCK_IPC_ERROR,
          (int32_t)g_sent[0].request_id,
          SERVER_EP,
          WASMOS_ERR_BLOCK_DEV_WRITE_FAILED,
          0,
          0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 0, "the flush fails");
    fat_block_release(&g_blk, &g_op);

    memset(&next, 0, sizeof(next));
    fat_block_set_owner(&g_blk, &next);
    expect(fat_block_flush(&g_blk) == FAT_R_WAIT, "the next op's flush is submitted");
    expect(g_sent_count == 2, "...and sent");
}

/* A flush the ended server never answered is held and resent to its successor,
 * like any transfer. */
static void test_a_held_flush_is_resent_to_the_successor(void) {
    int ok = 0;
    following_fixture();
    expect(fat_block_flush(&g_blk) == FAT_R_WAIT, "a flush is submitted");
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup holds it");
    expect(fat_block_event(&g_blk, &ok) == 0, "the REMOVE behind it fails nothing");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "the successor's ADD fails nothing");
    expect(g_sent_count == 2 && g_sent[1].type == BLOCK_IPC_FLUSH_REQ &&
               (int32_t)g_sent[1].destination == SUCCESSOR_EP && g_desc.target == TARGET,
           "the flush is resent to the successor");
    answer_last(BLOCK_IPC_FLUSH_RESP, SUCCESSOR_EP);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes the op");
}

/* --- IDENTIFY -------------------------------------------------------------- */

/* The descriptor buffer of the IDENTIFY last sent. */
static int32_t identify_buffer(void) {
    return (int32_t)g_sent[g_sent_count - 1].arg1;
}

static void test_an_identify_names_the_disk_and_lands_the_descriptor(void) {
    wasmos_block_descriptor_t desc;
    int ok = 0;
    int32_t bid;
    fixture();
    memset(&desc, 0xEE, sizeof(desc));
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY is submitted");
    expect(g_sent_count == 1 && g_sent[0].type == BLOCK_IPC_IDENTIFY_REQ &&
               (int32_t)g_sent[0].destination == SERVER_EP && (int32_t)g_sent[0].source == REPLY_EP,
           "...to the server, answered on the reply endpoint");
    expect((uint32_t)g_sent[0].arg0 == TARGET, "...naming the disk by its class instance");
    bid = identify_buffer();
    expect(buffer_live(bid) && bid != FIRST_BUFFER, "...with a buffer of its own for the answer");
    expect(lent_to(bid, SERVER_EP), "...lent to the server");
    expect(!fat_block_idle(&g_blk), "the request is outstanding");
    queue(REPLY_EP,
          BLOCK_IPC_IDENTIFY_RESP,
          (int32_t)g_sent[0].request_id,
          SERVER_EP,
          0,
          (int32_t)sizeof(desc),
          0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes the op");
    expect(desc.version == BLOCK_DESCRIPTOR_VERSION && desc.unit == 3u && desc.partition == 2u,
           "the descriptor is the server's");
    expect(!buffer_live(bid), "the buffer is given back");
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_DONE, "the op's resume sees one IDENTIFY");
    expect(g_sent_count == 1, "...without sending another");
    expect(fat_block_idle(&g_blk), "nothing is left outstanding");
}

/* An IDENTIFY that fails with `expected`, answered by a reply of `type`
 * carrying `status` and `bytes`. */
static void identify_fails(int32_t type, int32_t status, int32_t bytes, int32_t expected,
                           const char* what) {
    wasmos_block_descriptor_t desc;
    wasmos_block_descriptor_t untouched;
    int ok = 1;
    int32_t bid;
    memset(&desc, 0xEE, sizeof(desc));
    memset(&untouched, 0xEE, sizeof(untouched));
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY is submitted");
    bid = identify_buffer();
    queue(REPLY_EP, type, (int32_t)g_sent[0].request_id, SERVER_EP, status, bytes, 0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 0, "its reply fails the op");
    expect(g_op.err == expected, what);
    expect(memcmp(&desc, &untouched, sizeof(desc)) == 0, "the caller's descriptor is not written");
    expect(!buffer_live(bid), "the buffer is given back");
}

/* Regression: #673 -- every way IDENTIFY could fail reached fs-fat's bring-up
 * as one bare -1, so the log could not say whether the server refused, the
 * descriptor was unusable or the volume was out of reach. */
static void test_a_failed_identify_names_its_failure(void) {
    fat_op_ctx_t next;
    wasmos_block_descriptor_t desc;

    fixture();
    identify_fails(BLOCK_IPC_ERROR,
                   WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT,
                   0,
                   WASMOS_ERR_BLOCK_DEV_NO_SUCH_UNIT,
                   "a refusal carries the server's own code");

    fixture();
    identify_fails(BLOCK_IPC_IDENTIFY_RESP,
                   0,
                   (int32_t)sizeof(desc) - 1,
                   WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_MALFORMED,
                   "a short descriptor is malformed");

    fixture();
    identify_fails(BLOCK_IPC_READ_RESP,
                   0,
                   (int32_t)sizeof(desc),
                   WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_MALFORMED,
                   "an answer of another type is malformed");

    fixture();
    g_identity.version = BLOCK_DESCRIPTOR_VERSION + 1u;
    identify_fails(BLOCK_IPC_IDENTIFY_RESP,
                   0,
                   (int32_t)sizeof(desc),
                   WASMOS_ERR_BLOCK_DEV_DESCRIPTOR_VERSION,
                   "an unknown layout names its version");

    fixture();
    g_identity.lba_count = 0x100000000ull;
    identify_fails(BLOCK_IPC_IDENTIFY_RESP,
                   0,
                   (int32_t)sizeof(desc),
                   WASMOS_ERR_FS_VOLUME_TOO_LARGE,
                   "a device beyond a 32-bit LBA is too large");

    /* The failed op's yield-once latch does not outlive it. */
    fat_block_release(&g_blk, &g_op);
    memset(&next, 0, sizeof(next));
    fat_block_set_owner(&g_blk, &next);
    g_sent_count = 0;
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "the next op's IDENTIFY is submitted");
    expect(g_sent_count == 1, "...and sent");
}

/* Regression: #673 -- a server that ended with IDENTIFY outstanding failed the
 * mount for good. The request is held like any other and asked of the
 * successor, which needs its own grant of the descriptor buffer: the ended
 * instance's grant ended with it. */
static void test_a_held_identify_is_resent_with_the_buffer_lent_to_the_successor(void) {
    wasmos_block_descriptor_t desc;
    int ok = 0;
    int32_t first;
    int32_t bid;
    following_fixture();
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY is submitted");
    first = (int32_t)g_sent[0].request_id;
    bid = identify_buffer();
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup holds it");
    expect(fat_block_event(&g_blk, &ok) == 0, "the REMOVE behind it fails nothing");
    expect(fat_block_holding(&g_blk) && buffer_live(bid), "it is held, buffer and all");
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "the successor's ADD fails nothing");
    expect(g_sent_count == 2 && g_sent[1].type == BLOCK_IPC_IDENTIFY_REQ &&
               (int32_t)g_sent[1].destination == SUCCESSOR_EP,
           "the IDENTIFY is resent to the successor");
    expect((int32_t)g_sent[1].request_id != first, "...under a new request id");
    expect(identify_buffer() == bid && lent_to(bid, SUCCESSOR_EP),
           "...with the same buffer, lent to the successor");
    queue(REPLY_EP, BLOCK_IPC_IDENTIFY_RESP, first, SERVER_EP, 0, (int32_t)sizeof(desc), 0);
    expect(fat_block_complete(&g_blk, &ok) == 0, "a late reply to the old send completes nothing");
    queue(REPLY_EP,
          BLOCK_IPC_IDENTIFY_RESP,
          (int32_t)g_sent[1].request_id,
          SUCCESSOR_EP,
          0,
          (int32_t)sizeof(desc),
          0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "the successor's reply does");
    expect(desc.unit == 3u && !buffer_live(bid),
           "the descriptor lands and the buffer is given back");
}

static void test_a_held_identify_whose_server_never_returns_ends_gone(void) {
    wasmos_block_descriptor_t desc;
    int ok = 1;
    int32_t bid;
    following_fixture();
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY is submitted");
    bid = identify_buffer();
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup holds it");
    g_ticks += HOLD_TICKS;
    expect(fat_block_expire(&g_blk, &ok) == &g_op && ok == 0, "the closed window fails it");
    expect(g_op.err == WASMOS_ERR_BLOCK_DEV_GONE, "...naming the server's end");
    expect(!buffer_live(bid), "the buffer is given back");
}

/* --- finding the first server ---------------------------------------------- */

/* Regression: #673 -- fs-fat found its disk's server by asking the process
 * manager and blocking on the answer, again and again until the server had
 * registered. The layer starts without one instead, and a request begun then
 * waits for whichever of the enumeration and a registration names the disk. */
static void test_a_request_before_the_server_is_known_waits_for_the_enumeration(void) {
    wasmos_block_descriptor_t desc;
    int ok = 0;
    unbound_fixture();
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY begun then waits");
    expect(g_sent_count == 2, "...and is sent nowhere");
    expect(!fat_block_holding(&g_blk), "no outage is being timed");
    g_ticks += HOLD_TICKS * 2u;
    expect(fat_block_expire(&g_blk, &ok) == 0, "...so no window closes on it");
    pm_answers_follow();
    expect(fat_block_event(&g_blk, &ok) == 0, "the subscription's answer fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does the enumeration's");
    expect(g_grant_count >= 1 && lent_to(FIRST_BUFFER, SERVER_EP),
           "the server it names is lent the request buffer");
    expect(g_sent_count == 3 && g_sent[2].type == BLOCK_IPC_IDENTIFY_REQ &&
               (int32_t)g_sent[2].destination == SERVER_EP,
           "and the IDENTIFY is sent to it");
    expect(live_buffers() == 3, "the enumeration's buffer is given back");
    queue(REPLY_EP,
          BLOCK_IPC_IDENTIFY_RESP,
          (int32_t)g_sent[2].request_id,
          SERVER_EP,
          0,
          (int32_t)sizeof(desc),
          0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "its reply completes the op");
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    expect(g_sent[g_sent_count - 1].type == BLOCK_IPC_READ_REQ &&
               (int32_t)g_sent[g_sent_count - 1].destination == SERVER_EP,
           "...to the same server");
}

/* A filesystem may be started before its disk's driver: the enumeration then
 * names nothing, and the driver's registration is what binds the layer. */
static void test_a_server_that_registers_after_the_enumeration_is_bound_by_its_add(void) {
    wasmos_block_descriptor_t desc;
    int ok = 0;
    unbound_fixture();
    g_provider_count = 0;
    g_live_server = -1;
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY begun then waits");
    pm_answers_follow();
    expect(fat_block_event(&g_blk, &ok) == 0, "the subscription's answer fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does an enumeration naming no disk");
    expect(g_sent_count == 2 && !fat_block_idle(&g_blk), "the IDENTIFY still waits");
    g_live_server = SERVER_EP;
    queue(FOLLOW_EP,
          SVC_IPC_CLASS_EVENT,
          0,
          PROC_EP,
          SVC_CLASS_EVENT_ADD,
          (int32_t)TARGET,
          SERVER_EP);
    expect(fat_block_event(&g_blk, &ok) == 0, "the driver's ADD fails nothing");
    expect(g_sent_count == 3 && g_sent[2].type == BLOCK_IPC_IDENTIFY_REQ &&
               (int32_t)g_sent[2].destination == SERVER_EP,
           "and the IDENTIFY is sent to it");
}

/* An ADD that arrives between the subscription and the enumeration's answer
 * binds the layer first; the enumeration naming the same endpoint then
 * changes nothing. */
static void test_an_enumeration_naming_the_bound_server_sends_nothing_twice(void) {
    wasmos_block_descriptor_t desc;
    int ok = 0;
    unbound_fixture();
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY begun then waits");
    queue(FOLLOW_EP,
          SVC_IPC_CLASS_EVENT,
          0,
          PROC_EP,
          SVC_CLASS_EVENT_ADD,
          (int32_t)TARGET,
          SERVER_EP);
    pm_answers_follow();
    expect(fat_block_event(&g_blk, &ok) == 0, "the ADD binds the layer");
    expect(g_sent_count == 3, "...and sends the IDENTIFY");
    expect(fat_block_event(&g_blk, &ok) == 0, "the subscription's answer fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does the enumeration's");
    expect(g_sent_count == 3 && g_grant_count == 3, "nothing is sent or lent again");
}

/* With the subscription refused no later registration is announced, so an
 * enumeration that does not name the disk leaves nothing to wait for. */
static void test_a_disk_that_can_never_be_found_fails_the_waiting_request(void) {
    wasmos_block_descriptor_t desc;
    int ok = 1;
    int32_t bid;

    unbound_fixture();
    g_provider_count = 0;
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY begun then waits");
    bid = FIRST_BUFFER + g_buffer_count - 1;
    queue(FOLLOW_EP,
          SVC_IPC_ERROR,
          (int32_t)g_sent[0].request_id,
          PROC_EP,
          SVC_IPC_SUBSCRIBE_CLASS_REQ,
          WASMOS_ERR_PROC_PM_NOT_AUTHORIZED,
          0);
    queue(FOLLOW_EP, SVC_IPC_LOOKUP_CLASS_RESP, (int32_t)g_sent[1].request_id, PROC_EP, 0, 0, 0);
    expect(fat_block_event(&g_blk, &ok) == 0, "a refused subscription alone fails nothing");
    expect(fat_block_event(&g_blk, &ok) == &g_op && ok == 0,
           "an enumeration without the disk then fails the request");
    expect(g_op.err == WASMOS_ERR_PROC_PM_NOT_AUTHORIZED, "...with the process manager's code");
    expect(!buffer_live(bid) && fat_block_idle(&g_blk), "nothing is left outstanding");
    g_op.err = 0;
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_ERR &&
               g_op.err == WASMOS_ERR_PROC_PM_NOT_AUTHORIZED,
           "and a later request fails at once, for the same reason");

    unbound_fixture();
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY begun then waits");
    queue(FOLLOW_EP, SVC_IPC_SUBSCRIBE_CLASS_RESP, (int32_t)g_sent[0].request_id, PROC_EP, 0, 0, 0);
    queue(FOLLOW_EP,
          SVC_IPC_ERROR,
          (int32_t)g_sent[1].request_id,
          PROC_EP,
          SVC_IPC_LOOKUP_CLASS_REQ,
          WASMOS_ERR_PROC_PM_CALLER_FSBUF,
          0);
    expect(fat_block_event(&g_blk, &ok) == 0, "the subscription's answer fails nothing");
    expect(fat_block_event(&g_blk, &ok) == &g_op && ok == 0,
           "a refused enumeration fails the request");
    expect(g_op.err == WASMOS_ERR_PROC_PM_CALLER_FSBUF, "...with the process manager's code");
    expect(live_buffers() == 2, "only the request and staging buffers are kept");
}

/* Regression: #673 -- the process manager's refusal reached a request only
 * when one was already waiting. Processed first, it left the layer reporting
 * WASMOS_ERR_BLOCK_DEV_GONE, so which code a failed mount logged depended on
 * whether the refusal or the request came first. */
static void test_a_refusal_before_any_request_fails_the_next_one_with_its_code(void) {
    wasmos_block_descriptor_t desc;
    int ok = 1;

    unbound_fixture();
    g_provider_count = 0;
    queue(FOLLOW_EP,
          SVC_IPC_ERROR,
          (int32_t)g_sent[0].request_id,
          PROC_EP,
          SVC_IPC_SUBSCRIBE_CLASS_REQ,
          WASMOS_ERR_PROC_PM_NOT_AUTHORIZED,
          0);
    queue(FOLLOW_EP, SVC_IPC_LOOKUP_CLASS_RESP, (int32_t)g_sent[1].request_id, PROC_EP, 0, 0, 0);
    expect(fat_block_event(&g_blk, &ok) == 0, "a refused subscription fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does the enumeration, with nothing waiting");
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_ERR, "an IDENTIFY begun then fails at once");
    expect(g_op.err == WASMOS_ERR_PROC_PM_NOT_AUTHORIZED, "...with the process manager's code");
    expect(live_buffers() == 2 && g_sent_count == 2, "nothing is sent and nothing is kept");

    unbound_fixture();
    queue(FOLLOW_EP, SVC_IPC_SUBSCRIBE_CLASS_RESP, (int32_t)g_sent[0].request_id, PROC_EP, 0, 0, 0);
    queue(FOLLOW_EP,
          SVC_IPC_ERROR,
          (int32_t)g_sent[1].request_id,
          PROC_EP,
          SVC_IPC_LOOKUP_CLASS_REQ,
          WASMOS_ERR_PROC_PM_CALLER_FSBUF,
          0);
    expect(fat_block_event(&g_blk, &ok) == 0, "the subscription's answer fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does a refused enumeration, yet");
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_ERR, "an IDENTIFY begun then fails at once");
    expect(g_op.err == WASMOS_ERR_PROC_PM_CALLER_FSBUF, "...with the process manager's code");

    /* The refusals still queued when the request begins are read by it. */
    unbound_fixture();
    queue(FOLLOW_EP, SVC_IPC_SUBSCRIBE_CLASS_RESP, (int32_t)g_sent[0].request_id, PROC_EP, 0, 0, 0);
    queue(FOLLOW_EP,
          SVC_IPC_ERROR,
          (int32_t)g_sent[1].request_id,
          PROC_EP,
          SVC_IPC_LOOKUP_CLASS_REQ,
          WASMOS_ERR_PROC_PM_CALLER_FSBUF,
          0);
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_ERR, "so does one that reads the refusal");
    expect(g_op.err == WASMOS_ERR_PROC_PM_CALLER_FSBUF, "...with the same code");
}

/* Regression: #673 -- an enumeration can name a provider that has ended since:
 * its REMOVE and its successor's ADD are still to come. Binding to it lent the
 * request buffer to nobody and failed bring-up for good. */
static void test_an_enumerated_server_that_has_ended_is_not_bound(void) {
    wasmos_block_descriptor_t desc;
    int ok = 0;
    unbound_fixture();
    g_live_server = -1;
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY begun then waits");
    pm_answers_follow();
    expect(fat_block_event(&g_blk, &ok) == 0, "the subscription's answer fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does an enumeration naming an ended server");
    expect(g_sent_count == 2 && g_grant_count == 0, "which is sent and lent nothing");
    expect(!fat_block_idle(&g_blk) && !fat_block_holding(&g_blk), "the IDENTIFY waits on, untimed");
    queue(FOLLOW_EP,
          SVC_IPC_CLASS_EVENT,
          0,
          PROC_EP,
          SVC_CLASS_EVENT_REMOVE,
          (int32_t)TARGET,
          SERVER_EP);
    successor_registers();
    expect(fat_block_event(&g_blk, &ok) == 0, "its REMOVE fails nothing");
    expect(fat_block_event(&g_blk, &ok) == 0, "nor does the successor's ADD");
    expect(g_sent_count == 3 && g_sent[2].type == BLOCK_IPC_IDENTIFY_REQ &&
               (int32_t)g_sent[2].destination == SUCCESSOR_EP,
           "and the IDENTIFY is sent to the successor");
    queue(REPLY_EP,
          BLOCK_IPC_IDENTIFY_RESP,
          (int32_t)g_sent[2].request_id,
          SUCCESSOR_EP,
          0,
          (int32_t)sizeof(desc),
          0);
    expect(fat_block_complete(&g_blk, &ok) == &g_op && ok == 1, "whose reply completes the op");
}

/* The same for a bound layer: an ADD naming an endpoint that has ended since
 * leaves the request held, its window running, for the provider after it. */
static void test_an_announced_successor_that_has_ended_is_not_bound(void) {
    int ok = 0;
    following_fixture();
    expect(fat_need_sector(&g_blk, 5u) == FAT_R_WAIT, "a read is submitted");
    server_ends(1);
    expect(fat_block_complete(&g_blk, &ok) == 0, "the hangup holds it");
    expect(fat_block_event(&g_blk, &ok) == 0, "the REMOVE behind it fails nothing");
    queue(FOLLOW_EP,
          SVC_IPC_CLASS_EVENT,
          0,
          PROC_EP,
          SVC_CLASS_EVENT_ADD,
          (int32_t)TARGET,
          SUCCESSOR_EP);
    expect(fat_block_event(&g_blk, &ok) == 0, "an ADD naming an ended instance fails nothing");
    expect(g_sent_count == 1 && fat_block_holding(&g_blk), "the read stays held, unsent");
    g_live_server = SUCCESSOR_EP + 1;
    queue(FOLLOW_EP,
          SVC_IPC_CLASS_EVENT,
          0,
          PROC_EP,
          SVC_CLASS_EVENT_ADD,
          (int32_t)TARGET,
          SUCCESSOR_EP + 1);
    expect(fat_block_event(&g_blk, &ok) == 0, "the next instance's ADD fails nothing");
    expect(g_sent_count == 2 && (int32_t)g_sent[1].destination == SUCCESSOR_EP + 1,
           "and the read is resent to it");
}

/* With no subscription there is no ADD to wait for, so an enumerated server
 * that has ended leaves the disk unfindable. */
static void test_an_ended_first_server_with_no_subscription_fails_the_request(void) {
    wasmos_block_descriptor_t desc;
    int ok = 1;
    unbound_fixture();
    g_live_server = -1;
    expect(fat_block_identify(&g_blk, &desc) == FAT_R_WAIT, "an IDENTIFY begun then waits");
    queue(FOLLOW_EP,
          SVC_IPC_ERROR,
          (int32_t)g_sent[0].request_id,
          PROC_EP,
          SVC_IPC_SUBSCRIBE_CLASS_REQ,
          WASMOS_ERR_PROC_PM_NOT_AUTHORIZED,
          0);
    queue(FOLLOW_EP, SVC_IPC_LOOKUP_CLASS_RESP, (int32_t)g_sent[1].request_id, PROC_EP, 1, 0, 0);
    expect(fat_block_event(&g_blk, &ok) == 0, "a refused subscription alone fails nothing");
    expect(fat_block_event(&g_blk, &ok) == &g_op && ok == 0,
           "an enumeration naming an ended server then fails the request");
    expect(g_op.err == WASMOS_ERR_PROC_PM_NOT_AUTHORIZED, "...with the process manager's code");
}

int main(void) {
    test_a_read_is_sent_to_the_server_and_completes();
    test_a_read_in_flight_when_its_server_ends_fails_gone();
    test_a_read_after_its_server_ended_is_not_sent();
    test_a_failed_write_leaves_the_next_write_to_be_sent();
    test_the_successor_is_lent_the_request_buffer_and_served();
    test_a_read_drains_queued_events_before_failing();
    test_a_read_in_flight_when_its_server_ends_is_resent_to_the_successor();
    test_a_read_with_no_successor_yet_is_held_until_one_registers();
    test_a_remove_holds_a_read_in_flight();
    test_the_hangup_and_the_remove_hold_a_read_once();
    test_a_stale_reply_after_a_rebind_is_dropped();
    test_a_held_direct_read_is_resent_with_a_grant_to_the_successor();
    test_a_refused_direct_read_completes_moving_nothing();
    test_a_held_write_is_resent_and_completes_once();
    test_a_hold_with_no_successor_ends_gone();
    test_a_flush_names_the_disk_and_keeps_the_cached_sector();
    test_a_failed_flush_leaves_the_next_flush_to_be_sent();
    test_a_held_flush_is_resent_to_the_successor();
    test_an_identify_names_the_disk_and_lands_the_descriptor();
    test_a_failed_identify_names_its_failure();
    test_a_held_identify_is_resent_with_the_buffer_lent_to_the_successor();
    test_a_held_identify_whose_server_never_returns_ends_gone();
    test_a_request_before_the_server_is_known_waits_for_the_enumeration();
    test_a_server_that_registers_after_the_enumeration_is_bound_by_its_add();
    test_an_enumeration_naming_the_bound_server_sends_nothing_twice();
    test_a_disk_that_can_never_be_found_fails_the_waiting_request();
    test_a_refusal_before_any_request_fails_the_next_one_with_its_code();
    test_an_enumerated_server_that_has_ended_is_not_bound();
    test_an_announced_successor_that_has_ended_is_not_bound();
    test_an_ended_first_server_with_no_subscription_fails_the_request();
    printf("test_fat_block: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
