/* test_libc_fs.c - the filesystem exchange behind libc's file calls
 * (src/libc/src/unistd.c), against a scripted fs-manager.
 *
 * unistd.c is compiled on the host with its POSIX names renamed (-Dopen=
 * libc_open ...; tests/unit/BUILD.py), so the harness keeps the host's own,
 * and the host calls it reaches are defined here. The fake kernel holds one
 * queue per endpoint. A send to FS_EP is answered by the fake fs-manager as
 * the case scripts it: at once, or only once the caller waits for the answer
 * (a park on a select set or a blocking receive), which is where a real
 * fs-manager on another CPU would answer. A wait that nothing can end answers
 * NOTHING_WILL_COME, so a caller that keeps waiting ends the case instead of
 * hanging the suite.
 *
 * The kernel side of a server's end follows docs/architecture/09-process-and-
 * ipc.md, "Peer Hangup": when the fake fs-manager ends, WASMOS_IPC_HANGUP
 * naming FS_EP reaches the reply endpoint only if that endpoint awaits FS_EP
 * (ipc_peer_await) or fs-manager had sent to it before.
 *
 * Regression: #673 -- every libc file call was a synchronous exchange: a send,
 * then a blocking receive on libc's reply endpoint that skipped every message
 * but the reply. A file call therefore waited in a receive rather than on an
 * event loop, and an fs-manager that ended while a request was outstanding
 * left the call waiting for a reply that could not come (its hangup was
 * skipped as "another request's reply"). The exchange is a future settled by
 * libc's own event loop: the call parks on the loop's select set, and the
 * hangup rejects the request with WASMOS_PEER_GONE.
 *
 * The parity cases (CLIENT_INFLIGHT retried, a stale reply skipped, the packed
 * code of an error reply relayed, a full queue retried) pin what the exchange
 * already guaranteed (#653, #656) and must keep. WASMOS_ERR_FS_CLIENT_INFLIGHT
 * is the one retryable fs code and WASMOS_ERR_FS_BUSY is final
 * (docs/architecture/33-completion-ports.md, "Plain IPC").
 *
 * Regression: #817 -- a send that failed because fs-manager had ended (between
 * the await and the send, or before a CLIENT_INFLIGHT resend) was reported as
 * WASMOS_ERR_FS_BACKEND_IPC, though unistd.h and doc 14 promise
 * WASMOS_PEER_GONE for an fs-manager that has ended.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fcntl.h"
#include "unistd.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos_driver_abi.h"
#include "test_shuffle.h"

#define FS_EP 11
/* The endpoint a restarted fs-manager registers. */
#define FS_EP_RESTARTED 13
#define REPLY_EP 12
#define FD 3
#define QUEUE_MAX 32
/* The source of a kernel-owed message (IPC_ENDPOINT_NONE, src/kernel/include/ipc.h). */
#define KERNEL_SOURCE 0xFFFFFFFFu
/* What a wait answers when nothing can end it. */
#define NOTHING_WILL_COME WASMOS_ERR_LIBSYS_NO_REPLY

/* ---------------------------------------------------------- fake kernel */

typedef struct {
    int32_t endpoint;
    wasmos_ipc_message_t msgs[QUEUE_MAX];
    int head;
    int count;
} queue_t;

/* REPLY_EP's queue: the only endpoint the code under test creates. */
static queue_t g_reply;

/* How the fake fs-manager answers each request. */
typedef enum {
    FS_ANSWER_OK,                 /* FS_IPC_RESP, arg0 = g_answer_arg0 */
    FS_ANSWER_NOT_FOUND,          /* FS_IPC_ERROR carrying WASMOS_ERR_FS_NOT_FOUND */
    FS_ANSWER_INFLIGHT_TWICE,     /* CLIENT_INFLIGHT to the first two requests, then OK */
    FS_ANSWER_BUSY,               /* BUSY to every request */
    FS_ANSWER_STALE_FIRST,        /* an answer under another request id, then OK */
    FS_ANSWER_ENDS,               /* no answer: fs-manager ends with the request outstanding */
    FS_ANSWER_FULL_TWICE,         /* the first two sends find fs-manager's queue full, then OK */
    FS_ANSWER_FULL_ALWAYS,        /* every send finds fs-manager's queue full */
    FS_ANSWER_ENDS_AT_SEND,       /* fs-manager ends between the await and the send */
    FS_ANSWER_INFLIGHT_THEN_ENDS, /* CLIENT_INFLIGHT, then fs-manager ends before the resend */
} fs_answer_t;

