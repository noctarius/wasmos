/* test_libtls_net.c - libtls.wlp's socket helper (src/libtls/include/wasmos/
 * tls_net.h) over host-memory rings, with the session and the host calls
 * stubbed.
 *
 * The session is a fake: it queues `g_out_pending` bytes of ciphertext,
 * which wasmos_tls_drain hands out, counts what is fed, and its calls answer
 * what a case sets. net-stack is a fake too, with net-stack's one property
 * that matters here: it drains the TX ring only when a TX doorbell reached it
 * (there is no timer); a doorbell is a ring of its TX doorbell endpoint
 * (wasmos_ipc_notify on TX_BELL), answered `g_notify_rc`. A receive on the
 * reply endpoint is where it runs: a doorbell queued since the last receive
 * makes it take the whole TX ring (counted in g_stack_took), write
 * `g_stack_answer` bytes into the RX ring, and deliver a message --
 * NET_IPC_TX_SPACE_NOTIFY when a wait for room is armed in the TX ring
 * (wasmos_ringbuf_space_waiter), else NET_IPC_RX_NOTIFY; with no doorbell
 * queued nothing ever arrives. With `g_stack_acks` set it instead models a
 * drain net-stack started on an acknowledgement, before the ring filled: a
 * doorbell starts no drain of its own, and a receive frees up to
 * `g_stack_acks` bytes of the TX ring and delivers NET_IPC_TX_SPACE_NOTIFY
 * only for an armed wait. The first
 * `g_send_full` sends are refused with WASMOS_FULL: net-stack's queue is full,
 * which no doorbell depends on. wasmos_sched_yield
 * counts: a helper that yields more than YIELD_BUDGET times is taken to wait
 * forever, and the case fails at the helper call rather than hanging the
 * suite.
 *
 * Regression: #1047 review -- after net-stack reset a connection (it sets
 * WASMOS_RINGBUF_FLAG_RESET and stops draining the TX ring), every helper
 * that waited for room in the TX ring yielded forever; and a doorbell that
 * could not be queued (a full net-stack endpoint) failed the call although
 * its ciphertext was already in the ring.
 * Regression: #1055 -- a doorbell refused as FULL was then never rung again,
 * so with nothing else in flight the ciphertext stayed in the ring and the
 * wait for the answer lasted forever; and a doorbell of a net-stack that is
 * gone was taken as success.
 * Regression: #1056 -- a reset was reported before the bytes that had
 * already arrived were fed, losing the peer's last data and its
 * close_notify. test_i is a contract case, not a regression: it holds the
 * helpers to ending a blocking read on a reset marked on the TX ring alone.
 * The #1056 bug on that path -- net-stack marked the TX ring without the
 * RX_NOTIFY that wakes a parked reader -- lives in net-stack, and no case
 * here or e2e provokes it: lwIP refuses a TCP write with an error other
 * than ERR_MEM only for a pcb a local close has already moved out of
 * ESTABLISHED and CLOSE_WAIT, a peer's RST frees the pcb instead, and on a
 * TLS socket net-stack terminates the refusal is an mbedTLS record failure
 * no conforming peer causes.
 * Regression: #1057 -- a client that found its TX ring full waited for a
 * NET_IPC_TX_SPACE_NOTIFY net-stack sent only for a drain that started on a
 * full ring, so a drain already running when the ring filled freed it without
 * a word, and the client waited forever; and the close waited for the ring
 * to empty by yielding.
 * Regression: #1055 -- the close's wait never rang a doorbell owed, so the
 * close_notify stayed in the ring; and a doorbell refused after a read
 * returned its plaintext was forgotten, so the next read waited forever.
 * Regression: #1083 -- the TX room was wasmos_ringbuf_free, which reads the
 * shared write word net-stack can store: a rewound word made room appear, the
 * session handed out that much ciphertext, the ring write took less, and the
 * rest was lost from the TLS stream; a corrupt ring read as full forever.
 * Regression: #1062 -- the TX doorbell was a message, which net-stack's full
 * queue refuses: a write then left net-stack uninformed of its bytes, and a
 * wait yielded until the queue took the doorbell, a busy-wait for as long as
 * net-stack stayed busy. The TX doorbell is net-stack's notification endpoint
 * (wasmos_ipc_notify on TX_BELL here), which no full queue refuses.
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
/* net-stack's TX doorbell: a notification endpoint it owns and grants its
 * clients a ring of (docs/architecture/22, "Doorbells and wakeups"). */
#define TX_BELL 60

