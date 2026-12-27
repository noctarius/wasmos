/* net_tcp_server - passive-open TCP echo server for the native net-stack.
 *
 * Opens a stream socket, binds a port, listens, and posts one accept slot (a
 * second client-owned TX/RX ring pair). When a peer connects, net-stack pairs
 * the connection with the posted rings and answers the deferred NET_IPC_ACCEPT
 * with the accepted socket id and net-stack's TX doorbell, a notification
 * endpoint this process is granted a ring of. The server then echoes the first inbound segment
 * back through the accepted socket's TX ring.
 *
 * The control plane runs on a libsys event loop: net.stack's name is awaited
 * (wasmos_sys_svc_await_start), each request -- the deferred ACCEPT among them,
 * whose reply comes only once a peer connects -- is an IPC future settled by
 * its reply, and the RX doorbell and net.stack's HANGUP are loop handlers.
 * net.stack's end rejects an outstanding request with WASMOS_PEER_GONE without
 * help from the server: the IPC-future bridge awaits the endpoint each request
 * goes to (docs/architecture/32-coroutines-futures-promises.md §51).
 * While any of them is outstanding the server is parked on the loop's select
 * set, never in a receive on one reply.
 *
 * With the argument `close` the server listens on CLOSE_LISTEN_PORT, writes the
 * echo into the accepted socket's TX ring WITHOUT ringing the TX doorbell, and
 * closes the socket (NET_IPC_CLOSE) at once. Nothing but the close can drain
 * that ring: the close hands what the ring holds to the transport before it
 * closes the pcb (docs/architecture/22, "Socket State Machine"), so the peer
 * still receives the echo.
 *
 * With the argument `linger` the server listens on LINGER_LISTEN_PORT and, as
 * soon as a peer connects, fills a LINGER_STREAM_BYTES TX ring with a
 * deterministic byte stream (linger_byte), again WITHOUT ringing the TX
 * doorbell, and closes the socket at once. The stream is several times lwIP's
 * send buffer, so the close cannot hand all of it to lwIP in one drain: the
 * rest reaches the peer only if net-stack keeps draining the ring after the
 * close, as lwIP acknowledges what it sent (docs/architecture/22, "Closing a
 * stream socket"). The ring is this app's, so the server stays alive until
 * net-stack's `read` reaches the stream's end, or LINGER_DRAIN_POLLS polls
 * have passed, and prints whether it did.
 *
 * The host reaches the guest listener through a QEMU SLIRP hostfwd rule (see
 * tests/test_net_stack_tcp_server_e2e.py). */
#include <stdint.h>
#include <string.h>

#include "stdio.h"
#include "wasmos/api.h"
#include "wasmos/coroutine_wasm.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos_driver_abi.h"

#define RING_BYTES 256u
#define RING_HEADER_BYTES 64u
#define RING_MAGIC 0x474E5257u /* 'WRNG' */
#define RING_OFF_WRITE 16u
#define RING_OFF_READ 48u

/* How long the server waits for net-stack to take the echo out of its TX ring
 * before it exits anyway, in polls of DRAIN_POLL_MS. */
#define DRAIN_POLLS 200
#define DRAIN_POLL_MS 10
#define LISTEN_PORT 5571u
/* The port of the `close` mode, so both modes can be forwarded in one boot. */
#define CLOSE_LISTEN_PORT 5573u
/* The port of the `linger` mode. */
#define LINGER_LISTEN_PORT 5575u
/* Bytes the `linger` mode writes before its close: the whole data region of
 * its TX ring, a power of two several times lwIP's send buffer (TCP_SND_BUF,
 * 2144 bytes in net-stack's lwipopts.h). */
#define LINGER_STREAM_BYTES 16384u
/* How long the `linger` mode waits after its close for net-stack to take the
 * stream out of its TX ring, in polls of DRAIN_POLL_MS. */
#define LINGER_DRAIN_POLLS 1000
/* How long net.stack has to register its name. */
#define SRV_NAME_TIMEOUT_MS 5000
/* How often an idle poll returns while the name is awaited, so the await's
 * deadline is checked even when no message arrives. */
#define SRV_POLL_MS 100

typedef struct {
    int32_t tx_bid;
    int32_t rx_bid;
    int32_t desc_bid;
    int32_t tx_grant;
    int32_t rx_grant;
    int32_t desc_grant;
} sock_bufs_t;

