/* test_libtls_trust - the system trust load of libtls.wlp's facade
 * (src/libtls/facade/tls_facade.c; wasmos/tls.h): finishing a load before its
 * future settled answers WASMOS_ERR_TLS_PENDING and leaves it in flight, and
 * wasmos_tls_trust_system_cancel, at every stage of a load, leaves no borrow,
 * no buffer and no library allocation behind.
 *
 * The facade is wasm code; it is compiled here for the host with __wasm__
 * defined after wasmos/imports.h, so wasmos/tls.h declares the trust load
 * while the host calls stay plain externs, against stubs of what it calls. The stubs model the
 * contracts the facade relies on: the IPC future record of wasmos/libsys.h (the reply predicate's
 * answer decides the record -- 0 resolves, WASMOS_SYS_IPC_FUTURE_RESENT keeps it waiting, a
 * negative code rejects; a cancel rejects a record in flight and stops its tracking), and the
 * transfer buffers of docs/architecture/12-dma-transfers.md (a release revokes every borrow on the
 * buffer). Each reply the "loop" delivers goes through the predicate only while the record is in
 * flight, as the loop's routing does.
 *
 * Regression: #1058 -- a system trust load whose answer did not come could
 * not be abandoned: nothing stopped its tracking or returned the keyring's
 * grant, the buffer and the library's record of it.
 * Regression: #1060 review -- a retry whose buffer could not be acquired kept
 * the id of the grant the release had revoked, and the cancel unborrowed it.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Library allocations are counted: every load record the facade allocates is
 * freed by the time the load is idle. */
static int g_allocs;
static void* t_malloc(size_t n) {
    void* p = malloc(n);
    if (p != NULL) {
        ++g_allocs;
    }
    return p;
}
static void t_free(void* p) {
    if (p != NULL) {
        --g_allocs;
    }
    free(p);
}
#include "wasmos/imports.h"
#define __wasm__ 1
#define malloc t_malloc
#define free t_free
#include "../../src/libtls/facade/tls_facade.c"
#undef malloc
#undef free

#include "test_shuffle.h"

#define KEYRING_EP 9
#define PROC_EP 7
#define REPLY_EP 5

/* --- the IPC future record (wasmos/libsys.h) --- */

static wasmos_sys_wasm_ipc_future_t* g_record; /* the last record a send used */
static int g_sends;
static int32_t g_last_send_type;
static int32_t g_last_send_dest;
static int g_fail_send_at;     /* the send of this number (1-based) fails, 0 for none */
static int32_t g_fail_send_rc; /* and rejects its record with this code */

bool wasmos_future_poll(const wasmos_future_t* future, int32_t* out_status, uintptr_t* out_value) {
    if (future->state == WASMOS_FUTURE_PENDING) {
        return false;
    }
    if (out_status != NULL) {
        *out_status = future->status;
    }
    if (out_value != NULL) {
        *out_value = future->value;
    }
    return true;
}

/* Settles the future a promise names, once. */
static bool settle(wasmos_promise_t* promise, int32_t status, uintptr_t value) {
    wasmos_future_t* f = promise->future;
    if (f == NULL || f->state != WASMOS_FUTURE_PENDING) {
        return false;
    }
    f->state = status == 0 ? WASMOS_FUTURE_READY : WASMOS_FUTURE_FAILED;
    f->status = status;
    f->value = value;
    return true;
}

bool wasmos_promise_resolve(wasmos_promise_t* promise, uintptr_t value) {
    return settle(promise, 0, value);
}

bool wasmos_promise_reject(wasmos_promise_t* promise, int32_t status) {
    return settle(promise, status, 0);
}

void wasmos_sys_wasm_ipc_future_init(wasmos_sys_wasm_ipc_future_t* operation,
                                     wasmos_sys_wasm_ipc_future_reply_status_fn reply_status,
                                     void* user) {
    memset(operation, 0, sizeof(*operation));
    operation->promise.future = &operation->future;
    operation->reply_status = reply_status;
    operation->user = user;
}

