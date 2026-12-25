#ifndef WASMOS_TLS_NET_H
#define WASMOS_TLS_NET_H

/* tls_net.h - a libtls.wlp TLS session (wasmos/tls.h) over a net-stack TCP
 * socket (wasmos/net.h): the session's ciphertext moves through the socket's
 * TX and RX rings, the zero-copy data plane of
 * docs/architecture/22-networking-virtio-net-and-stack.md.
 *
 * The socket is connected already -- by wasmos_net_tcp_connect_begin and
 * wasmos_net_tcp_advance from an event loop, or by wasmos_net_tcp_connect --
 * and is a plain TCP socket: TLS runs in this process, not in net-stack
 * (wasmos_net_tls_connect is net-stack's own TLS). Closing the socket stays
 * the caller's (wasmos_net_tcp_close), as does freeing the session.
 *
 * wasmos_tls_net_pump never blocks and dequeues no message: an event-loop
 * caller runs it when its loop delivers the socket's NET_IPC_RX_NOTIFY and
 * after each session call, and calls the session functions themselves. The
 * other functions are for a program with nothing else to serve: they run a
 * session call to completion, sending what it leaves and waiting for what it
 * needs. While one of them runs, the messages that arrive on the socket's
 * reply endpoint are taken as net-stack's doorbells and dropped, as
 * wasmos_net_tcp_recv does, so the endpoint serves this socket alone. They
 * wait without a deadline: a peer that stops sending keeps a read waiting.
 *
 * Status convention: as wasmos/tls.h, plus the codes of the socket --
 * WASMOS_ERR_NET_NOT_READY for a socket that is not connected,
 * WASMOS_ERR_NET_RESET once net-stack has reset the connection (it marks
 * both rings WASMOS_RINGBUF_FLAG_RESET and stops draining the TX ring, so
 * nothing queued leaves any more), and the code of a wait on the reply
 * endpoint that failed. A TX doorbell that cannot be queued is not a
 * failure: its ciphertext is in the ring already, and net-stack takes it at
 * the next doorbell or when the bytes it sent before are acknowledged
 * (net_stack_drain_tcp_tx).
 *
 * TODO(#1045): this helper is C only; a Rust, Go, Zig or AssemblyScript
 * consumer moves ciphertext between wasmos_tls_feed/drain and its socket's
 * rings itself. */

#include <stdint.h>

#include "wasmos/net.h"
#include "wasmos/tls.h"

/* Bytes one bridged feed or drain moves, through a buffer on the caller's
 * stack. */
#define WASMOS_TLS_NET_CHUNK 2048u

/* How many times wasmos_tls_net_close yields while waiting for net-stack to
 * take the close_notify out of the TX ring. */
#define WASMOS_TLS_NET_CLOSE_YIELDS 100000

/* Rings net-stack's TX doorbell for socket `s`. A refused send is dropped
 * (see the status convention above). */
static inline void wasmos_tls_net__doorbell(wasmos_net_tcp_t* s) {
    (void)wasmos_ipc_send(s->stack_ep,
                          s->reply_ep,
                          NET_IPC_TX_NOTIFY,
                          s->request_id++,
                          (uint32_t)s->socket_id,
                          0,
                          0,
                          0);
}

/* Whether net-stack has reset the connection of socket `s`. */
static inline int wasmos_tls_net__reset(const wasmos_net_tcp_t* s) {
    return ((wasmos_ringbuf_flags(&s->tx) | wasmos_ringbuf_flags(&s->rx)) &
            WASMOS_RINGBUF_FLAG_RESET) != 0u;
}

/* Moves the session's outgoing ciphertext into the TX ring, as far as the ring
 * has room, ringing net-stack's TX doorbell when it wrote any. Returns the
 * count moved, or a negative code: WASMOS_ERR_NET_RESET for a connection
 * net-stack has reset. */
static inline int32_t wasmos_tls_net__send(int32_t tls, wasmos_net_tcp_t* s) {
    uint8_t chunk[WASMOS_TLS_NET_CHUNK];
    int32_t moved = 0;
    if (wasmos_tls_net__reset(s)) {
        return WASMOS_ERR_NET_RESET;
    }
    for (;;) {
        uint32_t room = wasmos_ringbuf_free(&s->tx);
        if (room > WASMOS_TLS_NET_CHUNK) {
            room = WASMOS_TLS_NET_CHUNK;
        }
        if (room == 0u) {
            break;
        }
        int32_t n = wasmos_tls_drain(tls, chunk, room);
        if (n < 0) {
            return n;
        }
        if (n == 0) {
            break;
        }
        /* The ring's free space only grows behind its producer, so the drained
         * bytes fit. */
        (void)wasmos_ringbuf_write(&s->tx, chunk, (uint32_t)n);
        moved += n;
    }
    if (moved > 0) {
        wasmos_tls_net__doorbell(s);
    }
    return moved;
}

