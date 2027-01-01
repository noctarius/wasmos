/* net_smoke - packet-socket smoke client that validates the RX push path.
 *
 * Opens an AF_PACKET / NET_SOCKET_RAW socket on net-stack, transmits an ARP
 * request for the SLIRP gateway (10.0.2.2), and waits for the reply to be pushed
 * back over the socket's RX ring rather than polled for.
 *
 * ARP is the reason a packet socket exists: it lives below IP, so no stream or
 * datagram socket can carry it. Everything under this app -- net-stack's frame
 * fan-out, the driver's frame rings to net-stack, and the device interrupt that
 * starts it -- has to work for the reply to arrive, and the app reaches none of
 * it directly: it never talks to the NIC driver, so it cannot compete with
 * net-stack for the device's frames.
 *
 * Two burst modes measure the driver boundary (tests/test_net_driver_burst.py):
 *   net_smoke burst-tx <n>: writes <n> frames of ethertype 0x88B5 (IEEE 802
 *     local experimental), each carrying its sequence number in the first four
 *     payload bytes, into the socket's TX ring in one pass, then prints
 *     "[net-smoke] burst-tx queued=<n>". The test counts them on the wire.
 *   net_smoke burst-rx <port>: prints "[net-smoke] burst-rx ready", then
 *     counts the IPv4/UDP frames to <port> the socket receives, until one
 *     whose payload starts with "END", and prints
 *     "[net-smoke] burst-rx got=<k>" with the count of the others.
 *
 * One stream mode measures TCP receive flow control
 * (tests/test_net_stack_tcp_window.py):
 *   net_smoke tcp-sink <port> <delay_ms>: connects to the SLIRP host
 *     (10.0.2.2:<port>) with a NET_SMOKE_SINK_RING_CAP receive ring, reads
 *     the stream NET_SMOKE_SINK_CHUNK bytes at a time, sleeping <delay_ms>
 *     after each read, and at the end of the stream prints
 *     "[net-smoke] tcp-sink got=<bytes>". */

#include <stdint.h>

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/net.h"
#include "wasmos/startup.h"
#include "wasmos/libsys.h"
#include "wasmos_driver_abi.h"

/* Per-direction ring capacity. A power of two, and large enough for a burst of
 * full-size frames so a slow reader does not drop the reply it is waiting for. */
#define NET_SMOKE_RING_CAP 4096u

/* How many RX doorbells to wait through before giving up. Broadcast traffic
 * shares the socket, so the ARP reply is not necessarily the first frame in. */
#define NET_SMOKE_RX_ROUNDS 16

/* Ring capacity in the burst modes: a power of two that holds every frame of
 * the largest burst the test sends (64 frames of at most 1,042 bytes, a
 * 1,000-byte UDP payload behind its headers, plus the 4-byte record prefix
 * each: 66,944 bytes), so the socket's own ring never limits
 * what reaches the driver boundary. */
#define NET_SMOKE_BURST_RING_CAP 131072u
#define NET_SMOKE_BURST_PAYLOAD 1000u
#define NET_SMOKE_BURST_ETHERTYPE 0x88B5u

/* The stream sink's receive ring and read size: a ring far smaller than the
 * TCP window, read slowly, is what makes the sender outrun the reader. */
#define NET_SMOKE_SINK_RING_CAP 16384u
#define NET_SMOKE_SINK_CHUNK 1024

/* Queue `count` numbered frames into the TX ring without waiting between
 * them. A frame the ring cannot take yet is an error here: the ring is sized
 * for the whole burst. */
static int net_smoke_burst_tx(wasmos_net_tcp_t* sock, const uint8_t mac[6], int count) {
    uint8_t frame[14 + NET_SMOKE_BURST_PAYLOAD];
    for (int i = 0; i < 6; ++i) {
        frame[i] = 0xFFu;
        frame[6 + i] = mac[i];
    }
    frame[12] = (uint8_t)(NET_SMOKE_BURST_ETHERTYPE >> 8);
    frame[13] = (uint8_t)NET_SMOKE_BURST_ETHERTYPE;
    for (uint32_t i = 0; i < NET_SMOKE_BURST_PAYLOAD; ++i) {
        frame[14 + i] = (uint8_t)i;
    }
    for (int seq = 0; seq < count; ++seq) {
        frame[14] = (uint8_t)((uint32_t)seq >> 24);
        frame[15] = (uint8_t)((uint32_t)seq >> 16);
        frame[16] = (uint8_t)((uint32_t)seq >> 8);
        frame[17] = (uint8_t)seq;
        int32_t rc = wasmos_net_packet_send(sock, frame, (int32_t)sizeof frame);
        if (rc != (int32_t)sizeof frame) {
            (void)printf("[net-smoke] burst-tx send %d failed rc=%d\n", seq, (int)rc);
            return 1;
        }
    }
    (void)printf("[net-smoke] burst-tx queued=%d\n", count);
    /* Closing releases the ring, and net-stack reads zeros through a released
     * ring, so the socket stays open until net-stack has taken every record:
     * the ring's read index reaching its write index. A packet socket has no
     * room notification, so this polls, for at most 10 s. */
    for (int waited = 0; waited < 1000 && wasmos_ringbuf_used(&sock->tx) != 0u; ++waited) {
        (void)wasmos_sched_sleep_ms(10);
    }
    if (wasmos_ringbuf_used(&sock->tx) != 0u) {
        puts("[net-smoke] burst-tx ring never drained");
        return 1;
    }
    puts("[net-smoke] burst-tx drained");
    return 0;
}

