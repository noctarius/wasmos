/* test_net_socket.c — the net stack's socket table (socket.h): slot lifecycle,
 * the owner check that keeps one client off another's socket, and the descriptor
 * validation that stands between a client's claim and an attached ring.
 *
 * src/services/net_stack/socket.c is the only source linked in; the ring buffer
 * is header-only. lwIP is absent, so every state here is the one socket.c itself
 * assigns -- no pcb is created, no handshake completes, and the CLOSING state
 * (entered only from the lwIP error callback) is unreachable. The one
 * exception is CONNECTED for a stream socket, which the linger case assigns
 * itself, as net_stack_tcp_connected would.
 *
 * Each case returns 0 to pass or __LINE__ to fail, and wasmos_test_run_all
 * shuffles the cases and stops at the first failure (test_shuffle.h).
 */
#include "socket.h"

#include <stdint.h>
#include <string.h>

#include "test_shuffle.h"

/* Data-region bytes per ring. Must be a power of two -- wasmos_ringbuf_init
 * refuses anything else, since the ring indexes with `pos & (capacity - 1)`.
 * The value is otherwise arbitrary; the record-drain case sizes its records
 * against it. */
#define CAPACITY 64u

/* The two shared ring regions, one per direction. Each is exactly what
 * wasmos_ringbuf_bytes_for(CAPACITY) asks for -- the 64-byte header plus the
 * data region -- and 64-byte aligned because the header type requires it. They
 * are file statics shared by every case, and the cases run in a shuffled order,
 * so a case that cares about the header state re-initialises it first: a
 * previous case's close leaves PEER_CLOSED set. On target this memory would be
 * an xfer buffer the client owns and the service maps. */
static uint8_t tx_region[WASMOS_RINGBUF_HDR_BYTES + CAPACITY] __attribute__((aligned(64)));
static uint8_t rx_region[WASMOS_RINGBUF_HDR_BYTES + CAPACITY] __attribute__((aligned(64)));

/* Bail out of the case at the first failure, returning the line number as the
 * marker wasmos_test_run_all prints. Nothing is counted and nothing after it in
 * the case runs. */
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr))                                                                               \
            return __LINE__;                                                                       \
    } while (0)

/* An open descriptor that passes every check in net_socket_open: current
 * version, self-declared size, AF_INET/STREAM, and four non-zero buffer/borrow
 * ids (a zero in any of them is the "no capability" spelling and is refused).
 * tx_bytes/rx_bytes describe the regions above, so the attach that follows finds
 * a whole ring. Returned by value; cases mutate one field to build a rejection
 * case. */
static net_socket_open_descriptor_v1_t valid_descriptor(void) {
    net_socket_open_descriptor_v1_t descriptor;
    memset(&descriptor, 0, sizeof(descriptor));
    descriptor.version = NET_SOCKET_OPEN_DESCRIPTOR_VERSION;
    descriptor.bytes = sizeof(descriptor);
    descriptor.family = NET_SOCKET_AF_INET;
    descriptor.type = NET_SOCKET_STREAM;
    descriptor.tx_buffer_id = 11u;
    descriptor.tx_borrow_id = 12u;
    descriptor.tx_bytes = sizeof(tx_region);
    descriptor.rx_buffer_id = 13u;
    descriptor.rx_borrow_id = 14u;
    descriptor.rx_bytes = sizeof(rx_region);
    return descriptor;
}

