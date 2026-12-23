/* net_udp_echo - UDP socket-ring smoke client for the native net-stack.
 *
 * Demonstrates the socket data plane at its lowest level: instead of the
 * wasmos/net.h helpers, this app builds the wire structures itself, so it
 * doubles as documentation of the layout net-stack expects.
 *
 * The setup, which every socket follows:
 *   1. acquire three xfer buffers — a TX ring, an RX ring and a one-shot
 *      descriptor;
 *   2. write the SPSC ring header (magic 'WRNG', version, header size, data
 *      capacity) at offset 0 of each ring;
 *   3. borrow the rings to net-stack R|W and the descriptor R-only, keeping the
 *      grant handles the borrow returns;
 *   4. fill a net_socket_open_descriptor_v1_t with the address family, socket
 *      type and the (buffer id, grant, region size) triple for each ring, and
 *      send it with NET_IPC_SOCKET_OPEN.
 * The reply's arg0 is the socket id. Ownership stays with this process: the
 * rings are its buffers, net-stack only holds a borrow.
 *
 * Sending is: append a length-prefixed net_udp_datagram_record_v1_t (carrying
 * the destination address and port, since the socket is unconnected) after the
 * TX ring header, publish the new write offset into the header, then ring the
 * doorbell with NET_IPC_TX_NOTIFY. Receiving is the mirror, woken by an
 * unsolicited NET_IPC_RX_NOTIFY naming the socket id.
 *
 * The control plane runs on a libsys event loop: net.stack's name is awaited
 * (wasmos_sys_svc_await_start), each request is an IPC future settled by its
 * reply, and the RX doorbell and net.stack's HANGUP are loop handlers. While
 * any of them is outstanding the app is parked on the loop's select set, never
 * in a receive on one reply.
 *
 * Prints "[net-udp-echo] echo ok" and exits 0, or a step-specific line and 1.
 *
 * Preconditions: the "net.stack" service must be running with a configured
 * interface, and the host must answer UDP on 10.0.2.2:5555 (the QEMU SLIRP
 * gateway plus the echo server the test harness starts). */
#include <stdint.h>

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

/* How long net.stack has to register its name. */
#define UDP_NAME_TIMEOUT_MS 5000
/* How often an idle poll returns while the name is awaited, so the await's
 * deadline is checked even when no message arrives. */
#define UDP_POLL_MS 100

/* Every message for this app arrives on one endpoint and is routed by one
 * event loop: replies settle the IPC future of their request, the RX doorbell
 * and the kernel's HANGUP reach their handlers. Nothing waits on a reply
 * directly; main() runs the loop until what it needs has happened. */
static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static int32_t g_stack_ep = -1;
/* The request whose reply is outstanding, NULL between requests. */
static wasmos_sys_wasm_ipc_future_t* g_in_flight;
/* The socket whose NET_IPC_RX_NOTIFY ends the wait for the echo, -1 before. */
static int32_t g_rx_socket = -1;
static int g_rx_ready;
static int g_stack_gone;
/* The code of net.stack's NET_IPC_ERROR answer to a TX doorbell, 0 while there
 * is none. */
static int32_t g_tx_error;

/* net.stack's end (WASMOS_IPC_HANGUP naming its endpoint, registered with
 * wasmos_ipc_peer_await) rejects the outstanding request with WASMOS_PEER_GONE
 * and ends the wait for the echo. */
static void udp_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->arg0 != g_stack_ep) {
        return;
    }
    g_stack_gone = 1;
    if (g_in_flight) {
        wasmos_sys_wasm_ipc_future_cancel(g_in_flight, WASMOS_PEER_GONE);
    }
}

/* A NET_IPC_ERROR from net.stack that answers no outstanding request: its
 * refusal of a TX doorbell, which carries the doorbell's request id 0. It ends
 * every wait with the code it carries. */
static void udp_on_net_error(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if ((int32_t)msg->source == g_stack_ep) {
        g_tx_error = (int32_t)msg->arg0 < 0 ? (int32_t)msg->arg0 : WASMOS_ERR_NET_UNEXPECTED_REPLY;
    }
}

static void udp_on_rx_notify(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_rx_socket >= 0 && msg->arg0 == (uint32_t)g_rx_socket) {
        g_rx_ready = 1;
    }
}

/* Reply-status callback of every request: a NET_IPC_RESP resolves (its arg0 is
 * the request's result, checked by the caller); a NET_IPC_ERROR rejects with
 * the code it carries; anything else with WASMOS_ERR_NET_UNEXPECTED_REPLY. */
