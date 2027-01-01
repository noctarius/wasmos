/* net.h - minimal net-stack client helpers for WASM apps.
 *
 * System-wide, dependency-light entry points for talking to the `net.stack`
 * service: DNS resolution plus TCP/TLS stream sockets over the zero-copy ring
 * data plane, so apps need not hand-roll raw NET_IPC_* traffic.
 */
#ifndef WASMOS_NET_H
#define WASMOS_NET_H

#include <stdint.h>

#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/ringbuf.h"
#include "wasmos_driver_abi.h"

/* Status convention of every helper in this file: a failure is a negative
 * packed code (abi/errors.yaml), never a bare -1, so wasmos_strerror decodes a
 * return value directly. A code a host call or net-stack already produced is
 * returned unchanged -- a WASMOS_ERR_XFER_BUFFER_* from a transfer-buffer call,
 * the transport status of a send or receive, the WASMOS_ERR_NET_* an error
 * reply carries. The helpers' own refusals are:
 *   WASMOS_ERR_NET_INVALID           a NULL pointer, a negative endpoint, an
 *                                    empty hostname, a length out of range
 *                                    (a frame the ring can never hold
 *                                    included), or a ring capacity that is
 *                                    not a power of two;
 *   WASMOS_ERR_NET_NOT_READY         the socket is not open (no completed
 *                                    open or handshake), or a handshake reply
 *                                    arrives with none armed;
 *   WASMOS_ERR_NET_NO_REPLY          the awaited reply did not arrive within
 *                                    the helper's retry budget;
 *   WASMOS_ERR_NET_UNEXPECTED_REPLY  net-stack answered with something that
 *                                    is neither a response nor an error reply
 *                                    carrying a code;
 *   WASMOS_ERR_NET_QUEUE_FULL        the TX ring has no room for the frame
 *                                    until net-stack drains it
 *                                    (wasmos_net_packet_send; retryable);
 *   WASMOS_ERR_NET_TIMEOUT           no frame arrived within the caller's
 *                                    rounds (wasmos_net_packet_recv).
 * The same refusals made by net-stack carry the same codes: the helpers are
 * the client half of the net domain. */

/* The status a net-stack reply carries: its arg0 for a NET_IPC_RESP (0, a
 * non-negative datum such as a socket id, or a negative code), the negative
 * packed code of a NET_IPC_ERROR, and WASMOS_ERR_NET_UNEXPECTED_REPLY for
 * any other message. */
static inline int32_t wasmos_net__reply_status(const wasmos_ipc_message_t* reply) {
    if (reply->type == NET_IPC_RESP) {
        return (int32_t)reply->arg0;
    }
    if (reply->type == NET_IPC_ERROR && (int32_t)reply->arg0 < 0) {
        return (int32_t)reply->arg0;
    }
    return WASMOS_ERR_NET_UNEXPECTED_REPLY;
}

/* Resolve `hostname` to an IPv4 address through net.stack (NET_IPC_RESOLVE).
 *
 * Synchronous from the caller's view: the request is sent and this blocks on
 * `reply_ep` for the reply. net-stack itself never blocks - it defers the reply
 * until lwIP's DNS callback fires, so a slow lookup does not stall the stack.
 * `request_id` must be unique on `reply_ep`. On success returns 0 and writes the
 * resolved address as a network-order IPv4 word (octet a in the low byte, the
 * form lwIP uses) to *out_addr_no. Otherwise returns a negative code:
 * WASMOS_ERR_NET_INVALID for a negative endpoint or a NULL or empty
 * hostname, the code of the transfer-buffer call that refused the name, the
 * status of wasmos_ipc_call, the code of net-stack's error reply (an unknown
 * name, or WASMOS_ERR_NET_TIMEOUT), or WASMOS_ERR_NET_UNEXPECTED_REPLY. */