static int test_open_lifecycle_and_owner_check(void) {
    net_socket_pool_t pool;
    net_socket_pool_init(&pool);
    wasmos_ringbuf_t tx, rx;
    CHECK(wasmos_ringbuf_init(&tx, tx_region, sizeof(tx_region), CAPACITY) == 0);
    CHECK(wasmos_ringbuf_init(&rx, rx_region, sizeof(rx_region), CAPACITY) == 0);
    net_socket_open_descriptor_v1_t descriptor = valid_descriptor();
    uint32_t id = 0;
    CHECK(net_socket_open(&pool, 101u, &descriptor, tx_region, rx_region, &id) == WASMOS_ERR_NONE);
    CHECK(pool.sockets[id].state == NET_SOCKET_OPEN);
    CHECK(pool.sockets[id].tx_ring.hdr == tx.hdr);
    CHECK(pool.sockets[id].rx_ring.hdr == rx.hdr);
    CHECK(net_socket_bind(&pool, 102u, id, 1234u, 0u) == WASMOS_ERR_NET_INVALID);
    CHECK(net_socket_bind(&pool, 101u, id, 1234u, 0u) == WASMOS_ERR_NONE);
    CHECK(net_socket_listen(&pool, 101u, id) == WASMOS_ERR_NONE);
    CHECK(net_socket_connect(&pool, 101u, id, 80u, 0x01020304u) == WASMOS_ERR_NET_INVALID);
    CHECK(net_socket_close(&pool, 102u, id) == WASMOS_ERR_NET_DENIED);
    CHECK(net_socket_close(&pool, 101u, id) == WASMOS_ERR_NONE);
    CHECK(pool.sockets[id].state == NET_SOCKET_FREE);
    CHECK((wasmos_ringbuf_flags(&tx) & WASMOS_RINGBUF_FLAG_PEER_CLOSED) != 0u);
    CHECK((wasmos_ringbuf_flags(&rx) & WASMOS_RINGBUF_FLAG_PEER_CLOSED) != 0u);
    return 0;
}

static int test_rejects_bad_descriptor_or_ring(void) {
    net_socket_pool_t pool;
    net_socket_pool_init(&pool);
    net_socket_open_descriptor_v1_t descriptor = valid_descriptor();
    uint32_t id = 0;
    memset(tx_region, 0, sizeof(tx_region));
    memset(rx_region, 0, sizeof(rx_region));
    CHECK(net_socket_open(&pool, 101u, &descriptor, tx_region, rx_region, &id) ==
          WASMOS_ERR_NET_INVALID);
    wasmos_ringbuf_t tx, rx;
    CHECK(wasmos_ringbuf_init(&tx, tx_region, sizeof(tx_region), CAPACITY) == 0);
    CHECK(wasmos_ringbuf_init(&rx, rx_region, sizeof(rx_region), CAPACITY) == 0);
    descriptor.version++;
    CHECK(net_socket_open(&pool, 101u, &descriptor, tx_region, rx_region, &id) ==
          WASMOS_ERR_NET_INVALID);
    descriptor = valid_descriptor();
    descriptor.rx_borrow_id = 0u;
    CHECK(net_socket_open(&pool, 101u, &descriptor, tx_region, rx_region, &id) ==
          WASMOS_ERR_NET_INVALID);
    return 0;
}

/* A stream connect enters CONNECTING (the TCP handshake is still in flight),
 * while a datagram connect is immediately CONNECTED. */
