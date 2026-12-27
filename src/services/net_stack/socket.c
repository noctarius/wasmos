#include "socket.h"

static net_socket_t* socket_owned(net_socket_pool_t* pool, uint32_t owner_endpoint,
                                  uint32_t socket_id) {
    if (pool == 0 || owner_endpoint == 0u || socket_id >= NET_SOCKET_MAX)
        return 0;
    net_socket_t* socket = &pool->sockets[socket_id];
    /* A lingering socket has no owner (owner_endpoint 0, never valid); the
     * state is checked too, so no client request reaches one. */
    if (socket->state == NET_SOCKET_FREE || socket->state == NET_SOCKET_LINGER ||
        socket->owner_endpoint != owner_endpoint)
        return 0;
    return socket;
}

void net_socket_pool_init(net_socket_pool_t* pool) {
    if (pool != 0)
        __builtin_memset(pool, 0, sizeof(*pool));
}

int32_t net_socket_open(net_socket_pool_t* pool, uint32_t owner_endpoint,
                        const net_socket_open_descriptor_v1_t* descriptor, void* tx_base,
                        void* rx_base, uint32_t* out_socket_id) {
    if (pool == 0 || descriptor == 0 || out_socket_id == 0 || owner_endpoint == 0u)
        return WASMOS_ERR_NET_INVALID;
    if (descriptor->version != NET_SOCKET_OPEN_DESCRIPTOR_VERSION ||
        descriptor->bytes != sizeof(*descriptor) ||
        (descriptor->family != NET_SOCKET_AF_INET && descriptor->family != NET_SOCKET_AF_INET6 &&
         descriptor->family != NET_SOCKET_AF_PACKET) ||
        (descriptor->type != NET_SOCKET_STREAM && descriptor->type != NET_SOCKET_DGRAM &&
         descriptor->type != NET_SOCKET_RAW) ||
        /* The two axes are not independent in practice: RAW carries an ethernet
         * header, which only the link-layer family can address, and AF_PACKET
         * has no protocol above it to run a stream or datagram over. */
        ((descriptor->family == NET_SOCKET_AF_PACKET) != (descriptor->type == NET_SOCKET_RAW)) ||
        descriptor->tx_buffer_id == 0u || descriptor->tx_borrow_id == 0u ||
        descriptor->rx_buffer_id == 0u || descriptor->rx_borrow_id == 0u || tx_base == 0 ||
        rx_base == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    for (uint32_t id = 0; id < NET_SOCKET_MAX; ++id) {
        net_socket_t* socket = &pool->sockets[id];
        if (socket->state != NET_SOCKET_FREE)
            continue;
        if (wasmos_ringbuf_attach(&socket->tx_ring, tx_base, descriptor->tx_bytes) != 0 ||
            wasmos_ringbuf_attach(&socket->rx_ring, rx_base, descriptor->rx_bytes) != 0) {
            return WASMOS_ERR_NET_INVALID;
        }
        socket->state = NET_SOCKET_OPEN;
        socket->owner_endpoint = owner_endpoint;
        socket->family = descriptor->family;
        socket->type = descriptor->type;
        socket->stack_id = descriptor->stack_id;
        socket->tx_buffer_id = descriptor->tx_buffer_id;
        socket->tx_borrow_id = descriptor->tx_borrow_id;
        socket->rx_buffer_id = descriptor->rx_buffer_id;
        socket->rx_borrow_id = descriptor->rx_borrow_id;
        /* Copy the SNI/verification hostname (bounded, NUL terminated) so the
         * pcb-open path can hand it to mbedTLS. */
        socket->sni_len = 0u;
        if (descriptor->sni_len > 0u) {
            uint16_t n = descriptor->sni_len;
            if (n > NET_SOCKET_SNI_MAX - 1u)
                n = NET_SOCKET_SNI_MAX - 1u;
            for (uint16_t i = 0u; i < n; ++i)
                socket->sni[i] = descriptor->sni[i];
            socket->sni[n] = 0u;
            socket->sni_len = n;
        }
        *out_socket_id = id;
        return WASMOS_ERR_NONE;
    }
    return WASMOS_ERR_NET_NO_MEM;
}

int32_t net_socket_bind(net_socket_pool_t* pool, uint32_t owner_endpoint, uint32_t socket_id,
                        uint16_t port, uint32_t addr_v4) {
    net_socket_t* socket = socket_owned(pool, owner_endpoint, socket_id);
    if (socket == 0 || socket->state != NET_SOCKET_OPEN)
        return WASMOS_ERR_NET_INVALID;
    socket->local_port = port;
    socket->local_addr_v4 = addr_v4;
    socket->state = NET_SOCKET_BOUND;
    return WASMOS_ERR_NONE;
}

int32_t net_socket_connect(net_socket_pool_t* pool, uint32_t owner_endpoint, uint32_t socket_id,
                           uint16_t port, uint32_t addr_v4) {
    net_socket_t* socket = socket_owned(pool, owner_endpoint, socket_id);
    if (socket == 0 || (socket->state != NET_SOCKET_OPEN && socket->state != NET_SOCKET_BOUND))
        return WASMOS_ERR_NET_INVALID;
    socket->remote_port = port;
    socket->remote_addr_v4 = addr_v4;
    /* A datagram socket is connected immediately; a stream socket enters
     * CONNECTING until its TCP handshake completes in a lwIP callback. */
    socket->state =
        (socket->type == NET_SOCKET_STREAM) ? NET_SOCKET_CONNECTING : NET_SOCKET_CONNECTED;
    return WASMOS_ERR_NONE;
}

int32_t net_socket_listen(net_socket_pool_t* pool, uint32_t owner_endpoint, uint32_t socket_id) {
    net_socket_t* socket = socket_owned(pool, owner_endpoint, socket_id);
    if (socket == 0 || socket->type != NET_SOCKET_STREAM || socket->state != NET_SOCKET_BOUND)
        return WASMOS_ERR_NET_INVALID;
    socket->state = NET_SOCKET_LISTENING;
    return WASMOS_ERR_NONE;
}

int32_t net_socket_close(net_socket_pool_t* pool, uint32_t owner_endpoint, uint32_t socket_id) {
    net_socket_t* socket = socket_owned(pool, owner_endpoint, socket_id);
    if (socket == 0)
        return WASMOS_ERR_NET_DENIED;
    wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_PEER_CLOSED);
    wasmos_ringbuf_set_flags(&socket->rx_ring, WASMOS_RINGBUF_FLAG_PEER_CLOSED);
    __builtin_memset(socket, 0, sizeof(*socket));
    return WASMOS_ERR_NONE;
}