static int32_t g_out_pending;
static int32_t g_send_rc;
static int32_t g_sends;
static int32_t g_call_rc;
static int32_t g_yields;
static int32_t g_fed;
static int32_t g_read_after_feed;
static int32_t g_stack_doorbells;
static uint32_t g_stack_took;
static uint32_t g_stack_answer;
static uint32_t g_stack_acks;
static int32_t g_send_full;
static int32_t g_notify_rc;
static wasmos_ringbuf_t* g_stack_tx;
static wasmos_ringbuf_t* g_stack_rx;
static jmp_buf g_spin;

static void stubs_reset(void) {
    g_out_pending = 0;
    g_send_rc = 0;
    g_sends = 0;
    g_call_rc = 0;
    g_yields = 0;
    g_fed = 0;
    g_read_after_feed = 0;
    g_stack_doorbells = 0;
    g_stack_took = 0;
    g_stack_answer = 0;
    g_stack_acks = 0;
    g_send_full = 0;
    g_notify_rc = 0;
    g_stack_tx = 0;
    g_stack_rx = 0;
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
    g_fed += (int32_t)len;
    return (int32_t)len;
}

/* g_call_rc, or 0 once anything was fed when g_read_after_feed is set. */
int32_t wasmos_tls_handshake(int32_t tls) {
    (void)tls;
    return g_read_after_feed && g_fed > 0 ? 0 : g_call_rc;
}

/* g_call_rc; with g_read_after_feed, the count fed (consumed) once anything
 * was. */
int32_t wasmos_tls_read(int32_t tls, void* out, uint32_t cap) {
    (void)tls;
    (void)out;
    (void)cap;
    if (g_read_after_feed && g_fed > 0) {
        int32_t n = g_fed;
        g_fed = 0;
        g_read_after_feed = 0;
        return n;
    }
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
    if (g_send_full > 0) {
        --g_send_full;
        return WASMOS_FULL;
    }
    return g_send_rc;
}

/* The fake net-stack's turn (see the file comment). */
int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)endpoint;
    if (len < 1 || g_stack_tx == 0) {
        return 0;
    }
    if (g_stack_acks > 0u) {
        uint32_t freed = wasmos_ringbuf_skip(g_stack_tx, g_stack_acks);
        g_stack_took += freed;
        if (freed == 0u || !wasmos_ringbuf_space_waiter(g_stack_tx)) {
            return 0;
        }
        memset(out, 0, sizeof(*out));
        out->type = NET_IPC_TX_SPACE_NOTIFY;
        out->arg0 = 3;
        return 1;
    }
    if (g_stack_doorbells == 0) {
        return 0;
    }
    g_stack_doorbells = 0;
    uint32_t used = wasmos_ringbuf_used(g_stack_tx);
    (void)wasmos_ringbuf_skip(g_stack_tx, used);
    g_stack_took += used;
    if (g_stack_answer > 0u) {
        uint8_t answer[RING_CAP];
        memset(answer, 0x42, sizeof(answer));
        (void)wasmos_ringbuf_write(g_stack_rx, answer, g_stack_answer);
        g_stack_answer = 0;
    }
    memset(out, 0, sizeof(*out));
    out->type =
        wasmos_ringbuf_space_waiter(g_stack_tx) ? NET_IPC_TX_SPACE_NOTIFY : NET_IPC_RX_NOTIFY;
    out->arg0 = 3;
    return 1;
}

/* A ring of net-stack's TX doorbell reaches it whatever its queue holds: it is
 * a doorbell queued for the fake net-stack's next turn. */
int32_t wasmos_ipc_notify(int32_t endpoint) {
    if (endpoint != TX_BELL) {
        return WASMOS_NOENT;
    }
    if (g_notify_rc != 0) {
        return g_notify_rc;
    }
    if (g_stack_acks == 0u) {
        ++g_stack_doorbells;
    }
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
    o->sock.tx_doorbell = TX_BELL;
    g_stack_tx = &o->sock.tx;
    g_stack_rx = &o->sock.rx;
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

/* A full net-stack queue neither fails the pump nor holds back its doorbell:
 * the ciphertext is in the ring and net-stack is told of it, so the bytes
 * leave and the answer arrives although nothing else would have made
 * net-stack drain the ring. */
static int test_c_a_full_stack_queue_holds_back_no_doorbell(void) {
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_out_pending = 10;
    g_send_rc = WASMOS_FULL;
    if (setjmp(g_spin) != 0) {
        return __LINE__; /* waited for an answer that never comes */
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != 10 || g_stack_doorbells != 1 ||
        wasmos_ringbuf_used(&o.sock.tx) != 10u) {
        return __LINE__;
    }
    /* The handshake waits for the server, which answers once the 10 bytes
     * reached it. */
    g_send_rc = 0;
    g_call_rc = WASMOS_ERR_TLS_WANT_READ;
    g_read_after_feed = 1;
    g_stack_answer = 8;
    if (wasmos_tls_net_handshake(SESSION, &o.sock) != 0 || g_stack_took != 10u ||
        wasmos_ringbuf_used(&o.sock.tx) != 0u) {
        return __LINE__;
    }
    return 0;
}

/* A ring refused because net-stack is gone (its doorbell endpoint with it)
 * ends the call with that code. */
static int test_e_a_gone_stack_fails_the_pump(void) {
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_out_pending = 5;
    g_notify_rc = WASMOS_NOENT;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != WASMOS_NOENT) {
        return __LINE__;
    }
    return 0;
}