/* Count received IPv4/UDP frames to `port` until the "END" datagram. */
static int net_smoke_burst_rx(wasmos_net_tcp_t* sock, uint32_t port) {
    int got = 0;
    puts("[net-smoke] burst-rx ready");
    for (;;) {
        uint8_t frame[NET_PACKET_FRAME_MAX];
        int32_t len = wasmos_net_packet_recv(sock, frame, (int32_t)sizeof frame, 64);
        if (len < 0) {
            (void)printf("[net-smoke] burst-rx recv failed rc=%d got=%d\n", (int)len, got);
            return 1;
        }
        /* Ethernet (14) + IPv4 header (IHL words) + UDP (8). */
        if (len < 14 + 20 + 8 || frame[12] != 0x08u || frame[13] != 0x00u || frame[23] != 17u) {
            continue;
        }
        uint32_t ihl = ((uint32_t)frame[14] & 0x0Fu) * 4u;
        uint32_t udp = 14u + ihl;
        if (ihl < 20u || (uint32_t)len < udp + 8u) {
            continue;
        }
        uint32_t dport = ((uint32_t)frame[udp + 2u] << 8) | (uint32_t)frame[udp + 3u];
        if (dport != port) {
            continue;
        }
        const uint8_t* payload = frame + udp + 8u;
        if ((uint32_t)len >= udp + 11u && payload[0] == 'E' && payload[1] == 'N' &&
            payload[2] == 'D') {
            (void)printf("[net-smoke] burst-rx got=%d\n", got);
            return 0;
        }
        got++;
    }
}

/* Read a TCP stream from the SLIRP host's `port` to its end, slowly. */
static int net_smoke_tcp_sink(int32_t stack_ep, int32_t reply_ep, int32_t rid, uint32_t port,
                              uint32_t delay_ms) {
    static uint8_t chunk[NET_SMOKE_SINK_CHUNK];
    wasmos_net_tcp_t sock;
    uint32_t got = 0u;
    /* 10.0.2.2 as a network-order word, octet a in the low byte. */
    int32_t rc = wasmos_net_tcp_connect(
        &sock, stack_ep, reply_ep, 0x0202000Au, (uint16_t)port, NET_SMOKE_SINK_RING_CAP, rid);
    if (rc != 0) {
        (void)printf("[net-smoke] tcp-sink connect failed rc=%d\n", (int)rc);
        return 1;
    }
    puts("[net-smoke] tcp-sink connected");
    for (;;) {
        int32_t n = wasmos_net_tcp_recv(&sock, chunk, (int32_t)sizeof chunk);
        if (n < 0) {
            (void)printf("[net-smoke] tcp-sink recv failed rc=%d got=%u\n", (int)n, (unsigned)got);
            wasmos_net_tcp_close(&sock);
            return 1;
        }
        if (n == 0) {
            break;
        }
        got += (uint32_t)n;
        if (delay_ms != 0u) {
            (void)wasmos_sched_sleep_ms(delay_ms);
        }
    }
    (void)printf("[net-smoke] tcp-sink got=%u\n", (unsigned)got);
    wasmos_net_tcp_close(&sock);
    return 0;
}

