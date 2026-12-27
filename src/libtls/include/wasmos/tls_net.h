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
 * caller runs it when its loop delivers one of the socket's doorbells --
 * NET_IPC_RX_NOTIFY (bytes arrived) or NET_IPC_TX_SPACE_NOTIFY (a full TX
 * ring has room again) -- and after each session call, and calls the session
 * functions themselves. The other functions are for a program with nothing
 * else to serve: they run a session call to completion, sending what it
 * leaves and waiting for what it needs. While one of them runs, the messages
 * that arrive on the socket's reply endpoint are taken as net-stack's
 * doorbells and dropped, as wasmos_net_tcp_recv does, so the endpoint serves
 * this socket alone. They wait without a deadline: a peer that stops sending
 * keeps a read waiting.
 *
 * Doorbells: net-stack drains a TX ring only when it is told of new bytes
 * (NET_IPC_TX_NOTIFY) or when bytes it sent are acknowledged; it has no
 * timer. A doorbell net-stack's full queue refuses (WASMOS_FULL) is
 * therefore owed (wasmos_net_tcp_t.tx_doorbell_owed): the next pump rings it
 * again, and no helper waits while it is owed. A caller that parks on the
 * socket's endpoint itself parks only after a pump that left no doorbell
 * owed; otherwise it pumps again on a later turn. Any other refusal of a
 * doorbell is kept on the socket (wasmos_net_tcp_t.tx_error) and returned by
 * that call and every later one.
 *
 * Room: a send that finds the TX ring full with ciphertext left arms a wait
 * for room in the ring (wasmos_ringbuf_arm_space) before it gives up, and
 * net-stack answers an armed wait with NET_IPC_TX_SPACE_NOTIFY after it next
 * frees space (docs/architecture/22, "Doorbells and wakeups"). A pump that
 * leaves ciphertext in the session has therefore armed that doorbell, so
 * parking until a message arrives cannot miss the room.
 *
 * Status convention: as wasmos/tls.h, plus the codes of the socket --
 * WASMOS_ERR_NET_NOT_READY for a socket that is not connected,
 * WASMOS_ERR_NET_RESET once net-stack has reset the connection (it marks
 * both rings WASMOS_RINGBUF_FLAG_RESET, or the TX ring alone when lwIP
 * refused a write, and never drains a reset TX ring again, so nothing queued
 * leaves any more), the code of a TX doorbell net-stack's
 * endpoint refused other than WASMOS_FULL (WASMOS_PEER_GONE when net-stack is
 * gone), and the code of a wait on the reply endpoint that failed. A reset
 * is reported only once the bytes that arrived before it have been fed to
 * the session, so the peer's last data, close_notify or alert decides the
 * session's result first.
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

/* Whether net-stack has reset the connection of socket `s`. */
static inline int wasmos_tls_net__reset(const wasmos_net_tcp_t* s) {
    return ((wasmos_ringbuf_flags(&s->tx) | wasmos_ringbuf_flags(&s->rx)) &
            WASMOS_RINGBUF_FLAG_RESET) != 0u;
}

/* Moves the session's outgoing ciphertext into the TX ring, as far as the ring
 * has room, ringing net-stack's TX doorbell when it wrote any or one is owed.
 * It stops only at a full ring or an empty session, so ciphertext left in the
 * session means a full ring -- and a wait for room armed in it, which
 * net-stack answers with NET_IPC_TX_SPACE_NOTIFY. The room is this side's own
 * (wasmos_ringbuf_space: its write position against net-stack's read index,
 * validated), so the session hands out only what the ring then takes. Returns
 * the count moved, or a negative code: WASMOS_ERR_NET_RESET for a connection
 * net-stack has reset, WASMOS_ERR_LIBSYS_RING_CORRUPT for a TX ring whose read
 * index net-stack left where the ring cannot hold it, or the code of a refused
 * doorbell (s->tx_error, this call's or an earlier one's). */