wasmos_future_t* wasmos_sys_wasm_ipc_future_send(wasmos_sys_event_loop_t* loop,
                                                 wasmos_sys_wasm_ipc_future_t* operation,
                                                 int32_t destination_endpoint,
                                                 int32_t source_endpoint, int32_t msg_type,
                                                 int32_t arg0, int32_t arg1, int32_t arg2,
                                                 int32_t arg3, int32_t* out_request_id) {
    (void)source_endpoint;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    if (out_request_id != NULL) {
        *out_request_id = 0;
    }
    operation->loop = loop;
    g_record = operation;
    ++g_sends;
    g_last_send_type = msg_type;
    g_last_send_dest = destination_endpoint;
    if (g_sends == g_fail_send_at) {
        /* A failed send returns the future already rejected (wasmos/libsys.h). */
        (void)wasmos_promise_reject(&operation->promise, g_fail_send_rc);
        return &operation->future;
    }
    operation->active = 1;
    return &operation->future;
}

void wasmos_sys_wasm_ipc_future_cancel(wasmos_sys_wasm_ipc_future_t* operation, int32_t status) {
    if (!operation->active) {
        return;
    }
    operation->active = 0;
    (void)wasmos_promise_reject(&operation->promise, status);
}

const wasmos_ipc_message_t*
wasmos_sys_wasm_ipc_future_reply(const wasmos_sys_wasm_ipc_future_t* operation) {
    return operation == NULL ? NULL : &operation->reply;
}

/* The loop delivers `reply` to the record in flight: the predicate decides
 * it. Returns 0 when it was delivered, 1 when no record was in flight (the
 * loop's default handler takes it). */
static int deliver(int32_t type, int32_t arg0, int32_t arg1, int32_t arg2) {
    wasmos_sys_wasm_ipc_future_t* op = g_record;
    if (op == NULL || !op->active) {
        return 1;
    }
    wasmos_ipc_message_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = type;
    msg.arg0 = arg0;
    msg.arg1 = arg1;
    msg.arg2 = arg2;
    op->reply = msg;
    op->active = 0;
    const int32_t rc = op->reply_status(op->user, &msg);
    if (rc == WASMOS_SYS_IPC_FUTURE_RESENT && op->active) {
        return 0;
    }
    if (rc == 0) {
        (void)wasmos_promise_resolve(&op->promise, (uintptr_t)&op->reply);
    } else {
        (void)wasmos_promise_reject(&op->promise, rc < 0 ? rc : WASMOS_ERR_LIBSYS_BAD_ARGS);
    }
    return 0;
}

/* The keyring ends while the record waits for it: the hangup rejects the
 * record with WASMOS_PEER_GONE (wasmos/libsys.h), and the kernel revokes the
 * keyring's grants, so an unborrow of one answers INACTIVE_BORROW. */
static void keyring_ends(void);

/* --- transfer buffers (docs/architecture/12-dma-transfers.md) --- */

#define MAX_IDS 16
static bool g_buffer_live[MAX_IDS];
static int32_t g_grant_buffer[MAX_IDS]; /* buffer of each live grant, -1 for none */
static int g_unborrows;
static int g_acquires;
static int g_fail_acquire_at;     /* the acquire of this number (1-based) fails, 0 for none */
static int32_t g_unborrow_answer; /* what the next unborrow answers */

static int live_buffers(void) {
    int n = 0;
    for (int i = 0; i < MAX_IDS; ++i) {
        n += g_buffer_live[i];
    }
    return n;
}

static int live_grants(void) {
    int n = 0;
    for (int i = 0; i < MAX_IDS; ++i) {
        n += g_grant_buffer[i] >= 0;
    }
    return n;
}

int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    if (++g_acquires == g_fail_acquire_at) {
        return WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED;
    }
    for (int32_t i = 1; i < MAX_IDS; ++i) {
        if (!g_buffer_live[i]) {
            g_buffer_live[i] = true;
            return i;
        }
    }
    return WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED;
}

int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    (void)grantee;
    (void)flags;
    for (int32_t i = 1; i < MAX_IDS; ++i) {
        if (g_grant_buffer[i] < 0) {
            g_grant_buffer[i] = buffer_id;
            return i;
        }
    }
    return WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED;
}

int32_t wasmos_xfer_buffer_unborrow(int32_t borrow_id) {
    ++g_unborrows;
    if (borrow_id > 0 && borrow_id < MAX_IDS) {
        g_grant_buffer[borrow_id] = -1;
    }
    return g_unborrow_answer;
}

/* A release revokes every borrow on the buffer. */
int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    if (buffer_id <= 0 || buffer_id >= MAX_IDS || !g_buffer_live[buffer_id]) {
        return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
    }
    g_buffer_live[buffer_id] = false;
    for (int i = 0; i < MAX_IDS; ++i) {
        if (g_grant_buffer[i] == buffer_id) {
            g_grant_buffer[i] = -1;
        }
    }
    return 0;
}

