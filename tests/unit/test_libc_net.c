/* test_libc_net.c - the status the net-stack client helpers return
 * (src/libc/include/wasmos/net.h).
 *
 * The host calls the helpers reach are stubbed: sends and transfer-buffer calls
 * answer with a code the case sets, and receives take the next message of a
 * script. An exhausted script answers every receive with g_recv_empty_rc -- the
 * real call would park there -- so a helper that keeps waiting ends its retries
 * rather than hanging the suite. With `g_stack_tx` set, a scripted message is
 * net-stack's answer to a drain: before it is delivered the TX ring is emptied
 * (counted in g_stack_took) and an armed wait for room answered.
 * wasmos_sched_yield counts: in a case that armed g_spin, a helper that yields
 * more than YIELD_BUDGET times is taken to wait forever, and the case fails at
 * the helper call.
 *
 * Regression: #673 -- every failure of a net helper was a bare -1 (and the
 * non-blocking handshake's were -2..-7, which decode as transport statuses), so
 * an application could not tell a refused transfer buffer from a receive that
 * failed, an error reply from net-stack, or its own bad argument, and
 * wasmos_strerror named the wrong cause or none.
 * Regression: #1050 -- wasmos_net_tcp_send yielded while the TX ring was full:
 * forever once net-stack had reset the connection, and as a busy-wait while
 * the ring drained.
 * Regression: #1083 -- wasmos_net_packet_send answered every refused record
 * with the retryable WASMOS_ERR_NET_QUEUE_FULL, a TX ring whose peer index is
 * corrupt included, which no amount of waiting repairs.
 * Regression: #1062 -- the TX doorbell was a message, which net-stack's full
 * queue refuses: a stream send then yielded until the queue took it, a
 * busy-wait for as long as net-stack stayed busy, and a packet send left
 * net-stack uninformed of its frame. The first `g_send_full` sends are refused
 * with WASMOS_FULL; `g_stack_informed` counts the TX doorbells that reached
 * net-stack, an accepted NET_IPC_TX_NOTIFY or a ring of its TX doorbell
 * endpoint (wasmos_ipc_notify on TX_BELL).
 *
 * Each case returns 0 to pass or __LINE__ to fail (test_shuffle.h). */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "wasmos/net.h"
#include "test_shuffle.h"

#define STACK_EP 40
#define REPLY_EP 50
#define SCRIPT_MAX 80
#define RING_CAP 64u
#define YIELD_BUDGET 10000
/* net-stack's TX doorbell: a notification endpoint it owns and grants its
 * clients a ring of (docs/architecture/22, "Doorbells and wakeups"). */
#define TX_BELL 60

static wasmos_ipc_message_t g_script[SCRIPT_MAX];
static uint32_t g_script_len;
static uint32_t g_script_next;
/* What a receive answers once the script is exhausted. */
static int32_t g_recv_empty_rc;
/* What the next calls answer: 0 / a positive id, or the refusal under test. */
static int32_t g_send_rc;
static int32_t g_send_full;
static int32_t g_stack_informed;
static int32_t g_acquire_rc;
static int32_t g_borrow_rc;
static int32_t g_write_rc;
static int32_t g_map_rc;
static int32_t g_next_buffer_id;
static int32_t g_yields;
static wasmos_ringbuf_t* g_stack_tx;
static uint32_t g_stack_took;
static jmp_buf g_spin;
static int g_spin_armed;

static void stubs_reset(void) {
    memset(g_script, 0, sizeof(g_script));
    g_script_len = 0;
    g_script_next = 0;
    g_recv_empty_rc = WASMOS_PEER_GONE;
    g_send_rc = 0;
    g_send_full = 0;
    g_stack_informed = 0;
    g_acquire_rc = 0;
    g_borrow_rc = 0;
    g_write_rc = 0;
    g_map_rc = 0;
    g_next_buffer_id = 1;
    g_yields = 0;
    g_stack_tx = 0;
    g_stack_took = 0;
    g_spin_armed = 0;
}

static void script_push(int32_t type, int32_t request_id, int32_t arg0, int32_t arg1) {
    wasmos_ipc_message_t* m = &g_script[g_script_len++];
    m->type = type;
    m->request_id = request_id;
    m->arg0 = arg0;
    m->arg1 = arg1;
    m->source = STACK_EP;
    m->destination = REPLY_EP;
}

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
    if (g_send_full > 0) {
        --g_send_full;
        return WASMOS_FULL;
    }
    if (g_send_rc == 0 && type == NET_IPC_TX_NOTIFY) {
        ++g_stack_informed;
    }
    return g_send_rc;
}