static inline int32_t wasmos_tls_net__send(int32_t tls, wasmos_net_tcp_t* s) {
    uint8_t chunk[WASMOS_TLS_NET_CHUNK];
    int32_t moved = 0;
    if (s->tx_error != 0) {
        return s->tx_error;
    }
    if (wasmos_tls_net__reset(s)) {
        return WASMOS_ERR_NET_RESET;
    }
    for (;;) {
        int32_t space = wasmos_ringbuf_space(&s->tx, 1u);
        if (space < 0) {
            return space;
        }
        uint32_t room = (uint32_t)space;
        if (room == 0u) {
            /* The wait is armed before the free space is read again, so
             * either that read sees the room net-stack frees or net-stack
             * answers the wait (wasmos/ringbuf.h, "waiting for room"). */
            if (wasmos_tls_pending(tls) <= 0) {
                break;
            }
            room = wasmos_ringbuf_arm_space(&s->tx);
            if (room == 0u) {
                break;
            }
        }
        if (room > WASMOS_TLS_NET_CHUNK) {
            room = WASMOS_TLS_NET_CHUNK;
        }
        int32_t n = wasmos_tls_drain(tls, chunk, room);
        if (n < 0) {
            return n;
        }
        if (n == 0) {
            break;
        }
        /* The room was measured from this side's own write position, and
         * net-stack's read index only moves forward, so the drained bytes
         * fit. A shorter write means net-stack moved its read index back:
         * the ciphertext left out is gone from the stream, which is broken. */
        if (wasmos_ringbuf_write(&s->tx, chunk, (uint32_t)n) != (uint32_t)n) {
            return WASMOS_ERR_LIBSYS_RING_CORRUPT;
        }
        moved += n;
    }
    if (moved > 0 || s->tx_doorbell_owed) {
        int32_t rc = wasmos_net__tx_doorbell(s);
        if (rc < 0) {
            return rc;
        }
    }
    return moved;
}

/* Feeds the session what the RX ring holds, as far as the session takes it,
 * and the end of the stream once net-stack has marked the peer closed and the
 * ring is empty. Returns the count fed, 1 when it fed the end, or a negative
 * code: WASMOS_ERR_NET_RESET once the RX ring is empty on a connection reset
 * -- in place of the end of the stream, and also for a reset net-stack marked
 * on the TX ring alone (a write lwIP refused), which ends no stream. */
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
    if (fed != 0) {
        return fed;
    }
    /* The flags first: net-stack publishes the stream's last bytes before it
     * marks the peer closed or the connection reset, so an empty ring read
     * after the flags holds nothing more. */
    const int closed = (wasmos_ringbuf_flags(&s->rx) & WASMOS_RINGBUF_FLAG_PEER_CLOSED) != 0u;
    const int reset = wasmos_tls_net__reset(s);
    if ((closed || reset) && wasmos_ringbuf_is_empty(&s->rx)) {
        if (reset) {
            return WASMOS_ERR_NET_RESET;
        }
        int32_t rc = wasmos_tls_feed(tls, 0, 0u);
        return rc < 0 ? rc : 1;
    }
    return 0;
}

/* Moves ciphertext both ways between session `tls` and connected socket `s`
 * without blocking: wasmos_tls_net__send, then wasmos_tls_net__recv. Returns
 * the count moved (>= 0), or a negative code. After a reset it feeds what
 * the RX ring still holds and answers WASMOS_ERR_NET_RESET only once that
 * ring is empty. */
static inline int32_t wasmos_tls_net_pump(int32_t tls, wasmos_net_tcp_t* s) {
    if (s == 0) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (s->socket_id < 0) {
        return WASMOS_ERR_NET_NOT_READY;
    }
    int32_t sent = wasmos_tls_net__send(tls, s);
    if (sent < 0 && sent != WASMOS_ERR_NET_RESET) {
        return sent;
    }
    int32_t fed = wasmos_tls_net__recv(tls, s);
    if (fed < 0) {
        return fed;
    }
    if (sent < 0) {
        /* Reset: what arrived goes to the session first. */
        return wasmos_ringbuf_is_empty(&s->rx) && fed == 0 ? sent : fed;
    }
    return sent + fed;
}

/* Waits for one message on the socket's reply endpoint -- a doorbell of
 * net-stack's -- after ringing an owed TX doorbell: with bytes in the TX
 * ring net-stack was not told of and nothing else in flight, no message
 * would come. While net-stack's queue stays full it is given turns until it
 * takes the doorbell. Returns 0, a refused doorbell's code, or the wait's. */
