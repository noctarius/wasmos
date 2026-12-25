/* test_libtls_net.c - libtls.wlp's socket helper (src/libtls/include/wasmos/
 * tls_net.h) over host-memory rings, with the session and the host calls
 * stubbed.
 *
 * The session is a fake: it queues `g_out_pending` bytes of ciphertext,
 * which wasmos_tls_drain hands out, and its calls answer what a case sets.
 * wasmos_sched_yield counts: a helper that yields more than YIELD_BUDGET
 * times is taken to spin forever, and the case fails at the helper call
 * rather than hanging the suite.
 *
 * Regression: #1047 review -- after net-stack reset a connection (it sets
 * WASMOS_RINGBUF_FLAG_RESET and stops draining the TX ring), every helper
 * that waited for room in the TX ring yielded forever; and a doorbell that
 * could not be queued (a full net-stack endpoint) failed the call although
 * its ciphertext was already in the ring.
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test_shuffle.h"
#include "wasmos/tls_net.h"

#define STACK_EP 40
#define REPLY_EP 50
#define RING_CAP 64u
#define YIELD_BUDGET 10000
#define SESSION 0x10001

static int32_t g_out_pending;
static int32_t g_send_rc;
static int32_t g_sends;
static int32_t g_call_rc;
static int32_t g_yields;
static jmp_buf g_spin;

static void stubs_reset(void) {
    g_out_pending = 0;
    g_send_rc = 0;
    g_sends = 0;
    g_call_rc = 0;
    g_yields = 0;
}

/* --- the session ------------------------------------------------------- */

int32_t wasmos_tls_drain(int32_t tls, void* out, uint32_t cap) {
    (void)tls;
    int32_t n = (int32_t)cap < g_out_pending ? (int32_t)cap : g_out_pending;
    memset(out, 0x17, (size_t)n);
    g_out_pending -= n;
    return n;
}

int32_t wasmos_tls_pending(int32_t tls) {
    (void)tls;
    return g_out_pending;
}

int32_t wasmos_tls_feed(int32_t tls, const void* in, uint32_t len) {
    (void)tls;
    (void)in;
    return (int32_t)len;
}

int32_t wasmos_tls_handshake(int32_t tls) {
    (void)tls;
    return g_call_rc;
}

int32_t wasmos_tls_read(int32_t tls, void* out, uint32_t cap) {
    (void)tls;
    (void)out;
    (void)cap;
    return g_call_rc;
}

/* Takes all `len` bytes and queues as many of ciphertext. */
int32_t wasmos_tls_write(int32_t tls, const void* in, uint32_t len) {
    (void)tls;
    (void)in;
    g_out_pending += (int32_t)len;
    return (int32_t)len;
}

int32_t wasmos_tls_close_notify(int32_t tls) {
    (void)tls;
    g_out_pending += 31;
    return 0;
}

/* --- host calls -------------------------------------------------------- */

int32_t wasmos_ipc_send(int32_t dest, int32_t src, int32_t type, int32_t request_id, int32_t a0,
                        int32_t a1, int32_t a2, int32_t a3) {
    (void)dest;
    (void)src;
    (void)type;
    (void)request_id;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    ++g_sends;
    return g_send_rc;
}

int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)endpoint;
    (void)out;
    (void)len;
    return 0;
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)endpoint;
    (void)out;
    (void)len;
    return 0;
}

int32_t wasmos_sched_yield(void) {
    if (++g_yields > YIELD_BUDGET) {
        longjmp(g_spin, 1);
    }
    return 0;
}

/* A connected socket over host-memory rings. */
typedef struct {
    wasmos_net_tcp_t sock;
    _Alignas(64) uint8_t tx_region[WASMOS_RINGBUF_HDR_BYTES + RING_CAP];
    _Alignas(64) uint8_t rx_region[WASMOS_RINGBUF_HDR_BYTES + RING_CAP];
} open_socket_t;