static void keyring_ends(void) {
    if (g_record != NULL && g_record->active) {
        g_record->active = 0;
        (void)wasmos_promise_reject(&g_record->promise, WASMOS_PEER_GONE);
    }
    for (int i = 0; i < MAX_IDS; ++i) {
        g_grant_buffer[i] = -1;
    }
    g_unborrow_answer = WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
}

int32_t wasmos_xfer_buffer_map(int32_t buffer_id) {
    (void)buffer_id;
    return WASMOS_ERR_XFER_BUFFER_NOT_FOUND;
}

int32_t wasmos_xfer_buffer_unmap(int32_t buffer_id) {
    (void)buffer_id;
    return 0;
}

/* --- the rest of what the facade calls --- */

int32_t wasmos_ipc_endpoint_has_cap(int32_t endpoint, int32_t cap) {
    (void)endpoint;
    (void)cap;
    return 1;
}

int32_t wasmos_startup_proc_endpoint(void) {
    return PROC_EP;
}

static int g_trust_der_calls;

int32_t libtls_answer(int32_t status, int32_t value) {
    return status != 0 ? status : value;
}
int32_t libtls_ready(void) {
    return 0;
}
int32_t libtls_trust_der(const void* der, uint32_t der_len, int32_t* result) {
    (void)der;
    (void)der_len;
    ++g_trust_der_calls;
    *result = 1;
    return 0;
}
int32_t libtls_trust_pem(const void* pem, uint32_t pem_len, int32_t* result) {
    (void)pem;
    (void)pem_len;
    *result = 0;
    return 0;
}
int32_t libtls_tls_open(const void* host, uint32_t host_len, int32_t* result) {
    (void)host;
    (void)host_len;
    *result = 0;
    return 0;
}
/* The session calls the facade also bridges; no case calls them. */
int32_t libtls_tls_free(int32_t session, int32_t* result) {
    *result = session;
    return 0;
}
int32_t libtls_tls_pending(int32_t session, int32_t* result) {
    *result = session;
    return 0;
}
int32_t libtls_tls_handshake(int32_t session, int32_t* result) {
    *result = session;
    return 0;
}
int32_t libtls_tls_close_notify(int32_t session, int32_t* result) {
    *result = session;
    return 0;
}
int32_t libtls_tls_feed(int32_t session, const void* in, uint32_t in_len, int32_t* result) {
    (void)session;
    (void)in;
    (void)in_len;
    *result = 0;
    return 0;
}
int32_t libtls_tls_drain(int32_t session, void* out, uint32_t out_cap, int32_t* result) {
    (void)session;
    (void)out;
    (void)out_cap;
    *result = 0;
    return 0;
}
int32_t libtls_tls_read(int32_t session, void* out, uint32_t out_cap, int32_t* result) {
    (void)session;
    (void)out;
    (void)out_cap;
    *result = 0;
    return 0;
}
int32_t libtls_tls_write(int32_t session, const void* in, uint32_t in_len, int32_t* result) {
    (void)session;
    (void)in;
    (void)in_len;
    *result = 0;
    return 0;
}
int32_t libtls_tls_info(int32_t session, uint32_t item, int32_t* result) {
    (void)session;
    (void)item;
    *result = 0;
    return 0;
}

/* --- cases --- */

static wasmos_sys_event_loop_t g_loop;
static wasmos_tls_trust_load_t g_load;

static void reset(void) {
    g_allocs = 0;
    g_record = NULL;
    g_sends = 0;
    g_last_send_type = 0;
    g_last_send_dest = 0;
    g_unborrows = 0;
    g_unborrow_answer = 0;
    g_acquires = 0;
    g_fail_acquire_at = 0;
    g_fail_send_at = 0;
    g_fail_send_rc = 0;
    g_trust_der_calls = 0;
    g_system_roots = 0;
    memset(g_buffer_live, 0, sizeof(g_buffer_live));
    for (int i = 0; i < MAX_IDS; ++i) {
        g_grant_buffer[i] = -1;
    }
    memset(&g_loop, 0, sizeof(g_loop));
    memset(&g_load, 0, sizeof(g_load));
}

/* Starts a load and answers the process manager's lookup with the keyring's
 * endpoint, so the keyring is asked with a lent buffer. */
static wasmos_future_t* start_asked(void) {
    wasmos_future_t* future = wasmos_tls_trust_system_async(&g_loop, &g_load, REPLY_EP);
    if (future == NULL || deliver(SVC_IPC_LOOKUP_RESP, KEYRING_EP, 0, 0) != 0) {
        return NULL;
    }
    return future;
}

