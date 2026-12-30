/* test_fs_manager_read_path.c - a READ_PATH's outcome from its READ's answer
 * and the client's answer with it (fs_manager_read_path.h): the bytes read,
 * 0 to the requested capacity, are a success answered FS_IPC_RESP with the
 * count in reply[0]; a count past the capacity is WASMOS_ERR_FS_RANGE; a
 * backend's refusal is relayed with its own code.
 *
 * src/services/fs_manager/fs_manager_read_path.c and fs_manager_sink.c are
 * the only sources linked in; the sink's send, complete and live operations
 * are stubs that record their calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fs_manager_read_path.h"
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
    int32_t type, a0;
    int completes;
    int32_t status;
    uint32_t reply0;
    const void* result;
    uint32_t length;
} rec_t;

static rec_t g_rec;

static int32_t stub_send(void* user, int32_t endpoint, int32_t type, int32_t request_id, int32_t a0,
                         int32_t a1, int32_t a2, int32_t a3) {
    rec_t* r = user;
    (void)endpoint;
    (void)request_id;
    (void)a1;
    (void)a2;
    (void)a3;
    r->sends++;
    r->type = type;
    r->a0 = a0;
    return 0;
}

static int32_t stub_complete(void* user, wasmos_sys_chan_req_ref_t ref, int32_t status,
                             const uint32_t reply[4], const void* result, uint32_t length) {
    rec_t* r = user;
    (void)ref;
    r->completes++;
    r->status = status;
    r->reply0 = reply[0];
    r->result = result;
    r->length = length;
    return 0;
}

static int32_t stub_live(void* user, wasmos_sys_chan_req_ref_t ref) {
    (void)user;
    (void)ref;
    return 1;
}

static const fsmgr_sink_ops_t g_ops = {stub_send, stub_complete, stub_live, &g_rec};

#define READ_CAP 4096

static void reset(void) {
    memset(&g_rec, 0, sizeof(g_rec));
    g_rec.status = 1;
    g_rec.reply0 = 0xffffffffu;
    g_rec.length = 0xffffffffu;
}

static fsmgr_reply_sink_t chan_sink(void) {
    wasmos_sys_chan_req_ref_t ref;
    ref.index = 3;
    ref.generation = 1;
    return fsmgr_sink_chan(ref, 5);
}

/* Regression: #1241 -- a READ_PATH of an existing empty file failed with
 * fs.RANGE: the READ step took the backend's answer of 0 bytes for a count
 * outside the requested capacity, and the answer treated a result of 0 as a
 * failure. A client reading an emptied file (the vt's /boot/system/keyboard)
 * was told the read failed instead of getting a file of 0 bytes. */
static void test_an_empty_file_is_a_read_of_0_bytes(void) {
    const int32_t outcome = fsmgr_read_path_outcome(FS_IPC_RESP, 0, READ_CAP);
    CHECK(outcome == 0, "a READ answering 0 bytes is an outcome of 0 bytes");

    reset();
    fsmgr_reply_sink_t ipc = fsmgr_sink_ipc(40, 7, 5);
    CHECK(fsmgr_read_path_answer(&g_ops, &ipc, outcome) == 0, "the IPC client is answered");
    CHECK(g_rec.sends == 1 && g_rec.type == FS_IPC_RESP && g_rec.a0 == 0,
          "with FS_IPC_RESP and 0 bytes in arg0, not FS_IPC_ERROR");

    reset();
    fsmgr_reply_sink_t chan = chan_sink();
    CHECK(fsmgr_read_path_answer(&g_ops, &chan, outcome) == 0, "the channel client is answered");
    CHECK(g_rec.completes == 1 && g_rec.status == 0 && g_rec.reply0 == 0u && g_rec.length == 0u,
          "with status 0, reply[0] 0 and no result bytes");
}

/* A file that fits is answered with its length; on a channel, the bytes the
 * backend placed in the request's target are reported (result NULL). */
static void test_a_count_within_the_capacity_is_the_answer(void) {
    CHECK(fsmgr_read_path_outcome(FS_IPC_RESP, 17, READ_CAP) == 17, "17 bytes read");
    CHECK(fsmgr_read_path_outcome(FS_IPC_RESP, READ_CAP, READ_CAP) == READ_CAP,
          "a file filling the capacity is a full read");

    reset();
    fsmgr_reply_sink_t ipc = fsmgr_sink_ipc(40, 7, 5);
    (void)fsmgr_read_path_answer(&g_ops, &ipc, 17);
    CHECK(g_rec.sends == 1 && g_rec.type == FS_IPC_RESP && g_rec.a0 == 17,
          "FS_IPC_RESP with the count in arg0");

    reset();
    fsmgr_reply_sink_t chan = chan_sink();
    (void)fsmgr_read_path_answer(&g_ops, &chan, 17);
    CHECK(g_rec.completes == 1 && g_rec.status == 0 && g_rec.reply0 == 17u && g_rec.result == 0 &&
              g_rec.length == 17u,
          "status 0, reply[0] the count, the target's 17 bytes reported");
}

/* A backend that reports more bytes than it was asked for is out of range. */
static void test_a_count_past_the_capacity_is_out_of_range(void) {
    const int32_t outcome = fsmgr_read_path_outcome(FS_IPC_RESP, READ_CAP + 1, READ_CAP);
    CHECK(outcome == WASMOS_ERR_FS_RANGE, "more than the capacity is fs.RANGE");

    reset();
    fsmgr_reply_sink_t ipc = fsmgr_sink_ipc(40, 7, 5);
    (void)fsmgr_read_path_answer(&g_ops, &ipc, outcome);
    CHECK(g_rec.sends == 1 && g_rec.type == FS_IPC_ERROR && g_rec.a0 == WASMOS_ERR_FS_RANGE,
          "answered FS_IPC_ERROR carrying fs.RANGE");
}

/* A backend's refusal is relayed with its own code; an answer that is neither
 * a response nor a refusal is BACKEND_IPC. */
static void test_a_refusal_keeps_its_code(void) {
    CHECK(fsmgr_read_path_outcome(FS_IPC_ERROR, WASMOS_ERR_FS_IO, READ_CAP) == WASMOS_ERR_FS_IO,
          "the backend's code is the outcome");
    CHECK(fsmgr_read_path_outcome(FS_IPC_RESP, WASMOS_ERR_FS_IO, READ_CAP) == WASMOS_ERR_FS_IO,
          "a negative count is the code it carries");
    CHECK(fsmgr_read_path_outcome(FS_IPC_ERROR, 0, READ_CAP) == WASMOS_ERR_FS_BACKEND_IPC,
          "an error answer without a code is BACKEND_IPC");

    reset();
    fsmgr_reply_sink_t chan = chan_sink();
    (void)fsmgr_read_path_answer(&g_ops, &chan, WASMOS_ERR_FS_IO);
    CHECK(g_rec.completes == 1 && g_rec.status == WASMOS_ERR_FS_IO && g_rec.length == 0u,
          "the channel request completes with the code and no result");
}

int main(void) {
    test_an_empty_file_is_a_read_of_0_bytes();
    test_a_count_within_the_capacity_is_the_answer();
    test_a_count_past_the_capacity_is_out_of_range();
    test_a_refusal_keeps_its_code();
    printf("test_fs_manager_read_path: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