static int open_socket_init(open_socket_t* o) {
    memset(o, 0, sizeof(*o));
    wasmos_net__reset(&o->sock, STACK_EP, REPLY_EP, 1);
    if (wasmos_ringbuf_init(&o->sock.tx, o->tx_region, sizeof(o->tx_region), RING_CAP) != 0 ||
        wasmos_ringbuf_init(&o->sock.rx, o->rx_region, sizeof(o->rx_region), RING_CAP) != 0) {
        return -1;
    }
    o->sock.socket_id = 3;
    return 0;
}

/* The state net-stack leaves after a reset (net_stack_tcp_err): the TX ring
 * full of bytes it will never take, both rings marked. */
static void reset_by_stack(open_socket_t* o) {
    uint8_t fill[RING_CAP];
    memset(fill, 0, sizeof(fill));
    (void)wasmos_ringbuf_write(&o->sock.tx, fill, RING_CAP);
    wasmos_ringbuf_set_flags(&o->sock.tx, WASMOS_RINGBUF_FLAG_RESET);
    wasmos_ringbuf_set_flags(&o->sock.rx,
                             WASMOS_RINGBUF_FLAG_RESET | WASMOS_RINGBUF_FLAG_PEER_CLOSED);
}

/* Every helper answers WASMOS_ERR_NET_RESET once net-stack reset the
 * connection, with more ciphertext queued than the TX ring holds. */
static int test_a_reset_connection_ends_every_helper(void) {
    static uint8_t data[4096];
    uint8_t buf[16];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    reset_by_stack(&o);
    g_out_pending = 1000;
    if (setjmp(g_spin) != 0) {
        return __LINE__; /* a helper spun */
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    g_yields = 0;
    if (wasmos_tls_net_write(SESSION, &o.sock, data, sizeof(data)) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    g_yields = 0;
    g_call_rc = WASMOS_ERR_TLS_WANT_READ;
    if (wasmos_tls_net_handshake(SESSION, &o.sock) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    g_yields = 0;
    if (wasmos_tls_net_read(SESSION, &o.sock, buf, sizeof(buf)) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    g_yields = 0;
    if (wasmos_tls_net_close(SESSION, &o.sock) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    return 0;
}

/* A reset after the last byte reached the TX ring still ends the close's wait
 * for net-stack to take it. */
static int test_b_reset_ends_the_close_wait(void) {
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    uint8_t byte = 0;
    (void)wasmos_ringbuf_write(&o.sock.tx, &byte, 1u);
    wasmos_ringbuf_set_flags(&o.sock.tx, WASMOS_RINGBUF_FLAG_RESET);
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_close(SESSION, &o.sock) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    return 0;
}

/* A doorbell that cannot be queued does not fail the pump: the ciphertext is
 * in the ring, and the next doorbell or net-stack's own drain moves it. */
static int test_c_a_refused_doorbell_is_not_a_failure(void) {
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_out_pending = 10;
    g_send_rc = WASMOS_FULL;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != 10 || g_sends != 1 ||
        wasmos_ringbuf_used(&o.sock.tx) != 10u) {
        return __LINE__;
    }
    g_call_rc = 0;
    g_out_pending = 20;
    if (wasmos_tls_net_handshake(SESSION, &o.sock) != 0 || wasmos_ringbuf_used(&o.sock.tx) != 30u) {
        return __LINE__;
    }
    return 0;
}

/* Without a reset the helpers move everything: the bytes queued reach the TX
 * ring as net-stack frees it. */
static int test_d_pump_moves_what_fits(void) {
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_out_pending = 100;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != (int32_t)RING_CAP ||
        wasmos_tls_pending(SESSION) != 100 - (int32_t)RING_CAP) {
        return __LINE__;
    }
    (void)wasmos_ringbuf_skip(&o.sock.tx, RING_CAP);
    if (wasmos_tls_net_pump(SESSION, &o.sock) != 100 - (int32_t)RING_CAP ||
        wasmos_tls_pending(SESSION) != 0) {
        return __LINE__;
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_reset_connection_ends_every_helper),
        WASMOS_TEST_CASE(test_b_reset_ends_the_close_wait),
        WASMOS_TEST_CASE(test_c_a_refused_doorbell_is_not_a_failure),
        WASMOS_TEST_CASE(test_d_pump_moves_what_fits),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_libtls_net: ok\n");
    return 0;
}
