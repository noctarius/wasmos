/* test_fs_manager_sink.c — where fs-manager's answer to a request goes
 * (fs_manager_sink.h): an IPC sink answers with one message, a channel sink
 * with one completion, an orphaned IPC sink and a NONE sink with nothing, an
 * orphaned channel sink still with a completion (it frees the handle), and
 * every sink at most once.
 *
 * src/services/fs_manager/fs_manager_sink.c is the only source linked in; the
 * send, complete and live operations are stubs that record their calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fs_manager_sink.h"
#include "wasmos_opcodes.h"
#include "wasmos_status.h"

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

typedef struct {
    int sends;
    int32_t endpoint, type, request_id, a[4];
    int completes;
    wasmos_sys_chan_req_ref_t ref;
    int32_t status;
    uint32_t reply[4];
    const void* result;
    uint32_t length;
    int32_t complete_rc;
    int32_t live; /* what live() answers */
} rec_t;

static rec_t g_rec;

static int32_t stub_send(void* user, int32_t endpoint, int32_t type, int32_t request_id,
                         int32_t a0, int32_t a1, int32_t a2, int32_t a3) {
    rec_t* r = user;
    r->sends++;
    r->endpoint = endpoint;
    r->type = type;
    r->request_id = request_id;
    r->a[0] = a0;
    r->a[1] = a1;
    r->a[2] = a2;
    r->a[3] = a3;
    return 0;
}

static int32_t stub_complete(void* user, wasmos_sys_chan_req_ref_t ref, int32_t status,
                             const uint32_t reply[4], const void* result, uint32_t length) {
    rec_t* r = user;
    r->completes++;
    r->ref = ref;
    r->status = status;
    memcpy(r->reply, reply, sizeof(r->reply));
    r->result = result;
    r->length = length;
    return r->complete_rc;
}

static int32_t stub_live(void* user, wasmos_sys_chan_req_ref_t ref) {
    (void)ref;
    return ((rec_t*)user)->live;
}

static const fsmgr_sink_ops_t g_ops = {stub_send, stub_complete, stub_live, &g_rec};

static void reset(void) {
    memset(&g_rec, 0, sizeof(g_rec));
}

static wasmos_sys_chan_req_ref_t ref_of(uint32_t index, uint32_t generation) {
    wasmos_sys_chan_req_ref_t ref;
    ref.index = index;
    ref.generation = generation;
    return ref;
}

/* An IPC sink answers once, with the response type and the four words. */
static void test_ipc_ok_sends_once(void) {
    reset();
    fsmgr_reply_sink_t s = fsmgr_sink_ipc(40, 7, 3);
    const uint32_t words[4] = {11, 22, 33, 44};
    CHECK(fsmgr_sink_live(&g_ops, &s), "a fresh IPC sink is live");
    CHECK(fsmgr_sink_ok(&g_ops, &s, FS_IPC_RESP, words, 0, 0) == 0, "ok sends");
    CHECK(g_rec.sends == 1 && g_rec.endpoint == 40 && g_rec.type == FS_IPC_RESP &&
              g_rec.request_id == 7,
          "the response goes to the requester with its id");
    CHECK(g_rec.a[0] == 11 && g_rec.a[1] == 22 && g_rec.a[2] == 33 && g_rec.a[3] == 44,
          "the four words travel as arg0..arg3");
    CHECK(s.kind == FSMGR_SINK_NONE, "an answered sink is NONE");
    CHECK(fsmgr_sink_ok(&g_ops, &s, FS_IPC_RESP, words, 0, 0) == WASMOS_ERR_CHAN_CLOSED,
          "a second answer is refused");
    CHECK(g_rec.sends == 1, "and sends nothing");
    CHECK(g_rec.completes == 0, "an IPC sink never completes");
}

/* An IPC refusal is FS_IPC_ERROR carrying the code. */
static void test_ipc_error_sends_fs_error(void) {
    reset();
    fsmgr_reply_sink_t s = fsmgr_sink_ipc(40, 9, 3);
    CHECK(fsmgr_sink_error(&g_ops, &s, WASMOS_ERR_FS_NOT_FOUND) == 0, "error sends");
    CHECK(g_rec.sends == 1 && g_rec.type == FS_IPC_ERROR && g_rec.request_id == 9 &&
              g_rec.a[0] == WASMOS_ERR_FS_NOT_FOUND,
          "FS_IPC_ERROR with the packed code in arg0");
}

/* An orphaned IPC sink delivers nothing and is not live. */
static void test_orphaned_ipc_sends_nothing(void) {
    reset();
    fsmgr_reply_sink_t s = fsmgr_sink_ipc(40, 9, 3);
    s.orphaned = 1;
    CHECK(!fsmgr_sink_live(&g_ops, &s), "an orphaned sink is not live");
    CHECK(fsmgr_sink_error(&g_ops, &s, WASMOS_ERR_FS_NOT_FOUND) == WASMOS_ERR_CHAN_CLOSED,
          "the answer reaches nobody");
    CHECK(g_rec.sends == 0, "nothing is sent");
}