/* Feeds the session what the RX ring holds, as far as the session takes it,
 * and the end of the stream once net-stack has marked the peer closed and the
 * ring is empty. Returns the count fed, 1 when it fed the end, or a negative
 * code: WASMOS_ERR_NET_RESET once the ring of a reset connection is empty, in
 * place of the end of the stream. */
static inline int32_t wasmos_tls_net__recv(int32_t tls, wasmos_net_tcp_t* s) {
    uint8_t chunk[WASMOS_TLS_NET_CHUNK];
    int32_t fed = 0;
    for (;;) {
        uint32_t n = wasmos_ringbuf_peek(&s->rx, chunk, WASMOS_TLS_NET_CHUNK);
        if (n == 0u) {
            break;
        }
        int32_t took = wasmos_tls_feed(tls, chunk, n);
        if (took < 0) {
            return took;
        }
        (void)wasmos_ringbuf_skip(&s->rx, (uint32_t)took);
        fed += took;
        if ((uint32_t)took < n) {
            return fed; /* the session's incoming buffer is full */
        }
    }
    /* The flag first: net-stack publishes the stream's last bytes before it
     * marks the peer closed, so an empty ring read after the flag is the end. */
    if (fed == 0 && (wasmos_ringbuf_flags(&s->rx) & WASMOS_RINGBUF_FLAG_PEER_CLOSED) &&
        wasmos_ringbuf_is_empty(&s->rx)) {
        if (wasmos_tls_net__reset(s)) {
            return WASMOS_ERR_NET_RESET;
        }
        int32_t rc = wasmos_tls_feed(tls, 0, 0u);
        return rc < 0 ? rc : 1;
    }
    return fed;
}

/* Moves ciphertext both ways between session `tls` and connected socket `s`
 * without blocking: wasmos_tls_net__send, then wasmos_tls_net__recv. Returns
 * the count moved (>= 0), or a negative code. */