int main(int argc, char** argv) {
    int burst_tx = argc == 3 && strcmp(argv[1], "burst-tx") == 0;
    int burst_rx = argc == 3 && strcmp(argv[1], "burst-rx") == 0;

    int32_t proc_ep = wasmos_startup_proc_endpoint();
    int32_t reply_ep = wasmos_ipc_create_endpoint();
    if (proc_ep <= 0 || reply_ep < 0) {
        puts("[net-smoke] setup failed");
        return 1;
    }

    int32_t rid = 1;
    int32_t stack_ep = -1;
    for (int spin = 0; spin < 2048 && stack_ep < 0; ++spin) {
        stack_ep = wasmos_svc_lookup(proc_ep, reply_ep, "net.stack", rid++);
        if (stack_ep < 0) {
            (void)wasmos_sched_yield();
        }
    }
    if (stack_ep < 0) {
        puts("[net-smoke] no net.stack");
        return 1;
    }
    puts("[net-smoke] found net.stack");
    if (argc == 4 && strcmp(argv[1], "tcp-sink") == 0) {
        return net_smoke_tcp_sink(
            stack_ep, reply_ep, rid, (uint32_t)atoi(argv[2]), (uint32_t)atoi(argv[3]));
    }

    wasmos_net_tcp_t sock;
    uint32_t ring_cap = (burst_tx || burst_rx) ? NET_SMOKE_BURST_RING_CAP : NET_SMOKE_RING_CAP;
    if (wasmos_net_packet_open(&sock, stack_ep, reply_ep, ring_cap, rid) != 0) {
        puts("[net-smoke] packet socket open failed");
        return 1;
    }
    puts("[net-smoke] packet socket open");

    /* The interface's own MAC, so the gateway's reply is unicast back to this
     * machine rather than dropped as being for someone else. */
    uint8_t mac[6];
    if (wasmos_net_if_hwaddr(stack_ep, reply_ep, mac, rid++) != 0) {
        puts("[net-smoke] hwaddr failed");
        return 1;
    }
    if (burst_tx || burst_rx) {
        int rc = burst_tx ? net_smoke_burst_tx(&sock, mac, atoi(argv[2]))
                          : net_smoke_burst_rx(&sock, (uint32_t)atoi(argv[2]));
        wasmos_net_tcp_close(&sock);
        return rc;
    }

    /* ARP request for 10.0.2.2, sent from 10.0.2.15 — QEMU's SLIRP gateway and
     * the address it hands out. */
    static const uint8_t sender_ip[4] = {10, 0, 2, 15};
    static const uint8_t target_ip[4] = {10, 0, 2, 2};
    uint8_t arp[42];
    uint32_t p = 0;
    int i;
    for (i = 0; i < 6; ++i)
        arp[p++] = 0xFFu; /* dst broadcast */
    for (i = 0; i < 6; ++i)
        arp[p++] = mac[i]; /* src: this interface */
    arp[p++] = 0x08u;
    arp[p++] = 0x06u; /* ethertype ARP */
    arp[p++] = 0x00u;
    arp[p++] = 0x01u; /* hardware type ethernet */
    arp[p++] = 0x08u;
    arp[p++] = 0x00u; /* protocol type IPv4 */
    arp[p++] = 6u;    /* hardware address length */
    arp[p++] = 4u;    /* protocol address length */
    arp[p++] = 0x00u;
    arp[p++] = 0x01u; /* opcode: request */
    for (i = 0; i < 6; ++i)
        arp[p++] = mac[i];
    for (i = 0; i < 4; ++i)
        arp[p++] = sender_ip[i];
    for (i = 0; i < 6; ++i)
        arp[p++] = 0x00u; /* target hardware address: unknown */
    for (i = 0; i < 4; ++i)
        arp[p++] = target_ip[i];

    if (wasmos_net_packet_send(&sock, arp, (int32_t)p) != (int32_t)p) {
        puts("[net-smoke] arp send failed");
        wasmos_net_tcp_close(&sock);
        return 1;
    }
    puts("[net-smoke] arp sent");

    /* Wait for the reply to be PUSHED to the socket. Frames other than the reply
     * may arrive first, so keep reading until an ARP frame shows up or the
     * doorbell budget runs out. */
    for (int round = 0; round < NET_SMOKE_RX_ROUNDS; ++round) {
        uint8_t frame[NET_PACKET_FRAME_MAX];
        int32_t len = wasmos_net_packet_recv(&sock, frame, (int32_t)sizeof frame, 2);
        if (len < 14) {
            continue;
        }
        unsigned et = ((unsigned)frame[12] << 8) | (unsigned)frame[13];
        if (et != 0x0806u) {
            continue;
        }
        (void)printf("[net-smoke] notify rx=%d ethertype=0x%04X "
                     "from=%02X:%02X:%02X:%02X:%02X:%02X\n",
                     (int)len,
                     et,
                     frame[6],
                     frame[7],
                     frame[8],
                     frame[9],
                     frame[10],
                     frame[11]);
        wasmos_net_tcp_close(&sock);
        return 0;
    }

    puts("[net-smoke] no notify");
    wasmos_net_tcp_close(&sock);
    return 1;
}