/* Nothing of a load is left: no grant, no buffer, no library allocation, and
 * the record is idle (a finish then refuses it). */
static int all_returned(void) {
    return live_grants() == 0 && live_buffers() == 0 && g_allocs == 0 &&
           wasmos_tls_trust_system_finish(&g_load) == WASMOS_ERR_CRYPTO_BAD_ARGS;
}

static int test_finish_before_the_answer_is_pending(void) {
    reset();
    wasmos_future_t* future = wasmos_tls_trust_system_async(&g_loop, &g_load, REPLY_EP);
    if (future == NULL || wasmos_tls_trust_system_finish(&g_load) != WASMOS_ERR_TLS_PENDING) {
        return __LINE__;
    }
    /* Still in flight: the lookup's answer goes on to ask the keyring. */
    if (deliver(SVC_IPC_LOOKUP_RESP, KEYRING_EP, 0, 0) != 0 ||
        g_last_send_type != KEYRING_IPC_CA_ROOTS_REQ || g_last_send_dest != KEYRING_EP ||
        wasmos_tls_trust_system_finish(&g_load) != WASMOS_ERR_TLS_PENDING) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 1 && all_returned() ? 0 : __LINE__;
}

static int test_cancel_during_the_lookup(void) {
    reset();
    wasmos_future_t* future = wasmos_tls_trust_system_async(&g_loop, &g_load, REPLY_EP);
    int32_t status = 0;
    if (future == NULL || g_allocs != 1) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    if (!wasmos_future_poll(future, &status, NULL) || status != WASMOS_ERR_TLS_CANCELLED) {
        return __LINE__;
    }
    /* The lookup's late answer reaches no predicate, so no buffer is lent. */
    if (deliver(SVC_IPC_LOOKUP_RESP, KEYRING_EP, 0, 0) != 1 || g_sends != 1 || g_unborrows != 0) {
        return __LINE__;
    }
    return all_returned() ? 0 : __LINE__;
}

/* The keyring holds a WRITE grant on the lent buffer: the cancel takes it
 * back and releases the buffer, so a keyring still working finds no borrow. */
static int test_cancel_while_the_keyring_is_asked(void) {
    reset();
    wasmos_future_t* future = start_asked();
    int32_t status = 0;
    if (future == NULL || live_buffers() != 1 || live_grants() != 1) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    if (!wasmos_future_poll(future, &status, NULL) || status != WASMOS_ERR_TLS_CANCELLED ||
        g_unborrows != 1) {
        return __LINE__;
    }
    if (deliver(KEYRING_IPC_RESP, 0, 100, 100) != 1 || g_trust_der_calls != 0) {
        return __LINE__;
    }
    return all_returned() ? 0 : __LINE__;
}

/* A grant the kernel revoked already answers the unborrow INACTIVE_BORROW;
 * the buffer is released all the same. */
static int test_cancel_of_a_revoked_grant(void) {
    reset();
    if (start_asked() == NULL) {
        return __LINE__;
    }
    g_unborrow_answer = WASMOS_ERR_XFER_BUFFER_INACTIVE_BORROW;
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 1 && all_returned() ? 0 : __LINE__;
}

/* The keyring ended while asked: its hangup rejected the future with
 * PEER_GONE before the cancel, which keeps that result and returns the
 * buffer and the record. */