static fs_answer_t g_answer;
/* fs-manager's endpoint as the process manager knows it (wasmos_fs_endpoint). */
static int32_t g_fs_ep;
/* The answer is held until the caller waits for it (a park or a blocking
 * receive), as a server on another CPU answers while the caller sleeps. */
static int g_answer_on_wait;
static wasmos_ipc_message_t g_held;
static int g_holding;
static int g_fs_ended;
static int32_t g_answer_arg0;
static int g_fs_requests;
static int g_full_sends;
static int g_yields;
/* fs-manager has sent to REPLY_EP, so its end is owed there regardless of an await. */
static int g_fs_sent_before;
/* The endpoint REPLY_EP awaits (ipc_peer_await), -1 for none. */
static int32_t g_awaited;
static int32_t g_peer_await_rc;
/* How the caller waited: blocking receives and select-set parks. */
static int g_blocking_recvs;
static int g_select_parks;
static int g_select_sets;

static void fake_reset(fs_answer_t answer, int on_wait) {
    memset(&g_reply, 0, sizeof(g_reply));
    g_reply.endpoint = REPLY_EP;
    g_answer = answer;
    g_fs_ep = FS_EP;
    g_answer_on_wait = on_wait;
    g_holding = 0;
    g_fs_ended = 0;
    g_answer_arg0 = 0;
    g_fs_requests = 0;
    g_full_sends = 0;
    g_yields = 0;
    g_fs_sent_before = 0;
    g_awaited = -1;
    g_peer_await_rc = 0;
    g_blocking_recvs = 0;
    g_select_parks = 0;
}

static void queue_push(queue_t* q, const wasmos_ipc_message_t* m) {
    if (q->count < QUEUE_MAX) {
        q->msgs[(q->head + q->count) % QUEUE_MAX] = *m;
        q->count++;
    }
}

static int queue_take(queue_t* q, wasmos_ipc_message_t* out) {
    if (q->count == 0) {
        return 0;
    }
    *out = q->msgs[q->head];
    q->head = (q->head + 1) % QUEUE_MAX;
    q->count--;
    return 1;
}

/* fs-manager's message to REPLY_EP. */
static void fs_reply(int32_t type, int32_t request_id, int32_t arg0) {
    wasmos_ipc_message_t m;
    memset(&m, 0, sizeof(m));
    m.type = (uint32_t)type;
    m.request_id = (uint32_t)request_id;
    m.arg0 = (uint32_t)arg0;
    m.source = (uint32_t)g_fs_ep;
    m.destination = REPLY_EP;
    queue_push(&g_reply, &m);
    g_fs_sent_before = 1;
}

static void fs_end(void);

/* fs-manager's answer to the request `req`, by g_answer. */
static void fs_answer(const wasmos_ipc_message_t* req) {
    const int32_t id = (int32_t)req->request_id;
    switch (g_answer) {
    case FS_ANSWER_NOT_FOUND:
        fs_reply(FS_IPC_ERROR, id, WASMOS_ERR_FS_NOT_FOUND);
        return;
    case FS_ANSWER_INFLIGHT_TWICE:
        if (g_fs_requests <= 2) {
            fs_reply(FS_IPC_ERROR, id, WASMOS_ERR_FS_CLIENT_INFLIGHT);
            return;
        }
        break;
    case FS_ANSWER_BUSY:
        fs_reply(FS_IPC_ERROR, id, WASMOS_ERR_FS_BUSY);
        return;
    case FS_ANSWER_STALE_FIRST:
        fs_reply(FS_IPC_ERROR, id + 1000, WASMOS_ERR_FS_IO);
        break;
    case FS_ANSWER_ENDS:
        return;
    case FS_ANSWER_INFLIGHT_THEN_ENDS:
        fs_reply(FS_IPC_ERROR, id, WASMOS_ERR_FS_CLIENT_INFLIGHT);
        fs_end();
        return;
    default:
        break;
    }
    fs_reply(FS_IPC_RESP, id, g_answer_arg0);
}

/* fs-manager ends. Its hangup is owed to REPLY_EP when REPLY_EP awaits it or it
 * had sent there (doc 09, "Peer Hangup"). */