static int test_connect_state_depends_on_type(void) {
    net_socket_pool_t pool;
    net_socket_pool_init(&pool);
    /* The two regions are file statics shared with the other cases, which run in
     * a shuffled order and leave behind PEER_CLOSED flags or a zeroed header.
     * Only the stamped header matters here, so the handles are discarded --
     * net_socket_open attaches its own. */
    CHECK(wasmos_ringbuf_init(&(wasmos_ringbuf_t){0}, tx_region, sizeof(tx_region), CAPACITY) == 0);
    CHECK(wasmos_ringbuf_init(&(wasmos_ringbuf_t){0}, rx_region, sizeof(rx_region), CAPACITY) == 0);

    net_socket_open_descriptor_v1_t stream = valid_descriptor();
    uint32_t sid = 0;
    CHECK(net_socket_open(&pool, 200u, &stream, tx_region, rx_region, &sid) == WASMOS_ERR_NONE);
    CHECK(net_socket_bind(&pool, 200u, sid, 1000u, 0u) == WASMOS_ERR_NONE);
    CHECK(net_socket_connect(&pool, 200u, sid, 80u, 0x01020304u) == WASMOS_ERR_NONE);
    CHECK(pool.sockets[sid].state == NET_SOCKET_CONNECTING);
    CHECK(pool.sockets[sid].remote_port == 80u);
    CHECK(pool.sockets[sid].remote_addr_v4 == 0x01020304u);
    CHECK(net_socket_close(&pool, 200u, sid) == WASMOS_ERR_NONE);

    net_socket_open_descriptor_v1_t dgram = valid_descriptor();
    dgram.type = NET_SOCKET_DGRAM;
    uint32_t did = 0;
    CHECK(net_socket_open(&pool, 200u, &dgram, tx_region, rx_region, &did) == WASMOS_ERR_NONE);
    CHECK(net_socket_connect(&pool, 200u, did, 53u, 0x08080808u) == WASMOS_ERR_NONE);
    CHECK(pool.sockets[did].state == NET_SOCKET_CONNECTED);
    return 0;
}

/* The record drains (net_stack.c, UDP and packet sockets) loop on
 * net_socket_tx_next_record until it returns a negative code. An empty ring
 * must end the loop at once rather than read as a record or a skip; an
 * over-long record is dropped and the next one delivered; a ring the client
 * corrupted ends every drain at once, however often it is asked. */
static int test_tx_record_drain_stops_and_drops(void) {
    net_socket_pool_t pool;
    net_socket_pool_init(&pool);
    wasmos_ringbuf_t client_tx;
    CHECK(wasmos_ringbuf_init(&client_tx, tx_region, sizeof(tx_region), CAPACITY) == 0);
    CHECK(wasmos_ringbuf_init(&(wasmos_ringbuf_t){0}, rx_region, sizeof(rx_region), CAPACITY) == 0);
    net_socket_open_descriptor_v1_t descriptor = valid_descriptor();
    descriptor.type = NET_SOCKET_DGRAM;
    uint32_t id = 0;
    CHECK(net_socket_open(&pool, 300u, &descriptor, tx_region, rx_region, &id) == WASMOS_ERR_NONE);
    net_socket_t* socket = &pool.sockets[id];
    uint8_t buf[16];

    CHECK(net_socket_tx_next_record(socket, buf, sizeof(buf)) == WASMOS_ERR_LIBSYS_RING_EMPTY);

    uint8_t big[24];
    memset(big, 0xAB, sizeof(big));
    const uint8_t small[3] = {1, 2, 3};
    CHECK(wasmos_ringbuf_write_record(&client_tx, big, sizeof(big)) == (int32_t)sizeof(big));
    CHECK(wasmos_ringbuf_write_record(&client_tx, small, sizeof(small)) == (int32_t)sizeof(small));
    CHECK(net_socket_tx_next_record(socket, buf, sizeof(buf)) == (int32_t)sizeof(small));
    CHECK(memcmp(buf, small, sizeof(small)) == 0);
    CHECK((wasmos_ringbuf_flags(&client_tx) & WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED) != 0u);
    CHECK(net_socket_tx_next_record(socket, buf, sizeof(buf)) == WASMOS_ERR_LIBSYS_RING_EMPTY);

    /* The client moves its write index more than a ring ahead. */
    __atomic_store_n(&client_tx.hdr->write, client_tx.hdr->read + CAPACITY + 1u, __ATOMIC_RELEASE);
    CHECK(net_socket_tx_next_record(socket, buf, sizeof(buf)) == WASMOS_ERR_LIBSYS_RING_CORRUPT);
    CHECK(net_socket_tx_next_record(socket, buf, sizeof(buf)) == WASMOS_ERR_LIBSYS_RING_CORRUPT);
    CHECK(net_socket_close(&pool, 300u, id) == WASMOS_ERR_NONE);
    return 0;
}