/* A channel sink completes with status 0, the words, and the result. */
static void test_chan_ok_completes(void) {
    reset();
    fsmgr_reply_sink_t s = fsmgr_sink_chan(ref_of(5, 2), 3);
    const uint32_t words[4] = {1, 2, 3, 4};
    static const char bytes[] = "abc";
    CHECK(fsmgr_sink_ok(&g_ops, &s, FS_IPC_RESP, words, bytes, 3) == 0, "ok completes");
    CHECK(g_rec.completes == 1 && g_rec.ref.index == 5 && g_rec.ref.generation == 2,
          "the request handle is completed");
    CHECK(g_rec.status == 0 && g_rec.reply[0] == 1 && g_rec.reply[3] == 4,
          "status 0 and the reply words");
    CHECK(g_rec.result == bytes && g_rec.length == 3, "the result is handed over");
    CHECK(g_rec.sends == 0, "a channel sink never sends");
    CHECK(s.kind == FSMGR_SINK_NONE, "answered once");
}

/* A channel refusal completes with the code and no result. */
static void test_chan_error_completes_without_result(void) {
    reset();
    fsmgr_reply_sink_t s = fsmgr_sink_chan(ref_of(5, 2), 3);
    CHECK(fsmgr_sink_error(&g_ops, &s, WASMOS_ERR_FS_BAD_FD) == 0, "error completes");
    CHECK(g_rec.completes == 1 && g_rec.status == WASMOS_ERR_FS_BAD_FD, "the code is the status");
    CHECK(g_rec.result == 0 && g_rec.length == 0u, "no result");
    CHECK(g_rec.reply[0] == 0 && g_rec.reply[1] == 0, "zero reply words");
}

/* An answer relayed as an FS_IPC_ERROR -- a backend's refusal, arg0 its code --
 * completes a channel request with that code as its status, not as reply
 * words of a success; on IPC it is that FS_IPC_ERROR. */
static void test_a_relayed_fs_error_is_the_status(void) {
    reset();
    fsmgr_reply_sink_t s = fsmgr_sink_chan(ref_of(5, 2), 3);
    const uint32_t words[4] = {(uint32_t)WASMOS_ERR_FS_NOT_FOUND, 0, 0, 0};
    static const char bytes[] = "abc";
    CHECK(fsmgr_sink_ok(&g_ops, &s, FS_IPC_ERROR, words, bytes, 3) == 0, "error completes");
    CHECK(g_rec.completes == 1 && g_rec.status == WASMOS_ERR_FS_NOT_FOUND,
          "the relayed code is the status");
    CHECK(g_rec.result == 0 && g_rec.length == 0u && g_rec.reply[0] == 0,
          "with no result and zero reply words");
    reset();
    fsmgr_reply_sink_t i = fsmgr_sink_ipc(40, 9, 3);
    CHECK(fsmgr_sink_ok(&g_ops, &i, FS_IPC_ERROR, words, 0, 0) == 0, "error sends");
    CHECK(g_rec.sends == 1 && g_rec.type == FS_IPC_ERROR &&
              g_rec.a[0] == WASMOS_ERR_FS_NOT_FOUND,
          "FS_IPC_ERROR with the code in arg0");
}

/* An orphaned channel sink still completes, which frees the handle on the
 * dropped channel; the completion's CLOSED is returned. */
static void test_orphaned_chan_still_completes(void) {
    reset();
    g_rec.complete_rc = WASMOS_ERR_CHAN_CLOSED;
    g_rec.live = 1;
    fsmgr_reply_sink_t s = fsmgr_sink_chan(ref_of(1, 1), 3);
    s.orphaned = 1;
    CHECK(!fsmgr_sink_live(&g_ops, &s), "an orphaned channel sink is not live");
    CHECK(fsmgr_sink_error(&g_ops, &s, WASMOS_ERR_FS_NOT_FOUND) == WASMOS_ERR_CHAN_CLOSED,
          "the completion's CLOSED is returned");
    CHECK(g_rec.completes == 1, "the handle is completed anyway");
}

/* A channel sink is live while its handle is. */
static void test_chan_live_follows_handle(void) {
    reset();
    fsmgr_reply_sink_t s = fsmgr_sink_chan(ref_of(1, 1), 3);
    g_rec.live = 1;
    CHECK(fsmgr_sink_live(&g_ops, &s), "live while the handle is");
    g_rec.live = 0;
    CHECK(!fsmgr_sink_live(&g_ops, &s), "not live once its channel is dropped");
}

/* fs-manager's own request has nobody to answer. */
static void test_none_answers_nobody(void) {
    reset();
    fsmgr_reply_sink_t s = fsmgr_sink_none();
    CHECK(!fsmgr_sink_live(&g_ops, &s), "NONE is not live");
    CHECK(fsmgr_sink_ok(&g_ops, &s, FS_IPC_RESP, 0, 0, 0) == WASMOS_ERR_CHAN_CLOSED,
          "NONE answers nobody");
    CHECK(g_rec.sends == 0 && g_rec.completes == 0, "nothing is sent or completed");
}

int main(void) {
    test_ipc_ok_sends_once();
    test_ipc_error_sends_fs_error();
    test_orphaned_ipc_sends_nothing();
    test_chan_ok_completes();
    test_chan_error_completes_without_result();
    test_orphaned_chan_still_completes();
    test_chan_live_follows_handle();
    test_none_answers_nobody();
    test_a_relayed_fs_error_is_the_status();
    printf("test_fs_manager_sink: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