static void fs_end(void) {
    wasmos_ipc_message_t m;
    g_fs_ended = 1;
    if (g_awaited != FS_EP && !g_fs_sent_before) {
        return;
    }
    memset(&m, 0, sizeof(m));
    m.type = WASMOS_IPC_HANGUP;
    m.source = KERNEL_SOURCE;
    m.destination = REPLY_EP;
    m.arg0 = (uint32_t)g_fs_ep;
    queue_push(&g_reply, &m);
}

/* fs-manager is registered again at `ep`: alive, its hangup not owed yet. */
static void fs_restart(int32_t ep) {
    g_fs_ep = ep;
    g_fs_ended = 0;
    g_fs_sent_before = 0;
    g_awaited = -1;
}

/* What happens while the caller waits on REPLY_EP: a held answer is sent, or
 * fs-manager ends. */
static void caller_waits(void) {
    if (g_holding) {
        g_holding = 0;
        fs_answer(&g_held);
    } else if (g_answer == FS_ANSWER_ENDS && !g_fs_ended) {
        fs_end();
    }
}

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    wasmos_ipc_message_t m;
    if (dest != g_fs_ep) {
        return WASMOS_NOENT;
    }
    if (g_answer == FS_ANSWER_ENDS_AT_SEND && !g_fs_ended) {
        fs_end();
    }
    if (g_fs_ended) {
        return WASMOS_NOENT;
    }
    if ((g_answer == FS_ANSWER_FULL_TWICE && g_full_sends < 2) ||
        g_answer == FS_ANSWER_FULL_ALWAYS) {
        g_full_sends++;
        return WASMOS_FULL;
    }
    memset(&m, 0, sizeof(m));
    m.type = (uint32_t)type;
    m.request_id = (uint32_t)request_id;
    m.source = (uint32_t)src;
    m.destination = (uint32_t)dest;
    m.arg0 = (uint32_t)a0;
    m.arg1 = (uint32_t)a1;
    m.arg2 = (uint32_t)a2;
    m.arg3 = (uint32_t)a3;
    g_fs_requests++;
    if (g_answer_on_wait || g_answer == FS_ANSWER_ENDS) {
        g_held = m;
        g_holding = g_answer != FS_ANSWER_ENDS;
        return 0;
    }
    fs_answer(&m);
    return 0;
}

int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    if (endpoint != REPLY_EP) {
        return WASMOS_NOENT;
    }
    g_blocking_recvs++;
    if (g_reply.count == 0) {
        caller_waits();
    }
    return queue_take(&g_reply, out) ? 1 : NOTHING_WILL_COME;
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    if (endpoint != REPLY_EP) {
        return 0;
    }
    return queue_take(&g_reply, out);
}

int32_t wasmos_ipc_create_endpoint(void) {
    return REPLY_EP;
}

int32_t wasmos_fs_endpoint(void) {
    return g_fs_ep;
}

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    if (g_peer_await_rc != 0) {
        return g_peer_await_rc;
    }
    if (awaited != g_fs_ep || g_fs_ended) {
        return WASMOS_NOENT;
    }
    if (waiter == REPLY_EP) {
        g_awaited = awaited;
    }
    return 0;
}

int32_t wasmos_ipc_select_create(void) {
    return ++g_select_sets;
}

int32_t wasmos_ipc_select_add(int32_t sel, int32_t endpoint) {
    (void)sel;
    return endpoint == REPLY_EP ? 0 : WASMOS_NOENT;
}

int32_t wasmos_ipc_select_destroy(int32_t sel) {
    (void)sel;
    return 0;
}

int32_t wasmos_ipc_select_wait(int32_t sel) {
    (void)sel;
    g_select_parks++;
    if (g_reply.count == 0) {
        caller_waits();
    }
    return g_reply.count > 0 ? REPLY_EP : NOTHING_WILL_COME;
}

int32_t wasmos_ipc_select_wait_timeout(int32_t sel, int32_t timeout_ms) {
    (void)timeout_ms;
    return wasmos_ipc_select_wait(sel);
}

int32_t wasmos_ipc_select_wait_recv(int32_t sel, int32_t endpoint, wasmos_ipc_message_t* out,
                                    int32_t len, int32_t timeout_ms) {
    (void)len;
    (void)timeout_ms;
    (void)sel;
    g_select_parks++;
    if (g_reply.count == 0) {
        caller_waits();
    }
    if (g_reply.count == 0) {
        return NOTHING_WILL_COME;
    }
    return endpoint == REPLY_EP && queue_take(&g_reply, out) ? 1 : 0;
}