static void put_u32(uint8_t* out, uint32_t offset, uint32_t value) {
    out[offset] = (uint8_t)value;
    out[offset + 1u] = (uint8_t)(value >> 8u);
    out[offset + 2u] = (uint8_t)(value >> 16u);
    out[offset + 3u] = (uint8_t)(value >> 24u);
}

static void put_u16(uint8_t* out, uint32_t offset, uint16_t value) {
    out[offset] = (uint8_t)value;
    out[offset + 1u] = (uint8_t)(value >> 8u);
}

/* Every message for this server arrives on one endpoint and is routed by one
 * event loop: replies settle the IPC future of their request, the RX doorbell
 * and the kernel's HANGUP reach their handlers. */
static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static int32_t g_stack_ep = -1;
/* The accepted socket, -1 before the accept; its NET_IPC_RX_NOTIFY sets
 * g_rx_ready. */
static int32_t g_rx_socket = -1;
static int g_rx_ready;
static int g_stack_gone;
/* The code a ring of net.stack's TX doorbell was refused with, or of a
 * NET_IPC_ERROR from net.stack that answers no outstanding request; 0 while
 * there is none. */
static int32_t g_tx_error;
/* Set once the echo is in the TX ring and its doorbell rung. */
static int g_echoed;

/* net.stack's end (WASMOS_IPC_HANGUP naming its endpoint, owed to the reply
 * endpoint since the first request awaited it) ends the waits for a doorbell;
 * the loop has already rejected the outstanding request by then. */
static void srv_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->arg0 == g_stack_ep) {
        g_stack_gone = 1;
    }
}

/* A NET_IPC_ERROR from net.stack that answers no outstanding request ends
 * every wait with the code it carries. */
static void srv_on_net_error(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->source == g_stack_ep) {
        g_tx_error = (int32_t)msg->arg0 < 0 ? (int32_t)msg->arg0 : WASMOS_ERR_NET_UNEXPECTED_REPLY;
    }
}

static void srv_on_rx_notify(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_rx_socket >= 0 && msg->arg0 == (uint32_t)g_rx_socket) {
        g_rx_ready = 1;
    }
}

/* Reply-status callback of every request: a NET_IPC_RESP resolves (its arg0 is
 * the request's result, checked by the caller); a NET_IPC_ERROR rejects with
 * the code it carries; anything else with WASMOS_ERR_NET_UNEXPECTED_REPLY. */
static int32_t srv_reply_status(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (reply->type == NET_IPC_RESP) {
        return 0;
    }
    if (reply->type == NET_IPC_ERROR && (int32_t)reply->arg0 < 0) {
        return (int32_t)reply->arg0;
    }
    return WASMOS_ERR_NET_UNEXPECTED_REPLY;
}

/* Run the loop until `future` settles; 0 with its value, or its rejection. The
 * loop delivers one message per poll, so a reply settles its future before any
 * message net.stack sent after it is dispatched. */
static int32_t srv_await(wasmos_future_t* future, uintptr_t* out_value) {
    int32_t status = WASMOS_ERR_LIBSYS_BAD_ARGS;
    uintptr_t value = 0;
    if (!future) {
        return WASMOS_ERR_LIBSYS_BAD_ARGS;
    }
    while (!wasmos_future_poll(future, &status, &value)) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
        wasmos_sys_svc_watch_set_expire(&g_watches);
    }
    if (out_value) {
        *out_value = value;
    }
    return status;
}

/* Start one request to net.stack on `request`, whose reply settles the
 * returned future. */
static wasmos_future_t* srv_send(wasmos_sys_wasm_ipc_future_t* request, int32_t reply_ep,
                                 int32_t type, int32_t arg0, int32_t arg1, int32_t arg2,
                                 int32_t arg3) {
    wasmos_sys_wasm_ipc_future_init(request, srv_reply_status, 0);
    return wasmos_sys_wasm_ipc_future_send(
        &g_loop, request, g_stack_ep, reply_ep, type, arg0, arg1, arg2, arg3, 0);
}

/* Await the reply to `request` into *out. Returns 0 or the code its future was
 * rejected with. */
static int32_t srv_finish(wasmos_sys_wasm_ipc_future_t* request, wasmos_future_t* future,
                          wasmos_ipc_message_t* out) {
    int32_t status = srv_await(future, 0);
    if (status == 0) {
        *out = *wasmos_sys_wasm_ipc_future_reply(request);
    }
    return status;
}

/* One request to net.stack, sent and awaited. */
static int32_t srv_request(int32_t reply_ep, int32_t type, int32_t arg0, int32_t arg1, int32_t arg2,
                           int32_t arg3, wasmos_ipc_message_t* out) {
    static wasmos_sys_wasm_ipc_future_t request;
    return srv_finish(&request, srv_send(&request, reply_ep, type, arg0, arg1, arg2, arg3), out);
}