static int32_t udp_reply_status(void* user, const wasmos_ipc_message_t* reply) {
    (void)user;
    if (reply->type == NET_IPC_RESP) {
        return 0;
    }
    if (reply->type == NET_IPC_ERROR && (int32_t)reply->arg0 < 0) {
        return (int32_t)reply->arg0;
    }
    return WASMOS_ERR_NET_UNEXPECTED_REPLY;
}

/* Run the loop until `future` settles; 0 with its value, or its rejection. */
static int32_t udp_await(wasmos_future_t* future, uintptr_t* out_value) {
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

/* Send one request to net.stack and await its reply into *out. Returns 0 or
 * the code its future was rejected with. */
static int32_t udp_request(int32_t reply_ep, int32_t type, int32_t arg0, int32_t arg1, int32_t arg2,
                           int32_t arg3, wasmos_ipc_message_t* out) {
    static wasmos_sys_wasm_ipc_future_t request;
    wasmos_sys_wasm_ipc_future_init(&request, udp_reply_status, 0);
    g_in_flight = &request;
    int32_t status =
        udp_await(wasmos_sys_wasm_ipc_future_send(
                      &g_loop, &request, g_stack_ep, reply_ep, type, arg0, arg1, arg2, arg3, 0),
                  0);
    g_in_flight = 0;
    if (status == 0) {
        *out = *wasmos_sys_wasm_ipc_future_reply(&request);
    }
    return status;
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    int32_t proc_ep = wasmos_startup_arg(0);
    int32_t reply_ep = wasmos_ipc_create_endpoint();
    wasmos_ipc_message_t message;
    if (proc_ep <= 0 || reply_ep < 0) {
        puts("[net-udp-echo] setup failed");
        return 1;
    }
    wasmos_sys_event_loop_init(&g_loop, reply_ep, 1);
    g_loop.poll_timeout_ms = UDP_POLL_MS;
    if (wasmos_sys_event_register(&g_loop, WASMOS_IPC_HANGUP, udp_on_hangup, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, NET_IPC_RX_NOTIFY, udp_on_rx_notify, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, NET_IPC_ERROR, udp_on_net_error, 0) != 0 ||
        wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, proc_ep) != 0) {
        puts("[net-udp-echo] setup failed");
        return 1;
    }
    static wasmos_sys_svc_await_t await_stack;
    uintptr_t endpoint = 0;
    if (udp_await(
            wasmos_sys_svc_await_start(&g_watches, &await_stack, "net.stack", UDP_NAME_TIMEOUT_MS),
            &endpoint) != 0) {
        puts("[net-udp-echo] no net.stack");
        return 1;
    }
    g_stack_ep = (int32_t)endpoint;
    /* Nothing is left to time out: from here a poll parks until a message. */
    g_loop.poll_timeout_ms = 0;
    if (wasmos_ipc_peer_await(reply_ep, g_stack_ep) == WASMOS_NOENT) {
        puts("[net-udp-echo] no net.stack");
        return 1;
    }
    const int32_t stack_ep = g_stack_ep;
    puts("[net-udp-echo] found net.stack");

    int32_t tx_bid = wasmos_xfer_buffer_acquire(RING_HEADER_BYTES + RING_BYTES);
    int32_t rx_bid = wasmos_xfer_buffer_acquire(RING_HEADER_BYTES + RING_BYTES);
    int32_t desc_bid = wasmos_xfer_buffer_acquire((int32_t)sizeof(net_socket_open_descriptor_v1_t));
    if (tx_bid < 0 || rx_bid < 0 || desc_bid < 0) {
        puts("[net-udp-echo] buffer setup failed");
        return 1;
    }
    uint8_t ring_header[RING_HEADER_BYTES] = {0};
    put_u32(ring_header, 0u, RING_MAGIC);
    put_u16(ring_header, 4u, 1u);
    put_u16(ring_header, 6u, RING_HEADER_BYTES);
    put_u32(ring_header, 8u, RING_BYTES);
    if (wasmos_xfer_buffer_write(tx_bid, ring_header, sizeof(ring_header), 0) != 0 ||
        wasmos_xfer_buffer_write(rx_bid, ring_header, sizeof(ring_header), 0) != 0) {
        puts("[net-udp-echo] ring init failed");
        return 1;
    }
    int32_t tx_grant = wasmos_xfer_buffer_borrow(
        stack_ep, tx_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    int32_t rx_grant = wasmos_xfer_buffer_borrow(
        stack_ep, rx_bid, WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE);
    int32_t desc_grant = wasmos_xfer_buffer_borrow(stack_ep, desc_bid, WASMOS_BUFFER_GRANT_READ);
    if (tx_grant < 0 || rx_grant < 0 || desc_grant < 0) {
        puts("[net-udp-echo] grant failed");
        return 1;
    }
    uint8_t descriptor[sizeof(net_socket_open_descriptor_v1_t)] = {0};
    put_u16(descriptor, 0u, NET_SOCKET_OPEN_DESCRIPTOR_VERSION);
    put_u16(descriptor, 2u, sizeof(descriptor));
    put_u32(descriptor, 4u, NET_SOCKET_AF_INET);
    put_u32(descriptor, 8u, NET_SOCKET_DGRAM);
    put_u32(descriptor, 20u, (uint32_t)tx_bid);
    put_u32(descriptor, 24u, (uint32_t)tx_grant);
    put_u32(descriptor, 28u, RING_HEADER_BYTES + RING_BYTES);
    put_u32(descriptor, 32u, (uint32_t)rx_bid);
    put_u32(descriptor, 36u, (uint32_t)rx_grant);
    put_u32(descriptor, 40u, RING_HEADER_BYTES + RING_BYTES);
    if (wasmos_xfer_buffer_write(desc_bid, descriptor, sizeof(descriptor), 0) != 0 ||
        udp_request(
            reply_ep, NET_IPC_SOCKET_OPEN, desc_bid, desc_grant, sizeof(descriptor), 0, &message) !=
            0 ||
        (int32_t)message.arg0 < 0) {
        puts("[net-udp-echo] open failed");
        return 1;
    }
    int32_t socket_id = message.arg0;
    if (udp_request(reply_ep, NET_IPC_BIND, socket_id, 0, 0, 0, &message) != 0) {
        puts("[net-udp-echo] bind failed");
        return 1;
    }
    static const uint8_t payload[] = "wasmos-udp-echo";
    uint8_t record[4 + sizeof(net_udp_datagram_record_v1_t) + sizeof(payload) - 1];
    uint32_t len = sizeof(payload) - 1u;
    uint32_t record_bytes = sizeof(net_udp_datagram_record_v1_t) + len;
    record[0] = (uint8_t)record_bytes;
    record[1] = (uint8_t)(record_bytes >> 8u);
    record[2] = 0u;
    record[3] = 0u;
    put_u16(record, 4u, NET_UDP_DATAGRAM_RECORD_VERSION);
    put_u16(record, 6u, NET_UDP_DATAGRAM_FLAG_DESTINATION);
    /* lwIP's ip_addr_set_ip4_u32 takes the network-order IPv4 word. */
    put_u32(record, 8u, 0x0202000Au);
    put_u16(record, 12u, 5555u);
    put_u16(record, 14u, len);
    for (uint32_t i = 0; i < len; ++i) {
        record[16u + i] = payload[i];
    }
    uint32_t write = sizeof(record);
    /* The doorbell is not a request: net-stack answers it only on error, with a
     * NET_IPC_ERROR that matches no outstanding request and reaches
     * udp_on_net_error, which ends the wait below. */
    g_rx_socket = socket_id;
    if (wasmos_xfer_buffer_write(tx_bid, record, sizeof(record), RING_HEADER_BYTES) != 0 ||
        wasmos_xfer_buffer_write(tx_bid, &write, sizeof(write), 16) != 0 ||
        wasmos_ipc_send(stack_ep, reply_ep, NET_IPC_TX_NOTIFY, 0, socket_id, 0, 0, 0) != 0) {
        puts("[net-udp-echo] send failed");
        return 1;
    }
    /* The echo arrives as NET_IPC_RX_NOTIFY naming the socket. */
    while (!g_rx_ready && !g_stack_gone && g_tx_error == 0) {
        (void)wasmos_sys_event_loop_poll(&g_loop, 1);
    }
    if (g_tx_error != 0) {
        printf("[net-udp-echo] send refused (%d)\n", (int)g_tx_error);
        return 1;
    }
    uint8_t response[sizeof(payload) - 1];
    uint8_t length_bytes[4];
    if (!g_rx_ready ||
        wasmos_xfer_buffer_read(rx_bid, length_bytes, sizeof(length_bytes), RING_HEADER_BYTES) !=
            0 ||
        length_bytes[0] != len + sizeof(net_udp_datagram_record_v1_t) || length_bytes[1] != 0 ||
        length_bytes[2] != 0 || length_bytes[3] != 0 ||
        wasmos_xfer_buffer_read(
            rx_bid, response, len, RING_HEADER_BYTES + 4u + sizeof(net_udp_datagram_record_v1_t)) !=
            0) {
        puts("[net-udp-echo] no echo");
        return 1;
    }
    for (uint32_t i = 0; i < len; ++i) {
        if (response[i] != payload[i]) {
            puts("[net-udp-echo] payload mismatch");
            return 1;
        }
    }
    puts("[net-udp-echo] echo ok");
    return 0;
}