static int test_cancel_after_the_keyring_ended(void) {
    reset();
    wasmos_future_t* future = start_asked();
    int32_t status = 0;
    if (future == NULL) {
        return __LINE__;
    }
    keyring_ends();
    if (!wasmos_future_poll(future, &status, NULL) || status != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    if (!wasmos_future_poll(future, &status, NULL) || status != WASMOS_PEER_GONE ||
        g_unborrows != 1) {
        return __LINE__;
    }
    return all_returned() ? 0 : __LINE__;
}

/* The keyring request could not be sent: the record is rejected with the
 * send's code at once, and the lent buffer is still returned. */
static int test_cancel_after_a_failed_send(void) {
    reset();
    g_fail_send_at = 2; /* the lookup goes out, the keyring request does not */
    g_fail_send_rc = WASMOS_FULL;
    wasmos_future_t* future = start_asked();
    int32_t status = 0;
    if (future == NULL || !wasmos_future_poll(future, &status, NULL) || status != WASMOS_FULL ||
        live_buffers() != 1) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 1 && all_returned() ? 0 : __LINE__;
}

/* The retry's larger buffer could not be acquired: the first buffer is
 * released, which revoked its grant, and the load fails with the acquire's
 * code. The cancel then holds no grant to unborrow. */
static int test_cancel_after_a_failed_retry_acquire(void) {
    reset();
    g_fail_acquire_at = 2;
    wasmos_future_t* future = start_asked();
    int32_t status = 0;
    if (future == NULL ||
        deliver(KEYRING_IPC_RESP, 0, 0, (int32_t)(TRUST_FIRST_CAPACITY + 1u)) != 0 ||
        !wasmos_future_poll(future, &status, NULL) ||
        status != WASMOS_ERR_XFER_BUFFER_CAPACITY_EXCEEDED || live_buffers() != 0) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 0 && all_returned() ? 0 : __LINE__;
}

/* A finished load is idle: a cancel after it does nothing more. */
static int test_cancel_after_the_finish(void) {
    reset();
    if (start_asked() == NULL || deliver(KEYRING_IPC_RESP, 0, 64, 64) != 0 ||
        wasmos_tls_trust_system_finish(&g_load) >= 0 || g_unborrows != 1 ||
        g_load.request.user != NULL) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 1 && all_returned() ? 0 : __LINE__;
}

/* A second cancel finds the load idle. */
static int test_cancel_twice(void) {
    reset();
    if (start_asked() == NULL) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 1 && all_returned() ? 0 : __LINE__;
}

/* The keyring answered that the store is larger: the load lends a buffer of
 * that size and asks again. A cancel then returns the second buffer. */
static int test_cancel_during_the_retry(void) {
    reset();
    if (start_asked() == NULL ||
        deliver(KEYRING_IPC_RESP, 0, 0, (int32_t)(TRUST_FIRST_CAPACITY + 1u)) != 0 ||
        g_sends != 3 || live_buffers() != 1 || live_grants() != 1) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 1 && all_returned() ? 0 : __LINE__;
}

/* A load whose future settled keeps its result, and its cancel returns what
 * the finish would have, adding no root. */
static int test_cancel_after_the_answer(void) {
    reset();
    wasmos_future_t* future = start_asked();
    int32_t status = -1;
    if (future == NULL || deliver(KEYRING_IPC_RESP, 0, 64, 64) != 0 ||
        !wasmos_future_poll(future, &status, NULL) || status != 0) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    if (!wasmos_future_poll(future, &status, NULL) || status != 0 || g_trust_der_calls != 0 ||
        g_system_roots != 0 || g_unborrows != 1) {
        return __LINE__;
    }
    return all_returned() ? 0 : __LINE__;
}

/* A load answered from the roots an earlier load added holds nothing. */
static int test_cancel_a_load_answered_at_once(void) {
    reset();
    g_system_roots = 3;
    wasmos_future_t* future = wasmos_tls_trust_system_async(&g_loop, &g_load, REPLY_EP);
    if (future == NULL || !wasmos_future_poll(future, NULL, NULL) || g_sends != 0) {
        return __LINE__;
    }
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 0 && all_returned() ? 0 : __LINE__;
}

static int test_cancel_of_nothing_does_nothing(void) {
    reset();
    wasmos_tls_trust_system_cancel(NULL);
    wasmos_tls_trust_system_cancel(&g_load);
    return g_unborrows == 0 && all_returned() ? 0 : __LINE__;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_finish_before_the_answer_is_pending),
        WASMOS_TEST_CASE(test_cancel_during_the_lookup),
        WASMOS_TEST_CASE(test_cancel_while_the_keyring_is_asked),
        WASMOS_TEST_CASE(test_cancel_of_a_revoked_grant),
        WASMOS_TEST_CASE(test_cancel_after_the_keyring_ended),
        WASMOS_TEST_CASE(test_cancel_after_a_failed_send),
        WASMOS_TEST_CASE(test_cancel_after_a_failed_retry_acquire),
        WASMOS_TEST_CASE(test_cancel_after_the_finish),
        WASMOS_TEST_CASE(test_cancel_twice),
        WASMOS_TEST_CASE(test_cancel_during_the_retry),
        WASMOS_TEST_CASE(test_cancel_after_the_answer),
        WASMOS_TEST_CASE(test_cancel_a_load_answered_at_once),
        WASMOS_TEST_CASE(test_cancel_of_nothing_does_nothing),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    puts("test_libtls_trust: ok");
    return 0;
}