/* net_stack_tcp_recv takes a segment only when net_socket_rx_room says it
 * fits, then writes it and acknowledges all of it to lwIP. The room is
 * net-stack's to measure: a client that stores the shared write word back to
 * its read index must not make bytes fit that the write would then cut short
 * (and lwIP would count as delivered); a client that corrupts its read index
 * gets CORRUPT, not back-pressure that waits forever.
 * Regression: #1083 -- the room was wasmos_ringbuf_free, which reads the
 * client-writable shared write word. */
static int test_rx_room_is_net_stacks_to_measure(void) {
    net_socket_pool_t pool;
    net_socket_pool_init(&pool);
    wasmos_ringbuf_t client_rx;
    CHECK(wasmos_ringbuf_init(&(wasmos_ringbuf_t){0}, tx_region, sizeof(tx_region), CAPACITY) == 0);
    CHECK(wasmos_ringbuf_init(&client_rx, rx_region, sizeof(rx_region), CAPACITY) == 0);
    net_socket_open_descriptor_v1_t descriptor = valid_descriptor();
    uint32_t id = 0;
    CHECK(net_socket_open(&pool, 301u, &descriptor, tx_region, rx_region, &id) == WASMOS_ERR_NONE);
    net_socket_t* socket = &pool.sockets[id];
    uint8_t bytes[48];
    memset(bytes, 0x5C, sizeof(bytes));

    CHECK(net_socket_rx_room(socket, CAPACITY) == WASMOS_ERR_NONE);
    CHECK(wasmos_ringbuf_write(&socket->rx_ring, bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(net_socket_rx_room(socket, CAPACITY - 48u) == WASMOS_ERR_NONE);
    CHECK(net_socket_rx_room(socket, 32u) == WASMOS_ERR_NET_QUEUE_FULL);

    /* The client stores the shared write word back to its read index: the
     * ring looks empty to anyone reading the header, yet net-stack's 48 bytes
     * still occupy it. */
    __atomic_store_n(&client_rx.hdr->write, client_rx.hdr->read, __ATOMIC_RELEASE);
    CHECK(net_socket_rx_room(socket, 32u) == WASMOS_ERR_NET_QUEUE_FULL);

    /* The client moves its read index past what net-stack wrote. */
    __atomic_store_n(&client_rx.hdr->read, 49u, __ATOMIC_RELEASE);
    CHECK(net_socket_rx_room(socket, 1u) == WASMOS_ERR_LIBSYS_RING_CORRUPT);
    CHECK(net_socket_rx_room(0, 1u) == WASMOS_ERR_NET_INVALID);
    CHECK(net_socket_close(&pool, 301u, id) == WASMOS_ERR_NONE);
    return 0;
}

/* A connected stream socket's NET_IPC_CLOSE hands it to net-stack's linger
 * (net_socket_linger): the client sees the rings closed and can no longer name
 * the socket, while the slot keeps its rings and borrow ids so net-stack can
 * still drain the TX ring, and is not handed out again until the linger ends.
 * Regression: #1107 -- the close freed the slot and its TX ring at once, so
 * TX bytes beyond lwIP's free send buffer were lost. */
static int test_linger_keeps_the_slot_from_its_client(void) {
    net_socket_pool_t pool;
    net_socket_pool_init(&pool);
    wasmos_ringbuf_t tx, rx;
    CHECK(wasmos_ringbuf_init(&tx, tx_region, sizeof(tx_region), CAPACITY) == 0);
    CHECK(wasmos_ringbuf_init(&rx, rx_region, sizeof(rx_region), CAPACITY) == 0);
    net_socket_open_descriptor_v1_t descriptor = valid_descriptor();
    uint32_t id = 0;
    CHECK(net_socket_open(&pool, 400u, &descriptor, tx_region, rx_region, &id) == WASMOS_ERR_NONE);
    CHECK(net_socket_connect(&pool, 400u, id, 80u, 0x01020304u) == WASMOS_ERR_NONE);
    /* Still CONNECTING: there is nothing a linger could send yet. */
    CHECK(net_socket_linger(&pool, 400u, id, 5u, 0u) == WASMOS_ERR_NET_INVALID);
    /* What net_stack_tcp_connected assigns once the handshake completes. */
    pool.sockets[id].state = NET_SOCKET_CONNECTED;
    CHECK(net_socket_linger(&pool, 401u, id, 5u, 0u) == WASMOS_ERR_NET_DENIED);
    CHECK(net_socket_linger(&pool, 400u, id, 1234u, 0u) == WASMOS_ERR_NONE);
    CHECK(pool.sockets[id].state == NET_SOCKET_LINGER);
    CHECK(pool.sockets[id].linger_progress_ms == 1234u);
    CHECK(pool.sockets[id].tx_borrow_id == 12u);
    CHECK(pool.sockets[id].rx_borrow_id == 14u);
    CHECK(pool.sockets[id].tx_ring.hdr == tx.hdr);
    CHECK((wasmos_ringbuf_flags(&tx) & WASMOS_RINGBUF_FLAG_PEER_CLOSED) != 0u);
    CHECK((wasmos_ringbuf_flags(&rx) & WASMOS_RINGBUF_FLAG_PEER_CLOSED) != 0u);

    /* The former owner cannot name the socket any more. */
    CHECK(net_socket_close(&pool, 400u, id) == WASMOS_ERR_NET_DENIED);
    CHECK(net_socket_linger(&pool, 400u, id, 5u, 0u) == WASMOS_ERR_NET_DENIED);
    CHECK(net_socket_bind(&pool, 400u, id, 1u, 0u) == WASMOS_ERR_NET_INVALID);
    /* A new open gets another slot. */
    uint32_t other = id;
    CHECK(net_socket_open(&pool, 400u, &descriptor, tx_region, rx_region, &other) ==
          WASMOS_ERR_NONE);
    CHECK(other != id);
    CHECK(net_socket_linger_end(&pool, other) == WASMOS_ERR_NET_INVALID);

    CHECK(net_socket_linger_end(&pool, id) == WASMOS_ERR_NONE);
    CHECK(pool.sockets[id].state == NET_SOCKET_FREE);
    CHECK(pool.sockets[id].tx_borrow_id == 0u);
    CHECK(net_socket_linger_end(&pool, id) == WASMOS_ERR_NET_INVALID);
    CHECK(net_socket_linger_end(&pool, NET_SOCKET_MAX) == WASMOS_ERR_NET_INVALID);
    return 0;
}

/* Open a stream socket for `owner` over the two file-static regions with a
 * fresh TX ring, mark it CONNECTED (what net_stack_tcp_connected assigns),
 * and have the client write `written` bytes into its TX ring. Returns the
 * socket id; *client_tx is the client's handle onto the TX ring. */
static uint32_t connected_with_tx(net_socket_pool_t* pool, uint32_t owner, uint32_t written,
                                  wasmos_ringbuf_t* client_tx) {
    uint8_t bytes[CAPACITY];
    memset(bytes, 0x3C, sizeof(bytes));
    net_socket_open_descriptor_v1_t descriptor = valid_descriptor();
    uint32_t id = NET_SOCKET_MAX;
    if (wasmos_ringbuf_init(client_tx, tx_region, sizeof(tx_region), CAPACITY) != 0 ||
        wasmos_ringbuf_init(&(wasmos_ringbuf_t){0}, rx_region, sizeof(rx_region), CAPACITY) != 0 ||
        net_socket_open(pool, owner, &descriptor, tx_region, rx_region, &id) != WASMOS_ERR_NONE ||
        wasmos_ringbuf_write(client_tx, bytes, written) != written) {
        return NET_SOCKET_MAX;
    }
    pool->sockets[id].state = NET_SOCKET_CONNECTED;
    return id;
}

/* The linger closes the pcb -- the peer gets a FIN, a clean end of stream --
 * only when net_socket_tx_drain_state reports the TX ring drained. A ring the
 * kernel revoked (the client exited) reads zeros, and zeroed indices look like
 * an empty ring; reading that as drained while bytes of the stream were never
 * taken would end a truncated stream with a FIN. It must read as lost, as must
 * a corrupt or reset ring. The stream ends at the write index the ring held at
 * the close, or, for a ring revoked before the close was served, at the one
 * the client sent with it.
 * Regression: #1107 */
static int test_tx_drain_state_never_takes_a_revoked_ring_for_drained(void) {
    net_socket_pool_t pool;
    wasmos_ringbuf_t client_tx;
    uint8_t more[8] = {0};

    /* Revoked before net-stack took a byte: its read position is still 0, so
     * the zeroed write index alone looks like an empty ring. */
    net_socket_pool_init(&pool);
    uint32_t id = connected_with_tx(&pool, 500u, 40u, &client_tx);
    CHECK(id < NET_SOCKET_MAX);
    net_socket_t* socket = &pool.sockets[id];
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_LOST); /* not lingering */
    CHECK(net_socket_linger(&pool, 500u, id, 0u, 0u) == WASMOS_ERR_NONE);
    CHECK(socket->linger_tx_end == 40u);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_PENDING);
    memset(tx_region, 0, sizeof(tx_region));
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_LOST);

    /* Revoked after net-stack took part of the stream. */
    net_socket_pool_init(&pool);
    id = connected_with_tx(&pool, 501u, 40u, &client_tx);
    socket = &pool.sockets[id];
    CHECK(net_socket_linger(&pool, 501u, id, 0u, 0u) == WASMOS_ERR_NONE);
    CHECK(wasmos_ringbuf_skip(&socket->tx_ring, 16u) == 16u);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_PENDING);
    memset(tx_region, 0, sizeof(tx_region));
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_LOST);

    /* Bytes the client writes after the close are past the stream's end. */
    net_socket_pool_init(&pool);
    id = connected_with_tx(&pool, 502u, 40u, &client_tx);
    socket = &pool.sockets[id];
    CHECK(net_socket_linger(&pool, 502u, id, 0u, 0u) == WASMOS_ERR_NONE);
    CHECK(wasmos_ringbuf_write(&client_tx, more, sizeof(more)) == sizeof(more));
    CHECK(wasmos_ringbuf_skip(&socket->tx_ring, 40u) == 40u);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_DRAINED);

    /* Revoked before the close was served: the end is the client's. */
    net_socket_pool_init(&pool);
    id = connected_with_tx(&pool, 503u, 40u, &client_tx);
    socket = &pool.sockets[id];
    CHECK(wasmos_ringbuf_skip(&socket->tx_ring, 40u) == 40u);
    memset(tx_region, 0, sizeof(tx_region));
    CHECK(net_socket_linger(&pool, 503u, id, 0u, 48u) == WASMOS_ERR_NONE);
    CHECK(socket->linger_tx_end == 48u);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_LOST);
    net_socket_pool_init(&pool);
    id = connected_with_tx(&pool, 504u, 40u, &client_tx);
    socket = &pool.sockets[id];
    CHECK(wasmos_ringbuf_skip(&socket->tx_ring, 40u) == 40u);
    memset(tx_region, 0, sizeof(tx_region));
    CHECK(net_socket_linger(&pool, 504u, id, 0u, 40u) == WASMOS_ERR_NONE);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_DRAINED);

    /* A client that moves its write index behind the stream's end, or more
     * than a ring ahead, and a ring marked reset. */
    net_socket_pool_init(&pool);
    id = connected_with_tx(&pool, 505u, 40u, &client_tx);
    socket = &pool.sockets[id];
    CHECK(net_socket_linger(&pool, 505u, id, 0u, 0u) == WASMOS_ERR_NONE);
    CHECK(wasmos_ringbuf_skip(&socket->tx_ring, 16u) == 16u);
    __atomic_store_n(&client_tx.hdr->write, 20u, __ATOMIC_RELEASE);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_LOST);
    __atomic_store_n(&client_tx.hdr->write, 16u + CAPACITY + 1u, __ATOMIC_RELEASE);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_LOST);
    __atomic_store_n(&client_tx.hdr->write, 40u, __ATOMIC_RELEASE);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_PENDING);
    wasmos_ringbuf_set_flags(&client_tx, WASMOS_RINGBUF_FLAG_RESET);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_LOST);
    CHECK(net_socket_tx_drain_state(0) == NET_SOCKET_TX_LOST);
    return 0;
}