static inline int32_t wasmos_net_resolve(int32_t stack_ep, int32_t reply_ep, const char* hostname,
                                         int32_t request_id, uint32_t* out_addr_no) {
    wasmos_ipc_message_t reply;
    int32_t len = 0;
    int32_t bid;
    int32_t grant;
    int32_t rc;
    if (stack_ep < 0 || reply_ep < 0 || hostname == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    while (hostname[len] != '\0') {
        len++;
    }
    if (len <= 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    bid = wasmos_xfer_buffer_acquire(len);
    if (bid < 0) {
        return bid;
    }
    rc = wasmos_xfer_buffer_write(bid, hostname, len, 0);
    if (rc != 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return rc;
    }
    grant = wasmos_xfer_buffer_borrow(stack_ep, bid, WASMOS_BUFFER_GRANT_READ);
    if (grant < 0) {
        (void)wasmos_xfer_buffer_release(bid);
        return grant;
    }
    /* net-stack maps the name, copies it, and unmaps before it can reply, so the
     * buffer is safe to release once the (possibly deferred) reply arrives. */
    rc = wasmos_ipc_call(
        stack_ep, reply_ep, NET_IPC_RESOLVE, request_id, bid, grant, len, 0, &reply);
    (void)wasmos_xfer_buffer_release(bid);
    if (rc != 0) {
        return rc;
    }
    rc = wasmos_net__reply_status(&reply);
    if (rc != WASMOS_ERR_NONE) {
        return rc < 0 ? rc : WASMOS_ERR_NET_UNEXPECTED_REPLY;
    }
    if (out_addr_no != 0) {
        *out_addr_no = reply.arg1;
    }
    return 0;
}

/* --- TCP stream sockets over the zero-copy ring data plane ---------------- *
 *
 * A connected TCP socket whose TX/RX byte rings (wasmos/ringbuf.h) are the app's
 * own xfer-buffer objects, overlaid into linear memory with wasmos_xfer_buffer_map
 * and borrowed to net.stack (docs/architecture/22). Payload never travels in IPC:
 * the app writes/reads the rings in place and only exchanges lightweight
 * doorbells with net-stack: a ring of net-stack's TX doorbell endpoint
 * (wasmos_ipc_notify) after each TX write, and NET_IPC_RX_NOTIFY /
 * NET_IPC_TX_SPACE_NOTIFY messages back (docs/architecture/22, "Doorbells and
 * wakeups"). */
typedef struct {
    /* Peer and reply addressing, set by wasmos_net__reset and stable for the
     * socket's life. */
    int32_t stack_ep;
    int32_t reply_ep;
    /* net-stack's handle for the connected socket, -1 until the handshake
     * completes; every doorbell carries it. */
    int32_t socket_id;
    /* Owned transfer buffers: the two data rings, and the socket-open
     * descriptor (released as soon as net-stack has copied it). -1 when not
     * held — wasmos_net_tcp_close relies on that to stay idempotent. */
    int32_t tx_bid;
    int32_t rx_bid;
    int32_t desc_bid;
    /* Borrow ids handed to net.stack for the rings; they stay live for as long
     * as the socket does. */
    int32_t tx_grant;
    int32_t rx_grant;
    /* Next request id to use on reply_ep; private to this socket, so two
     * sockets sharing a reply endpoint need disjoint id_base ranges. */
    int32_t request_id;
    wasmos_ringbuf_t tx; /* app is producer */
    wasmos_ringbuf_t rx; /* app is consumer */
    /* Non-blocking handshake state (all zero / WASMOS_NET_HS_IDLE until a
     * *_begin call arms it; stepped by wasmos_net_tcp_advance on each doorbell). */
    int32_t hs_state;       /* WASMOS_NET_HS_* */
    int32_t hs_err;         /* the negative code that failed it, once hs_state == ERROR */
    int32_t hs_pending_rid; /* request_id of the in-flight step */
    int32_t hs_listen_id;   /* passive open: the listening socket id */
    int32_t hs_l_tx_bid;    /* passive open: listen placeholder ring bids */
    int32_t hs_l_rx_bid;
    uint32_t hs_cap;  /* per-direction data-ring capacity */
    uint32_t hs_port; /* bind (passive) / connect (active) port */
    uint32_t hs_addr; /* connect address, network order (active) */
    /* net-stack's TX doorbell, the notification endpoint the SOCKET_OPEN or
     * ACCEPT reply names in arg1 and this process holds a ring of; -1 until
     * then. A ring is never refused for room, so net-stack hears of every
     * write. */
    int32_t tx_doorbell;
    /* 0, or the code a ring of the TX doorbell was refused with (WASMOS_NOENT
     * once net-stack is gone). Kept for the socket's life: no doorbell reaches
     * net-stack after it, so every later wasmos_net_tcp_send and
     * wasmos/tls_net.h call reports it rather than waiting. */
    int32_t tx_error;
} wasmos_net_tcp_t;

/* Handshake states for wasmos_net_tcp_advance (see wasmos_net_tcp_connect_begin /
 * wasmos_net_tcp_listen_begin). Active = client connect; passive = server accept. */
enum {
    WASMOS_NET_HS_IDLE = 0,
    WASMOS_NET_HS_C_OPEN,    /* active: awaiting SOCKET_OPEN reply */
    WASMOS_NET_HS_C_CONNECT, /* active: awaiting CONNECT reply (deferred) */
    WASMOS_NET_HS_L_OPEN,    /* passive: awaiting listen SOCKET_OPEN reply */
    WASMOS_NET_HS_L_BIND,    /* passive: awaiting BIND reply */
    WASMOS_NET_HS_L_LISTEN,  /* passive: awaiting LISTEN reply */
    WASMOS_NET_HS_L_ACCEPT,  /* passive: awaiting ACCEPT reply (deferred) */
    WASMOS_NET_HS_READY,     /* socket connected/accepted; g_sock live */
    WASMOS_NET_HS_ERROR,     /* handshake failed; see hs_err */
};

/* Wait for any single message on `ep` and receive it into `*out`.
 * wasmos_ipc_recv_message blocks in the kernel until one arrives, so the loop
 * only re-arms after a receive error: it yields and retries a bounded number of
 * times. Returns 0 on arrival, or, once the retries are exhausted, the negative
 * code the last receive failed with (abi/hostcalls.yaml ipc_recv_messages);
 * WASMOS_ERR_NET_NO_REPLY stands in for a last receive that reported neither
 * a message nor a code. */
static inline int32_t wasmos_net__recv_on(int32_t ep, wasmos_ipc_message_t* out) {
    int32_t rc = 0;
    for (int32_t spin = 0; spin < 300000; ++spin) {
        rc = wasmos_ipc_recv_message(ep, out);
        if (rc == 1) {
            return 0;
        }
        (void)wasmos_sched_yield();
    }
    return rc < 0 ? rc : WASMOS_ERR_NET_NO_REPLY;
}

/* Wait for the reply that matches `request_id`, dropping unrelated messages.
 * Returns 0 with the reply in `*out`, the code of a wait that failed
 * (wasmos_net__recv_on), or WASMOS_ERR_NET_NO_REPLY once 64 other messages
 * have passed without it.
 * TODO(#139): wasmos_net_resolve (through wasmos_ipc_call) and, through this
 * wait, wasmos_net__connect_flags, wasmos_net_if_hwaddr and
 * wasmos_net_packet_open are synchronous request/reply exchanges; a caller
 * that serves an endpoint cannot serve it while one of them blocks. */
static inline int32_t wasmos_net__recv_reply(int32_t ep, int32_t request_id,
                                             wasmos_ipc_message_t* out) {
    for (int32_t round = 0; round < 64; ++round) {
        int32_t rc = wasmos_net__recv_on(ep, out);
        if (rc != 0) {
            return rc;
        }
        if (out->request_id == request_id) {
            return 0;
        }
    }
    return WASMOS_ERR_NET_NO_REPLY;
}

/* wasmos_net__recv_reply, then the status of the reply it received
 * (wasmos_net__reply_status): a NET_IPC_RESP's arg0, or a negative code. */
static inline int32_t wasmos_net__recv_status(int32_t ep, int32_t request_id,
                                              wasmos_ipc_message_t* out) {
    int32_t rc = wasmos_net__recv_reply(ep, request_id, out);
    return rc != 0 ? rc : wasmos_net__reply_status(out);
}

/* Acquire a TX/RX data-ring pair, overlay both into linear memory, build the
 * ring headers in place, and borrow them read/write to `stack_ep`. On success
 * s->tx/s->rx are ready to read/write and s->tx_bid/rx_bid/tx_grant/rx_grant own
 * the backing. Returns 0 on success; otherwise the code of the first acquire,
 * map or borrow that refused, or WASMOS_ERR_NET_INVALID for a `cap` no ring
 * can be built with (not a power of two). The caller cleans up: the ids
 * acquired before the failure are left in `s`. */
static inline int32_t wasmos_net__setup_rings(wasmos_net_tcp_t* s, int32_t stack_ep, uint32_t cap) {
    uint32_t region = wasmos_ringbuf_bytes_for(cap);
    int32_t tx_off;
    int32_t rx_off;
    s->tx_bid = wasmos_xfer_buffer_acquire((int32_t)region);
    s->rx_bid = wasmos_xfer_buffer_acquire((int32_t)region);
    if (s->tx_bid < 0) {
        return s->tx_bid;
    }
    if (s->rx_bid < 0) {
        return s->rx_bid;
    }
    tx_off = wasmos_xfer_buffer_map(s->tx_bid);
    rx_off = wasmos_xfer_buffer_map(s->rx_bid);
    if (tx_off < 0) {
        return tx_off;
    }
    if (rx_off < 0) {
        return rx_off;
    }
    if (wasmos_ringbuf_init(&s->tx, (void*)(uintptr_t)tx_off, region, cap) != 0 ||
        wasmos_ringbuf_init(&s->rx, (void*)(uintptr_t)rx_off, region, cap) != 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    s->tx_grant = wasmos_xfer_buffer_borrow(
        stack_ep, s->tx_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    s->rx_grant = wasmos_xfer_buffer_borrow(
        stack_ep, s->rx_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    if (s->tx_grant < 0) {
        return s->tx_grant;
    }
    if (s->rx_grant < 0) {
        return s->rx_grant;
    }
    return 0;
}

/* Fill a STREAM socket-open descriptor for the given TX/RX ring grants. `region`
 * is the per-direction ring region size (wasmos_ringbuf_bytes_for(cap)). Taking
 * the ring ids explicitly lets both the data rings (s->tx_bid/…) and a listen
 * socket's placeholder rings share one builder. For a TLS socket
 * (NET_SOCKET_OPEN_FLAG_TLS) the SNI/verification hostname is copied in; `sni` is
 * ignored (may be NULL) for plain TCP. */
static inline void wasmos_net__fill_desc(net_socket_open_descriptor_v1_t* desc, int32_t tx_bid,
                                         int32_t tx_grant, int32_t rx_bid, int32_t rx_grant,
                                         uint32_t region, uint32_t open_flags, const char* sni) {
    uint32_t i;
    for (i = 0; i < sizeof(*desc); ++i) {
        ((uint8_t*)desc)[i] = 0u;
    }
    desc->version = NET_SOCKET_OPEN_DESCRIPTOR_VERSION;
    desc->bytes = (uint16_t)sizeof(*desc);
    desc->family = NET_SOCKET_AF_INET;
    desc->type = NET_SOCKET_STREAM;
    desc->flags = open_flags;
    desc->tx_buffer_id = (uint32_t)tx_bid;
    desc->tx_borrow_id = (uint32_t)tx_grant;
    desc->tx_bytes = region;
    desc->rx_buffer_id = (uint32_t)rx_bid;
    desc->rx_borrow_id = (uint32_t)rx_grant;
    desc->rx_bytes = region;
    desc->sni_len = 0u;
    if ((open_flags & NET_SOCKET_OPEN_FLAG_TLS) && sni != 0) {
        i = 0u;
        while (sni[i] != '\0' && i < NET_SOCKET_SNI_MAX - 1u) {
            desc->sni[i] = (uint8_t)sni[i];
            i++;
        }
        desc->sni_len = (uint16_t)i;
    }
}

/* Placeholder capacity for a listen socket's (never-used) rings; power of two. */
#define WASMOS_NET_LISTEN_CAP 256u

/* Compose a fresh 64-byte ring header into an (unmapped) xfer buffer via the copy
 * path. Used for a listen socket's placeholder rings, which never carry data.
 * Returns wasmos_xfer_buffer_write's status. */
static inline int32_t wasmos_net__write_ring_header(int32_t bid, uint32_t capacity) {
    uint8_t hdr[WASMOS_RINGBUF_HDR_BYTES];
    uint32_t i;
    for (i = 0u; i < sizeof(hdr); ++i) {
        hdr[i] = 0u;
    }
    /* magic@0, version@4, hdr_bytes@6, capacity@8 (little-endian) */
    hdr[0] = (uint8_t)(WASMOS_RINGBUF_MAGIC & 0xFFu);
    hdr[1] = (uint8_t)((WASMOS_RINGBUF_MAGIC >> 8) & 0xFFu);
    hdr[2] = (uint8_t)((WASMOS_RINGBUF_MAGIC >> 16) & 0xFFu);
    hdr[3] = (uint8_t)((WASMOS_RINGBUF_MAGIC >> 24) & 0xFFu);
    hdr[4] = (uint8_t)(WASMOS_RINGBUF_VERSION & 0xFFu);
    hdr[6] = (uint8_t)(WASMOS_RINGBUF_HDR_BYTES & 0xFFu);
    hdr[7] = (uint8_t)((WASMOS_RINGBUF_HDR_BYTES >> 8) & 0xFFu);
    hdr[8] = (uint8_t)(capacity & 0xFFu);
    hdr[9] = (uint8_t)((capacity >> 8) & 0xFFu);
    hdr[10] = (uint8_t)((capacity >> 16) & 0xFFu);
    hdr[11] = (uint8_t)((capacity >> 24) & 0xFFu);
    return wasmos_xfer_buffer_write(bid, hdr, (int32_t)sizeof(hdr), 0);
}

/* Reset a socket to the "nothing acquired" baseline: every buffer id / grant /
 * socket id is -1 and the handshake state is IDLE. Callers MUST run this before
 * any setup so wasmos_net_tcp_close never frees a stale/garbage id (matters for
 * static sockets that start zero-initialized, where id 0 is a valid buffer). */
static inline void wasmos_net__reset(wasmos_net_tcp_t* s, int32_t stack_ep, int32_t reply_ep,
                                     int32_t request_id_base) {
    s->stack_ep = stack_ep;
    s->reply_ep = reply_ep;
    s->socket_id = -1;
    s->tx_bid = -1;
    s->rx_bid = -1;
    s->desc_bid = -1;
    s->tx_grant = -1;
    s->rx_grant = -1;
    s->request_id = request_id_base;
    s->hs_state = WASMOS_NET_HS_IDLE;
    s->hs_err = 0;
    s->hs_pending_rid = 0;
    s->hs_listen_id = -1;
    s->hs_l_tx_bid = -1;
    s->hs_l_rx_bid = -1;
    s->hs_cap = 0u;
    s->hs_port = 0u;
    s->hs_addr = 0u;
    s->tx_doorbell = -1;
    s->tx_error = 0;
}

/* Release every resource a socket holds. Safe to call on a partially-set-up
 * socket (fields are -1 until acquired). NET_IPC_CLOSE is sent without
 * awaiting its reply: net-stack answers at once and, for a connected socket,
 * keeps draining the TX ring after the close until every byte is in lwIP and
 * the FIN queued behind it (docs/architecture/22, "Closing a stream socket").
 * The ring buffers are unmapped but NOT released, so they stay borrowed to
 * net-stack for that linger; process reap reclaims both, and bytes net-stack
 * has not taken by then are lost (the connection is reset). A caller that
 * exits right after closing and must have its last bytes delivered waits
 * before the close until the TX ring is empty.
 * TODO(#1028): release the rings once net-stack's linger is done with them
 * -- a release revokes net-stack's borrow and the bytes it has not sent -- so
 * a long-lived process that opens and closes sockets does not hold every ring
 * it ever used. */
static inline void wasmos_net_tcp_close(wasmos_net_tcp_t* s) {
    if (s == 0) {
        return;
    }
    if (s->socket_id >= 0 && s->stack_ep >= 0) {
        /* arg1: the end of the stream this socket wrote (abi/opcodes.yaml). */
        (void)wasmos_ipc_send(s->stack_ep,
                              s->reply_ep,
                              NET_IPC_CLOSE,
                              s->request_id++,
                              (uint32_t)s->socket_id,
                              s->tx.my_write,
                              0,
                              0);
    }
    if (s->tx_bid >= 0) {
        (void)wasmos_xfer_buffer_unmap(s->tx_bid);
    }
    if (s->rx_bid >= 0) {
        (void)wasmos_xfer_buffer_unmap(s->rx_bid);
    }
    if (s->desc_bid >= 0) {
        (void)wasmos_xfer_buffer_release(s->desc_bid); /* not overlaid; safe to free */
        s->desc_bid = -1;
    }
    /* Listen placeholder rings are copy-poked (never overlaid), so release them. */
    if (s->hs_l_tx_bid >= 0) {
        (void)wasmos_xfer_buffer_release(s->hs_l_tx_bid);
        s->hs_l_tx_bid = -1;
    }
    if (s->hs_l_rx_bid >= 0) {
        (void)wasmos_xfer_buffer_release(s->hs_l_rx_bid);
        s->hs_l_rx_bid = -1;
    }
    s->socket_id = -1;
}

/* Shared implementation for the plain-TCP and TLS connect helpers. `open_flags`
 * is written into the socket-open descriptor (NET_SOCKET_OPEN_FLAG_TLS selects a
 * TLS stream socket). `sni` is the server hostname for TLS certificate/hostname
 * verification; it is written into the descriptor's sni field and ignored (may
 * be NULL) for plain TCP. The two paths are otherwise identical. Returns 0
 * connected, or the negative code wasmos_net_tcp_connect documents. */
static inline int32_t wasmos_net__connect_flags(wasmos_net_tcp_t* s, int32_t stack_ep,
                                                int32_t reply_ep, uint32_t addr_no, uint16_t port,
                                                uint32_t ring_capacity, int32_t request_id_base,
                                                uint32_t open_flags, const char* sni) {
    wasmos_ipc_message_t reply;
    net_socket_open_descriptor_v1_t desc;
    uint32_t region;
    int32_t desc_grant;
    int32_t rid;
    int32_t rc;
    if (s == 0 || stack_ep < 0 || reply_ep < 0 || !wasmos_ringbuf_is_pow2(ring_capacity)) {
        return WASMOS_ERR_NET_INVALID;
    }
    wasmos_net__reset(s, stack_ep, reply_ep, request_id_base);

    region = wasmos_ringbuf_bytes_for(ring_capacity);
    /* Overlay both rings into linear memory and build the ring headers in place
     * (the app owns/creates both rings; net-stack attaches to the same pages). */
    s->desc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(desc));
    rc = s->desc_bid < 0 ? s->desc_bid : wasmos_net__setup_rings(s, stack_ep, ring_capacity);
    if (rc != 0) {
        wasmos_net_tcp_close(s);
        return rc;
    }
    desc_grant = wasmos_xfer_buffer_borrow(stack_ep, s->desc_bid, WASMOS_BUFFER_GRANT_READ);
    if (desc_grant < 0) {
        wasmos_net_tcp_close(s);
        return desc_grant;
    }
    wasmos_net__fill_desc(
        &desc, s->tx_bid, s->tx_grant, s->rx_bid, s->rx_grant, region, open_flags, sni);
    rid = s->request_id++;
    rc = wasmos_xfer_buffer_write(s->desc_bid, &desc, (int32_t)sizeof(desc), 0);
    if (rc == 0) {
        rc = wasmos_ipc_send(stack_ep,
                             reply_ep,
                             NET_IPC_SOCKET_OPEN,
                             rid,
                             s->desc_bid,
                             desc_grant,
                             (int32_t)sizeof(desc),
                             0);
    }
    if (rc == 0) {
        rc = wasmos_net__recv_status(reply_ep, rid, &reply);
    }
    if (rc < 0) {
        wasmos_net_tcp_close(s);
        return rc;
    }
    s->socket_id = rc;
    s->tx_doorbell = (int32_t)reply.arg1;
    /* net-stack has copied the descriptor; the ring grants stay live but the
     * descriptor buffer is done with. */
    (void)wasmos_xfer_buffer_release(s->desc_bid);
    s->desc_bid = -1;

    rid = s->request_id++;
    rc = wasmos_ipc_send(
        stack_ep, reply_ep, NET_IPC_CONNECT, rid, (uint32_t)s->socket_id, port, addr_no, 0);
    if (rc == 0) {
        rc = wasmos_net__recv_status(reply_ep, rid, &reply);
    }
    if (rc != WASMOS_ERR_NONE) {
        wasmos_net_tcp_close(s);
        return rc < 0 ? rc : WASMOS_ERR_NET_UNEXPECTED_REPLY;
    }
    return 0;
}

/* Read the link-layer address of the interface a packet socket transmits on.
 * Writes six bytes in wire order to `out`. Returns 0; WASMOS_ERR_NET_INVALID
 * for a negative endpoint or a NULL `out`; the status of a send or receive that
 * failed; WASMOS_ERR_NET_NO_REPLY; the code of net-stack's error reply
 * (WASMOS_ERR_NET_NOT_READY while no interface is up); or
 * WASMOS_ERR_NET_UNEXPECTED_REPLY.
 *
 * A packet socket needs this: the caller builds the ethernet header itself, and
 * a frame sent with a made-up source address gets its reply delivered to a
 * machine that does not exist. */
static inline int32_t wasmos_net_if_hwaddr(int32_t stack_ep, int32_t reply_ep, uint8_t* out,
                                           int32_t request_id) {
    wasmos_ipc_message_t reply;
    int32_t rc;
    if (stack_ep < 0 || reply_ep < 0 || out == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    rc = wasmos_ipc_send(stack_ep, reply_ep, NET_IPC_IF_HWADDR, request_id, 0, 0, 0, 0);
    if (rc == 0) {
        rc = wasmos_net__recv_reply(reply_ep, request_id, &reply);
    }
    if (rc != 0) {
        return rc;
    }
    /* A response's arg0/arg1 are address bytes, not a status. */
    if (reply.type != NET_IPC_RESP) {
        return wasmos_net__reply_status(&reply);
    }
    out[0] = (uint8_t)(reply.arg0 & 0xFFu);
    out[1] = (uint8_t)((reply.arg0 >> 8) & 0xFFu);
    out[2] = (uint8_t)((reply.arg0 >> 16) & 0xFFu);
    out[3] = (uint8_t)((reply.arg0 >> 24) & 0xFFu);
    out[4] = (uint8_t)(reply.arg1 & 0xFFu);
    out[5] = (uint8_t)((reply.arg1 >> 8) & 0xFFu);
    return 0;
}

/* Open an AF_PACKET / NET_SOCKET_RAW socket: whole ethernet frames in both
 * directions, with the caller owning the ethernet header.
 *
 * This is the only socket that can carry a protocol below IP -- ARP is the
 * reason it exists -- so an app never has to talk to a NIC driver directly to
 * reach the link layer. There is no address to bind and no peer to connect to,
 * so the socket is usable as soon as this returns; net-stack copies every
 * received frame to each packet socket, so several may listen at once without
 * taking frames from each other or from the stack.
 *
 * Frames are RECORDS, not a byte stream: use wasmos_net_packet_send /
 * wasmos_net_packet_recv rather than the tcp send/recv helpers, which would
 * split or merge frames.
 *
 * `ring_capacity` is the per-direction region size and MUST be a power of two.
 * Returns 0 on success. On failure the socket is cleaned up and the result is
 * WASMOS_ERR_NET_INVALID (a NULL socket, a negative endpoint, a capacity
 * that is not a power of two), the code of the transfer-buffer call that
 * refused, the status of a send or receive that failed,
 * WASMOS_ERR_NET_NO_REPLY, the code of net-stack's error reply, or
 * WASMOS_ERR_NET_UNEXPECTED_REPLY. */
static inline int32_t wasmos_net_packet_open(wasmos_net_tcp_t* s, int32_t stack_ep,
                                             int32_t reply_ep, uint32_t ring_capacity,
                                             int32_t request_id_base) {
    wasmos_ipc_message_t reply;
    net_socket_open_descriptor_v1_t desc;
    uint32_t region;
    int32_t desc_grant;
    int32_t rid;
    int32_t rc;
    if (s == 0 || stack_ep < 0 || reply_ep < 0 || !wasmos_ringbuf_is_pow2(ring_capacity)) {
        return WASMOS_ERR_NET_INVALID;
    }
    wasmos_net__reset(s, stack_ep, reply_ep, request_id_base);
    region = wasmos_ringbuf_bytes_for(ring_capacity);
    s->desc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(desc));
    rc = s->desc_bid < 0 ? s->desc_bid : wasmos_net__setup_rings(s, stack_ep, ring_capacity);
    if (rc != 0) {
        wasmos_net_tcp_close(s);
        return rc;
    }
    desc_grant = wasmos_xfer_buffer_borrow(stack_ep, s->desc_bid, WASMOS_BUFFER_GRANT_READ);
    if (desc_grant < 0) {
        wasmos_net_tcp_close(s);
        return desc_grant;
    }
    wasmos_net__fill_desc(&desc, s->tx_bid, s->tx_grant, s->rx_bid, s->rx_grant, region, 0u, 0);
    desc.family = NET_SOCKET_AF_PACKET;
    desc.type = NET_SOCKET_RAW;
    rid = s->request_id++;
    rc = wasmos_xfer_buffer_write(s->desc_bid, &desc, (int32_t)sizeof(desc), 0);
    if (rc == 0) {
        rc = wasmos_ipc_send(stack_ep,
                             reply_ep,
                             NET_IPC_SOCKET_OPEN,
                             rid,
                             s->desc_bid,
                             desc_grant,
                             (int32_t)sizeof(desc),
                             0);
    }
    if (rc == 0) {
        rc = wasmos_net__recv_status(reply_ep, rid, &reply);
    }
    if (rc < 0) {
        wasmos_net_tcp_close(s);
        return rc;
    }
    s->socket_id = rc;
    s->tx_doorbell = (int32_t)reply.arg1;
    (void)wasmos_xfer_buffer_release(s->desc_bid);
    s->desc_bid = -1;
    return 0;
}

/* Rings net-stack's TX doorbell for socket `s` after a write to its TX ring:
 * net-stack drains a TX ring only when told of new bytes or when bytes it sent
 * are acknowledged (docs/architecture/22, "Doorbells and wakeups"). The ring is
 * a notification, never refused for room. Returns 0, or the code it was
 * refused with (net-stack is gone), kept in s->tx_error. */
static inline int32_t wasmos_net__tx_doorbell(wasmos_net_tcp_t* s) {
    int32_t rc = wasmos_ipc_notify(s->tx_doorbell);
    if (rc != 0) {
        s->tx_error = rc;
    }
    return rc;
}

/* After a read advanced the RX ring of stream socket `s`: when net-stack
 * armed a wait for room -- it holds received bytes the ring could not take,
 * and reopens the TCP window only as they go in -- ring its TX doorbell,
 * which also answers that wait (docs/architecture/22, "TCP Receive Window").
 * Returns 0, or the code the ring was refused with (s->tx_error). */
static inline int32_t wasmos_net__rx_consumed(wasmos_net_tcp_t* s) {
    if (!wasmos_ringbuf_space_waiter(&s->rx)) {
        return 0;
    }
    return wasmos_net__tx_doorbell(s);
}

/* Transmit one complete ethernet frame, destination MAC first. A frame is
 * queued as one record -- a 4-byte length prefix plus the frame -- written
 * whole or not at all. Returns `len` on success; WASMOS_ERR_NET_INVALID for a
 * NULL socket, a `len` below the 14-byte ethernet header, or a frame whose
 * record exceeds the TX ring's capacity and so fits no state of the ring;
 * WASMOS_ERR_NET_NOT_READY for a socket that is not open;
 * WASMOS_ERR_NET_QUEUE_FULL when the ring has no room for the record yet, which
 * is retryable: room returns as net-stack drains the ring;
 * WASMOS_ERR_LIBSYS_RING_CORRUPT when net-stack's read index is not one the
 * ring can hold, which no wait repairs; or the code the TX doorbell was
 * refused with (s->tx_error), the frame then queued but net-stack gone. */
static inline int32_t wasmos_net_packet_send(wasmos_net_tcp_t* s, const void* frame, int32_t len) {
    if (s == 0 || len < 14) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    if ((uint32_t)len > s->tx.capacity || s->tx.capacity - (uint32_t)len < 4u) {
        return WASMOS_ERR_NET_INVALID;
    }
    int32_t wrote = wasmos_ringbuf_write_record(&s->tx, frame, (uint32_t)len);
    if (wrote == WASMOS_ERR_LIBSYS_RING_FULL) {
        return WASMOS_ERR_NET_QUEUE_FULL;
    }
    if (wrote < 0) {
        /* RING_CORRUPT; RECORD_TOO_LARGE cannot occur past the size check. */
        return wrote;
    }
    int32_t rc = wasmos_net__tx_doorbell(s);
    return rc != 0 ? rc : len;
}

/* Receive one complete ethernet frame into `buf`. Returns its length;
 * WASMOS_ERR_NET_TIMEOUT if no frame arrives before `rounds` doorbells have
 * been waited on; the code of a wait that failed (wasmos_net__recv_on);
 * WASMOS_ERR_NET_INVALID for a NULL socket or a non-positive `cap`;
 * WASMOS_ERR_NET_NOT_READY for a socket that is not open; or
 * WASMOS_ERR_LIBSYS_RING_CORRUPT once the RX ring is corrupt, which no wait
 * repairs. Each frame is delivered whole; a frame larger than `cap` is skipped
 * rather than truncated, so the caller never sees a partial frame. */
static inline int32_t wasmos_net_packet_recv(wasmos_net_tcp_t* s, void* buf, int32_t cap,
                                             int32_t rounds) {
    wasmos_ipc_message_t msg;
    if (s == 0 || cap <= 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    for (int32_t i = 0; i < rounds; ++i) {
        uint32_t len = 0u;
        int32_t got = wasmos_ringbuf_read_record(&s->rx, buf, (uint32_t)cap, &len);
        int32_t rc;
        if (got >= 0) {
            return got;
        }
        if (got == WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE) {
            (void)wasmos_ringbuf_skip(&s->rx, len + 4u);
            continue;
        }
        if (got == WASMOS_ERR_LIBSYS_RING_CORRUPT) {
            return got;
        }
        rc = wasmos_net__recv_on(s->reply_ep, &msg);
        if (rc < 0) {
            return rc;
        }
    }
    return WASMOS_ERR_NET_TIMEOUT;
}

/* Open a TCP socket and connect to `addr_no`:`port` (addr_no is a network-order
 * IPv4 word, octet a in the low byte — the form wasmos_net_resolve yields).
 * `ring_capacity` is the per-direction data-region size and MUST be a power of
 * two; ~16-64 KiB is typical. `request_id_base` seeds the socket's private id
 * counter on `reply_ep`. Returns 0 connected. On failure the socket is cleaned
 * up and the result is WASMOS_ERR_NET_INVALID (a NULL socket, a negative
 * endpoint, a capacity that is not a power of two), the code of the
 * transfer-buffer call that refused, the status of a send or receive that
 * failed, WASMOS_ERR_NET_NO_REPLY, the code of net-stack's error reply to
 * the open or the connect, or WASMOS_ERR_NET_UNEXPECTED_REPLY. TCP connect
 * is asynchronous in the stack, so this blocks on `reply_ep` until the
 * handshake completes. */
static inline int32_t wasmos_net_tcp_connect(wasmos_net_tcp_t* s, int32_t stack_ep,
                                             int32_t reply_ep, uint32_t addr_no, uint16_t port,
                                             uint32_t ring_capacity, int32_t request_id_base) {
    return wasmos_net__connect_flags(
        s, stack_ep, reply_ep, addr_no, port, ring_capacity, request_id_base, 0u, 0);
}

/* Same as wasmos_net_tcp_connect but wraps the stream in TLS (net-stack creates
 * an altcp_tls pcb). net-stack validates the server certificate chain against
 * its CA trust store and checks `sni` against the certificate CN/SAN (also sent
 * as the SNI extension). `sni` MUST be the server hostname (or the IP literal
 * for an IP-based connection); an empty/NULL sni is rejected by net-stack for a
 * TLS socket. The connect reply is deferred until the TLS handshake completes
 * (it fails if verification fails). wasmos_net_tcp_send/recv/close work the same
 * on the result — payload is plaintext to the app and encrypted on the wire by
 * net-stack. */
static inline int32_t wasmos_net_tls_connect(wasmos_net_tcp_t* s, int32_t stack_ep,
                                             int32_t reply_ep, uint32_t addr_no, uint16_t port,
                                             uint32_t ring_capacity, int32_t request_id_base,
                                             const char* sni) {
    return wasmos_net__connect_flags(s,
                                     stack_ep,
                                     reply_ep,
                                     addr_no,
                                     port,
                                     ring_capacity,
                                     request_id_base,
                                     NET_SOCKET_OPEN_FLAG_TLS,
                                     sni);
}

/* --- Non-blocking handshake (event-loop driven) -------------------------- *
 *
 * The blocking connect/listen above stall the process in-hostcall waiting for
 * net-stack's deferred replies, which freezes an app that also renders a window.
 * The pair below splits a handshake into a fire-and-return `*_begin` plus
 * `wasmos_net_tcp_advance`, a doorbell handler the app calls from its existing
 * event loop whenever the reply endpoint wakes it. No busy-poll, no blocking:
 * every net-stack reply is an IPC doorbell on `reply_ep`, and the loop simply
 * steps the state machine as each arrives.
 *
 * A handshake that fails is torn down and latched in WASMOS_NET_HS_ERROR with
 * the negative code that failed it in `hs_err`: the code of the transfer-buffer
 * call or send that refused, or the one net-stack's error reply to the step
 * carries (WASMOS_ERR_NET_ADDR_IN_USE for a bind, WASMOS_ERR_NET_IO_ERROR for a
 * connect the peer refused). `hs_state` before the failure is not kept. */

/* Tear down and latch the handshake into ERROR with `code`, the negative code
 * that failed it, and return that code. */
static inline int32_t wasmos_net__hs_fail(wasmos_net_tcp_t* s, int32_t code) {
    wasmos_net_tcp_close(s);
    s->hs_state = WASMOS_NET_HS_ERROR;
    s->hs_err = code;
    return code;
}

/* Copy `desc` into the socket's descriptor buffer and send it to net-stack as
 * request `type` with the three argument words given, under a fresh request id
 * recorded as the handshake's pending step. Returns 0, or the status of the
 * transfer-buffer write or the send that failed. */
static inline int32_t wasmos_net__hs_send_desc(wasmos_net_tcp_t* s,
                                               const net_socket_open_descriptor_v1_t* desc,
                                               int32_t type, int32_t arg0, int32_t arg1,
                                               int32_t arg2, int32_t arg3) {
    int32_t rc = wasmos_xfer_buffer_write(s->desc_bid, desc, (int32_t)sizeof(*desc), 0);
    if (rc != 0) {
        return rc;
    }
    s->hs_pending_rid = s->request_id++;
    return wasmos_ipc_send(
        s->stack_ep, s->reply_ep, type, s->hs_pending_rid, arg0, arg1, arg2, arg3);
}

/* Client role, step 1: overlay the data rings and send SOCKET_OPEN, then return
 * immediately. Drive to completion with wasmos_net_tcp_advance. `flags`/`sni`
 * mirror wasmos_net_tls_connect (pass 0/NULL for plain TCP). Returns 0 armed;
 * WASMOS_ERR_NET_INVALID for a NULL socket, a negative endpoint or a
 * capacity that is not a power of two; or the code of the transfer-buffer call
 * or send that refused, which is also latched in `hs_err`. */
static inline int32_t wasmos_net_tcp_connect_begin(wasmos_net_tcp_t* s, int32_t stack_ep,
                                                   int32_t reply_ep, uint32_t addr_no,
                                                   uint16_t port, uint32_t ring_capacity,
                                                   int32_t request_id_base, uint32_t flags,
                                                   const char* sni) {
    net_socket_open_descriptor_v1_t desc;
    uint32_t region;
    int32_t desc_grant;
    int32_t rc;
    if (s == 0 || stack_ep < 0 || reply_ep < 0 || !wasmos_ringbuf_is_pow2(ring_capacity)) {
        return WASMOS_ERR_NET_INVALID;
    }
    wasmos_net__reset(s, stack_ep, reply_ep, request_id_base);
    s->hs_cap = ring_capacity;
    s->hs_port = port;
    s->hs_addr = addr_no;
    region = wasmos_ringbuf_bytes_for(ring_capacity);
    s->desc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(desc));
    rc = s->desc_bid < 0 ? s->desc_bid : wasmos_net__setup_rings(s, stack_ep, ring_capacity);
    if (rc != 0) {
        return wasmos_net__hs_fail(s, rc);
    }
    desc_grant = wasmos_xfer_buffer_borrow(stack_ep, s->desc_bid, WASMOS_BUFFER_GRANT_READ);
    if (desc_grant < 0) {
        return wasmos_net__hs_fail(s, desc_grant);
    }
    wasmos_net__fill_desc(
        &desc, s->tx_bid, s->tx_grant, s->rx_bid, s->rx_grant, region, flags, sni);
    rc = wasmos_net__hs_send_desc(
        s, &desc, NET_IPC_SOCKET_OPEN, s->desc_bid, desc_grant, (int32_t)sizeof(desc), 0);
    if (rc != 0) {
        return wasmos_net__hs_fail(s, rc);
    }
    s->hs_state = WASMOS_NET_HS_C_OPEN;
    return 0;
}

/* Server role, step 1: open a listen socket (placeholder rings) and send its
 * SOCKET_OPEN, then return immediately. Drive with wasmos_net_tcp_advance, which
 * chains BIND -> LISTEN -> ACCEPT and finalizes the accepted socket. Returns 0
 * armed, or a negative code as wasmos_net_tcp_connect_begin does. */
static inline int32_t wasmos_net_tcp_listen_begin(wasmos_net_tcp_t* s, int32_t stack_ep,
                                                  int32_t reply_ep, uint16_t port,
                                                  uint32_t ring_capacity, int32_t request_id_base) {
    net_socket_open_descriptor_v1_t desc;
    uint32_t l_region = wasmos_ringbuf_bytes_for(WASMOS_NET_LISTEN_CAP);
    int32_t l_txg;
    int32_t l_rxg;
    int32_t desc_grant;
    int32_t rc;
    if (s == 0 || stack_ep < 0 || reply_ep < 0 || !wasmos_ringbuf_is_pow2(ring_capacity)) {
        return WASMOS_ERR_NET_INVALID;
    }
    wasmos_net__reset(s, stack_ep, reply_ep, request_id_base);
    s->hs_cap = ring_capacity;
    s->hs_port = port;
    s->hs_l_tx_bid = wasmos_xfer_buffer_acquire((int32_t)l_region);
    s->hs_l_rx_bid = wasmos_xfer_buffer_acquire((int32_t)l_region);
    s->desc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(desc));
    if (s->hs_l_tx_bid < 0) {
        return wasmos_net__hs_fail(s, s->hs_l_tx_bid);
    }
    if (s->hs_l_rx_bid < 0) {
        return wasmos_net__hs_fail(s, s->hs_l_rx_bid);
    }
    if (s->desc_bid < 0) {
        return wasmos_net__hs_fail(s, s->desc_bid);
    }
    rc = wasmos_net__write_ring_header(s->hs_l_tx_bid, WASMOS_NET_LISTEN_CAP);
    if (rc == 0) {
        rc = wasmos_net__write_ring_header(s->hs_l_rx_bid, WASMOS_NET_LISTEN_CAP);
    }
    if (rc != 0) {
        return wasmos_net__hs_fail(s, rc);
    }
    l_txg = wasmos_xfer_buffer_borrow(
        stack_ep, s->hs_l_tx_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    l_rxg = wasmos_xfer_buffer_borrow(
        stack_ep, s->hs_l_rx_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    desc_grant = wasmos_xfer_buffer_borrow(stack_ep, s->desc_bid, WASMOS_BUFFER_GRANT_READ);
    if (l_txg < 0) {
        return wasmos_net__hs_fail(s, l_txg);
    }
    if (l_rxg < 0) {
        return wasmos_net__hs_fail(s, l_rxg);
    }
    if (desc_grant < 0) {
        return wasmos_net__hs_fail(s, desc_grant);
    }
    wasmos_net__fill_desc(&desc, s->hs_l_tx_bid, l_txg, s->hs_l_rx_bid, l_rxg, l_region, 0u, 0);
    rc = wasmos_net__hs_send_desc(
        s, &desc, NET_IPC_SOCKET_OPEN, s->desc_bid, desc_grant, (int32_t)sizeof(desc), 0);
    if (rc != 0) {
        return wasmos_net__hs_fail(s, rc);
    }
    s->hs_state = WASMOS_NET_HS_L_OPEN;
    return 0;
}

/* Doorbell handler for a non-blocking handshake armed by *_begin. Call it from
 * the app's event loop whenever `s->reply_ep` wakes it. It consumes queued
 * messages and steps the state machine; a content-free RX_NOTIFY that a fast
 * peer races ahead of the completion reply is acknowledged (the payload is
 * already in the RX ring), never dropped as if it were a reply. Returns 1 when
 * the socket is connected/accepted (ready to send/recv), 0 while still
 * handshaking (wait for the next doorbell), or a negative code:
 * WASMOS_ERR_NET_INVALID for a NULL socket, or the code that failed the
 * handshake, which every later call returns again from `hs_err`. That code is
 * WASMOS_ERR_NET_UNEXPECTED_REPLY for a step answered by neither a response
 * nor an error reply carrying a code, and WASMOS_ERR_NET_NOT_READY for a
 * response that arrives while no handshake is armed. */
static inline int32_t wasmos_net_tcp_advance(wasmos_net_tcp_t* s) {
    int32_t rc;
    if (s == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->hs_state == WASMOS_NET_HS_READY) {
        return 1;
    }
    if (s->hs_state == WASMOS_NET_HS_ERROR) {
        return s->hs_err;
    }
    wasmos_ipc_message_t m;
    while (wasmos_ipc_try_recv_message(s->reply_ep, &m) > 0) {
        int32_t type = m.type;
        int32_t rid = m.request_id;
        int32_t arg0 = m.arg0;
        if (rid != s->hs_pending_rid) {
            /* Not this step's reply. During a handshake the only other traffic is
             * a data-arrival doorbell (RX_NOTIFY, request_id 0) that a fast peer
             * queued right behind the accept/connect completion; its payload is
             * already sitting in the RX ring, so consuming it here loses nothing
             * and the caller's loop still reads the ring. Keep draining toward
             * the awaited reply. */
            continue;
        }
        /* A deferred step (CONNECT/ACCEPT) can fail with NET_IPC_ERROR; an
         * immediate step (OPEN/BIND/LISTEN) reports failure the same way. For
         * a message that is not a response, the status is always negative. */
        if (type != NET_IPC_RESP) {
            return wasmos_net__hs_fail(s, wasmos_net__reply_status(&m));
        }
        switch (s->hs_state) {
        case WASMOS_NET_HS_C_OPEN:
            if (arg0 < 0) {
                return wasmos_net__hs_fail(s, arg0);
            }
            s->socket_id = arg0;
            s->tx_doorbell = (int32_t)m.arg1;
            (void)wasmos_xfer_buffer_release(s->desc_bid);
            s->desc_bid = -1;
            s->hs_pending_rid = s->request_id++;
            rc = wasmos_ipc_send(s->stack_ep,
                                 s->reply_ep,
                                 NET_IPC_CONNECT,
                                 s->hs_pending_rid,
                                 (uint32_t)s->socket_id,
                                 (int32_t)s->hs_port,
                                 (int32_t)s->hs_addr,
                                 0);
            if (rc != 0) {
                return wasmos_net__hs_fail(s, rc);
            }
            s->hs_state = WASMOS_NET_HS_C_CONNECT;
            break;
        case WASMOS_NET_HS_C_CONNECT:
            if (arg0 != WASMOS_ERR_NONE) {
                return wasmos_net__hs_fail(s, arg0 < 0 ? arg0 : WASMOS_ERR_NET_UNEXPECTED_REPLY);
            }
            s->hs_state = WASMOS_NET_HS_READY;
            return 1;
        case WASMOS_NET_HS_L_OPEN:
            if (arg0 < 0) {
                return wasmos_net__hs_fail(s, arg0);
            }
            s->hs_listen_id = arg0;
            (void)wasmos_xfer_buffer_release(s->desc_bid);
            s->desc_bid = -1;
            s->hs_pending_rid = s->request_id++;
            rc = wasmos_ipc_send(s->stack_ep,
                                 s->reply_ep,
                                 NET_IPC_BIND,
                                 s->hs_pending_rid,
                                 s->hs_listen_id,
                                 (int32_t)s->hs_port,
                                 0,
                                 0);
            if (rc != 0) {
                return wasmos_net__hs_fail(s, rc);
            }
            s->hs_state = WASMOS_NET_HS_L_BIND;
            break;
        case WASMOS_NET_HS_L_BIND:
            s->hs_pending_rid = s->request_id++;
            rc = wasmos_ipc_send(s->stack_ep,
                                 s->reply_ep,
                                 NET_IPC_LISTEN,
                                 s->hs_pending_rid,
                                 s->hs_listen_id,
                                 0,
                                 0,
                                 0);
            if (rc != 0) {
                return wasmos_net__hs_fail(s, rc);
            }
            s->hs_state = WASMOS_NET_HS_L_LISTEN;
            break;
        case WASMOS_NET_HS_L_LISTEN: {
            /* Listener is live: overlay the accepted connection's real data
             * rings and post the (deferred) accept slot. */
            net_socket_open_descriptor_v1_t desc;
            int32_t desc_grant;
            rc = wasmos_net__setup_rings(s, s->stack_ep, s->hs_cap);
            if (rc != 0) {
                return wasmos_net__hs_fail(s, rc);
            }
            s->desc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(desc));
            if (s->desc_bid < 0) {
                return wasmos_net__hs_fail(s, s->desc_bid);
            }
            desc_grant =
                wasmos_xfer_buffer_borrow(s->stack_ep, s->desc_bid, WASMOS_BUFFER_GRANT_READ);
            if (desc_grant < 0) {
                return wasmos_net__hs_fail(s, desc_grant);
            }
            wasmos_net__fill_desc(&desc,
                                  s->tx_bid,
                                  s->tx_grant,
                                  s->rx_bid,
                                  s->rx_grant,
                                  wasmos_ringbuf_bytes_for(s->hs_cap),
                                  0u,
                                  0);
            rc = wasmos_net__hs_send_desc(s,
                                          &desc,
                                          NET_IPC_ACCEPT,
                                          s->hs_listen_id,
                                          s->desc_bid,
                                          desc_grant,
                                          (int32_t)sizeof(desc));
            if (rc != 0) {
                return wasmos_net__hs_fail(s, rc);
            }
            s->hs_state = WASMOS_NET_HS_L_ACCEPT;
            break;
        }
        case WASMOS_NET_HS_L_ACCEPT:
            if (arg0 < 0) {
                return wasmos_net__hs_fail(s, arg0);
            }
            s->socket_id = arg0;
            s->tx_doorbell = (int32_t)m.arg1;
            (void)wasmos_xfer_buffer_release(s->desc_bid);
            s->desc_bid = -1;
            s->hs_state = WASMOS_NET_HS_READY;
            return 1;
        default:
            /* IDLE: no *_begin armed a handshake on this socket. */
            return wasmos_net__hs_fail(s, WASMOS_ERR_NET_NOT_READY);
        }
        /* Stepped one state; loop to consume the next reply if it is already
         * queued, otherwise the drain returns 0 and the caller waits for the
         * next doorbell. */
    }
    return 0;
}

/* Send all `len` bytes, ringing net-stack's TX doorbell after each write to
 * the TX ring. While the ring is full the call parks on the reply endpoint for
 * net-stack's NET_IPC_TX_SPACE_NOTIFY, having armed a wait for room in the
 * ring before reading it again (wasmos_ringbuf_arm_space); the messages that
 * arrive meanwhile are taken as net-stack's doorbells and dropped, as
 * wasmos_net_tcp_recv does. Returns
 * the count sent (== len), or a negative code (bytes before it may have been
 * queued): WASMOS_ERR_NET_INVALID for a NULL socket or a negative `len`,
 * WASMOS_ERR_NET_NOT_READY for a socket that is not open,
 * WASMOS_ERR_NET_RESET once net-stack has reset the connection (it marks the
 * rings WASMOS_RINGBUF_FLAG_RESET and drains the TX ring no more), the code a
 * TX doorbell was refused with (s->tx_error), or the code of a wait that
 * failed. */
static inline int32_t wasmos_net_tcp_send(wasmos_net_tcp_t* s, const void* data, int32_t len) {
    const uint8_t* p = (const uint8_t*)data;
    int32_t done = 0;
    if (s == 0 || len < 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    while (done < len) {
        int32_t rc;
        if (s->tx_error != 0) {
            return s->tx_error;
        }
        if (((wasmos_ringbuf_flags(&s->tx) | wasmos_ringbuf_flags(&s->rx)) &
             WASMOS_RINGBUF_FLAG_RESET) != 0u) {
            return WASMOS_ERR_NET_RESET;
        }
        uint32_t n = wasmos_ringbuf_write(&s->tx, p + done, (uint32_t)(len - done));
        done += (int32_t)n;
        if (n != 0u) {
            rc = wasmos_net__tx_doorbell(s);
            if (rc != 0) {
                return rc;
            }
        }
        /* The wait is armed before the free space is read again, so either
         * that read sees the room net-stack frees or net-stack answers the
         * wait (wasmos/ringbuf.h, "waiting for room"). */
        if (done == len || n != 0u || wasmos_ringbuf_arm_space(&s->tx) != 0u) {
            continue;
        }
        wasmos_ipc_message_t doorbell;
        rc = wasmos_net__recv_on(s->reply_ep, &doorbell);
        if (rc != 0) {
            return rc;
        }
    }
    return done;
}

/* Read up to `cap` bytes from the RX ring. Returns the count read (> 0), or 0
 * at end of stream (peer closed and the ring is drained). Blocks (waits on
 * NET_IPC_RX_NOTIFY) when the ring is momentarily empty but the stream is still
 * open; a wait that fails with the ring still empty and the stream still open
 * ends the call with the wait's code (wasmos_net__recv_on).
 * WASMOS_ERR_NET_INVALID is a NULL socket or a non-positive `cap`,
 * WASMOS_ERR_NET_NOT_READY a socket that is not open. */
static inline int32_t wasmos_net_tcp_recv(wasmos_net_tcp_t* s, void* buf, int32_t cap) {
    wasmos_ipc_message_t msg;
    if (s == 0 || cap <= 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    for (;;) {
        uint32_t n = wasmos_ringbuf_read(&s->rx, buf, (uint32_t)cap);
        if (n != 0u) {
            /* A refused doorbell is kept in s->tx_error: the bytes read are
             * the caller's either way. */
            (void)wasmos_net__rx_consumed(s);
            return (int32_t)n;
        }
        if ((wasmos_ringbuf_flags(&s->rx) & WASMOS_RINGBUF_FLAG_PEER_CLOSED) &&
            wasmos_ringbuf_is_empty(&s->rx)) {
            return 0; /* end of stream */
        }
        /* Empty but open: wait for a wakeup, then re-read. The doorbell is edge
         * triggered, but a notify that races this arm is queued on reply_ep and
         * returns immediately, so no wakeup is lost. */
        int32_t rc = wasmos_net__recv_on(s->reply_ep, &msg);
        if (rc < 0) {
            /* Bytes that arrived meanwhile are read; a corrupt ring, which
             * reads nothing however often it is asked, ends the call. */
            if (wasmos_ringbuf_avail(&s->rx, 1u) > 0) {
                continue;
            }
            return (wasmos_ringbuf_flags(&s->rx) & WASMOS_RINGBUF_FLAG_PEER_CLOSED) ? 0 : rc;
        }
    }
}

#endif /* WASMOS_NET_H */