/* A ring of net-stack's TX doorbell reaches it whatever its queue holds. */
int32_t wasmos_ipc_notify(int32_t endpoint) {
    if (endpoint != TX_BELL) {
        return WASMOS_NOENT;
    }
    ++g_stack_informed;
    return 0;
}

static int32_t script_take(int32_t endpoint, wasmos_ipc_message_t* out, int32_t empty_rc) {
    if (endpoint != REPLY_EP || g_script_next >= g_script_len) {
        return empty_rc;
    }
    if (g_stack_tx != 0) {
        g_stack_took += wasmos_ringbuf_skip(g_stack_tx, wasmos_ringbuf_used(g_stack_tx));
        (void)wasmos_ringbuf_space_waiter(g_stack_tx);
    }
    *out = g_script[g_script_next++];
    return 1;
}

int32_t wasmos_ipc_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return script_take(endpoint, out, g_recv_empty_rc);
}

int32_t wasmos_ipc_try_recv_messages(int32_t endpoint, wasmos_ipc_message_t* out, int32_t len) {
    (void)len;
    return script_take(endpoint, out, 0);
}

int32_t wasmos_ipc_peer_await(int32_t waiter, int32_t awaited) {
    (void)waiter;
    (void)awaited;
    return 0;
}

int32_t wasmos_sched_yield(void) {
    if (++g_yields > YIELD_BUDGET && g_spin_armed) {
        longjmp(g_spin, 1);
    }
    return 0;
}

int32_t wasmos_xfer_buffer_acquire(int32_t minimum_size) {
    (void)minimum_size;
    return g_acquire_rc < 0 ? g_acquire_rc : g_next_buffer_id++;
}

int32_t wasmos_xfer_buffer_write(int32_t buffer_id, const void* src, int32_t len, int32_t offset) {
    (void)buffer_id;
    (void)src;
    (void)len;
    (void)offset;
    return g_write_rc;
}

int32_t wasmos_xfer_buffer_borrow(int32_t grantee, int32_t buffer_id, int32_t flags) {
    (void)grantee;
    (void)buffer_id;
    (void)flags;
    return g_borrow_rc < 0 ? g_borrow_rc : 1;
}

/* A mapping cannot succeed here: the helpers address the overlay through a
 * 32-bit linear-memory offset, which names no host memory. */
int32_t wasmos_xfer_buffer_map(int32_t buffer_id) {
    (void)buffer_id;
    return g_map_rc < 0 ? g_map_rc : WASMOS_ERR_XFER_BUFFER_NO_BACKING;
}

int32_t wasmos_xfer_buffer_unmap(int32_t buffer_id) {
    (void)buffer_id;
    return 0;
}

int32_t wasmos_xfer_buffer_release(int32_t buffer_id) {
    (void)buffer_id;
    return 0;
}