/* What arrived before a reset is fed to the session before the reset is
 * reported, so the peer's last data, close_notify or alert decides the
 * session's result: the pump feeds it, and a blocking read returns it. */
static int test_f_a_reset_keeps_what_arrived(void) {
    uint8_t buf[16];
    uint8_t last[12];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    memset(last, 0x23, sizeof(last));
    (void)wasmos_ringbuf_write(&o.sock.rx, last, sizeof(last));
    reset_by_stack(&o);
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != (int32_t)sizeof(last) ||
        g_fed != (int32_t)sizeof(last)) {
        return __LINE__;
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    /* The same through a blocking read with ciphertext still queued. */
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    (void)wasmos_ringbuf_write(&o.sock.rx, last, sizeof(last));
    reset_by_stack(&o);
    g_out_pending = 7;
    g_call_rc = WASMOS_ERR_TLS_WANT_READ;
    g_read_after_feed = 1;
    if (wasmos_tls_net_read(SESSION, &o.sock, buf, sizeof(buf)) != (int32_t)sizeof(last)) {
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

/* The TX room is the producer's own: net-stack storing the client's shared
 * write word back to the read index makes no room appear, so the session
 * hands out only the ciphertext the ring takes, and none is lost. */
static int test_k_tx_room_is_the_clients_to_measure(void) {
    open_socket_t o;
    uint8_t queued[48];
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    memset(queued, 0x17, sizeof(queued));
    if (wasmos_ringbuf_write(&o.sock.tx, queued, sizeof(queued)) != sizeof(queued)) {
        return __LINE__;
    }
    __atomic_store_n(&o.sock.tx.hdr->write, o.sock.tx.hdr->read, __ATOMIC_RELEASE);
    g_out_pending = 100;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != (int32_t)RING_CAP - 48 ||
        wasmos_tls_pending(SESSION) != 100 - ((int32_t)RING_CAP - 48)) {
        return __LINE__;
    }
    return 0;
}

/* A TX ring whose read index net-stack left past the write index fails the
 * pump with the corrupt code, rather than reading as a full ring that never
 * drains; the session keeps its ciphertext. */
static int test_l_a_corrupt_tx_ring_fails_the_pump(void) {
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    __atomic_store_n(&o.sock.tx.hdr->read, RING_CAP + 8u, __ATOMIC_RELEASE);
    g_out_pending = 100;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != WASMOS_ERR_LIBSYS_RING_CORRUPT ||
        wasmos_tls_pending(SESSION) != 100) {
        return __LINE__;
    }
    return 0;
}

/* A write with more ciphertext than the TX ring holds, while the drain that
 * frees the ring is one net-stack started before the ring filled: the
 * client's doorbells start none, so only the wait it armed in the ring gets
 * it a NET_IPC_TX_SPACE_NOTIFY. Every byte leaves, and no wait yields. */
static int test_g_a_full_ring_waits_for_its_armed_wakeup(void) {
    static uint8_t data[200];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_stack_acks = 24u;
    if (setjmp(g_spin) != 0) {
        return __LINE__; /* the wakeup was lost */
    }
    if (wasmos_tls_net_write(SESSION, &o.sock, data, sizeof(data)) != (int32_t)sizeof(data) ||
        g_yields != 0 || g_stack_took + wasmos_ringbuf_used(&o.sock.tx) != sizeof(data)) {
        return __LINE__;
    }
    return 0;
}

/* The close waits on net-stack's wakeups, not by yielding, until its
 * close_notify has left the TX ring, with net-stack's queue full when the
 * close_notify went in. */