/* Byte `i` of the `linger` mode's stream; the host test computes the same
 * sequence. */
static uint8_t linger_byte(uint32_t i) {
    return (uint8_t)((i * 7u + (i >> 8u)) & 0xFFu);
}

/* Acquire a TX ring of `tx_capacity` data bytes (a power of two), an RX ring
 * of RING_BYTES and a descriptor buffer, initialize the ring headers, borrow
 * all three to net-stack, and fill in the open descriptor. */
static int prepare_bufs(int32_t stack_ep, sock_bufs_t* b, uint32_t tx_capacity) {
    uint8_t ring_header[RING_HEADER_BYTES] = {0};
    uint8_t desc[sizeof(net_socket_open_descriptor_v1_t)] = {0};
    b->tx_bid = wasmos_xfer_buffer_acquire((int32_t)(RING_HEADER_BYTES + tx_capacity));
    b->rx_bid = wasmos_xfer_buffer_acquire(RING_HEADER_BYTES + RING_BYTES);
    b->desc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(net_socket_open_descriptor_v1_t));
    if (b->tx_bid < 0 || b->rx_bid < 0 || b->desc_bid < 0) {
        return -1;
    }
    put_u32(ring_header, 0u, RING_MAGIC);
    put_u16(ring_header, 4u, 1u);
    put_u16(ring_header, 6u, RING_HEADER_BYTES);
    put_u32(ring_header, 8u, tx_capacity);
    if (wasmos_xfer_buffer_write(b->tx_bid, ring_header, sizeof(ring_header), 0) != 0) {
        return -1;
    }
    put_u32(ring_header, 8u, RING_BYTES);
    if (wasmos_xfer_buffer_write(b->rx_bid, ring_header, sizeof(ring_header), 0) != 0) {
        return -1;
    }
    b->tx_grant = wasmos_xfer_buffer_borrow(
        stack_ep, b->tx_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    b->rx_grant = wasmos_xfer_buffer_borrow(
        stack_ep, b->rx_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    b->desc_grant = wasmos_xfer_buffer_borrow(stack_ep, b->desc_bid, WASMOS_BUFFER_GRANT_READ);
    if (b->tx_grant < 0 || b->rx_grant < 0 || b->desc_grant < 0) {
        return -1;
    }
    put_u16(desc, 0u, NET_SOCKET_OPEN_DESCRIPTOR_VERSION);
    put_u16(desc, 2u, sizeof(desc));
    put_u32(desc, 4u, NET_SOCKET_AF_INET);
    put_u32(desc, 8u, NET_SOCKET_STREAM);
    put_u32(desc, 20u, (uint32_t)b->tx_bid);
    put_u32(desc, 24u, (uint32_t)b->tx_grant);
    put_u32(desc, 28u, RING_HEADER_BYTES + tx_capacity);
    put_u32(desc, 32u, (uint32_t)b->rx_bid);
    put_u32(desc, 36u, (uint32_t)b->rx_grant);
    put_u32(desc, 40u, RING_HEADER_BYTES + RING_BYTES);
    if (wasmos_xfer_buffer_write(b->desc_bid, desc, sizeof(desc), 0) != 0) {
        return -1;
    }
    return 0;
}

/* The `linger` mode once a peer is connected: fill the accepted socket's TX
 * ring with LINGER_STREAM_BYTES of linger_byte, close the socket without
 * ringing the TX doorbell, then wait for net-stack's `read` to reach the
 * stream's end. Returns 0 once the close is answered, whether or not the wait
 * saw the ring drained; 1 when a step before it fails. */
static int linger_after_accept(int32_t reply_ep, int32_t accept_id, const sock_bufs_t* bufs) {
    wasmos_ipc_message_t message;
    uint8_t chunk[RING_BYTES];
    for (uint32_t off = 0u; off < LINGER_STREAM_BYTES; off += RING_BYTES) {
        for (uint32_t i = 0u; i < RING_BYTES; ++i) {
            chunk[i] = linger_byte(off + i);
        }
        if (wasmos_xfer_buffer_write(
                bufs->tx_bid, chunk, RING_BYTES, (int32_t)(RING_HEADER_BYTES + off)) != 0) {
            puts("[net-tcp-srv] ring write failed");
            return 1;
        }
    }
    const uint32_t stream_end = LINGER_STREAM_BYTES;
    if (wasmos_xfer_buffer_write(bufs->tx_bid, &stream_end, sizeof(stream_end), RING_OFF_WRITE) !=
        0) {
        puts("[net-tcp-srv] ring write failed");
        return 1;
    }
    if (srv_request(reply_ep, NET_IPC_CLOSE, accept_id, (int32_t)stream_end, 0, 0, &message) != 0) {
        puts("[net-tcp-srv] close failed");
        return 1;
    }
    puts("[net-tcp-srv] closed");
    /* The ring is this app's: exiting would take it from net-stack with the
     * bytes it has not taken yet (docs/architecture/22, "Ring lifetime"). */
    g_loop.poll_timeout_ms = DRAIN_POLL_MS;
    for (int32_t polls = 0; polls < LINGER_DRAIN_POLLS && !g_stack_gone; ++polls) {
        uint32_t tx_read = 0u;
        if (wasmos_xfer_buffer_read(bufs->tx_bid, &tx_read, sizeof(tx_read), RING_OFF_READ) != 0) {
            break;
        }
        if (tx_read == stream_end) {
            puts("[net-tcp-srv] drained");
            return 0;
        }
        (void)wasmos_sys_event_loop_poll(&g_loop, 8);
    }
    puts("[net-tcp-srv] not drained");
    return 0;
}

int main(int argc, char** argv) {
    const int close_after_echo = argc > 1 && strcmp(argv[1], "close") == 0;
    const int linger = argc > 1 && strcmp(argv[1], "linger") == 0;
    const uint32_t listen_port =
        linger ? LINGER_LISTEN_PORT : (close_after_echo ? CLOSE_LISTEN_PORT : LISTEN_PORT);
    int32_t proc_ep = wasmos_startup_arg(0);
    int32_t reply_ep = wasmos_ipc_create_endpoint();
    wasmos_ipc_message_t message;
    sock_bufs_t listen_bufs;
    sock_bufs_t accept_bufs;
    int32_t listen_id;
    int32_t accept_id;
    if (proc_ep <= 0 || reply_ep < 0) {
        puts("[net-tcp-srv] setup failed");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, reply_ep, 1);
    g_loop.poll_timeout_ms = SRV_POLL_MS;
    if (wasmos_sys_event_register(&g_loop, WASMOS_IPC_HANGUP, srv_on_hangup, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, NET_IPC_RX_NOTIFY, srv_on_rx_notify, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, NET_IPC_ERROR, srv_on_net_error, 0) != 0 ||
        wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_ep) != 0) {
        puts("[net-tcp-srv] setup failed");
        return 1;
    }
    static wasmos_sys_svc_await_t await_stack;
    uintptr_t endpoint = 0;
    if (srv_await(
            wasmos_sys_svc_await_start(&g_watches, &await_stack, "net.stack", SRV_NAME_TIMEOUT_MS),
            &endpoint) != 0) {
        puts("[net-tcp-srv] no net.stack");
        return 1;
    }
    g_stack_ep = (int32_t)endpoint;
    /* Nothing is left to time out: from here a poll parks until a message. */
    g_loop.poll_timeout_ms = 0;
    const int32_t stack_ep = g_stack_ep;

    if (prepare_bufs(stack_ep, &listen_bufs, RING_BYTES) != 0) {
        puts("[net-tcp-srv] listen buffer setup failed");
        return 1;
    }
    if (srv_request(reply_ep,
                    NET_IPC_SOCKET_OPEN,
                    listen_bufs.desc_bid,
                    listen_bufs.desc_grant,
                    sizeof(net_socket_open_descriptor_v1_t),
                    0,
                    &message) != 0 ||
        (int32_t)message.arg0 < 0) {
        puts("[net-tcp-srv] open failed");
        return 1;
    }
    listen_id = message.arg0;
    if (srv_request(reply_ep, NET_IPC_BIND, listen_id, (int32_t)listen_port, 0, 0, &message) != 0) {
        puts("[net-tcp-srv] bind failed");
        return 1;
    }
    if (srv_request(reply_ep, NET_IPC_LISTEN, listen_id, 0, 0, 0, &message) != 0) {
        puts("[net-tcp-srv] listen failed");
        return 1;
    }

    /* Post one accept slot (rings for the future connection), then announce. */
    if (prepare_bufs(stack_ep, &accept_bufs, linger ? LINGER_STREAM_BYTES : RING_BYTES) != 0) {
        puts("[net-tcp-srv] accept buffer setup failed");
        return 1;
    }
    /* The ACCEPT reply is deferred until a peer connects; its future stays
     * pending meanwhile, and "listening" is printed once it is on the wire. */
    static wasmos_sys_wasm_ipc_future_t accept_req;
    wasmos_future_t* accepted = srv_send(&accept_req,
                                         reply_ep,
                                         NET_IPC_ACCEPT,
                                         listen_id,
                                         accept_bufs.desc_bid,
                                         accept_bufs.desc_grant,
                                         sizeof(net_socket_open_descriptor_v1_t));
    if (!accepted || wasmos_future_poll(accepted, 0, 0)) {
        puts("[net-tcp-srv] accept post failed");
        return 1;
    }
    puts("[net-tcp-srv] listening");
    if (srv_finish(&accept_req, accepted, &message) != 0 || (int32_t)message.arg0 < 0) {
        puts("[net-tcp-srv] accept failed");
        return 1;
    }
    accept_id = message.arg0;
    const int32_t tx_doorbell = message.arg1;
    g_rx_socket = accept_id;
    puts("[net-tcp-srv] accepted");
    if (linger) {
        return linger_after_accept(reply_ep, accept_id, &accept_bufs);
    }

    /* Echo the first inbound segment: on each RX doorbell for the accepted
     * socket read its RX ring, and once it holds data write the same bytes into
     * the accepted TX ring and ring the TX doorbell. The doorbell is a
     * notification, not a request: no full queue refuses it and nothing
     * answers it; a refused ring (net.stack is gone) ends every wait below. */
    for (;;) {
        while (!g_rx_ready && !g_stack_gone && g_tx_error == 0) {
            (void)wasmos_sys_event_loop_poll(&g_loop, 1);
        }
        if (!g_rx_ready) {
            break;
        }
        g_rx_ready = 0;
        uint32_t rx_write = 0u;
        if (wasmos_xfer_buffer_read(
                accept_bufs.rx_bid, &rx_write, sizeof(rx_write), RING_OFF_WRITE) != 0) {
            break;
        }
        if (rx_write == 0u) {
            continue;
        }
        if (rx_write > RING_BYTES) {
            rx_write = RING_BYTES;
        }
        uint8_t buf[RING_BYTES];
        if (wasmos_xfer_buffer_read(accept_bufs.rx_bid, buf, rx_write, RING_HEADER_BYTES) != 0 ||
            wasmos_xfer_buffer_write(accept_bufs.tx_bid, buf, rx_write, RING_HEADER_BYTES) != 0 ||
            wasmos_xfer_buffer_write(
                accept_bufs.tx_bid, &rx_write, sizeof(rx_write), RING_OFF_WRITE) != 0) {
            break;
        }
        if (close_after_echo) {
            /* No doorbell: the close alone drains what the ring holds before
             * it closes the pcb, so only a close that drains delivers the
             * echo. */
            g_echoed = 1;
            if (srv_request(
                    reply_ep, NET_IPC_CLOSE, accept_id, (int32_t)rx_write, 0, 0, &message) != 0) {
                puts("[net-tcp-srv] close failed");
                return 1;
            }
            puts("[net-tcp-srv] closed");
            break;
        }
        g_tx_error = wasmos_ipc_notify(tx_doorbell);
        if (g_tx_error != 0) {
            break;
        }
        puts("[net-tcp-srv] echoed");
        g_echoed = 1;
        /* The echo sits in the TX ring this app owns until net-stack drains it
         * (advancing the ring's `read`). Exiting first ends the ring's borrow,
         * the kernel takes the ring away from net-stack, and the echo with it
         * (docs/architecture/22, "Ring lifetime"). The loop's bounded poll is
         * the clock; a notification that arrives meanwhile (RX, EOF) is
         * delivered to its handler and ends that poll early. */
        g_loop.poll_timeout_ms = DRAIN_POLL_MS;
        for (int32_t polls = 0; polls < DRAIN_POLLS && !g_stack_gone && g_tx_error == 0; ++polls) {
            uint32_t tx_read = 0u;
            if (wasmos_xfer_buffer_read(
                    accept_bufs.tx_bid, &tx_read, sizeof(tx_read), RING_OFF_READ) != 0 ||
                tx_read == rx_write) {
                break;
            }
            (void)wasmos_sys_event_loop_poll(&g_loop, 8);
        }
        break;
    }
    if (g_tx_error != 0) {
        printf("[net-tcp-srv] send refused (%d)\n", (int)g_tx_error);
        return 1;
    }
    if (g_echoed) {
        return 0;
    }
    puts("[net-tcp-srv] no data");
    return 1;
}