static inline int32_t wasmos_tls_net__wait(wasmos_net_tcp_t* s) {
    wasmos_ipc_message_t doorbell;
    while (s->tx_doorbell_owed) {
        int32_t rc = wasmos_net__tx_doorbell(s);
        if (rc < 0) {
            return rc;
        }
        if (s->tx_doorbell_owed) {
            /* TODO(#1062): no event says net-stack's queue has room again,
             * so this yields until a send is taken, a busy-wait on SMP or
             * while net-stack is stalled. */
            (void)wasmos_sched_yield();
        }
    }
    return wasmos_net__recv_on(s->reply_ep, &doorbell);
}

/* Sends everything the session has queued. While the TX ring is full it waits
 * for net-stack's doorbell: the send that found it full armed a wait for room
 * in the ring, which net-stack answers with NET_IPC_TX_SPACE_NOTIFY after it
 * next frees space. Returns 0 or a negative code (WASMOS_ERR_NET_RESET once
 * the connection is reset). */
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
            rc = wasmos_tls_net__wait(s);
            if (rc < 0) {
                return rc;
            }
        }
    }
}

/* Feeds the session at least one byte, or the end of the stream, waiting for
 * net-stack's RX doorbell while the ring is empty. Returns 0 or a negative
 * code. */
static inline int32_t wasmos_tls_net__fill(int32_t tls, wasmos_net_tcp_t* s) {
    for (;;) {
        int32_t rc = wasmos_tls_net__recv(tls, s);
        if (rc != 0) {
            return rc < 0 ? rc : 0;
        }
        /* The doorbell is edge-triggered, but one that races this check is
         * queued on the endpoint, so the wait returns at once. */
        rc = wasmos_tls_net__wait(s);
        if (rc != 0) {
            return rc;
        }
    }
}

/* After session call result `rc`: sends what the call queued and, for
 * WANT_READ, waits for more ciphertext. Returns 1 when the call is to be made
 * again, else the call's final result -- or the code of the socket's failure
 * when the call itself needs more I/O. A reset does not end a WANT_READ while
 * the RX ring still holds bytes: those are fed and the call made again, so
 * the session reaches what the peer sent last. */
static inline int32_t wasmos_tls_net__settle(int32_t tls, wasmos_net_tcp_t* s, int32_t rc) {
    int32_t io = wasmos_tls_net__flush(tls, s);
    if (rc != WASMOS_ERR_TLS_WANT_READ && rc != WASMOS_ERR_TLS_WANT_WRITE) {
        /* A result is final; a failed flush of what follows it (an alert)
         * does not replace it. */
        return rc;
    }
    if (rc == WASMOS_ERR_TLS_WANT_READ && (io == 0 || io == WASMOS_ERR_NET_RESET)) {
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
             * that answers a TLS 1.2 server's HelloRequest. The plaintext
             * read is returned even when that send fails; a refused doorbell
             * stays in s->tx_error and a reset in the rings' flags, so the
             * next call reports the failure. */
            (void)wasmos_tls_net__flush(tls, s);
            return n;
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

/* Sends the session's close_notify and waits until net-stack has taken it
 * and everything before it out of the TX ring -- the ring goes with the
 * socket when it closes (docs/architecture/22, "Ring lifetime"). The wait is
 * for net-stack's doorbells, with a wait for room armed in the ring, so each
 * drain that frees part of it wakes the close. Like a read, the close has no
 * deadline: it waits for as long as the peer leaves its receive window shut.
 * It ends when net-stack has taken the last byte, when the connection is
 * reset -- lwIP aborts a connection whose retransmissions or zero-window
 * probes go unanswered (lwIP's TCP_MAXRTX) and net-stack marks the rings
 * reset -- or when net-stack goes away (WASMOS_PEER_GONE). Returns 0, or a
 * negative code: WASMOS_ERR_NET_RESET when the connection is reset before
 * net-stack took it, or the socket's. The session and the socket stay the
 * caller's to free and close. */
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
    while (rc == 0 && !wasmos_ringbuf_is_empty(&s->tx)) {
        if (wasmos_tls_net__reset(s)) {
            return WASMOS_ERR_NET_RESET;
        }
        /* Armed before the ring is read again, as in wasmos_tls_net__send.
         * net-stack's reset wakes the wait too (NET_IPC_RX_NOTIFY). */
        if (wasmos_ringbuf_arm_space(&s->tx) == s->tx.capacity) {
            break;
        }
        rc = wasmos_tls_net__wait(s);
    }
    return rc;
}

#endif