/* The loop here takes no doorbell and arms no timer: a notification endpoint
 * is never raised and the clock never has to move. */
int32_t wasmos_ipc_notification_take(int32_t endpoint) {
    (void)endpoint;
    return 0;
}
int32_t wasmos_sched_ticks(void) {
    return 0;
}

int32_t wasmos_sched_yield(void) {
    g_yields++;
    return 0;
}

int32_t wasmos_xfer_buffer_size(void) {
    return 4096;
}

int32_t wasmos_xfer_buffer_acquire(int32_t size) {
    (void)size;
    return 7;
}

int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    (void)grantee;
    (void)buffer_id;
    (void)flags;
    return 1;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)buffer_id;
    (void)src;
    (void)len;
    (void)offset;
    return 0;
}

int32_t wasmos_xfer_buffer_read(int32_t buffer_id, void* dst, int32_t len, int32_t offset) {
    (void)buffer_id;
    (void)offset;
    memset(dst, 'x', (size_t)len);
    return 0;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    return 0;
}

int32_t wasmos_console_read(int32_t ptr, int32_t len) {
    (void)ptr;
    (void)len;
    return 0;
}

int32_t wasmos_console_write(int32_t ptr, int32_t len) {
    (void)ptr;
    return len;
}

int32_t wasmos_sched_sleep_ms(int32_t ms) {
    (void)ms;
    return 0;
}

/* ---------------------------------------------------------------- cases */

/* Regression: #673. fs-manager ends while a close is outstanding: the call
 * returns WASMOS_PEER_GONE instead of waiting for an answer that cannot come. */