/* A lingering socket whose client waited until net-stack took every byte,
 * then exited (wasmos_tls_net_close does that wait), has nothing left to
 * send: the revoke that follows the exit must not turn the linger into a
 * reset. Taking the zeroed ring for lost there would abort a connection that
 * main closed gracefully, and drop the unacknowledged tail with it.
 * Regression: #1107 (review of #1127) -- a revoked ring always read as lost. */
static int test_tx_fully_taken_then_revoked_is_drained(void) {
    net_socket_pool_t pool;
    net_socket_pool_init(&pool);
    wasmos_ringbuf_t client_tx;
    CHECK(wasmos_ringbuf_init(&client_tx, tx_region, sizeof(tx_region), CAPACITY) == 0);
    CHECK(wasmos_ringbuf_init(&(wasmos_ringbuf_t){0}, rx_region, sizeof(rx_region), CAPACITY) == 0);
    net_socket_open_descriptor_v1_t descriptor = valid_descriptor();
    uint32_t id = 0;
    CHECK(net_socket_open(&pool, 600u, &descriptor, tx_region, rx_region, &id) == WASMOS_ERR_NONE);
    net_socket_t* socket = &pool.sockets[id];
    pool.sockets[id].state = NET_SOCKET_CONNECTED;
    uint8_t bytes[40];
    memset(bytes, 0x7E, sizeof(bytes));
    CHECK(wasmos_ringbuf_write(&client_tx, bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(net_socket_linger(&pool, 600u, id, 0u, 0u) == WASMOS_ERR_NONE);
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_PENDING);
    CHECK(wasmos_ringbuf_skip(&socket->tx_ring, sizeof(bytes)) == sizeof(bytes));
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_DRAINED);
    memset(tx_region, 0, sizeof(tx_region));
    CHECK(net_socket_tx_drain_state(socket) == NET_SOCKET_TX_DRAINED);
    CHECK(net_socket_linger_end(&pool, id) == WASMOS_ERR_NONE);
    return 0;
}

int main(void) {
    /* Randomized order: a case that leaks state must not be able to make its
     * neighbour pass. Replay a failure with WASMOS_TEST_SEED. */
    static const wasmos_test_case_t cases[] = {
        WASMOS_TEST_CASE(test_open_lifecycle_and_owner_check),
        WASMOS_TEST_CASE(test_rejects_bad_descriptor_or_ring),
        WASMOS_TEST_CASE(test_connect_state_depends_on_type),
        WASMOS_TEST_CASE(test_tx_record_drain_stops_and_drops),
        WASMOS_TEST_CASE(test_rx_room_is_net_stacks_to_measure),
        WASMOS_TEST_CASE(test_linger_keeps_the_slot_from_its_client),
        WASMOS_TEST_CASE(test_tx_drain_state_never_takes_a_revoked_ring_for_drained),
        WASMOS_TEST_CASE(test_tx_fully_taken_then_revoked_is_drained),
    };
    if (wasmos_test_run_all(cases, (int)(sizeof(cases) / sizeof(cases[0]))) != 0) {
        return 1;
    }
    return 0;
}