static int test_h_the_close_rings_an_owed_doorbell(void) {
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_send_full = 1;
    if (setjmp(g_spin) != 0) {
        return __LINE__; /* waited for net-stack, which was never told */
    }
    if (wasmos_tls_net_close(SESSION, &o.sock) != 0 || g_stack_took != 31u ||
        !wasmos_ringbuf_is_empty(&o.sock.tx) || g_yields != 0) {
        return __LINE__;
    }
    return 0;
}

/* A reset net-stack marks on the TX ring alone -- lwIP refused a write --
 * ends a blocking read and a handshake once the RX ring is empty. */
static int test_i_a_tx_only_reset_ends_a_read(void) {
    uint8_t buf[16];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    wasmos_ringbuf_set_flags(&o.sock.tx, WASMOS_RINGBUF_FLAG_RESET);
    g_call_rc = WASMOS_ERR_TLS_WANT_READ;
    if (setjmp(g_spin) != 0) {
        return __LINE__; /* waited for an end of stream that never comes */
    }
    if (wasmos_tls_net_read(SESSION, &o.sock, buf, sizeof(buf)) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    g_yields = 0;
    if (wasmos_tls_net_handshake(SESSION, &o.sock) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    return 0;
}

/* A read returns its plaintext although the ring for what the read queued was
 * refused (net-stack is gone); the next call reports that code instead of
 * waiting for an answer that cannot come. */
static int test_j_a_refused_doorbell_after_a_read_is_reported_next(void) {
    uint8_t buf[16];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_fed = 5;
    g_read_after_feed = 1;
    g_out_pending = 3;
    g_notify_rc = WASMOS_NOENT;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_read(SESSION, &o.sock, buf, sizeof(buf)) != 5) {
        return __LINE__;
    }
    g_call_rc = WASMOS_ERR_TLS_WANT_READ;
    if (wasmos_tls_net_read(SESSION, &o.sock, buf, sizeof(buf)) != WASMOS_NOENT) {
        return __LINE__;
    }
    if (wasmos_tls_net_pump(SESSION, &o.sock) != WASMOS_NOENT) {
        return __LINE__;
    }
    return 0;
}

/* A write while net-stack's queue is full -- longer than the write lasts --
 * leaves net-stack informed of its bytes, without a yield. */
static int test_m_a_write_at_a_full_stack_queue_informs_it(void) {
    static uint8_t data[10];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_send_full = 50;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_write(SESSION, &o.sock, data, sizeof(data)) != (int32_t)sizeof(data) ||
        wasmos_ringbuf_used(&o.sock.tx) != sizeof(data)) {
        return __LINE__;
    }
    if (g_stack_doorbells != 1 || g_yields != 0) {
        return __LINE__; /* net-stack was not told of the bytes, or the write yielded */
    }
    return 0;
}

/* A close while net-stack's queue stays full waits on net-stack's wakeups,
 * not by yielding, until its close_notify has left the TX ring. */
static int test_n_a_close_at_a_full_stack_queue_never_yields(void) {
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_send_full = 50;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    if (wasmos_tls_net_close(SESSION, &o.sock) != 0 || g_stack_took != 31u ||
        !wasmos_ringbuf_is_empty(&o.sock.tx)) {
        return __LINE__;
    }
    if (g_yields != 0) {
        return __LINE__; /* yielded while net-stack's queue was full */
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_a_reset_connection_ends_every_helper),
        WASMOS_TEST_CASE(test_b_reset_ends_the_close_wait),
        WASMOS_TEST_CASE(test_c_a_full_stack_queue_holds_back_no_doorbell),
        WASMOS_TEST_CASE(test_d_pump_moves_what_fits),
        WASMOS_TEST_CASE(test_e_a_gone_stack_fails_the_pump),
        WASMOS_TEST_CASE(test_f_a_reset_keeps_what_arrived),
        WASMOS_TEST_CASE(test_g_a_full_ring_waits_for_its_armed_wakeup),
        WASMOS_TEST_CASE(test_h_the_close_rings_an_owed_doorbell),
        WASMOS_TEST_CASE(test_i_a_tx_only_reset_ends_a_read),
        WASMOS_TEST_CASE(test_j_a_refused_doorbell_after_a_read_is_reported_next),
        WASMOS_TEST_CASE(test_k_tx_room_is_the_clients_to_measure),
        WASMOS_TEST_CASE(test_l_a_corrupt_tx_ring_fails_the_pump),
        WASMOS_TEST_CASE(test_m_a_write_at_a_full_stack_queue_informs_it),
        WASMOS_TEST_CASE(test_n_a_close_at_a_full_stack_queue_never_yields),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_libtls_net: ok\n");
    return 0;
}