static int test_a_server_that_ends_rejects_the_request(void) {
    fake_reset(FS_ANSWER_ENDS, 1);
    if (close(FD) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    if (g_fs_requests != 1) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #673. An fs-manager that has already ended is reported as gone
 * before anything is sent. */
static int test_a_server_already_gone_is_peer_gone(void) {
    fake_reset(FS_ANSWER_OK, 0);
    g_peer_await_rc = WASMOS_NOENT;
    if (close(FD) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    if (g_fs_requests != 0) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #673. The answer that comes while the caller waits settles the
 * call, and the caller waits by parking on its loop's select set, never in a
 * blocking receive on the reply endpoint. */
static int test_the_call_waits_on_its_loop(void) {
    fake_reset(FS_ANSWER_OK, 1);
    g_answer_arg0 = 0;
    if (close(FD) != 0) {
        return __LINE__;
    }
    if (g_blocking_recvs != 0) {
        return __LINE__;
    }
    if (g_select_parks < 1) {
        return __LINE__;
    }
    return 0;
}

/* A multi-chunk read, every answer arriving while the caller waits, returns
 * the bytes of every chunk. */
static int test_a_read_runs_one_exchange_per_chunk(void) {
    static char buf[10000];
    fake_reset(FS_ANSWER_OK, 1);
    g_answer_arg0 = 4096;
    if (read(FD, buf, 8192) != 8192) {
        return __LINE__;
    }
    if (g_fs_requests != 2 || buf[0] != 'x' || buf[8191] != 'x') {
        return __LINE__;
    }
    return 0;
}

/* The packed code of an error reply is what the call returns. */
static int test_an_error_reply_names_its_code(void) {
    fake_reset(FS_ANSWER_NOT_FOUND, 0);
    if (open("/missing", O_RDONLY) != WASMOS_ERR_FS_NOT_FOUND) {
        return __LINE__;
    }
    fake_reset(FS_ANSWER_NOT_FOUND, 1);
    if (open("/missing", O_RDONLY) != WASMOS_ERR_FS_NOT_FOUND) {
        return __LINE__;
    }
    return 0;
}

/* CLIENT_INFLIGHT says nothing about the request: it is sent again, a yield
 * apart. */
static int test_client_inflight_is_retried_until_answered(void) {
    fake_reset(FS_ANSWER_INFLIGHT_TWICE, 0);
    g_answer_arg0 = FD;
    if (open("/file", O_RDONLY) != FD) {
        return __LINE__;
    }
    if (g_fs_requests != 3 || g_yields < 2) {
        return __LINE__;
    }
    return 0;
}

/* BUSY is final: the request is sent once and the call fails with it. */
static int test_busy_is_final(void) {
    fake_reset(FS_ANSWER_BUSY, 0);
    if (close(FD) != WASMOS_ERR_FS_BUSY) {
        return __LINE__;
    }
    if (g_fs_requests != 1) {
        return __LINE__;
    }
    return 0;
}

/* An answer carrying another request's id is a leftover and settles nothing. */
static int test_a_reply_for_another_request_is_skipped(void) {
    fake_reset(FS_ANSWER_STALE_FIRST, 0);
    if (close(FD) != 0) {
        return __LINE__;
    }
    if (g_fs_requests != 1) {
        return __LINE__;
    }
    return 0;
}

/* A full fs-manager queue is retried rather than failing the call. */
static int test_a_full_queue_is_retried(void) {
    fake_reset(FS_ANSWER_FULL_TWICE, 0);
    if (close(FD) != 0) {
        return __LINE__;
    }
    if (g_full_sends != 2 || g_fs_requests != 1) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #817. fs-manager ends between the await and the send: the
 * send's failure is WASMOS_PEER_GONE, as for an fs-manager that ends after
 * the send, not WASMOS_ERR_FS_BACKEND_IPC. */
static int test_a_server_that_ends_before_the_send_is_peer_gone(void) {
    fake_reset(FS_ANSWER_ENDS_AT_SEND, 0);
    if (close(FD) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    if (g_fs_requests != 0) {
        return __LINE__;
    }
    return 0;
}

/* Regression: #817. fs-manager answers CLIENT_INFLIGHT and ends before the
 * resend: the resend's failure is WASMOS_PEER_GONE. */
static int test_a_server_that_ends_during_an_inflight_resend_is_peer_gone(void) {
    fake_reset(FS_ANSWER_INFLIGHT_THEN_ENDS, 0);
    if (close(FD) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    if (g_fs_requests != 1) {
        return __LINE__;
    }
    fake_reset(FS_ANSWER_INFLIGHT_THEN_ENDS, 1);
    if (close(FD) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    return 0;
}

/* After fs-manager ended, a later call is WASMOS_PEER_GONE without a send;
 * once fs-manager is registered again, a call reaches the new one. */
static int test_a_call_after_the_server_ended(void) {
    fake_reset(FS_ANSWER_ENDS, 1);
    if (close(FD) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    g_answer = FS_ANSWER_OK;
    if (close(FD) != WASMOS_PEER_GONE || g_fs_requests != 1) {
        return __LINE__;
    }
    fs_restart(FS_EP_RESTARTED);
    g_answer_arg0 = FD;
    if (open("/file", O_RDONLY) != FD || g_fs_requests != 2) {
        return __LINE__;
    }
    if (g_awaited != FS_EP_RESTARTED) {
        return __LINE__;
    }
    return 0;
}

/* A queue that stays full fails the call once WASMOS_SYS_FS_SEND_RETRY_LIMIT
 * sends found it full, with nothing delivered. */
static int test_a_queue_that_stays_full_fails_the_call(void) {
    fake_reset(FS_ANSWER_FULL_ALWAYS, 0);
    if (close(FD) != WASMOS_ERR_FS_BACKEND_IPC) {
        return __LINE__;
    }
    if (g_full_sends != WASMOS_SYS_FS_SEND_RETRY_LIMIT || g_fs_requests != 0) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t k_cases[] = {
        WASMOS_TEST_CASE(test_a_server_that_ends_rejects_the_request),
        WASMOS_TEST_CASE(test_a_server_already_gone_is_peer_gone),
        WASMOS_TEST_CASE(test_the_call_waits_on_its_loop),
        WASMOS_TEST_CASE(test_a_read_runs_one_exchange_per_chunk),
        WASMOS_TEST_CASE(test_an_error_reply_names_its_code),
        WASMOS_TEST_CASE(test_client_inflight_is_retried_until_answered),
        WASMOS_TEST_CASE(test_busy_is_final),
        WASMOS_TEST_CASE(test_a_reply_for_another_request_is_skipped),
        WASMOS_TEST_CASE(test_a_full_queue_is_retried),
        WASMOS_TEST_CASE(test_a_server_that_ends_before_the_send_is_peer_gone),
        WASMOS_TEST_CASE(test_a_server_that_ends_during_an_inflight_resend_is_peer_gone),
        WASMOS_TEST_CASE(test_a_call_after_the_server_ended),
        WASMOS_TEST_CASE(test_a_queue_that_stays_full_fails_the_call),
    };
    return wasmos_test_run_all(k_cases, sizeof(k_cases) / sizeof(k_cases[0]));
}