static inline int32_t wasmos_tls_net_pump(int32_t tls, wasmos_net_tcp_t* s) {
    if (s == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    int32_t sent = wasmos_tls_net__send(tls, s);
    if (sent < 0) {
        return sent;
    }
    int32_t fed = wasmos_tls_net__recv(tls, s);
    return fed < 0 ? fed : sent + fed;
}

/* Sends everything the session has queued, yielding while the TX ring is
 * full until net-stack takes enough of it. Each wait rings the doorbell again,
 * so one that could not be queued does not leave the ring waiting. Returns 0
 * or a negative code (WASMOS_ERR_NET_RESET once the connection is reset). */
static inline int32_t wasmos_tls_net__flush(int32_t tls, wasmos_net_tcp_t* s) {
    for (;;) {
        int32_t rc = wasmos_tls_net__send(tls, s);
        if (rc < 0) {
            return rc;
        }
        int32_t left = wasmos_tls_pending(tls);
        if (left <= 0) {
            return left;
        }
        if (rc == 0) {
            wasmos_tls_net__doorbell(s);
        }
        (void)wasmos_sched_yield();
    }
}

/* Feeds the session at least one byte, or the end of the stream, waiting for
 * net-stack's RX doorbell while the ring is empty. Returns 0 or a negative
 * code. */
static inline int32_t wasmos_tls_net__fill(int32_t tls, wasmos_net_tcp_t* s) {
    wasmos_ipc_message_t doorbell;
    for (;;) {
        int32_t rc = wasmos_tls_net__recv(tls, s);
        if (rc != 0) {
            return rc < 0 ? rc : 0;
        }
        /* The doorbell is edge-triggered, but one that races this check is
         * queued on the endpoint, so the wait returns at once. */
        rc = wasmos_net__recv_on(s->reply_ep, &doorbell);
        if (rc != 0) {
            return rc;
        }
    }
}

/* After session call result `rc`: sends what the call queued and, for
 * WANT_READ, waits for more ciphertext. Returns 1 when the call is to be made
 * again, else the call's final result -- or the code of the socket's failure
 * when the call itself needs more I/O. */
static inline int32_t wasmos_tls_net__settle(int32_t tls, wasmos_net_tcp_t* s, int32_t rc) {
    int32_t io = wasmos_tls_net__flush(tls, s);
    if (rc != WASMOS_ERR_TLS_WANT_READ && rc != WASMOS_ERR_TLS_WANT_WRITE) {
        /* A result is final; a failed flush of what follows it (an alert)
         * does not replace it. */
        return rc;
    }
    if (io == 0 && rc == WASMOS_ERR_TLS_WANT_READ) {
        io = wasmos_tls_net__fill(tls, s);
    }
    return io < 0 ? io : 1;
}

/* Completes the handshake of session `tls` over socket `s`. Returns 0 or a
 * negative code: one wasmos_tls_handshake answers, or the socket's. */
static inline int32_t wasmos_tls_net_handshake(int32_t tls, wasmos_net_tcp_t* s) {
    if (s == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    int32_t rc;
    do {
        rc = wasmos_tls_net__settle(tls, s, wasmos_tls_handshake(tls));
    } while (rc == 1);
    return rc;
}

/* Reads up to `cap` (> 0) bytes of plaintext, waiting until at least one
 * arrives. Returns the count, WASMOS_ERR_TLS_CLOSED after the peer's
 * close_notify, WASMOS_ERR_TLS_EOF when the stream ended without it, or
 * another negative code. */
static inline int32_t wasmos_tls_net_read(int32_t tls, wasmos_net_tcp_t* s, void* buf,
                                          uint32_t cap) {
    if (s == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    int32_t rc;
    do {
        int32_t n = wasmos_tls_read(tls, buf, cap);
        if (n > 0) {
            /* Reading can queue ciphertext too: the no_renegotiation alert
             * that answers a TLS 1.2 server's HelloRequest. */
            int32_t io = wasmos_tls_net__flush(tls, s);
            return io < 0 ? io : n;
        }
        rc = wasmos_tls_net__settle(tls, s, n);
    } while (rc == 1);
    return rc;
}

/* Writes all `len` bytes at `data` and hands their records to net-stack.
 * Returns `len`, or a negative code (bytes before the failure may have been
 * sent). */
static inline int32_t wasmos_tls_net_write(int32_t tls, wasmos_net_tcp_t* s, const void* data,
                                           uint32_t len) {
    const uint8_t* p = (const uint8_t*)data;
    uint32_t done = 0;
    if (s == 0 || len > 0x7FFFFFFFu) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    while (done < len) {
        /* After WANT_READ or WANT_WRITE the same bytes go again, as
         * wasmos_tls_write requires. */
        int32_t n = wasmos_tls_write(tls, p + done, len - done);
        if (n > 0) {
            done += (uint32_t)n;
        }
        /* A record written is sent before the next, as after WANT_WRITE. */
        int32_t rc = wasmos_tls_net__settle(tls, s, n > 0 ? WASMOS_ERR_TLS_WANT_WRITE : n);
        if (rc != 1) {
            return rc;
        }
    }
    int32_t io = wasmos_tls_net__flush(tls, s);
    return io < 0 ? io : (int32_t)len;
}

/* Sends the session's close_notify and waits, yielding, until net-stack has
 * taken it and everything before it out of the TX ring -- the ring goes with
 * the socket when it closes (docs/architecture/22, "Ring lifetime"). Returns
 * 0, or a negative code: WASMOS_ERR_NET_RESET when the connection is reset
 * before net-stack took it, WASMOS_ERR_NET_NO_REPLY when net-stack has not
 * taken it after WASMOS_TLS_NET_CLOSE_YIELDS yields. The session and the
 * socket stay the caller's to free and close. */
static inline int32_t wasmos_tls_net_close(int32_t tls, wasmos_net_tcp_t* s) {
    if (s == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    int32_t rc;
    do {
        rc = wasmos_tls_close_notify(tls);
        rc = rc == 0 ? wasmos_tls_net__flush(tls, s) : wasmos_tls_net__settle(tls, s, rc);
    } while (rc == 1);
    for (int32_t i = 0; rc == 0 && !wasmos_ringbuf_is_empty(&s->tx); ++i) {
        if (wasmos_tls_net__reset(s)) {
            return WASMOS_ERR_NET_RESET;
        }
        if (i == WASMOS_TLS_NET_CLOSE_YIELDS) {
            return WASMOS_ERR_NET_NO_REPLY;
        }
        (void)wasmos_sched_yield();
    }
    return rc;
}

#endif