int32_t net_socket_linger(net_socket_pool_t* pool, uint32_t owner_endpoint, uint32_t socket_id,
                          uint32_t now_ms, uint32_t client_tx_end) {
    net_socket_t* socket = socket_owned(pool, owner_endpoint, socket_id);
    if (socket == 0)
        return WASMOS_ERR_NET_DENIED;
    if (socket->type != NET_SOCKET_STREAM || socket->state != NET_SOCKET_CONNECTED)
        return WASMOS_ERR_NET_INVALID;
    uint32_t end = __atomic_load_n(&socket->tx_ring.hdr->write, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&socket->tx_ring.hdr->magic, __ATOMIC_ACQUIRE) != WASMOS_RINGBUF_MAGIC)
        end = client_tx_end;
    wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_PEER_CLOSED);
    wasmos_ringbuf_set_flags(&socket->rx_ring, WASMOS_RINGBUF_FLAG_PEER_CLOSED);
    socket->linger_progress_ms = now_ms;
    socket->linger_tx_end = end;
    socket->owner_endpoint = 0u;
    socket->state = NET_SOCKET_LINGER;
    return WASMOS_ERR_NONE;
}

int32_t net_socket_linger_end(net_socket_pool_t* pool, uint32_t socket_id) {
    if (pool == 0 || socket_id >= NET_SOCKET_MAX ||
        pool->sockets[socket_id].state != NET_SOCKET_LINGER)
        return WASMOS_ERR_NET_INVALID;
    __builtin_memset(&pool->sockets[socket_id], 0, sizeof(pool->sockets[socket_id]));
    return WASMOS_ERR_NONE;
}

net_socket_tx_state_t net_socket_tx_drain_state(const net_socket_t* socket) {
    if (socket == 0 || socket->state != NET_SOCKET_LINGER || socket->tx_ring.hdr == 0)
        return NET_SOCKET_TX_LOST;
    if ((wasmos_ringbuf_flags(&socket->tx_ring) & WASMOS_RINGBUF_FLAG_RESET) != 0u)
        return NET_SOCKET_TX_LOST;
    const uint32_t left = socket->linger_tx_end - socket->tx_ring.my_read;
    if (left == 0u)
        return NET_SOCKET_TX_DRAINED;
    int32_t avail = wasmos_ringbuf_avail(&socket->tx_ring, 1u);
    /* After the indices: the magic shares their page, so a magic still intact
     * here means the indices were read before any revoke replaced that page
     * with zeros. */
    if (__atomic_load_n(&socket->tx_ring.hdr->magic, __ATOMIC_ACQUIRE) != WASMOS_RINGBUF_MAGIC)
        return NET_SOCKET_TX_LOST;
    if (avail <= 0 || left > socket->tx_ring.capacity || (uint32_t)avail < left)
        return NET_SOCKET_TX_LOST;
    return NET_SOCKET_TX_PENDING;
}

int32_t net_socket_tx_next_record(net_socket_t* socket, void* buf, uint32_t cap) {
    if (socket == 0 || buf == 0)
        return WASMOS_ERR_NET_INVALID;
    for (;;) {
        uint32_t len = 0u;
        int32_t got = wasmos_ringbuf_read_record(&socket->tx_ring, buf, cap, &len);
        if (got != WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE)
            return got;
        /* read_record validated len + 4 against the published span before it
         * reported the length, so the skip drops exactly this record. */
        (void)wasmos_ringbuf_skip(&socket->tx_ring, len + 4u);
        wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
    }
}

int32_t net_socket_rx_room(net_socket_t* socket, uint32_t len) {
    if (socket == 0)
        return WASMOS_ERR_NET_INVALID;
    int32_t room = wasmos_ringbuf_space(&socket->rx_ring, 1u);
    if (room < 0)
        return room;
    return (uint32_t)room >= len ? WASMOS_ERR_NONE : WASMOS_ERR_NET_QUEUE_FULL;
}