/* An open socket over host-memory rings, as a completed handshake leaves it. */
typedef struct {
    wasmos_net_tcp_t sock;
    /* wasmos_ringbuf_hdr_t is aligned(64), and a region starts with one. */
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

/* A stream receive whose wait fails on an empty, open ring ends with the
 * receive's own code. */
static int test_tcp_recv_relays_the_failed_receive(void) {
    open_socket_t o;
    uint8_t buf[8];
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_recv_empty_rc = WASMOS_PEER_GONE;
    if (wasmos_net_tcp_recv(&o.sock, buf, (int32_t)sizeof(buf)) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    return 0;
}

static int test_tcp_send_and_recv_name_their_refusals(void) {
    open_socket_t o;
    uint8_t buf[8] = {0};
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    if (wasmos_net_tcp_recv(0, buf, 8) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_tcp_recv(&o.sock, buf, 0) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_tcp_send(0, buf, 8) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_tcp_send(&o.sock, buf, -1) != WASMOS_ERR_NET_INVALID) {
        return __LINE__;
    }
    o.sock.socket_id = -1;
    if (wasmos_net_tcp_recv(&o.sock, buf, 8) != WASMOS_ERR_NET_NOT_READY ||
        wasmos_net_tcp_send(&o.sock, buf, 8) != WASMOS_ERR_NET_NOT_READY) {
        return __LINE__;
    }
    return 0;
}

/* The stream helpers keep their data results: the bytes queued, the bytes read,
 * and 0 at the end of a closed, drained stream. */
static int test_tcp_data_results_are_unchanged(void) {
    open_socket_t o;
    uint8_t buf[8];
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    if (wasmos_net_tcp_send(&o.sock, "abcd", 4) != 4) {
        return __LINE__;
    }
    if (wasmos_ringbuf_write(&o.sock.rx, "xyz", 3u) != 3u ||
        wasmos_net_tcp_recv(&o.sock, buf, (int32_t)sizeof(buf)) != 3 ||
        memcmp(buf, "xyz", 3) != 0) {
        return __LINE__;
    }
    wasmos_ringbuf_set_flags(&o.sock.rx, WASMOS_RINGBUF_FLAG_PEER_CLOSED);
    if (wasmos_net_tcp_recv(&o.sock, buf, (int32_t)sizeof(buf)) != 0) {
        return __LINE__;
    }
    return 0;
}

static int test_packet_recv_names_each_failure(void) {
    open_socket_t o;
    uint8_t frame[32];
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    /* The wait for a doorbell fails. */
    g_recv_empty_rc = WASMOS_NOENT;
    if (wasmos_net_packet_recv(&o.sock, frame, (int32_t)sizeof(frame), 4) != WASMOS_NOENT) {
        return __LINE__;
    }
    /* Doorbells arrive, a frame does not. */
    script_push(NET_IPC_RX_NOTIFY, 0, 0, 0);
    script_push(NET_IPC_RX_NOTIFY, 0, 0, 0);
    if (wasmos_net_packet_recv(&o.sock, frame, (int32_t)sizeof(frame), 2) !=
        WASMOS_ERR_NET_TIMEOUT) {
        return __LINE__;
    }
    if (wasmos_net_packet_recv(0, frame, 32, 2) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_packet_recv(&o.sock, frame, 0, 2) != WASMOS_ERR_NET_INVALID) {
        return __LINE__;
    }
    o.sock.socket_id = -1;
    if (wasmos_net_packet_recv(&o.sock, frame, 32, 2) != WASMOS_ERR_NET_NOT_READY) {
        return __LINE__;
    }
    return 0;
}

static int test_packet_send_names_each_failure(void) {
    open_socket_t o;
    uint8_t frame[RING_CAP + 16u];
    stubs_reset();
    memset(frame, 0xA5, sizeof(frame));
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    if (wasmos_net_packet_send(&o.sock, frame, 20) != 20) {
        return __LINE__;
    }
    /* Shorter than an ethernet header. */
    if (wasmos_net_packet_send(&o.sock, frame, 13) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_packet_send(0, frame, 20) != WASMOS_ERR_NET_INVALID) {
        return __LINE__;
    }
    /* A frame no ring of this capacity can hold, however empty: its record
     * (4-byte length prefix plus the frame) exceeds the capacity. */
    if (wasmos_net_packet_send(&o.sock, frame, (int32_t)sizeof(frame)) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_packet_send(&o.sock, frame, (int32_t)RING_CAP - 3) != WASMOS_ERR_NET_INVALID) {
        return __LINE__;
    }
    /* A frame that fits the ring, but not beside the 24-byte record already
     * queued: room returns once net-stack drains the ring. */
    if (wasmos_net_packet_send(&o.sock, frame, 40) != WASMOS_ERR_NET_QUEUE_FULL) {
        return __LINE__;
    }
    /* The largest frame the ring holds goes out once the ring is empty. */
    (void)wasmos_ringbuf_skip(&o.sock.tx, 24u);
    if (wasmos_net_packet_send(&o.sock, frame, (int32_t)RING_CAP - 4) != (int32_t)RING_CAP - 4) {
        return __LINE__;
    }
    o.sock.socket_id = -1;
    if (wasmos_net_packet_send(&o.sock, frame, 20) != WASMOS_ERR_NET_NOT_READY) {
        return __LINE__;
    }
    return 0;
}

/* A TX ring whose read index net-stack left past the write index holds no
 * state room can come back to: the send names the corrupt ring rather than the
 * retryable QUEUE_FULL, and queues nothing. */
static int test_packet_send_names_a_corrupt_ring(void) {
    open_socket_t o;
    uint8_t frame[20];
    stubs_reset();
    memset(frame, 0xA5, sizeof(frame));
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    o.sock.tx.hdr->read = o.sock.tx.hdr->write + RING_CAP + 8u;
    if (wasmos_net_packet_send(&o.sock, frame, (int32_t)sizeof(frame)) !=
        WASMOS_ERR_LIBSYS_RING_CORRUPT) {
        return __LINE__;
    }
    if (o.sock.tx.hdr->write != 0u) {
        return __LINE__;
    }
    return 0;
}

static int test_if_hwaddr_names_each_failure(void) {
    uint8_t mac[6] = {0};
    stubs_reset();
    script_push(NET_IPC_RESP, 7, 0x44332211, 0x6655);
    if (wasmos_net_if_hwaddr(STACK_EP, REPLY_EP, mac, 7) != 0 || mac[0] != 0x11 || mac[3] != 0x44 ||
        mac[4] != 0x55 || mac[5] != 0x66) {
        return __LINE__;
    }
    /* net-stack's error reply carries the cause. */
    stubs_reset();
    script_push(NET_IPC_ERROR, 7, WASMOS_ERR_NET_NOT_READY, 0);
    if (wasmos_net_if_hwaddr(STACK_EP, REPLY_EP, mac, 7) != WASMOS_ERR_NET_NOT_READY) {
        return __LINE__;
    }
    /* A reply of a type the helper does not know, with no code of its own. */
    stubs_reset();
    script_push(NET_IPC_RX_NOTIFY, 7, 0, 0);
    if (wasmos_net_if_hwaddr(STACK_EP, REPLY_EP, mac, 7) != WASMOS_ERR_NET_UNEXPECTED_REPLY) {
        return __LINE__;
    }
    /* The request could not be queued. */
    stubs_reset();
    g_send_rc = WASMOS_FULL;
    if (wasmos_net_if_hwaddr(STACK_EP, REPLY_EP, mac, 7) != WASMOS_FULL) {
        return __LINE__;
    }
    /* The receive fails before any reply. */
    stubs_reset();
    g_recv_empty_rc = WASMOS_PEER_GONE;
    if (wasmos_net_if_hwaddr(STACK_EP, REPLY_EP, mac, 7) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    /* Only other requests' messages arrive. */
    stubs_reset();
    for (int i = 0; i < 64; ++i) {
        script_push(NET_IPC_RESP, 900 + i, 0, 0);
    }
    if (wasmos_net_if_hwaddr(STACK_EP, REPLY_EP, mac, 7) != WASMOS_ERR_NET_NO_REPLY) {
        return __LINE__;
    }
    stubs_reset();
    if (wasmos_net_if_hwaddr(-1, REPLY_EP, mac, 7) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_if_hwaddr(STACK_EP, REPLY_EP, 0, 7) != WASMOS_ERR_NET_INVALID) {
        return __LINE__;
    }
    return 0;
}

static int test_resolve_names_each_failure(void) {
    uint32_t addr = 0;
    stubs_reset();
    script_push(NET_IPC_RESP, 9, WASMOS_ERR_NONE, 0x0100007F);
    if (wasmos_net_resolve(STACK_EP, REPLY_EP, "localhost", 9, &addr) != 0 || addr != 0x0100007Fu) {
        return __LINE__;
    }
    /* The resolver's deferred error reply. */
    stubs_reset();
    script_push(NET_IPC_ERROR, 9, WASMOS_ERR_NET_TIMEOUT, 0);
    if (wasmos_net_resolve(STACK_EP, REPLY_EP, "nowhere.invalid", 9, &addr) !=
        WASMOS_ERR_NET_TIMEOUT) {
        return __LINE__;
    }
    stubs_reset();
    g_acquire_rc = WASMOS_ERR_XFER_BUFFER_NO_BACKING;
    if (wasmos_net_resolve(STACK_EP, REPLY_EP, "a", 9, &addr) !=
        WASMOS_ERR_XFER_BUFFER_NO_BACKING) {
        return __LINE__;
    }
    stubs_reset();
    g_write_rc = WASMOS_ERR_XFER_BUFFER_RANGE;
    if (wasmos_net_resolve(STACK_EP, REPLY_EP, "a", 9, &addr) != WASMOS_ERR_XFER_BUFFER_RANGE) {
        return __LINE__;
    }
    stubs_reset();
    g_borrow_rc = WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED;
    if (wasmos_net_resolve(STACK_EP, REPLY_EP, "a", 9, &addr) !=
        WASMOS_ERR_XFER_BUFFER_ALREADY_BORROWED) {
        return __LINE__;
    }
    /* The call itself fails: the request could not be queued. */
    stubs_reset();
    g_send_rc = WASMOS_DENIED;
    if (wasmos_net_resolve(STACK_EP, REPLY_EP, "a", 9, &addr) != WASMOS_DENIED) {
        return __LINE__;
    }
    stubs_reset();
    if (wasmos_net_resolve(STACK_EP, REPLY_EP, "", 9, &addr) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_resolve(STACK_EP, REPLY_EP, 0, 9, &addr) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_resolve(STACK_EP, -1, "a", 9, &addr) != WASMOS_ERR_NET_INVALID) {
        return __LINE__;
    }
    return 0;
}

/* The blocking opens end with the code of the transfer-buffer call that
 * refused, and name a bad argument as their own refusal. */
static int test_blocking_opens_name_their_setup_failure(void) {
    wasmos_net_tcp_t s;
    stubs_reset();
    g_acquire_rc = WASMOS_ERR_XFER_BUFFER_NO_BACKING;
    if (wasmos_net_packet_open(&s, STACK_EP, REPLY_EP, RING_CAP, 1) !=
        WASMOS_ERR_XFER_BUFFER_NO_BACKING) {
        return __LINE__;
    }
    if (wasmos_net_tcp_connect(&s, STACK_EP, REPLY_EP, 0x0100007Fu, 80, RING_CAP, 1) !=
        WASMOS_ERR_XFER_BUFFER_NO_BACKING) {
        return __LINE__;
    }
    stubs_reset();
    g_map_rc = WASMOS_ERR_XFER_BUFFER_NOT_OWNER;
    if (wasmos_net_packet_open(&s, STACK_EP, REPLY_EP, RING_CAP, 1) !=
        WASMOS_ERR_XFER_BUFFER_NOT_OWNER) {
        return __LINE__;
    }
    if (wasmos_net_tls_connect(&s, STACK_EP, REPLY_EP, 0x0100007Fu, 443, RING_CAP, 1, "h") !=
        WASMOS_ERR_XFER_BUFFER_NOT_OWNER) {
        return __LINE__;
    }
    stubs_reset();
    /* A capacity that is not a power of two, and a NULL socket. */
    if (wasmos_net_packet_open(&s, STACK_EP, REPLY_EP, 100u, 1) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_tcp_connect(&s, STACK_EP, REPLY_EP, 0u, 80, 100u, 1) != WASMOS_ERR_NET_INVALID ||
        wasmos_net_packet_open(0, STACK_EP, REPLY_EP, RING_CAP, 1) != WASMOS_ERR_NET_INVALID) {
        return __LINE__;
    }
    return 0;
}

/* A handshake that cannot be armed reports why, and latches that code. */
static int test_handshake_begin_names_its_setup_failure(void) {
    wasmos_net_tcp_t s;
    stubs_reset();
    g_acquire_rc = WASMOS_ERR_XFER_BUFFER_NO_BACKING;
    if (wasmos_net_tcp_connect_begin(&s, STACK_EP, REPLY_EP, 0u, 80, RING_CAP, 1, 0u, 0) !=
            WASMOS_ERR_XFER_BUFFER_NO_BACKING ||
        s.hs_state != WASMOS_NET_HS_ERROR ||
        wasmos_net_tcp_advance(&s) != WASMOS_ERR_XFER_BUFFER_NO_BACKING) {
        return __LINE__;
    }
    if (wasmos_net_tcp_listen_begin(&s, STACK_EP, REPLY_EP, 7000, RING_CAP, 1) !=
            WASMOS_ERR_XFER_BUFFER_NO_BACKING ||
        s.hs_state != WASMOS_NET_HS_ERROR) {
        return __LINE__;
    }
    /* The listen socket's SOCKET_OPEN cannot be queued. */
    stubs_reset();
    g_send_rc = WASMOS_FULL;
    if (wasmos_net_tcp_listen_begin(&s, STACK_EP, REPLY_EP, 7000, RING_CAP, 1) != WASMOS_FULL) {
        return __LINE__;
    }
    stubs_reset();
    if (wasmos_net_tcp_connect_begin(&s, STACK_EP, REPLY_EP, 0u, 80, 100u, 1, 0u, 0) !=
            WASMOS_ERR_NET_INVALID ||
        wasmos_net_tcp_listen_begin(0, STACK_EP, REPLY_EP, 7000, RING_CAP, 1) !=
            WASMOS_ERR_NET_INVALID ||
        wasmos_net_tcp_advance(0) != WASMOS_ERR_NET_INVALID) {
        return __LINE__;
    }
    return 0;
}

/* A handshake step net-stack refuses ends with net-stack's code, which later
 * calls keep returning. */
static int test_handshake_advance_relays_the_error_reply(void) {
    wasmos_net_tcp_t s;
    stubs_reset();
    wasmos_net__reset(&s, STACK_EP, REPLY_EP, 1);
    s.socket_id = 3;
    s.hs_state = WASMOS_NET_HS_C_CONNECT;
    s.hs_pending_rid = 5;
    script_push(NET_IPC_RX_NOTIFY, 0, 0, 0); /* a doorbell ahead of the reply */
    script_push(NET_IPC_ERROR, 5, WASMOS_ERR_NET_IO_ERROR, 0);
    if (wasmos_net_tcp_advance(&s) != WASMOS_ERR_NET_IO_ERROR ||
        s.hs_state != WASMOS_NET_HS_ERROR ||
        wasmos_net_tcp_advance(&s) != WASMOS_ERR_NET_IO_ERROR) {
        return __LINE__;
    }
    /* A passive open whose bind is refused. */
    stubs_reset();
    wasmos_net__reset(&s, STACK_EP, REPLY_EP, 1);
    s.hs_state = WASMOS_NET_HS_L_BIND;
    s.hs_pending_rid = 2;
    script_push(NET_IPC_ERROR, 2, WASMOS_ERR_NET_ADDR_IN_USE, 0);
    if (wasmos_net_tcp_advance(&s) != WASMOS_ERR_NET_ADDR_IN_USE) {
        return __LINE__;
    }
    /* The next step's request cannot be queued. */
    stubs_reset();
    wasmos_net__reset(&s, STACK_EP, REPLY_EP, 1);
    s.hs_state = WASMOS_NET_HS_L_OPEN;
    s.hs_pending_rid = 1;
    script_push(NET_IPC_RESP, 1, 4, 0);
    g_send_rc = WASMOS_PEER_GONE;
    if (wasmos_net_tcp_advance(&s) != WASMOS_PEER_GONE) {
        return __LINE__;
    }
    /* A completed connect reads as ready, and an unanswered step as pending. */
    stubs_reset();
    wasmos_net__reset(&s, STACK_EP, REPLY_EP, 1);
    s.socket_id = 3;
    s.hs_state = WASMOS_NET_HS_C_CONNECT;
    s.hs_pending_rid = 5;
    if (wasmos_net_tcp_advance(&s) != 0) {
        return __LINE__;
    }
    script_push(NET_IPC_RESP, 5, WASMOS_ERR_NONE, 0);
    if (wasmos_net_tcp_advance(&s) != 1 || s.hs_state != WASMOS_NET_HS_READY) {
        return __LINE__;
    }
    return 0;
}

/* A send with more than the TX ring holds ends with WASMOS_ERR_NET_RESET once
 * net-stack has reset the connection (both rings marked, the TX ring full of
 * bytes it never takes), instead of waiting for room that never comes. */
static int test_tcp_send_ends_at_a_reset(void) {
    static uint8_t data[4u * RING_CAP];
    uint8_t fill[RING_CAP];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    memset(fill, 0, sizeof(fill));
    (void)wasmos_ringbuf_write(&o.sock.tx, fill, RING_CAP);
    wasmos_ringbuf_set_flags(&o.sock.tx, WASMOS_RINGBUF_FLAG_RESET);
    wasmos_ringbuf_set_flags(&o.sock.rx,
                             WASMOS_RINGBUF_FLAG_RESET | WASMOS_RINGBUF_FLAG_PEER_CLOSED);
    if (setjmp(g_spin) != 0) {
        return __LINE__; /* waited for room after the reset */
    }
    g_spin_armed = 1;
    if (wasmos_net_tcp_send(&o.sock, data, (int32_t)sizeof(data)) != WASMOS_ERR_NET_RESET) {
        return __LINE__;
    }
    return 0;
}

/* A send with more than the TX ring holds parks for net-stack's doorbells
 * while the ring is full -- the wait for room armed in the ring is what
 * net-stack answers -- rather than yielding, and queues every byte. */
static int test_tcp_send_waits_for_room(void) {
    static uint8_t data[4u * RING_CAP];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_stack_tx = &o.sock.tx;
    for (int i = 0; i < 4; ++i) {
        script_push(NET_IPC_TX_SPACE_NOTIFY, 0, 3, 0);
    }
    if (setjmp(g_spin) != 0) {
        return __LINE__; /* yielded instead of waiting */
    }
    g_spin_armed = 1;
    if (wasmos_net_tcp_send(&o.sock, data, (int32_t)sizeof(data)) != (int32_t)sizeof(data) ||
        g_yields != 0 || g_stack_took + wasmos_ringbuf_used(&o.sock.tx) != sizeof(data)) {
        return __LINE__;
    }
    return 0;
}

/* A stream send with more than the TX ring holds, while net-stack's queue is
 * full for longer than the send lasts: net-stack hears of every write, and
 * the send parks for its doorbells without a yield. */
static int test_tcp_send_at_a_full_stack_queue_never_yields(void) {
    static uint8_t data[4u * RING_CAP];
    open_socket_t o;
    stubs_reset();
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_stack_tx = &o.sock.tx;
    for (int i = 0; i < 4; ++i) {
        script_push(NET_IPC_TX_SPACE_NOTIFY, 0, 3, 0);
    }
    g_send_full = 50;
    if (setjmp(g_spin) != 0) {
        return __LINE__;
    }
    g_spin_armed = 1;
    if (wasmos_net_tcp_send(&o.sock, data, (int32_t)sizeof(data)) != (int32_t)sizeof(data) ||
        g_stack_took + wasmos_ringbuf_used(&o.sock.tx) != sizeof(data)) {
        return __LINE__;
    }
    if (g_yields != 0 || g_stack_informed < 4) {
        return __LINE__; /* yielded, or net-stack missed a write */
    }
    return 0;
}

/* A packet send while net-stack's queue is full leaves net-stack informed of
 * the frame. */
static int test_packet_send_at_a_full_stack_queue_informs_it(void) {
    uint8_t frame[20];
    open_socket_t o;
    stubs_reset();
    memset(frame, 0xA5, sizeof(frame));
    if (open_socket_init(&o) != 0) {
        return __LINE__;
    }
    g_send_full = 50;
    if (wasmos_net_packet_send(&o.sock, frame, (int32_t)sizeof(frame)) != (int32_t)sizeof(frame)) {
        return __LINE__;
    }
    if (g_stack_informed != 1 || g_yields != 0) {
        return __LINE__; /* net-stack was not told of the frame */
    }
    return 0;
}

int main(void) {
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_tcp_recv_relays_the_failed_receive),
        WASMOS_TEST_CASE(test_tcp_send_and_recv_name_their_refusals),
        WASMOS_TEST_CASE(test_tcp_data_results_are_unchanged),
        WASMOS_TEST_CASE(test_tcp_send_ends_at_a_reset),
        WASMOS_TEST_CASE(test_tcp_send_waits_for_room),
        WASMOS_TEST_CASE(test_tcp_send_at_a_full_stack_queue_never_yields),
        WASMOS_TEST_CASE(test_packet_send_at_a_full_stack_queue_informs_it),
        WASMOS_TEST_CASE(test_packet_recv_names_each_failure),
        WASMOS_TEST_CASE(test_packet_send_names_each_failure),
        WASMOS_TEST_CASE(test_packet_send_names_a_corrupt_ring),
        WASMOS_TEST_CASE(test_if_hwaddr_names_each_failure),
        WASMOS_TEST_CASE(test_resolve_names_each_failure),
        WASMOS_TEST_CASE(test_blocking_opens_name_their_setup_failure),
        WASMOS_TEST_CASE(test_handshake_begin_names_its_setup_failure),
        WASMOS_TEST_CASE(test_handshake_advance_relays_the_error_reply),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    printf("test_libc_net: ok\n");
    return 0;
}
