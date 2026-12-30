/* net_stack.c - native (non-WASM) net-stack service: an lwIP NO_SYS reactor.
 *
 * Control plane (endpoint `net.stack`, registered with the process manager):
 *   - Socket lifecycle (open/bind/connect/listen/accept/close), interface
 *     addressing for the `ip` tool, DHCP on/off, resolver config, and
 *     hostname resolution.
 *   - Never blocks: replies that cannot be answered immediately (TCP connect,
 *     accept, DNS) are deferred and sent from the lwIP callback that resolves
 *     them.
 *
 * Data plane:
 *   - Binds one lwIP Ethernet netif per `net.ifc` class provider (virtio.net)
 *     and moves frames over borrowed xfer buffers.
 *   - Addressing comes from /boot/system/net/interfaces (static or DHCP);
 *     nothing is hardcoded.
 *   - UDP sockets drain the client TX datagram ring and deliver received
 *     datagrams into the client RX ring.
 *   - TCP/TLS sockets stream client TX ring bytes through altcp_write with
 *     altcp_sndbuf backpressure and copy inbound segments into the client RX
 *     ring, acknowledging via altcp_recved.
 *
 * The whole service runs on one coroutine runtime; the idle hook blocks on a
 * select set over its three endpoints rather than spinning.
 */
#include <stdint.h>
#include <stdarg.h>
#include <stddef.h>

#include "lwip/altcp.h"
#include "lwip/altcp_tcp.h"
#include "lwip/altcp_tls.h"
/* mbedTLS SSL context handle, for per-connection SNI / hostname verification
 * (mbedtls_ssl_set_hostname on the pcb's ssl_context). */
#include "mbedtls/ssl.h"
#include "lwip/init.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/etharp.h"
#include "lwip/ip_addr.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/sys.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"

#include "stdlib.h"
#include "string.h"
#include "mbedtls/x509_crt.h"

#include "net_stack_ifcfg.h"
#include "socket.h"
#include "wasmos/libsys_native.h"
#include "wasmos_native_driver.h"

/* --- TLS: verifying TLS 1.2 client via mbedTLS behind altcp_tls --------------
 *
 * mbedTLS's calloc/free are the native slab allocator (heap_native.c, backed by
 * kernel pages), so the TLS heap grows on demand. Entropy is synchronous inside
 * mbedTLS but net-stack is a non-blocking reactor, so the hrng service pre-fills
 * g_entropy_pool at startup and mbedtls_hardware_poll() drains it.
 *
 * A single shared client config carries the CA trust store loaded from
 * /boot/system/net/certificates/ca-certs.pem (async FS read, mirroring the
 * interfaces loader); authmode is MBEDTLS_SSL_VERIFY_REQUIRED
 * (ALTCP_MBEDTLS_AUTHMODE in lwipopts.h). The config is built lazily on the first
 * TLS open, once entropy AND the CA store are ready. Each TLS pcb additionally
 * gets mbedtls_ssl_set_hostname() so the server certificate's CN/SAN is checked
 * against the requested hostname (and SNI is sent). If the CA file is missing or
 * unreadable the config is never built and TLS opens fail — verification is
 * never silently skipped. Certificate validity dates are NOT checked
 * (MBEDTLS_HAVE_TIME is off; see net_stack_mbedtls_config.h). */
#define NET_STACK_ENTROPY_POOL_BYTES 256u
static struct altcp_tls_config* g_tls_config = NULL;
static uint8_t g_tls_config_failed = 0u;
static uint8_t g_entropy_pool[NET_STACK_ENTROPY_POOL_BYTES];
static uint32_t g_entropy_pool_len = 0u; /* valid bytes available */
static uint32_t g_entropy_pool_pos = 0u; /* next unread byte */
static uint8_t g_entropy_underflow_logged = 0u;

/* Freestanding mbedTLS platform functions (bound at compile time via the
 * MBEDTLS_PLATFORM_*_MACRO forms in net_stack_mbedtls_config.h). calloc/free
 * forward to the native slab allocator so the TLS heap grows on demand from
 * kernel pages; snprintf is a stub only reached from unused X.509/debug string
 * helpers. Providing them here keeps the link free of libc stdio/stdlib. */
void* net_stack_mbedtls_std_calloc(size_t nmemb, size_t size) {
    return calloc(nmemb, size);
}
void net_stack_mbedtls_std_free(void* ptr) {
    free(ptr);
}
int net_stack_mbedtls_snprintf(char* buf, size_t size, const char* fmt, ...) {
    (void)fmt;
    if (buf != NULL && size > 0u) {
        buf[0] = '\0';
    }
    return 0;
}

/* The api table captured at initialize() time. Read by port.c (sys_now,
 * lwip_port_rand) and net_stack_lwip_diag(). NULL until initialize() runs. */
static wasmos_driver_api_t* g_api = NULL;
static net_socket_pool_t g_socket_pool;
static uint32_t g_endpoint = 0u;
static uint32_t g_control_endpoint = 0u;
static uint32_t g_netdrv_reply_endpoint = 0u;
/* The TX doorbell: a notification endpoint this service owns, in its select
 * set. Every client is granted a ring of it on NET_IPC_SOCKET_OPEN and
 * NET_IPC_ACCEPT (the reply's arg1) and rings it after each write to a TX
 * ring; a ring is never refused for room (docs/architecture/09, "Notify
 * Grants: Peer Doorbells"). The main loop takes it on every turn and drains
 * every socket whose TX ring holds bytes. Grants are never revoked: the
 * kernel drops a client's grant when its process ends. */
static uint32_t g_tx_doorbell = 0u;
static uint32_t g_proc_endpoint = 0u;
static uint32_t g_select_id = 0u;
static uint8_t g_select_ready = 0u;
static uint8_t g_net_want_block = 0u;
static uint32_t g_netdrv_endpoint = 0u;
typedef enum {
    NET_IFC_DISCOVERED = 0,
    NET_IFC_BUFFERS_GRANTED,
    NET_IFC_LINK_QUERIED,
    NET_IFC_NETIF_UP
} net_ifc_state_t;
/* Interface slots.  A ninth `net.ifc` provider is ignored rather than queued. */
#define NET_STACK_MAX_INTERFACES 8u
/* Per-interface TX slots held in flight towards the driver.  A frame that finds
 * no free slot is DROPPED (reported to lwIP as ERR_MEM), which under a burst is
 * visible as packet loss rather than as backpressure.
 * FIXME: the driver framing is still one IPC per frame; migrating it to the
 * ringbuf transport, or queueing deferred TX here, removes the drop. */
#define NET_STACK_TX_QUEUE_DEPTH 4u
typedef struct {
    uint32_t buffer_id;
    int32_t borrow_id; /* the grant to the bound driver, or -1 */
    uint8_t* buffer;
    uint8_t pending;
} net_tx_slot_t;
/* An interface outlives its driver. When the provider of an installed netif
 * ends (class REMOVE), the slot is DETACHED: the netif keeps its addresses and
 * every socket on it, its link is down, and its buffers stay this process's --
 * the kernel revoked the dead driver's borrows of them. The class ADD of the
 * same instance attaches the slot to the successor, which is lent the buffers
 * anew and asked for its link (net_stack_try_bind_interface). A frame sent
 * while detached finds no route and is lost like any other. */
typedef struct {
    uint8_t in_use;
    uint8_t link_up;
    uint8_t detached;
    uint8_t buffers_lent; /* rx and tx buffers are borrowed to `endpoint` */
    int32_t rx_borrow_id; /* the rx buffer's grant to the bound driver, or -1 */
    uint32_t endpoint;
    uint32_t instance;
    net_ifc_state_t state;
    struct netif netif;
    uint32_t rx_buffer_id;
    uint8_t* rx_buffer;
    net_tx_slot_t tx_slots[NET_STACK_TX_QUEUE_DEPTH];
    uint8_t rx_pending;
    uint32_t rx_poll_next_tick;
    uint8_t netif_ready;
    uint8_t netif_installed;
    uint8_t addr_ready;
    uint8_t dhcp_active;
    uint32_t dhcp_started_tick;
    uint8_t dhcp_timeout_logged;
    /* Explicit DNS servers from ifcfg; re-applied when an address is assigned so
     * they override any the DHCP client installed from option 6. */
    uint8_t cfg_dns[NET_IFCFG_MAX_DNS][4];
    uint8_t cfg_dns_count;
    uint8_t link_get_pending;
    uint8_t link_get_retire;
    wasmos_native_coroutine_t link_get_coroutine;
    wasmos_sys_native_ipc_future_t link_get_future;
    uint8_t link_get_stack[4096] __attribute__((aligned(16)));
} net_interface_slot_t;
static net_interface_slot_t g_interfaces[NET_STACK_MAX_INTERFACES];
static net_interface_slot_t* g_active_ifc = NULL;
#define g_netif (g_active_ifc->netif)
static net_ifc_state_t g_ifc_state = NET_IFC_DISCOVERED;
static uint32_t g_netifc_lookup_buffer_id = 0u;
static uint8_t* g_netifc_lookup_buffer = NULL;
static uint32_t g_netifc_subscribe_buffer_id = 0u;
static uint8_t* g_netifc_subscribe_buffer = NULL;
static uint8_t g_netifc_lookup_pending = 0u;
static uint8_t g_netifc_subscribe_pending = 0u;
static uint8_t g_netifc_subscribed = 0u;
/* One-shot guards: once the class subscription is live, the device-manager
 * pushes SVC_IPC_CLASS_EVENT(ADD) whenever a net.ifc provider registers, and
 * net_stack_dispatch() binds it.  Each discovery lookup therefore fires exactly
 * ONCE -- to catch a provider that registered before the subscription -- and
 * then waits for the event.  Re-polling PM every loop iteration instead pegs the
 * process-manager with SVC_IPC_LOOKUP(_CLASS)_REQ traffic while no interface
 * exists. */
static uint8_t g_netifc_lookup_kicked = 0u;
static uint8_t g_registered = 0u;
static uint8_t g_register_pending = 0u;
static wasmos_native_coroutine_runtime_t* g_control_runtime = NULL;
static uint8_t g_service_root_stack[8192] __attribute__((aligned(16)));
int32_t wasmos_async_main(wasmos_driver_api_t* driver_api,
                          wasmos_native_coroutine_runtime_t* runtime, void* user);
static void net_stack_idle(void* user);
wasmos_sys_native_async_service_config_t wasmos_async_service = {
    .root_stack = g_service_root_stack,
    .root_stack_size = sizeof(g_service_root_stack),
    .main = wasmos_async_main,
    .idle = net_stack_idle,
};
static uint8_t g_hrng_lookup_pending = 0u;
static uint8_t g_hrng_seeded = 0u;
static uint32_t g_hrng_lookup_buffer_id = 0u;
static uint8_t* g_hrng_lookup_buffer = NULL;
/* Backoff between hrng-class lookups.  virtio-rng normally registers early and
 * the first lookup seeds the pool, but on a host with no entropy device the
 * class never appears; without a delay this re-polls PM every loop iteration and
 * pegs it.  ~100 ms between attempts still finds a late provider. */
#define NET_STACK_HRNG_RETRY_TICKS 25u /* ~100 ms at 250 Hz */
static uint32_t g_hrng_next_tick = 0u;
static wasmos_sys_native_random_request_t g_hrng_request;
static wasmos_sys_native_event_loop_t g_control_loop;
static wasmos_sys_native_event_loop_t g_netdrv_loop;

/* Native ipc_recv return codes: 0 = a message was read, 1 = nothing queued. */
#define ND_IPC_OK 0
#define ND_IPC_EMPTY 1
/* Fixed request ids for the one-shot conversations this service originates, and
 * the base for the per-frame TX ids.  They share the 'NS' prefix (0x4E53) so an
 * unexpected reply is attributable to net-stack in a trace; being fixed rather
 * than counted is what lets a reply be matched without keeping state. */
#define NET_STACK_REGISTER_REQUEST_ID 0x4E530001u
#define NET_STACK_RX_POLL_REQUEST_ID 0x4E530003u
#define NET_STACK_TX_REQUEST_BASE 0x4E535000u
/* Largest Ethernet frame moved between the driver and the stack, in bytes: a
 * 1500-byte MTU plus headers, rounded up to a power of two.  Also sizes the
 * per-frame xfer buffers. */
/* The packet-socket ABI fixes this; see NET_PACKET_FRAME_MAX. */
#define NET_STACK_FRAME_BYTES NET_PACKET_FRAME_MAX
/* Largest UDP payload accepted or delivered in one datagram ring record:
 * 1500 - 20 (IPv4 header) - 8 (UDP header). */
#define NET_STACK_UDP_DATAGRAM_BYTES 1472u
/* One TX-drain chunk pulled from a stream socket's TX ring per tcp_write. */
#define NET_STACK_TCP_CHUNK_BYTES 1024u
/* How long a closed stream socket may linger without progress
 * (docs/architecture/22, "Closing a stream socket"), in milliseconds since its
 * close or its last progress -- a drain that took bytes out of the ring, or
 * lwIP reporting bytes acknowledged: 30 s. That outlasts lwIP's first three
 * retransmissions of a segment at TCP's initial 3 s retransmission timeout
 * (LWIP_TCP_RTO_TIME), which doubles per retransmission (rto << tcp_backoff
 * in tcp_slowtmr: sent 3, 9 and 21 s after the segment). A peer that has
 * acknowledged nothing for that long is not draining the ring, and one that
 * holds its window shut cannot pin a socket slot and the client's ring for
 * longer. A peer that keeps acknowledging keeps the linger going, as it would
 * keep an open connection going. */
#define NET_STACK_LINGER_MS 30000u
/* lwIP's poll interval for a lingering pcb, in TCP coarse-timer periods
 * (TCP_SLOW_INTERVAL, 500 ms): how often the linger retries a drain or a close
 * no lwIP event resumes, and checks its deadline. */
#define NET_STACK_LINGER_POLL_PERIODS 1u
#define NET_STACK_HRNG_LOOKUP_REQUEST_ID 0x4E530004u
#define NET_STACK_HRNG_REQUEST_ID 0x4E530005u
/* Scheduler ticks between empty-RX polls of the network driver (~12 ms at
 * 250 Hz).  A frame notification from the driver preempts the interval; this
 * only bounds how long an unnoticed frame can sit. */
#define NET_STACK_RX_POLL_INTERVAL_TICKS 3u
/* Upper bound on the idle select-wait so the empty-RX poll and other periodic
 * work still run when no watched endpoint fires (~12 ms, matching the RX poll
 * cadence at 250 Hz). Incoming frames and IPC replies wake the wait earlier. */
#define NET_STACK_IDLE_WAIT_MS 12u
#define NET_STACK_IFCFG_PATH "/boot/system/net/interfaces"
/* Read buffer for the interfaces file; a larger file is truncated to this. */
#define NET_STACK_IFCFG_CAP 1024u
#define NET_STACK_IFCFG_RETRY_TICKS 25u    /* ~100 ms at 250 Hz between attempts */
#define NET_STACK_IFCFG_MAX_ATTEMPTS 50u   /* bounded post-up retry, then give up */
#define NET_STACK_DHCP_TIMEOUT_TICKS 3750u /* ~15 s at 250 Hz */

/* TLS CA trust store. Loaded once, asynchronously, mirroring the
 * interfaces loader. The bundle is PEM (concatenated certificates); mbedTLS
 * requires PEM input to be NUL terminated and the length to include that NUL, so
 * the loader appends a NUL and passes ca_len = bytes + 1. The full Mozilla bundle
 * is ~250 KiB; the hermetic test uses a tiny self-signed CA. */
#define NET_STACK_CA_PATH "/boot/system/net/certificates/ca-certs.pem"
#define NET_STACK_CA_CAP (512u * 1024u) /* xfer buffer for the read (<= ~2 MiB) */
#define NET_STACK_CA_RETRY_TICKS 25u    /* ~100 ms at 250 Hz between attempts */
#define NET_STACK_CA_MAX_ATTEMPTS 50u   /* bounded retry, then give up (TLS off) */

/* The fs channel: net-stack's file reads (the interfaces file, the CA bundle)
 * are READ_PATH requests on a completion channel of its own to fs-manager
 * (docs/architecture/33-completion-ports.md, "First User: fs-manager"),
 * through the native loop-less client core: the client's doorbell is in the
 * idle select set, its hangups come to g_control_endpoint and reach the core
 * through a hangup hook of g_control_loop, the main loop polls it every turn,
 * and its next deadline (the open's) bounds the idle wait. The channel is
 * opened when a loader first needs it and again after it closed (fs-manager
 * ended), once nothing of the old one is outstanding. Its result buffer holds
 * the interfaces file's slice; the CA bundle is read straight into the
 * loader's own buffer, attached to the channel. */
#define NET_STACK_FS_OPEN_TIMEOUT_MS 5000
#define NET_STACK_FS_CHAN_RESULT_BYTES 4096u
#define NET_STACK_FS_CHAN_CQ_ENTRIES 4u
static wasmos_sys_chan_client_t g_fs_client;
static uint8_t g_fs_client_ready = 0u;
static wasmos_sys_native_hangup_hook_t g_fs_hangup_hook;
static wasmos_sys_chan_t g_fs_chan;
static uint8_t g_fs_chan_opening = 0u;
/* The loaders (NET_STACK_LOADER_*) waiting for the open in flight: the one
 * that started it and each that was due while it ran. A refused open costs
 * each of them, and no other, an attempt. */
#define NET_STACK_LOADER_IFCFG 1u
#define NET_STACK_LOADER_CA 2u
static uint8_t g_fs_open_waiters = 0u;

/* Interface config (/boot/system/net/interfaces), read when the interface
 * comes up. Strict: absence/failure or DHCP-no-lease leaves it unconfigured. */
static int32_t g_fs_endpoint = 0;
static uint8_t g_fs_lookup_pending = 0u;
static uint8_t g_fs_lookup_stage = 0u; /* 0 = try "fs.vfs", 1 = try legacy "fs" */
static uint8_t g_ifcfg_kicked = 0u;    /* link-up requested a load */
static uint8_t g_ifcfg_loaded = 0u;    /* config applied or given up */
static uint8_t g_ifcfg_read_pending = 0u;
static uint32_t g_ifcfg_attempts = 0u;
static uint32_t g_ifcfg_next_tick = 0u;

/* TLS CA trust store loader state, symmetric to the ifcfg loader
 * above. It shares g_fs_endpoint discovery with the ifcfg loader. On success
 * g_ca_bytes/g_ca_len hold the NUL-terminated PEM bundle for the process life. */
static uint8_t g_ca_kicked = 0u; /* startup requested a load */
static uint8_t g_ca_loaded = 0u; /* bundle available or given up */
static uint8_t g_ca_read_pending = 0u;
static uint32_t g_ca_buffer_id = 0u;
static uint8_t* g_ca_buffer = NULL;
static uint32_t g_ca_attempts = 0u;
static uint32_t g_ca_next_tick = 0u;
static uint8_t* g_ca_bytes = NULL; /* NUL-terminated PEM, malloc'd for life */
static uint32_t g_ca_len = 0u;     /* bytes + 1 (includes trailing NUL) */
static uint8_t g_ca_missing_logged = 0u;

static err_t net_stack_linkoutput(struct netif* netif, struct pbuf* p);
static err_t net_stack_tx_frame_raw(net_interface_slot_t* interface, const uint8_t* frame,
                                    uint32_t len);
static void net_stack_start_rx_poll(net_interface_slot_t* interface, uint8_t immediate);
static void net_stack_begin_registration(void);
static void net_stack_try_bind_interfaces(void);
static void net_stack_try_bind_interface(net_interface_slot_t* slot);
static void net_stack_try_discover_interfaces(void);
static void net_stack_unbind_interface(uint32_t endpoint);
static void net_stack_reap_interfaces(void);
static void net_stack_try_seed_random(void);
static void net_stack_udp_recv(void* arg, struct udp_pcb* pcb, struct pbuf* p,
                               const ip_addr_t* addr, u16_t port);
static void net_stack_kick_ifcfg_load(void);
static void net_stack_try_load_ifcfg(void);
static void net_stack_try_load_ca(void);
static void net_stack_apply_ifcfg(net_interface_slot_t* interface, const net_ifcfg_t* cfg);
static void net_stack_netif_status_cb(struct netif* netif);
static void net_stack_dispatch(const nd_ipc_message_t* request);
static err_t net_stack_tcp_recv(void* arg, struct altcp_pcb* pcb, struct pbuf* p, err_t err);
static err_t net_stack_tcp_sent(void* arg, struct altcp_pcb* pcb, u16_t len);
static void net_stack_tcp_err(void* arg, err_t err);
static err_t net_stack_tcp_linger_poll(void* arg, struct altcp_pcb* pcb);
static void net_stack_netdrv_event(void* user, const nd_ipc_message_t* request);

wasmos_driver_api_t* net_stack_api(void) {
    return g_api;
}

static net_interface_slot_t* net_stack_interface_slot(uint32_t endpoint, uint32_t instance,
                                                      uint8_t create) {
    for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
        if (g_interfaces[i].in_use && !g_interfaces[i].link_get_retire &&
            !g_interfaces[i].detached && g_interfaces[i].endpoint == endpoint)
            return &g_interfaces[i];
    }
    if (!create)
        return NULL;
    for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
        if (g_interfaces[i].in_use && g_interfaces[i].detached &&
            g_interfaces[i].instance == instance) {
            g_interfaces[i].detached = 0u;
            g_interfaces[i].endpoint = endpoint;
            g_interfaces[i].state = NET_IFC_DISCOVERED;
            return &g_interfaces[i];
        }
    }
    for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
        if (!g_interfaces[i].in_use) {
            __builtin_memset(&g_interfaces[i], 0, sizeof(g_interfaces[i]));
            g_interfaces[i].in_use = 1u;
            g_interfaces[i].endpoint = endpoint;
            g_interfaces[i].instance = instance;
            g_interfaces[i].state = NET_IFC_DISCOVERED;
            return &g_interfaces[i];
        }
    }
    return NULL; /* fixed eight-slot policy: ignore excess providers */
}

/* Minimal string length for the raw diag path below. */
static int ns_strlen(const char* s) {
    int n = 0;
    while (s != NULL && s[n] != '\0') {
        n++;
    }
    return n;
}

/* lwIP LWIP_PLATFORM_DIAG hook (see arch/cc.h). Emits the raw format string over
 * the native console hook; varargs are NOT expanded, because no minimal printf
 * is linked in. No currently reachable code path emits formatted lwIP
 * diagnostics.
 * TODO(net_stack): route through a real minimal vprintf once the netif step
 * needs formatted diagnostics. */
void net_stack_lwip_diag(const char* fmt, ...) {
    (void)0;
    if (g_api != NULL && g_api->console_write != NULL && fmt != NULL) {
        g_api->console_write(fmt, ns_strlen(fmt));
    }
    /* Consume varargs to keep the signature honest even though unused. */
    va_list ap;
    va_start(ap, fmt);
    va_end(ap);
}

static void net_stack_send_reply(const nd_ipc_message_t* request, uint32_t type, int32_t status,
                                 uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    nd_ipc_message_t reply;
    uint32_t context_id;
    if (g_api == NULL || request == NULL || request->source == 0u ||
        request->source == 0xFFFFFFFFu || g_api->ipc_send == NULL ||
        g_api->sched_current_pid == NULL) {
        return;
    }
    reply.type = type;
    reply.source = g_endpoint;
    reply.destination = request->source;
    reply.request_id = request->request_id;
    reply.arg0 = (uint32_t)status;
    reply.arg1 = arg1;
    reply.arg2 = arg2;
    reply.arg3 = arg3;
    context_id = g_api->sched_current_pid();
    (void)g_api->ipc_send(context_id, request->source, &reply);
}

static void net_stack_reply_error(const nd_ipc_message_t* request, int32_t status) {
    net_stack_send_reply(request, NET_IPC_ERROR, status, 0u, 0u, 0u);
}

/* Pushes doorbell `type` (NET_IPC_RX_NOTIFY or NET_IPC_TX_SPACE_NOTIFY) for
 * `socket` to its client. A doorbell the client's queue refuses is dropped:
 * the ring indices, not the doorbells, carry the state. */
static void net_stack_notify(net_socket_t* socket, uint32_t type) {
    nd_ipc_message_t notice;
    if (socket == NULL || socket->owner_endpoint == 0u || g_api == NULL ||
        g_api->ipc_send == NULL || g_api->sched_current_pid == NULL) {
        return;
    }
    notice.type = type;
    notice.source = g_endpoint;
    notice.destination = socket->owner_endpoint;
    notice.request_id = 0u;
    notice.arg0 = (uint32_t)(socket - g_socket_pool.sockets);
    notice.arg1 = 0u;
    notice.arg2 = 0u;
    notice.arg3 = 0u;
    (void)g_api->ipc_send(g_api->sched_current_pid(), socket->owner_endpoint, &notice);
}

static void net_stack_notify_rx(net_socket_t* socket) {
    net_stack_notify(socket, NET_IPC_RX_NOTIFY);
}

static void net_stack_udp_recv(void* arg, struct udp_pcb* pcb, struct pbuf* p,
                               const ip_addr_t* addr, u16_t port) {
    net_socket_t* socket = (net_socket_t*)arg;
    uint8_t datagram[sizeof(net_udp_datagram_record_v1_t) + NET_STACK_UDP_DATAGRAM_BYTES];
    net_udp_datagram_record_v1_t* record = (net_udp_datagram_record_v1_t*)datagram;
    u16_t copied;
    u16_t len;
    (void)pcb;
    if (socket == NULL || p == NULL || p->tot_len > NET_STACK_UDP_DATAGRAM_BYTES) {
        if (socket != NULL) {
            wasmos_ringbuf_set_flags(&socket->rx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
        }
        if (p != NULL) {
            pbuf_free(p);
        }
        return;
    }
    len = p->tot_len;
    record->version = NET_UDP_DATAGRAM_RECORD_VERSION;
    record->flags = 0u;
    record->addr_v4 = addr != NULL ? ip4_addr_get_u32(ip_2_ip4(addr)) : 0u;
    record->port = port;
    record->payload_bytes = len;
    copied = pbuf_copy_partial(p, datagram + sizeof(*record), len, 0u);
    pbuf_free(p);
    if (copied != len ||
        wasmos_ringbuf_write_record(&socket->rx_ring, datagram, copied + sizeof(*record)) < 0) {
        wasmos_ringbuf_set_flags(&socket->rx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
        return;
    }
    net_stack_notify_rx(socket);
}

/* Transmit whole frames a packet socket wrote into its TX ring.
 *
 * The frame goes to the driver exactly as the client wrote it -- the client owns
 * the ethernet header, which is the point of the socket -- so this bypasses lwIP
 * entirely rather than going through netif output. It uses the first interface
 * that is up; a packet socket carries no interface selector yet.
 *
 * A record larger than a frame is dropped rather than truncated, so a bad client
 * write cannot wedge the ring or put a malformed frame on the wire. */
static void net_stack_drain_packet_tx(net_socket_t* socket) {
    uint8_t frame[NET_STACK_FRAME_BYTES];
    net_interface_slot_t* interface = NULL;
    int32_t got;

    if (socket == NULL || socket->family != NET_SOCKET_AF_PACKET ||
        socket->type != NET_SOCKET_RAW) {
        return;
    }
    for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
        if (g_interfaces[i].in_use && g_interfaces[i].endpoint != 0u) {
            interface = &g_interfaces[i];
            break;
        }
    }
    if (interface == NULL) {
        return;
    }
    for (;;) {
        /* Stops at an empty or corrupt ring; drops over-frame records itself. */
        got = net_socket_tx_next_record(socket, frame, sizeof(frame));
        if (got < 0) {
            return;
        }
        if (got < 14) {
            /* Shorter than an ethernet header: not a frame. */
            wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
            continue;
        }
        /* TODO(#1125): a frame that finds no free driver TX slot is dropped
         * unflagged instead of waiting in the ring for one. */
        (void)net_stack_tx_frame_raw(interface, frame, (uint32_t)got);
    }
}

/* Send every whole datagram record a UDP socket wrote into its TX ring.
 * TODO(#1125): a record that finds no free driver TX slot is dropped (and
 * flagged) instead of waiting in the ring for one, and so is every record
 * after it in the same pass. */
static void net_stack_drain_udp_tx(net_socket_t* socket) {
    uint8_t datagram[sizeof(net_udp_datagram_record_v1_t) + NET_STACK_UDP_DATAGRAM_BYTES];
    int32_t got;
    ip_addr_t address;
    if (socket == NULL || socket->type != NET_SOCKET_DGRAM || socket->pcb == NULL ||
        (socket->state != NET_SOCKET_BOUND && socket->state != NET_SOCKET_CONNECTED)) {
        return;
    }
    for (;;) {
        /* Stops at an empty or corrupt ring; drops over-MTU records itself, so
         * one bad client write cannot wedge the socket's ring forever. */
        got = net_socket_tx_next_record(socket, datagram, sizeof(datagram));
        if (got < 0) {
            return;
        }
        net_udp_datagram_record_v1_t* record = (net_udp_datagram_record_v1_t*)datagram;
        uint32_t payload_bytes;
        uint32_t dest_addr;
        uint16_t dest_port;
        if ((uint32_t)got < sizeof(*record) || record->version != NET_UDP_DATAGRAM_RECORD_VERSION ||
            record->payload_bytes != (uint16_t)((uint32_t)got - sizeof(*record))) {
            wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
            continue;
        }
        payload_bytes = record->payload_bytes;
        dest_addr = (record->flags & NET_UDP_DATAGRAM_FLAG_DESTINATION) ? record->addr_v4
                                                                        : socket->remote_addr_v4;
        dest_port = (record->flags & NET_UDP_DATAGRAM_FLAG_DESTINATION) ? record->port
                                                                        : socket->remote_port;
        if (dest_addr == 0u || dest_port == 0u) {
            wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
            continue;
        }
        struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)payload_bytes, PBUF_RAM);
        if (p == NULL || pbuf_take(p, datagram + sizeof(*record), (u16_t)payload_bytes) != ERR_OK) {
            if (p != NULL) {
                pbuf_free(p);
            }
            wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
            return;
        }
        ip_addr_set_ip4_u32(&address, dest_addr);
        if (udp_sendto((struct udp_pcb*)socket->pcb, p, &address, dest_port) != ERR_OK) {
            wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
        }
        pbuf_free(p);
    }
}

/* Answer a request whose reply was deferred (a TCP connect or an accept
 * completing in a callback). The client's reply endpoint is its
 * owner_endpoint; the original request id was stashed when the request
 * arrived. arg1 is 0, or the TX doorbell for an accept. */
static void net_stack_reply_deferred(net_socket_t* socket, uint32_t type, int32_t status,
                                     uint32_t arg1) {
    nd_ipc_message_t reply;
    if (g_api == NULL || socket == NULL || socket->owner_endpoint == 0u ||
        g_api->ipc_send == NULL || g_api->sched_current_pid == NULL) {
        return;
    }
    reply.type = type;
    reply.source = g_endpoint;
    reply.destination = socket->owner_endpoint;
    reply.request_id = socket->connect_request_id;
    reply.arg0 = (uint32_t)status;
    reply.arg1 = arg1;
    reply.arg2 = 0u;
    reply.arg3 = 0u;
    (void)g_api->ipc_send(g_api->sched_current_pid(), socket->owner_endpoint, &reply);
}

/* Move queued TX bytes from a stream socket's ring into the TCP send buffer.
 * tcp_sndbuf() bounds each pass; a short send-buffer resumes from tcp_sent.
 * Bytes are peeked and only consumed once tcp_write accepts them, so nothing
 * is lost when the stack is momentarily full. */
static void net_stack_drain_tcp_tx(net_socket_t* socket) {
    uint8_t chunk[NET_STACK_TCP_CHUNK_BYTES];
    struct altcp_pcb* pcb;
    int wrote_any = 0;
    if (socket == NULL || socket->type != NET_SOCKET_STREAM || socket->pcb == NULL ||
        (socket->state != NET_SOCKET_CONNECTED && socket->state != NET_SOCKET_LINGER)) {
        return;
    }
    /* A reset ring is never drained again: lwIP refused a write, and the
     * bytes queued behind it are the client's to drop (doc 22, "Doorbells and
     * wakeups"). */
    if ((wasmos_ringbuf_flags(&socket->tx_ring) & WASMOS_RINGBUF_FLAG_RESET) != 0u) {
        return;
    }
    pcb = (struct altcp_pcb*)socket->pcb;
    for (;;) {
        uint32_t sndbuf = altcp_sndbuf(pcb);
        uint32_t used = wasmos_ringbuf_used(&socket->tx_ring);
        uint32_t want = sizeof(chunk);
        uint32_t got;
        err_t err;
        /* A lingering socket's stream ends at the write index of its close
         * (net_socket_linger); bytes written after it are not taken. */
        if (socket->state == NET_SOCKET_LINGER &&
            used > socket->linger_tx_end - socket->tx_ring.my_read) {
            used = socket->linger_tx_end - socket->tx_ring.my_read;
        }
        if (sndbuf == 0u || used == 0u) {
            break;
        }
        if (want > sndbuf) {
            want = sndbuf;
        }
        if (want > used) {
            want = used;
        }
        got = wasmos_ringbuf_peek(&socket->tx_ring, chunk, want);
        if (got == 0u) {
            break;
        }
        err = altcp_write(pcb, chunk, (u16_t)got, TCP_WRITE_FLAG_COPY);
        if (err == ERR_MEM) {
            /* No room in the send queue right now; retry from the sent callback. */
            break;
        }
        if (err != ERR_OK) {
            /* The client may be parked waiting for room or for bytes; the
             * reset ends either wait (doc 22, "Doorbells and wakeups"). */
            wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_RESET);
            net_stack_notify_rx(socket);
            break;
        }
        (void)wasmos_ringbuf_skip(&socket->tx_ring, got);
        wrote_any = 1;
    }
    if (wrote_any) {
        if (socket->state == NET_SOCKET_LINGER) {
            socket->linger_progress_ms = (uint32_t)sys_now();
        }
        (void)altcp_output(pcb);
        /* After the skips: a client that found the ring full armed a wait for
         * room before it read the ring again, so either it saw this drain's
         * room or the wait is seen here (wasmos/ringbuf.h, "waiting for
         * room"; doc 22, "Doorbells and wakeups"). */
        if (wasmos_ringbuf_space_waiter(&socket->tx_ring)) {
            net_stack_notify(socket, NET_IPC_TX_SPACE_NOTIFY);
        }
    }
}

/* --- Closing a stream socket: the linger (docs/architecture/22) ------------
 *
 * NET_IPC_CLOSE of a connected stream socket hands it to net-stack
 * (NET_SOCKET_LINGER) rather than freeing it: lwIP takes at most its free send
 * buffer per drain, and the TX ring may hold more. The linger keeps the pcb,
 * its callbacks and both ring borrows, and drains the ring again on every
 * lwIP sent callback (send buffer freed) and every lwIP poll
 * (NET_STACK_LINGER_POLL_PERIODS), up to the stream's end: the ring's write
 * index at the close. Once net-stack has taken the stream to its end -- the
 * ring may have been revoked since, which loses nothing -- and, for TLS, its
 * last record has left mbedTLS, it closes the pcb (altcp_close), which queues
 * the FIN behind the last byte. The linger aborts the connection -- the peer
 * sees a reset, never a FIN after a truncated stream -- when bytes of the
 * stream can no longer be taken (net_socket_tx_drain_state: the client exited
 * and the ring reads zeros, or it is corrupt or reset), when inbound data
 * arrives (the client can no longer read it; RFC 1122 4.2.2.13), and after
 * NET_STACK_LINGER_MS without progress. The pcb's priority is lowered to
 * TCP_PRIO_MIN, so lwIP's pcb allocator may kill a lingering pcb for a new
 * connection (tcp_kill_prio); that reaches the err callback. The linger ends,
 * and the slot and the borrows are released, when the pcb is closed or
 * aborted, or lwIP reports it dead. */

/* Release a lingering socket whose pcb is gone or handed to lwIP: unmap both
 * borrows and free the slot. */
static void net_stack_linger_end(net_socket_t* socket) {
    uint32_t tx_borrow_id = socket->tx_borrow_id;
    uint32_t rx_borrow_id = socket->rx_borrow_id;
    if (net_socket_linger_end(&g_socket_pool, (uint32_t)(socket - g_socket_pool.sockets)) !=
        WASMOS_ERR_NONE) {
        return;
    }
    (void)g_api->xfer_buffer_unmap_borrowed(tx_borrow_id);
    (void)g_api->xfer_buffer_unmap_borrowed(rx_borrow_id);
}

/* Install (or, with `on` 0, remove) a lingering pcb's callbacks. Removed
 * before the pcb is closed or aborted, so nothing lwIP does with it later
 * reaches the slot. */
static void net_stack_linger_callbacks(net_socket_t* socket, int on) {
    struct altcp_pcb* pcb = (struct altcp_pcb*)socket->pcb;
    altcp_arg(pcb, on ? socket : NULL);
    altcp_recv(pcb, on ? net_stack_tcp_recv : NULL);
    altcp_sent(pcb, on ? net_stack_tcp_sent : NULL);
    altcp_err(pcb, on ? net_stack_tcp_err : NULL);
    altcp_poll(pcb, on ? net_stack_tcp_linger_poll : NULL, NET_STACK_LINGER_POLL_PERIODS);
}

/* Abort a lingering connection (the peer gets a reset) and end the linger.
 * Returns ERR_ABRT, what an lwIP callback that aborted its pcb returns. */
static err_t net_stack_linger_abort(net_socket_t* socket) {
    struct altcp_pcb* pcb = (struct altcp_pcb*)socket->pcb;
    net_stack_linger_callbacks(socket, 0);
    altcp_abort(pcb);
    socket->pcb = NULL;
    net_stack_linger_end(socket);
    return ERR_ABRT;
}

/* One step of a linger: drain the TX ring into the pcb; once it is drained,
 * close the pcb and end the linger. Returns ERR_ABRT when the step aborted the
 * connection (an lwIP callback returns it), ERR_OK otherwise -- the linger
 * goes on, or the close is lwIP's now. */
static err_t net_stack_linger_step(net_socket_t* socket) {
    net_stack_drain_tcp_tx(socket);
    switch (net_socket_tx_drain_state(socket)) {
    case NET_SOCKET_TX_PENDING:
        return ERR_OK;
    case NET_SOCKET_TX_LOST:
        return net_stack_linger_abort(socket);
    case NET_SOCKET_TX_DRAINED:
        break;
    }
    struct altcp_pcb* pcb = (struct altcp_pcb*)socket->pcb;
    if (socket->tls) {
        /* altcp_tls takes a write once mbedTLS has the record, even when the
         * TCP send queue refused the record's bytes (its bio_send returns 0,
         * which mbedtls_ssl_flush_output counts as done): the record waits
         * in the context's out_left. altcp_tls_close would free it unsent,
         * so the close waits until altcp_tls's own sent and poll callbacks
         * have flushed it. */
        mbedtls_ssl_context* ssl = (mbedtls_ssl_context*)altcp_tls_context(pcb);
        if (ssl != NULL && ssl->MBEDTLS_PRIVATE(out_left) != 0u) {
            return ERR_OK;
        }
    }
    net_stack_linger_callbacks(socket, 0);
    if (altcp_close(pcb) != ERR_OK) {
        /* tcp_close never refuses a connected pcb: a FIN it cannot queue is
         * retried from lwIP's own timer (TF_CLOSEPEND) and the call returns
         * ERR_OK. A refusal from another altcp layer leaves the pcb ours, so
         * the next poll tries again rather than aborting. */
        net_stack_linger_callbacks(socket, 1);
        return ERR_OK;
    }
    socket->pcb = NULL;
    net_stack_linger_end(socket);
    return ERR_OK;
}

/* lwIP's poll of a lingering pcb: abort at the deadline, otherwise step. */
static err_t net_stack_tcp_linger_poll(void* arg, struct altcp_pcb* pcb) {
    net_socket_t* socket = (net_socket_t*)arg;
    (void)pcb;
    if (socket == NULL || socket->state != NET_SOCKET_LINGER) {
        return ERR_OK;
    }
    if ((uint32_t)(sys_now() - socket->linger_progress_ms) >= NET_STACK_LINGER_MS) {
        return net_stack_linger_abort(socket);
    }
    return net_stack_linger_step(socket);
}

/* An lwIP receive event on a lingering pcb. The peer's FIN (p NULL) is taken:
 * the linger still sends what the ring holds. Data is aborted on: the client
 * that would read it has closed (RFC 1122 4.2.2.13). */
static err_t net_stack_linger_recv(net_socket_t* socket, struct pbuf* p) {
    if (p == NULL) {
        return ERR_OK;
    }
    /* lwIP leaves a pbuf answered with ERR_ABRT to the callback. */
    pbuf_free(p);
    return net_stack_linger_abort(socket);
}

/* NET_IPC_CLOSE of `socket` by `owner`, with `client_tx_end` the TX ring's
 * write index the client sent: start its linger when it is a connected
 * stream socket with a pcb whose inbound data has all been taken, and run its
 * first step. Returns 1 when the socket lingers or the step already closed it
 * -- either way the close is answered -- and 0 when the caller closes it at
 * once. A socket lwIP holds a refused segment for is closed at once: lwIP then
 * resets the connection (tcp_close_shutdown; RFC 1122 4.2.2.13). */
static int net_stack_linger_begin(net_socket_t* socket, uint32_t owner, uint32_t client_tx_end) {
    if (socket->type != NET_SOCKET_STREAM || socket->state != NET_SOCKET_CONNECTED ||
        socket->pcb == NULL || socket->rx_refused) {
        return 0;
    }
    if (net_socket_linger(&g_socket_pool,
                          owner,
                          (uint32_t)(socket - g_socket_pool.sockets),
                          (uint32_t)sys_now(),
                          client_tx_end) != WASMOS_ERR_NONE) {
        return 0;
    }
    net_stack_linger_callbacks(socket, 1);
    altcp_setprio((struct altcp_pcb*)socket->pcb, TCP_PRIO_MIN);
    (void)net_stack_linger_step(socket);
    return 1;
}

/* SYN handshake completed: the socket is now writable. Answer the deferred
 * connect and flush anything the client queued while connecting. */
static err_t net_stack_tcp_connected(void* arg, struct altcp_pcb* pcb, err_t err) {
    net_socket_t* socket = (net_socket_t*)arg;
    (void)pcb;
    if (socket == NULL) {
        return ERR_OK;
    }
    if (err != ERR_OK) {
        /* tcp_err follows on a failed connect; let it own the reply/teardown. */
        return err;
    }
    socket->state = NET_SOCKET_CONNECTED;
    if (socket->connect_pending) {
        socket->connect_pending = 0u;
        net_stack_reply_deferred(socket, NET_IPC_RESP, WASMOS_ERR_NONE, 0u);
    }
    net_stack_drain_tcp_tx(socket);
    return ERR_OK;
}

/* Inbound stream bytes (or a FIN when p == NULL). Copy the whole segment into
 * the client RX ring and acknowledge it; if the ring cannot hold it, refuse
 * with ERR_MEM so lwIP retains the data and redelivers (TCP flow control).
 * The room is net_socket_rx_room's, measured from net-stack's own write
 * position. A ring the client corrupted, or one whose room shrank under the
 * write (only the client's read index can move it), can never deliver the
 * segment: the connection is aborted, which reaches the client as a reset
 * (net_stack_tcp_err), rather than lwIP acknowledging bytes the client never
 * gets. */
static err_t net_stack_tcp_recv(void* arg, struct altcp_pcb* pcb, struct pbuf* p, err_t err) {
    net_socket_t* socket = (net_socket_t*)arg;
    struct pbuf* q;
    if (socket == NULL) {
        if (p != NULL) {
            pbuf_free(p);
        }
        return ERR_OK;
    }
    if (err != ERR_OK) {
        if (p != NULL) {
            pbuf_free(p);
        }
        return err;
    }
    if (socket->state == NET_SOCKET_LINGER) {
        return net_stack_linger_recv(socket, p);
    }
    if (p == NULL) {
        /* Peer half-closed: surface EOF to the client and notify it. */
        wasmos_ringbuf_set_flags(&socket->rx_ring, WASMOS_RINGBUF_FLAG_PEER_CLOSED);
        net_stack_notify_rx(socket);
        return ERR_OK;
    }
    int32_t room = net_socket_rx_room(socket, p->tot_len);
    if (room == WASMOS_ERR_NET_QUEUE_FULL) {
        /* Backpressure: keep the data in lwIP and let it retry. */
        socket->rx_refused = 1u;
        return ERR_MEM;
    }
    uint32_t wrote = 0u;
    if (room == WASMOS_ERR_NONE) {
        for (q = p; q != NULL; q = q->next) {
            wrote += wasmos_ringbuf_write(&socket->rx_ring, q->payload, q->len);
        }
    }
    if (wrote != p->tot_len) {
        /* lwIP leaves a pbuf answered with ERR_ABRT to the callback, so it is
         * freed here; the abort runs net_stack_tcp_err. */
        pbuf_free(p);
        altcp_abort(pcb);
        return ERR_ABRT;
    }
    altcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    socket->rx_refused = 0u;
    net_stack_notify_rx(socket);
    return ERR_OK;
}

/* Peer acknowledged sent bytes: send-buffer space freed, resume draining TX. */
static err_t net_stack_tcp_sent(void* arg, struct altcp_pcb* pcb, u16_t len) {
    net_socket_t* socket = (net_socket_t*)arg;
    (void)pcb;
    if (socket != NULL && socket->state == NET_SOCKET_LINGER) {
        if (len > 0u) {
            socket->linger_progress_ms = (uint32_t)sys_now();
        }
        return net_stack_linger_step(socket);
    }
    net_stack_drain_tcp_tx(socket);
    return ERR_OK;
}

/* Fatal error: lwIP has already freed the pcb. Drops the socket's reference,
 * marks the rings reset, answers any deferred connect, and wakes the client.
 * A lingering socket has no client left to tell: its linger ends here. */
static void net_stack_tcp_err(void* arg, err_t err) {
    net_socket_t* socket = (net_socket_t*)arg;
    (void)err;
    if (socket == NULL) {
        return;
    }
    socket->pcb = NULL;
    if (socket->state == NET_SOCKET_LINGER) {
        net_stack_linger_end(socket);
        return;
    }
    wasmos_ringbuf_set_flags(&socket->tx_ring, WASMOS_RINGBUF_FLAG_RESET);
    wasmos_ringbuf_set_flags(&socket->rx_ring,
                             WASMOS_RINGBUF_FLAG_RESET | WASMOS_RINGBUF_FLAG_PEER_CLOSED);
    if (socket->connect_pending) {
        socket->connect_pending = 0u;
        net_stack_reply_deferred(socket, NET_IPC_ERROR, WASMOS_ERR_NET_IO_ERROR, 0u);
    }
    socket->state = NET_SOCKET_CLOSING;
    net_stack_notify_rx(socket);
}

/* Find the earliest accept slot posted for a given listener (a socket that has
 * client rings but no connection yet). Returns NULL when none is waiting. */
static net_socket_t* net_stack_find_accept_slot(uint32_t listener_id) {
    for (uint32_t id = 0; id < NET_SOCKET_MAX; ++id) {
        net_socket_t* socket = &g_socket_pool.sockets[id];
        if (socket->state == NET_SOCKET_ACCEPTING && socket->connect_pending &&
            socket->accept_listener_id == listener_id) {
            return socket;
        }
    }
    return NULL;
}

static net_interface_slot_t* net_stack_interface_from_netif(struct netif* netif) {
    if (netif == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
        if (g_interfaces[i].in_use && &g_interfaces[i].netif == netif) {
            return &g_interfaces[i];
        }
    }
    return NULL;
}

static net_interface_slot_t* net_stack_interface_from_endpoint(uint32_t endpoint) {
    return net_stack_interface_slot(endpoint, 0u, 0u);
}

static net_interface_slot_t* net_stack_interface_from_index(uint32_t index) {
    if (index >= NET_STACK_MAX_INTERFACES || !g_interfaces[index].in_use) {
        return NULL;
    }
    return &g_interfaces[index];
}

/* An inbound connection completed its handshake on a listening socket. Pair it
 * with a posted accept slot (its client-owned rings) and answer the deferred
 * NET_IPC_ACCEPT with the new socket id. With no slot posted, reject the
 * connection (ERR_MEM) so lwIP aborts it; the peer can retry once a slot is
 * available. */
static err_t net_stack_tcp_accept(void* arg, struct altcp_pcb* newpcb, err_t err) {
    net_socket_t* listener = (net_socket_t*)arg;
    net_socket_t* slot;
    uint32_t listener_id;
    if (listener == NULL || newpcb == NULL || err != ERR_OK) {
        return ERR_VAL;
    }
    listener_id = (uint32_t)(listener - g_socket_pool.sockets);
    slot = net_stack_find_accept_slot(listener_id);
    if (slot == NULL) {
        return ERR_MEM;
    }
    slot->pcb = newpcb;
    slot->state = NET_SOCKET_CONNECTED;
    slot->remote_port = altcp_get_port(newpcb, 0);
    slot->remote_addr_v4 = ip4_addr_get_u32(ip_2_ip4(altcp_get_ip(newpcb, 0)));
    slot->local_port = altcp_get_port(newpcb, 1);
    altcp_arg(newpcb, slot);
    altcp_recv(newpcb, net_stack_tcp_recv);
    altcp_sent(newpcb, net_stack_tcp_sent);
    altcp_err(newpcb, net_stack_tcp_err);
    /* altcp consumes the underlying listen backlog slot internally; with
     * TCP_LISTEN_BACKLOG off there is nothing further to acknowledge. */
    slot->connect_pending = 0u;
    net_stack_reply_deferred(
        slot, NET_IPC_RESP, (int32_t)(slot - g_socket_pool.sockets), g_tx_doorbell);
    /* A fast peer may already have data queued in the pcb. */
    net_stack_drain_tcp_tx(slot);
    return ERR_OK;
}

static err_t net_stack_netif_init(struct netif* netif) {
    netif->name[0] = 'e';
    netif->name[1] = 'n';
    netif->output = etharp_output;
    netif->linkoutput = net_stack_linkoutput;
    netif->mtu = 1500u;
    netif->hwaddr_len = ETH_HWADDR_LEN;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;
    return ERR_OK;
}

/* Hand one complete frame to the interface's driver, claiming a free TX slot to
 * stage it in. Returns ERR_MEM when every slot is still awaiting its completion,
 * which is the caller's signal to retry rather than drop.
 *
 * Shared by the lwIP link output and the packet-socket drain: both have a whole
 * ethernet frame and differ only in where the bytes came from. */
static err_t net_stack_tx_frame_raw(net_interface_slot_t* interface, const uint8_t* frame,
                                    uint32_t len) {
    nd_ipc_message_t request;
    uint32_t request_id;
    net_tx_slot_t* slot = NULL;

    if (interface == NULL || frame == NULL || len == 0u || len > NET_STACK_FRAME_BYTES ||
        interface->endpoint == 0u) {
        return ERR_BUF;
    }
    for (uint32_t i = 0u; i < NET_STACK_TX_QUEUE_DEPTH; ++i) {
        if (!interface->tx_slots[i].pending && interface->tx_slots[i].buffer != NULL) {
            slot = &interface->tx_slots[i];
            break;
        }
    }
    if (slot == NULL) {
        return ERR_MEM;
    }
    for (uint32_t i = 0u; i < len; ++i) {
        slot->buffer[i] = frame[i];
    }
    request_id = NET_STACK_TX_REQUEST_BASE + (uint32_t)(slot - interface->tx_slots);
    request.type = NETDRV_IPC_TX_FRAME;
    request.source = g_netdrv_reply_endpoint;
    request.destination = interface->endpoint;
    request.request_id = request_id;
    request.arg0 = len;
    request.arg1 = slot->buffer_id;
    request.arg2 = 0u;
    request.arg3 = 0u;
    if (g_api->ipc_send(g_api->sched_current_pid(), interface->endpoint, &request) != 0) {
        return ERR_IF;
    }
    slot->pending = 1u;
    return ERR_OK;
}

static err_t net_stack_linkoutput(struct netif* netif, struct pbuf* p) {
    net_interface_slot_t* interface = net_stack_interface_from_netif(netif);
    uint8_t frame[NET_STACK_FRAME_BYTES];
    uint16_t copied = 0u;
    struct pbuf* q;
    if (p == NULL || p->tot_len > NET_STACK_FRAME_BYTES || interface == NULL) {
        return ERR_BUF;
    }
    for (q = p; q != NULL; q = q->next) {
        uint8_t* src = (uint8_t*)q->payload;
        uint16_t i;
        for (i = 0u; i < q->len; ++i) {
            frame[copied + i] = src[i];
        }
        copied = (uint16_t)(copied + q->len);
    }
    return net_stack_tx_frame_raw(interface, frame, copied);
}

/* Copy one received frame into every open packet socket's RX ring and ring its
 * doorbell. A ring with no room drops for that socket alone and is flagged, so a
 * client that stopped reading loses frames without affecting anyone else. */
static void net_stack_deliver_packet_sockets(const uint8_t* frame, uint32_t len) {
    if (frame == NULL || len == 0u) {
        return;
    }
    for (uint32_t i = 0u; i < NET_SOCKET_MAX; ++i) {
        net_socket_t* socket = &g_socket_pool.sockets[i];
        if (socket->owner_endpoint == 0u || socket->family != NET_SOCKET_AF_PACKET ||
            socket->type != NET_SOCKET_RAW) {
            continue;
        }
        if (wasmos_ringbuf_write_record(&socket->rx_ring, frame, len) < 0) {
            wasmos_ringbuf_set_flags(&socket->rx_ring, WASMOS_RINGBUF_FLAG_OVERFLOW_DROPPED);
            continue;
        }
        net_stack_notify_rx(socket);
    }
}

static void net_stack_deliver_rx(net_interface_slot_t* interface, uint32_t len) {
    struct pbuf* p;
    if (interface == NULL || len == 0u || len > NET_STACK_FRAME_BYTES) {
        return;
    }
    p = pbuf_alloc(PBUF_RAW, (u16_t)len, PBUF_POOL);
    if (p == NULL) {
        return;
    }
    if (pbuf_take(p, interface->rx_buffer, (u16_t)len) != ERR_OK) {
        pbuf_free(p);
        return;
    }
    if (len >= 14u && interface->rx_buffer[12] == 0x08u && interface->rx_buffer[13] == 0x06u &&
        g_api->console_write != NULL) {
        static const char msg[] = "[net-stack] arp rx\n";
        g_api->console_write(msg, (int)(sizeof(msg) - 1));
    }
    /* Packet sockets see the frame before the stack consumes it, and they see a
     * COPY: ethernet_input takes ownership of the pbuf and a protocol that
     * handles the frame (ARP above all) frees it, so reading it afterwards would
     * be a use-after-free. Delivery is per socket, so one client that stops
     * reading cannot stall another or the stack itself. */
    net_stack_deliver_packet_sockets(interface->rx_buffer, len);
    (void)ethernet_input(p, &interface->netif);
}

static void net_stack_start_rx_poll(net_interface_slot_t* interface, uint8_t immediate) {
    nd_ipc_message_t request;
    uint32_t now;
    if (interface == NULL || interface->rx_pending || interface->endpoint == 0u ||
        interface->rx_buffer_id == 0u) {
        return;
    }
    now = g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u;
    if (!immediate && g_api->sched_ticks != NULL &&
        (int32_t)(now - interface->rx_poll_next_tick) < 0) {
        return;
    }
    request.type = NETDRV_IPC_RX_POLL;
    request.source = g_netdrv_reply_endpoint;
    request.destination = interface->endpoint;
    request.request_id = NET_STACK_RX_POLL_REQUEST_ID;
    request.arg0 = interface->rx_buffer_id;
    request.arg1 = 0u;
    request.arg2 = 0u;
    request.arg3 = 0u;
    if (g_api->ipc_send(g_api->sched_current_pid(), interface->endpoint, &request) == 0) {
        interface->rx_pending = 1u;
        interface->rx_poll_next_tick = now + NET_STACK_RX_POLL_INTERVAL_TICKS;
    }
}

static void net_stack_finish_bind(net_interface_slot_t* interface, uint8_t link_up) {
    if (interface == NULL) {
        return;
    }
    if (interface->netif_installed && g_api->console_write != NULL) {
        static const char msg[] = "[net-stack] eth0 rebound to a new driver instance\n";
        g_api->console_write(msg, (int)(sizeof(msg) - 1));
    }
    if (!interface->netif_installed) {
        ip4_addr_t zero;
        IP4_ADDR(&zero, 0, 0, 0, 0);
        /* Address is assigned later from /boot/system/net/interfaces (static)
         * or via DHCP; the netif is brought up unconfigured so DHCP has an
         * up, link-up interface to exchange DISCOVER/OFFER on. */
        if (netif_add(&interface->netif,
                      &zero,
                      &zero,
                      &zero,
                      NULL,
                      net_stack_netif_init,
                      ethernet_input) == NULL) {
            return;
        }
        for (uint32_t i = 0u; i < ETH_HWADDR_LEN; ++i) {
            interface->netif.hwaddr[i] = interface->rx_buffer[i];
        }
        if (g_active_ifc == interface)
            netif_set_default(&interface->netif);
        netif_set_status_callback(&interface->netif, net_stack_netif_status_cb);
        interface->netif_installed = 1u;
    }
    netif_set_up(&interface->netif);
    if (link_up)
        netif_set_link_up(&interface->netif);
    else
        netif_set_link_down(&interface->netif);
    interface->netif_ready = 1u;
    interface->state = NET_IFC_NETIF_UP;
    interface->link_up = link_up;
    /* Read the interface config only when the interface comes up; the "ready"
     * banner and gateway ARP are emitted from the status callback once an
     * address is actually assigned (static apply or DHCP bind). */
    if (link_up && g_active_ifc == interface)
        net_stack_kick_ifcfg_load();
}

/* Format a network-order IPv4 word as "a.b.c.d" into dst; returns the length. */
static int net_stack_fmt_ipv4(uint32_t addr_no, char* dst, int cap) {
    int len = 0;
    for (int i = 0; i < 4; ++i) {
        uint32_t octet = (addr_no >> (i * 8)) & 0xFFu;
        if (i != 0 && len < cap)
            dst[len++] = '.';
        if (octet >= 100u && len < cap)
            dst[len++] = (char)('0' + (octet / 100u));
        if (octet >= 10u && len < cap)
            dst[len++] = (char)('0' + ((octet / 10u) % 10u));
        if (len < cap)
            dst[len++] = (char)('0' + (octet % 10u));
    }
    return len;
}

/* Count set bits in a (contiguous) netmask to derive the prefix length. */
static int net_stack_mask_prefix(uint32_t mask_no) {
    int count = 0;
    for (int i = 0; i < 32; ++i) {
        if ((mask_no >> i) & 1u)
            count++;
    }
    return count;
}

/* Install explicit DNS servers into lwIP's resolver. Called at address-assign
 * time so it runs after the DHCP client set its own (option 6), giving ifcfg /
 * `ip dns` precedence over the leased resolver. */
static void net_stack_apply_dns_servers(const uint8_t (*dns)[4], uint8_t count) {
    for (uint8_t i = 0u; i < count && i < NET_IFCFG_MAX_DNS; ++i) {
        ip_addr_t server;
        IP_ADDR4(&server, dns[i][0], dns[i][1], dns[i][2], dns[i][3]);
        dns_setserver(i, &server);
    }
}

/* lwIP netif status callback: fires whenever the netif state changes. The body
 * runs only once per interface, on the first transition to a non-zero address
 * (static apply or DHCP bind): it installs the ifcfg resolvers over any the DHCP
 * client leased, emits the ready banner, and primes ARP for the gateway. */
static void net_stack_netif_status_cb(struct netif* netif) {
    net_interface_slot_t* interface = net_stack_interface_from_netif(netif);
    uint32_t addr_no;
    if (netif == NULL || interface == NULL) {
        return;
    }
    addr_no = ip4_addr_get_u32(ip_2_ip4(&netif->ip_addr));
    if (addr_no == 0u || interface->addr_ready) {
        return;
    }
    interface->addr_ready = 1u;
    /* Override any DHCP-provided resolver with the explicit ifcfg servers. */
    if (interface->cfg_dns_count > 0u) {
        net_stack_apply_dns_servers(interface->cfg_dns, interface->cfg_dns_count);
    }
    if (g_api->console_write != NULL) {
        char line[64];
        int n = 0;
        int prefix;
        static const char pfx[] = "[net-stack] eth0 ";
        static const char sfx[] = " ready\n";
        for (uint32_t i = 0u; i < sizeof(pfx) - 1u && n < (int)sizeof(line); ++i)
            line[n++] = pfx[i];
        n += net_stack_fmt_ipv4(addr_no, line + n, (int)sizeof(line) - n);
        if (n < (int)sizeof(line))
            line[n++] = '/';
        prefix = net_stack_mask_prefix(ip4_addr_get_u32(ip_2_ip4(&netif->netmask)));
        if (prefix >= 10 && n < (int)sizeof(line))
            line[n++] = (char)('0' + prefix / 10);
        if (n < (int)sizeof(line))
            line[n++] = (char)('0' + prefix % 10);
        for (uint32_t i = 0u; i < sizeof(sfx) - 1u && n < (int)sizeof(line); ++i)
            line[n++] = sfx[i];
        g_api->console_write(line, n);
    }
    if (ip4_addr_get_u32(ip_2_ip4(&netif->gw)) != 0u) {
        (void)etharp_request(netif, ip_2_ip4(&netif->gw));
    }
}

static void net_stack_apply_ifcfg(net_interface_slot_t* interface, const net_ifcfg_t* cfg) {
    if (cfg == NULL || interface == NULL || !interface->netif_installed) {
        return;
    }
    /* Stash explicit resolver servers; the status callback installs them once an
     * address is assigned (after DHCP, so they override the leased resolver). */
    interface->cfg_dns_count = cfg->dns_count;
    for (uint8_t i = 0u; i < cfg->dns_count && i < NET_IFCFG_MAX_DNS; ++i) {
        interface->cfg_dns[i][0] = cfg->dns[i][0];
        interface->cfg_dns[i][1] = cfg->dns[i][1];
        interface->cfg_dns[i][2] = cfg->dns[i][2];
        interface->cfg_dns[i][3] = cfg->dns[i][3];
    }
    if (cfg->dhcp) {
        if (!interface->dhcp_active && dhcp_start(&interface->netif) == ERR_OK) {
            interface->dhcp_active = 1u;
            interface->dhcp_started_tick = g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u;
        }
        if (g_api->console_write != NULL) {
            static const char msg[] = "[net-stack] dhcp: requesting lease\n";
            g_api->console_write(msg, (int)(sizeof(msg) - 1));
        }
        return;
    }
    ip4_addr_t ip;
    ip4_addr_t mask;
    ip4_addr_t gw;
    IP4_ADDR(&ip, cfg->addr[0], cfg->addr[1], cfg->addr[2], cfg->addr[3]);
    IP4_ADDR(&mask, cfg->mask[0], cfg->mask[1], cfg->mask[2], cfg->mask[3]);
    IP4_ADDR(&gw, cfg->gw[0], cfg->gw[1], cfg->gw[2], cfg->gw[3]);
    netif_set_addr(&interface->netif, &ip, &mask, &gw); /* fires status cb -> banner + ARP */
}

static void net_stack_kick_ifcfg_load(void) {
    if (!g_ifcfg_loaded)
        g_ifcfg_kicked = 1u;
}

/* A failed attempt of a loader: counted, and the next one is due after
 * `retry_ticks`; at `max`, or at once with `give_up`, the loader gives up
 * (`loaded` set) and `give_up_msg` is logged. */
static void net_stack_loader_retry(uint32_t* attempts, uint32_t* next_tick, uint8_t* loaded,
                                   uint32_t max, uint32_t retry_ticks, int give_up,
                                   const char* give_up_msg, int give_up_len) {
    (*attempts)++;
    *next_tick = (g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u) + retry_ticks;
    if (*attempts < max && !give_up) {
        return;
    }
    *loaded = 1u;
    if (g_api->console_write != NULL) {
        g_api->console_write(give_up_msg, give_up_len);
    }
}

/* A request that ended because fs-manager is gone (it ended, or the channel
 * closed with it): its endpoint is looked up again before the next attempt,
 * which the loaders' attempt counts bound. Any other code (the file not there
 * yet among them) leaves the endpoint as it is. */
static void net_stack_fs_status(int32_t status) {
    if (status == WASMOS_PEER_GONE || status == WASMOS_ERR_CHAN_CLOSED) {
        g_fs_endpoint = 0;
    }
}

/* `give_up`: the loader cannot succeed (no channel client) and stops now. */
static void net_stack_ifcfg_failed(int give_up) {
    static const char msg[] = "[net-stack] no interface config\n";
    net_stack_loader_retry(&g_ifcfg_attempts,
                           &g_ifcfg_next_tick,
                           &g_ifcfg_loaded,
                           NET_STACK_IFCFG_MAX_ATTEMPTS,
                           NET_STACK_IFCFG_RETRY_TICKS,
                           give_up,
                           msg,
                           (int)(sizeof(msg) - 1));
}

static void net_stack_ca_failed(int give_up) {
    static const char msg[] = "[net-stack] tls: no CA trust store\n";
    /* Giving up leaves g_ca_bytes NULL: TLS opens fail (no fall back to
     * no-verify). */
    net_stack_loader_retry(&g_ca_attempts,
                           &g_ca_next_tick,
                           &g_ca_loaded,
                           NET_STACK_CA_MAX_ATTEMPTS,
                           NET_STACK_CA_RETRY_TICKS,
                           give_up,
                           msg,
                           (int)(sizeof(msg) - 1));
}

/* fs-manager's endpoint ("fs.vfs", then the legacy "fs"), looked up for the
 * interfaces loader, or for the CA loader (`user` non-NULL) once the
 * interfaces loader is done and will look up no more. Both names unanswered
 * cost the asking loader an attempt. */
static void net_stack_fs_lookup_reply(void* user, const nd_ipc_message_t* reply) {
    g_fs_lookup_pending = 0u;
    if (reply != NULL && reply->type == SVC_IPC_LOOKUP_RESP && reply->arg0 != 0xFFFFFFFFu) {
        g_fs_endpoint = (int32_t)reply->arg0; /* read starts on the next tick */
        return;
    }
    if (g_fs_lookup_stage == 0u) {
        g_fs_lookup_stage = 1u; /* fall back to legacy "fs" name */
        if (user == NULL) {
            g_ifcfg_next_tick = (g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u) +
                                NET_STACK_IFCFG_RETRY_TICKS;
        } else {
            g_ca_next_tick =
                (g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u) + NET_STACK_CA_RETRY_TICKS;
        }
        return;
    }
    g_fs_lookup_stage = 0u;
    if (user != NULL) {
        net_stack_ca_failed(0);
        return;
    }
    static const char msg[] = "[net-stack] no interface config (fs unavailable)\n";
    net_stack_loader_retry(&g_ifcfg_attempts,
                           &g_ifcfg_next_tick,
                           &g_ifcfg_loaded,
                           NET_STACK_IFCFG_MAX_ATTEMPTS,
                           NET_STACK_IFCFG_RETRY_TICKS,
                           0,
                           msg,
                           (int)(sizeof(msg) - 1));
}

static void net_stack_fs_lookup(int for_ca) {
    uint32_t args[4];
    const char* name = g_fs_lookup_stage == 0u ? "fs.vfs" : "fs";
    uint32_t name_len = g_fs_lookup_stage == 0u ? 6u : 2u;
    wasmos_sys_ipc_pack_name16_native((const uint8_t*)name, name_len, args);
    if (wasmos_sys_native_intent_send(&g_control_loop,
                                      g_proc_endpoint,
                                      g_control_endpoint,
                                      SVC_IPC_LOOKUP_REQ,
                                      args[0],
                                      args[1],
                                      args[2],
                                      args[3],
                                      net_stack_fs_lookup_reply,
                                      for_ca ? (void*)&g_ca_kicked : NULL,
                                      NULL) == 0)
        g_fs_lookup_pending = 1u;
}

/* The service's end arrives on g_control_endpoint as a WASMOS_IPC_HANGUP
 * naming its endpoint in arg0; the client core ends every request of a
 * channel to it (wasmos/chan.h, wasmos_sys_chan_client_on_message). The end
 * of fs-manager's endpoint also drops it from g_fs_endpoint, so the next
 * attempt looks fs-manager up rather than opening to the dead endpoint. */
static void net_stack_fs_hangup(void* user, const nd_ipc_message_t* msg) {
    (void)user;
    if (!g_fs_client_ready || msg == NULL) {
        return;
    }
    if (msg->type == WASMOS_IPC_HANGUP && g_fs_endpoint != 0 &&
        msg->arg0 == (uint32_t)g_fs_endpoint) {
        g_fs_endpoint = 0;
    }
    const wasmos_sys_chan_msg_t m = {.type = msg->type,
                                     .source = msg->source,
                                     .arg0 = msg->arg0,
                                     .arg1 = msg->arg1,
                                     .arg2 = msg->arg2,
                                     .arg3 = msg->arg3};
    (void)wasmos_sys_chan_client_on_message(&g_fs_client, &m);
}

static void net_stack_fs_opened(void* user, int32_t status) {
    (void)user;
    const uint8_t waiters = g_fs_open_waiters;
    g_fs_chan_opening = 0u;
    g_fs_open_waiters = 0u;
    if (status == 0) {
        return;
    }
    /* A refused open names an endpoint that may have gone with an ended
     * fs-manager, whatever the code: it is looked up again. Each loader that
     * was waiting for this open has lost an attempt; one in its backoff has
     * not. */
    g_fs_endpoint = 0;
    if ((waiters & NET_STACK_LOADER_IFCFG) != 0u && !g_ifcfg_loaded) {
        net_stack_ifcfg_failed(0);
    }
    if ((waiters & NET_STACK_LOADER_CA) != 0u && !g_ca_loaded) {
        net_stack_ca_failed(0);
    }
}

/* Whether the fs channel is open for `loader` (a due NET_STACK_LOADER_*),
 * opening it to g_fs_endpoint when it is not: a record never opened, or one
 * CLOSED with nothing of its requests outstanding (no loader pending, nothing
 * admitted, no slice held), is opened afresh, and the answer comes from a
 * later poll. A loader that finds the channel opening, or starts the open,
 * waits for it, and a refused open costs each waiting loader an attempt. An
 * open channel serves whatever endpoint was looked up since: the endpoint is
 * looked up again only after the channel's fs-manager ended, which closes the
 * channel. The loaders give up before they ask without a client core. */
static int net_stack_fs_chan_ready(uint8_t loader) {
    if (!g_fs_client_ready || g_fs_endpoint == 0) {
        return 0;
    }
    if (g_fs_chan_opening) {
        g_fs_open_waiters |= loader;
        return 0;
    }
    if (g_fs_chan.state == WASMOS_SYS_CHAN_OPEN) {
        return 1;
    }
    if (g_fs_chan.state != 0u &&
        (g_fs_chan.state != WASMOS_SYS_CHAN_CLOSED || g_fs_chan.admitted || g_fs_chan.done_slices ||
         g_ifcfg_read_pending || g_ca_read_pending)) {
        return 0;
    }
    const wasmos_sys_chan_params_t params = {.cq_entries = NET_STACK_FS_CHAN_CQ_ENTRIES,
                                             .result_bytes = NET_STACK_FS_CHAN_RESULT_BYTES};
    __builtin_memset(&g_fs_chan, 0, sizeof(g_fs_chan));
    g_fs_chan_opening = 1u;
    g_fs_open_waiters = loader;
    int32_t rc = wasmos_sys_chan_open_cb(&g_fs_client,
                                         &g_fs_chan,
                                         (uint32_t)g_fs_endpoint,
                                         CHAN_PROTOCOL_FS,
                                         &params,
                                         NET_STACK_FS_OPEN_TIMEOUT_MS,
                                         net_stack_fs_opened,
                                         NULL);
    if (rc != 0) {
        net_stack_fs_opened(NULL, rc);
    }
    return 0;
}

/* The READ_PATH request record for `path` (doc 33, "Request payloads"):
 * wasmos_fs_path_req_t and the path. Returns its length, 0 when it does not
 * fit `cap`. */
static uint32_t net_stack_path_req(uint8_t* out, uint32_t cap, const char* path,
                                   uint32_t path_len) {
    const wasmos_fs_path_req_t head = {
        .path_len = path_len, .flags = 0u, .second_len = 0u, .opener_context = 0u};
    if (sizeof(head) + path_len > cap) {
        return 0u;
    }
    __builtin_memcpy(out, &head, sizeof(head));
    __builtin_memcpy(out + sizeof(head), path, path_len);
    return (uint32_t)sizeof(head) + path_len;
}

/* The interfaces file's READ_PATH ended: its bytes are in a slice of the
 * channel's result buffer, given back once parsed. A file read is applied or
 * found invalid, and either way the loader is done; a failure (the file not
 * there yet, /boot not mounted yet, fs-manager gone) is retried a bounded
 * number of times. */
static void net_stack_ifcfg_read_done(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_ifcfg_read_pending = 0u;
    if (op->status == 0) {
        static const uint8_t empty[1] = {0u};
        uint32_t n = op->result_length;
        net_ifcfg_t cfg;
        if (n >= NET_STACK_IFCFG_CAP)
            n = NET_STACK_IFCFG_CAP - 1u;
        if (net_ifcfg_parse((const char*)(op->result != NULL ? op->result : empty), n, &cfg)) {
            /* FIXME(multinet-ifcfg): the current file format has no interface
             * selector, so boot configuration deliberately targets default. */
            net_stack_apply_ifcfg(g_active_ifc, &cfg);
        } else if (g_api->console_write != NULL) {
            static const char msg[] = "[net-stack] interface config invalid\n";
            g_api->console_write(msg, (int)(sizeof(msg) - 1));
        }
        g_ifcfg_loaded = 1u; /* strict: stop retrying once the file was read */
    } else {
        net_stack_fs_status(op->status);
        net_stack_ifcfg_failed(0);
    }
    if (op->holds_slice) {
        wasmos_sys_chan_release_result(&g_fs_chan, op);
    }
}

static void net_stack_try_load_ifcfg(void) {
    uint32_t now;
    if (!g_ifcfg_kicked || g_ifcfg_loaded || g_ifcfg_read_pending) {
        return;
    }
    if (!g_fs_client_ready) {
        net_stack_ifcfg_failed(1); /* no channel can carry the read */
        return;
    }
    if (g_fs_lookup_pending) {
        return;
    }
    now = g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u;
    if (g_api->sched_ticks != NULL && (int32_t)(now - g_ifcfg_next_tick) < 0) {
        return;
    }
    if (g_fs_endpoint == 0) {
        net_stack_fs_lookup(0);
        return;
    }
    if (!net_stack_fs_chan_ready(NET_STACK_LOADER_IFCFG)) {
        return;
    }
    static const char path[] = NET_STACK_IFCFG_PATH;
    uint8_t req[sizeof(wasmos_fs_path_req_t) + sizeof(path)];
    uint32_t len =
        net_stack_path_req(req, (uint32_t)sizeof(req), path, (uint32_t)(sizeof(path) - 1u));
    /* Pending before the submit: the callback never runs inside it, and a
     * refusal clears it again. */
    g_ifcfg_read_pending = 1u;
    if (wasmos_sys_chan_submit_cb(&g_fs_chan,
                                  NULL,
                                  FS_IPC_READ_PATH_REQ,
                                  req,
                                  len,
                                  NET_STACK_IFCFG_CAP,
                                  0,
                                  0u,
                                  net_stack_ifcfg_read_done,
                                  NULL) != 0) {
        g_ifcfg_read_pending = 0u;
        net_stack_ifcfg_failed(0);
    }
}

/* Give the CA read's buffer back: the caller's reference on its attachment is
 * dropped (undoing fs-manager's borrow when nothing else holds it), then the
 * buffer is released. */
static void net_stack_ca_release_buffer(void) {
    if (g_ca_buffer_id == 0u) {
        return;
    }
    (void)wasmos_sys_chan_detach_now(&g_fs_chan, g_ca_buffer_id);
    (void)g_api->xfer_buffer_release(g_ca_buffer_id);
    g_ca_buffer_id = 0u;
    g_ca_buffer = NULL;
}

/* The CA bundle's READ_PATH ended; fs-manager wrote the bytes straight into
 * g_ca_buffer, the request's attached range. On success, copy them into a
 * process-lifetime heap buffer with a trailing NUL (mbedTLS PEM requirement)
 * and mark the store loaded; on error, retry a bounded number of times then
 * give up (TLS opens fail; no fall back to no-verify). */
static void net_stack_ca_read_done(void* user, wasmos_sys_chan_op_t* op) {
    (void)user;
    g_ca_read_pending = 0u;
    if (op->status == 0 && g_ca_buffer != NULL) {
        uint32_t n = op->result_length;
        if (n >= NET_STACK_CA_CAP)
            n = NET_STACK_CA_CAP - 1u;
        uint8_t* bytes = (uint8_t*)malloc(n + 1u);
        if (bytes != NULL) {
            __builtin_memcpy(bytes, g_ca_buffer, n);
            bytes[n] = 0u; /* NUL-terminate PEM */
            g_ca_bytes = bytes;
            g_ca_len = n + 1u; /* length must include the trailing NUL for PEM */
            if (g_api->console_write != NULL) {
                static const char msg[] = "[net-stack] tls: CA trust store loaded\n";
                g_api->console_write(msg, (int)(sizeof(msg) - 1));
            }
        }
        g_ca_loaded = 1u; /* strict: stop retrying once the file was read */
    } else {
        net_stack_fs_status(op->status);
        net_stack_ca_failed(0);
    }
    net_stack_ca_release_buffer();
}

/* The CA bundle's READ_PATH into a buffer net-stack owns, attached to the fs
 * channel as the request's result target, so fs-manager's backend writes it
 * in place. The ifcfg loader (kicked on link-up) discovers g_fs_endpoint;
 * until it has, this defers, and once that loader is done an endpoint lost
 * since (fs-manager ended) is looked up for this one. Kicked once at startup
 * so the store is ready well before the first TLS open (curl is spawned
 * manually from the CLI). */
static void net_stack_try_load_ca(void) {
    uint32_t now;
    if (!g_ca_kicked || g_ca_loaded || g_ca_read_pending) {
        return;
    }
    if (!g_fs_client_ready) {
        net_stack_ca_failed(1); /* no channel can carry the read */
        return;
    }
    if (g_fs_lookup_pending || !g_ifcfg_kicked) {
        return;
    }
    if (g_fs_endpoint == 0 && !g_ifcfg_loaded) {
        return;
    }
    now = g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u;
    if (g_api->sched_ticks != NULL && (int32_t)(now - g_ca_next_tick) < 0) {
        return;
    }
    if (g_fs_endpoint == 0) {
        net_stack_fs_lookup(1);
        return;
    }
    if (!net_stack_fs_chan_ready(NET_STACK_LOADER_CA)) {
        return;
    }
    g_ca_buffer = (uint8_t*)g_api->xfer_buffer_acquire(
        ND_BUFFER_KIND_XFER, NET_STACK_CA_CAP, &g_ca_buffer_id);
    if (g_ca_buffer == NULL) {
        g_ca_buffer_id = 0u;
        g_ca_next_tick = now + NET_STACK_CA_RETRY_TICKS;
        return;
    }
    if (wasmos_sys_chan_attach_buffer(
            &g_fs_chan, g_ca_buffer_id, NET_STACK_CA_CAP, WASMOS_SYS_CHAN_WRITE) != 0) {
        (void)g_api->xfer_buffer_release(g_ca_buffer_id);
        g_ca_buffer_id = 0u;
        g_ca_buffer = NULL;
        net_stack_ca_failed(0);
        return;
    }
    static const char path[] = NET_STACK_CA_PATH;
    uint8_t req[sizeof(wasmos_fs_path_req_t) + sizeof(path)];
    uint32_t len =
        net_stack_path_req(req, (uint32_t)sizeof(req), path, (uint32_t)(sizeof(path) - 1u));
    const wasmos_sys_chan_target_t target = {.buffer_id = g_ca_buffer_id,
                                             .upstream_borrow = 0u,
                                             .offset = 0u,
                                             .capacity = NET_STACK_CA_CAP,
                                             .rights = WASMOS_SYS_CHAN_WRITE,
                                             .lender = 0u};
    /* Pending before the submit: the callback never runs inside it, and a
     * refusal clears it again. */
    g_ca_read_pending = 1u;
    if (wasmos_sys_chan_submit_to_cb(&g_fs_chan,
                                     NULL,
                                     FS_IPC_READ_PATH_REQ,
                                     req,
                                     len,
                                     &target,
                                     0,
                                     0u,
                                     net_stack_ca_read_done,
                                     NULL) != 0) {
        g_ca_read_pending = 0u;
        net_stack_ca_release_buffer();
        net_stack_ca_failed(0);
    }
}

/* LINK_GET's answer resolves the future on NETDRV_IPC_RESP; a NETDRV_IPC_ERROR
 * rejects it with the driver's code, and any other answer with
 * WASMOS_ERR_NET_IO_ERROR. */
static int32_t net_stack_link_get_reply_status(void* user, const nd_ipc_message_t* reply) {
    (void)user;
    if (reply != NULL && reply->type == NETDRV_IPC_RESP) {
        return 0;
    }
    if (reply != NULL && reply->type == NETDRV_IPC_ERROR && (int32_t)reply->arg0 < 0) {
        return (int32_t)reply->arg0;
    }
    return WASMOS_ERR_NET_IO_ERROR;
}

static void net_stack_link_get_coroutine(void* arg) {
    net_interface_slot_t* slot = (net_interface_slot_t*)arg;
    uintptr_t value = 0u;
    nd_ipc_message_t* reply;
    if (slot == NULL || wasmos_future_await(&slot->link_get_future.future, &value) != 0 ||
        value == 0u) {
        if (slot != NULL)
            slot->link_get_pending = 0u;
        return;
    }
    reply = (nd_ipc_message_t*)value;
    slot->link_get_pending = 0u;
    net_stack_finish_bind(slot, reply->arg0 != 0u);
}

static void net_stack_class_lookup_reply(void* user, const nd_ipc_message_t* reply) {
    svc_class_entry_t entry;
    (void)user;
    g_netifc_lookup_pending = 0u;
    if (reply != NULL && reply->type == SVC_IPC_LOOKUP_CLASS_RESP && reply->arg0 != 0u &&
        g_netifc_lookup_buffer != NULL) {
        __builtin_memcpy(&entry, g_netifc_lookup_buffer, sizeof(entry));
        if (entry.endpoint != 0u) {
            net_interface_slot_t* slot =
                net_stack_interface_slot(entry.endpoint, entry.instance, 1u);
            if (g_active_ifc == NULL)
                g_active_ifc = slot;
            if (g_active_ifc == slot)
                g_netdrv_endpoint = entry.endpoint;
        }
    }
    if (g_netifc_lookup_buffer_id != 0u)
        (void)g_api->xfer_buffer_release(g_netifc_lookup_buffer_id);
    g_netifc_lookup_buffer_id = 0u;
    g_netifc_lookup_buffer = NULL;
}

static void net_stack_subscribe_reply(void* user, const nd_ipc_message_t* reply) {
    (void)user;
    g_netifc_subscribe_pending = 0u;
    if (reply != NULL && reply->type == SVC_IPC_SUBSCRIBE_CLASS_RESP)
        g_netifc_subscribed = 1u;
    if (g_netifc_subscribe_buffer_id != 0u)
        (void)g_api->xfer_buffer_release(g_netifc_subscribe_buffer_id);
    g_netifc_subscribe_buffer_id = 0u;
    g_netifc_subscribe_buffer = NULL;
    (void)reply;
}

static void net_stack_try_discover_interfaces(void) {
    if (!g_netifc_subscribed && !g_netifc_subscribe_pending && g_netifc_subscribe_buffer_id == 0u) {
        g_netifc_subscribe_buffer = (uint8_t*)g_api->xfer_buffer_acquire(
            ND_BUFFER_KIND_XFER, WASMOS_SVC_CLASS_MAX, &g_netifc_subscribe_buffer_id);
        if (g_netifc_subscribe_buffer != NULL) {
            __builtin_memcpy(g_netifc_subscribe_buffer, "net.ifc", 8u);
            if (wasmos_sys_native_intent_send(&g_control_loop,
                                              g_proc_endpoint,
                                              g_control_endpoint,
                                              SVC_IPC_SUBSCRIBE_CLASS_REQ,
                                              g_endpoint,
                                              g_netifc_subscribe_buffer_id,
                                              0u,
                                              0u,
                                              net_stack_subscribe_reply,
                                              NULL,
                                              NULL) == 0)
                g_netifc_subscribe_pending = 1u;
        }
    }
    /* One-shot: only look up pre-existing providers once the subscription is
     * live.  After that, arrivals come via SVC_IPC_CLASS_EVENT(ADD); a removed
     * interface is re-added by the same event, so re-polling is never needed. */
    if (!g_netifc_subscribed || g_netifc_lookup_kicked || g_netdrv_endpoint != 0u ||
        g_netifc_lookup_pending || g_netifc_lookup_buffer_id != 0u)
        return;
    g_netifc_lookup_buffer = (uint8_t*)g_api->xfer_buffer_acquire(
        ND_BUFFER_KIND_XFER, sizeof(svc_class_entry_t), &g_netifc_lookup_buffer_id);
    if (g_netifc_lookup_buffer == NULL)
        return;
    __builtin_memcpy(g_netifc_lookup_buffer, "net.ifc", 8u);
    if (wasmos_sys_native_intent_send(&g_control_loop,
                                      g_proc_endpoint,
                                      g_control_endpoint,
                                      SVC_IPC_LOOKUP_CLASS_REQ,
                                      g_netifc_lookup_buffer_id,
                                      1u,
                                      0u,
                                      0u,
                                      net_stack_class_lookup_reply,
                                      NULL,
                                      NULL) == 0) {
        g_netifc_lookup_pending = 1u;
        g_netifc_lookup_kicked = 1u;
    }
}

static void net_stack_reap_interfaces(void) {
    for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
        net_interface_slot_t* slot = &g_interfaces[i];
        if (slot->in_use && slot->link_get_retire &&
            slot->link_get_coroutine.state == WASMOS_NATIVE_COROUTINE_DEAD) {
            __builtin_memset(slot, 0, sizeof(*slot));
        }
    }
}

/* Detach an installed interface from its ended provider (see
 * net_interface_slot_t). Its buffers are kept for the successor. */
static void net_stack_detach_interface(net_interface_slot_t* slot) {
    netif_set_link_down(&slot->netif);
    slot->netif_ready = 0u;
    slot->link_up = 0u;
    wasmos_sys_native_ipc_future_cancel(&slot->link_get_future, -1);
    slot->rx_pending = 0u;
    slot->rx_poll_next_tick = 0u;
    for (uint32_t i = 0u; i < NET_STACK_TX_QUEUE_DEPTH; ++i) {
        slot->tx_slots[i].pending = 0u;
    }
    slot->buffers_lent = 0u;
    slot->endpoint = 0u;
    slot->detached = 1u;
    slot->state = NET_IFC_DISCOVERED;
    if (slot == g_active_ifc)
        g_netdrv_endpoint = 0u;
    if (g_api->console_write != NULL) {
        static const char msg[] = "[net-stack] eth0 driver ended; interface held\n";
        g_api->console_write(msg, (int)(sizeof(msg) - 1));
    }
}

static void net_stack_unbind_interface(uint32_t endpoint) {
    net_interface_slot_t* slot = net_stack_interface_from_endpoint(endpoint);
    uint8_t was_active;

    if (slot == NULL)
        return;
    if (slot->netif_installed) {
        net_stack_detach_interface(slot);
        return;
    }
    was_active = slot == g_active_ifc;
    if (slot->netif_ready)
        netif_set_down(&slot->netif);
    slot->netif_ready = 0u;
    wasmos_sys_native_ipc_future_cancel(&slot->link_get_future, -1);
    slot->rx_pending = 0u;
    slot->rx_poll_next_tick = 0u;
    if (slot->rx_buffer_id != 0u)
        (void)g_api->xfer_buffer_release(slot->rx_buffer_id);
    slot->rx_buffer_id = 0u;
    slot->rx_buffer = NULL;
    for (uint32_t i = 0u; i < NET_STACK_TX_QUEUE_DEPTH; ++i) {
        if (slot->tx_slots[i].buffer_id != 0u)
            (void)g_api->xfer_buffer_release(slot->tx_slots[i].buffer_id);
        slot->tx_slots[i].buffer_id = 0u;
        slot->tx_slots[i].buffer = NULL;
        slot->tx_slots[i].pending = 0u;
    }
    slot->state = NET_IFC_DISCOVERED;
    if (was_active) {
        /* Force a fresh active-interface config read on replacement. */
        g_ifcfg_kicked = 0u;
        g_ifcfg_loaded = 0u;
        g_netdrv_endpoint = 0u;
        g_active_ifc = NULL;
    }
    if (slot->link_get_coroutine.state == WASMOS_NATIVE_COROUTINE_NEW ||
        slot->link_get_coroutine.state == WASMOS_NATIVE_COROUTINE_DEAD) {
        __builtin_memset(slot, 0, sizeof(*slot));
    } else {
        slot->link_get_retire = 1u;
    }
}

static void net_stack_registered(void) {
    g_register_pending = 0u;
    g_registered = 1u;
    if (g_api->console_write != NULL) {
        static const char msg[] = "[net-stack] registered net.stack\n";
        g_api->console_write(msg, (int)(sizeof(msg) - 1));
    }
}

static void net_stack_hrng_seed_complete(void* user, int32_t status) {
    (void)user;
    if (status == WASMOS_ERR_NONE) {
        /* g_entropy_pool now holds fresh hardware randomness. Publish it for
         * mbedtls_hardware_poll() to drain during the TLS handshake, and seed
         * lwIP's PRNG (TCP ISN / ephemeral ports) from the same fill. */
        g_entropy_pool_len = NET_STACK_ENTROPY_POOL_BYTES;
        g_entropy_pool_pos = 0u;
        uint32_t seed = (uint32_t)g_entropy_pool[0] | ((uint32_t)g_entropy_pool[1] << 8) |
                        ((uint32_t)g_entropy_pool[2] << 16) | ((uint32_t)g_entropy_pool[3] << 24);
        lwip_port_seed(seed);
        /* Announced once: TLS opens are refused until this point
         * (net_stack_ensure_tls_config), so a client that must not race the
         * entropy device waits for this line. */
        if (!g_hrng_seeded && g_api != NULL && g_api->console_write != NULL) {
            static const char msg[] = "[net-stack] tls: entropy seeded\n";
            g_api->console_write(msg, (int)(sizeof(msg) - 1));
        }
        g_hrng_seeded = 1u;
    }
}

static void net_stack_hrng_lookup_reply(void* user, const nd_ipc_message_t* reply) {
    svc_class_entry_t entry;
    (void)user;
    g_hrng_lookup_pending = 0u;
    if (reply == NULL || reply->type != SVC_IPC_LOOKUP_CLASS_RESP || reply->arg0 == 0u ||
        g_hrng_lookup_buffer_id == 0u || g_hrng_lookup_buffer == NULL) {
        goto out;
    }
    __builtin_memcpy(&entry, g_hrng_lookup_buffer, sizeof(entry));
    if (entry.endpoint != 0u) {
        /* Fill the whole entropy pool (not just one word) so the TLS DRBG has a
         * synchronous source. The pool is filled once at startup and never
         * refilled; mbedtls_hardware_poll() logs and degrades to a weak fallback
         * if it ever underflows. */
        (void)wasmos_sys_native_random_bytes_async(&g_control_loop,
                                                   entry.endpoint,
                                                   g_entropy_pool,
                                                   NET_STACK_ENTROPY_POOL_BYTES,
                                                   &g_hrng_request,
                                                   net_stack_hrng_seed_complete,
                                                   NULL);
    }
out:
    if (g_hrng_lookup_buffer_id != 0u) {
        (void)g_api->xfer_buffer_release(g_hrng_lookup_buffer_id);
        g_hrng_lookup_buffer_id = 0u;
    }
    g_hrng_lookup_buffer = NULL;
}

static void net_stack_begin_registration(void) {
    uint32_t args[4];
    nd_ipc_message_t msg;
    if (g_registered || g_register_pending || g_api->ipc_send == NULL ||
        g_api->sched_current_pid == NULL) {
        return;
    }
    /* Register the PUBLIC endpoint (g_endpoint) so client socket/ifaddr requests
     * land on the endpoint net_stack_dispatch drains. A plain SVC register uses
     * msg.source as the registered endpoint, so it must be sent from g_endpoint
     * (not the control endpoint); the REGISTER_RESP then arrives on g_endpoint
     * and is handled in net_stack_dispatch. */
    wasmos_sys_ipc_pack_name16_native((const uint8_t*)"net.stack", 9u, args);
    msg.type = SVC_IPC_REGISTER_REQ;
    msg.source = g_endpoint;
    msg.destination = g_proc_endpoint;
    msg.request_id = NET_STACK_REGISTER_REQUEST_ID;
    msg.arg0 = args[0];
    msg.arg1 = args[1];
    msg.arg2 = args[2];
    msg.arg3 = args[3];
    if (g_api->ipc_send(g_api->sched_current_pid(), g_proc_endpoint, &msg) == 0) {
        g_register_pending = 1u;
    }
}

static void net_stack_try_seed_random(void) {
    uint32_t now;
    if (g_hrng_seeded || g_hrng_lookup_pending || g_hrng_request.buffer_id != 0u) {
        return;
    }
    now = g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u;
    if (g_api->sched_ticks != NULL && (int32_t)(now - g_hrng_next_tick) < 0) {
        return; /* wait out the backoff before re-polling PM for the hrng class */
    }
    g_hrng_next_tick = now + NET_STACK_HRNG_RETRY_TICKS;
    g_hrng_lookup_buffer = (uint8_t*)g_api->xfer_buffer_acquire(
        ND_BUFFER_KIND_XFER, WASMOS_SVC_CLASS_MAX, &g_hrng_lookup_buffer_id);
    if (g_hrng_lookup_buffer == NULL || g_hrng_lookup_buffer_id == 0u) {
        return;
    }
    g_hrng_lookup_buffer[0] = 'h';
    g_hrng_lookup_buffer[1] = 'r';
    g_hrng_lookup_buffer[2] = 'n';
    g_hrng_lookup_buffer[3] = 'g';
    g_hrng_lookup_buffer[4] = '\0';
    if (wasmos_sys_native_intent_send(&g_control_loop,
                                      g_proc_endpoint,
                                      g_control_endpoint,
                                      SVC_IPC_LOOKUP_CLASS_REQ,
                                      g_hrng_lookup_buffer_id,
                                      1u,
                                      0u,
                                      0u,
                                      net_stack_hrng_lookup_reply,
                                      NULL,
                                      NULL) != 0) {
        (void)g_api->xfer_buffer_release(g_hrng_lookup_buffer_id);
        g_hrng_lookup_buffer_id = 0u;
        g_hrng_lookup_buffer = NULL;
        return;
    }
    g_hrng_lookup_pending = 1u;
}

static void net_stack_try_bind_interface(net_interface_slot_t* slot) {
    if (slot != NULL && slot->netif_ready) {
        return;
    }
    if (slot == NULL || slot->endpoint == 0u || slot->link_get_pending) {
        return;
    }
    /* Cancellation wakes the awaiting coroutine on the next runtime turn.
     * Do not reinitialize its caller-owned future/stack until that turn has
     * retired the old operation. */
    if (slot->link_get_coroutine.state != WASMOS_NATIVE_COROUTINE_NEW &&
        slot->link_get_coroutine.state != WASMOS_NATIVE_COROUTINE_DEAD) {
        return;
    }
    /* The buffers are acquired once and kept for the interface's life; each
     * provider instance is lent them, since the kernel revokes a dead one's
     * borrows (docs/architecture/12-dma-transfers.md). */
    if (slot->rx_buffer == NULL) {
        slot->rx_buffer = (uint8_t*)g_api->xfer_buffer_acquire(
            ND_BUFFER_KIND_XFER, NET_STACK_FRAME_BYTES, &slot->rx_buffer_id);
        if (slot->rx_buffer == NULL) {
            return;
        }
    }
    for (uint32_t i = 0u; i < NET_STACK_TX_QUEUE_DEPTH; ++i) {
        if (slot->tx_slots[i].buffer == NULL) {
            slot->tx_slots[i].buffer = (uint8_t*)g_api->xfer_buffer_acquire(
                ND_BUFFER_KIND_XFER, NET_STACK_FRAME_BYTES, &slot->tx_slots[i].buffer_id);
            if (slot->tx_slots[i].buffer == NULL) {
                return;
            }
        }
    }
    /* All or none: a lend that fails part way withdraws the grants it made, so
     * the next attempt starts from no grant rather than meeting
     * ALREADY_BORROWED on the buffers lent before the failure. */
    if (!slot->buffers_lent) {
        uint32_t lent_tx = 0u;
        slot->rx_borrow_id = g_api->xfer_buffer_borrow(
            slot->endpoint, slot->rx_buffer_id, ND_BUFFER_BORROW_READ | ND_BUFFER_BORROW_WRITE);
        while (slot->rx_borrow_id >= 0 && lent_tx < NET_STACK_TX_QUEUE_DEPTH) {
            net_tx_slot_t* tx = &slot->tx_slots[lent_tx];
            tx->borrow_id = g_api->xfer_buffer_borrow(
                slot->endpoint, tx->buffer_id, ND_BUFFER_BORROW_READ | ND_BUFFER_BORROW_WRITE);
            if (tx->borrow_id < 0)
                break;
            lent_tx++;
        }
        if (slot->rx_borrow_id < 0 || lent_tx < NET_STACK_TX_QUEUE_DEPTH) {
            for (uint32_t i = 0u; i < lent_tx; ++i) {
                (void)g_api->xfer_buffer_unborrow((uint32_t)slot->tx_slots[i].borrow_id);
            }
            if (slot->rx_borrow_id >= 0)
                (void)g_api->xfer_buffer_unborrow((uint32_t)slot->rx_borrow_id);
            return;
        }
        slot->buffers_lent = 1u;
        slot->state = NET_IFC_BUFFERS_GRANTED;
    }
    wasmos_sys_native_ipc_future_init(
        &slot->link_get_future, net_stack_link_get_reply_status, NULL);
    if (!wasmos_sys_native_ipc_future_send(&g_netdrv_loop,
                                           &slot->link_get_future,
                                           slot->endpoint,
                                           g_netdrv_reply_endpoint,
                                           NETDRV_IPC_LINK_GET,
                                           slot->rx_buffer_id,
                                           0u,
                                           0u,
                                           0u,
                                           NULL)) {
        return;
    }
    slot->link_get_pending = 1u;
    slot->state = NET_IFC_LINK_QUERIED;
    if (!g_control_runtime || !wasmos_async_start(g_control_runtime,
                                                  &slot->link_get_coroutine,
                                                  slot->link_get_stack,
                                                  sizeof(slot->link_get_stack),
                                                  net_stack_link_get_coroutine,
                                                  slot)) {
        wasmos_sys_native_ipc_future_cancel(&slot->link_get_future, -1);
        slot->link_get_pending = 0u;
    }
}

/* Interfaces are discovered only through the net.ifc class -- its lookup and
 * its ADD events -- because both carry the provider's class instance, which is
 * what a detached interface is matched to its driver's successor by. */
static void net_stack_try_bind_interfaces(void) {
    for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
        if (g_interfaces[i].in_use && !g_interfaces[i].link_get_retire) {
            net_stack_try_bind_interface(&g_interfaces[i]);
        }
    }
}

/* mbedTLS synchronous entropy source (MBEDTLS_ENTROPY_HARDWARE_ALT). Serves the
 * one-shot hrng-filled pool; on underflow it keeps the handshake progressing with
 * a weak xorshift fallback and logs once.
 * TODO: refill the pool from the hrng service when it drains — repeated
 * handshakes after the first NET_STACK_ENTROPY_POOL_BYTES are seeded from the
 * xorshift fallback, which is not cryptographically strong. */
int mbedtls_hardware_poll(void* data, unsigned char* output, size_t len, size_t* olen) {
    size_t produced = 0u;
    (void)data;
    while (produced < len && g_entropy_pool_pos < g_entropy_pool_len) {
        output[produced++] = g_entropy_pool[g_entropy_pool_pos++];
    }
    if (produced < len) {
        static uint32_t s = 0x9E3779B9u;
        if (!g_entropy_underflow_logged && g_api != NULL && g_api->console_write != NULL) {
            static const char msg[] = "[net-stack] tls entropy pool underflow (weak fallback)\n";
            g_api->console_write(msg, (int)(sizeof(msg) - 1));
        }
        g_entropy_underflow_logged = 1u;
        if (g_entropy_pool_len > 0u) {
            s ^= (uint32_t)g_entropy_pool[g_entropy_pool_len - 1u];
        }
        while (produced < len) {
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            output[produced++] = (unsigned char)(s & 0xFFu);
        }
    }
    if (olen != NULL) {
        *olen = produced;
    }
    return 0;
}

/* Append the decimal form of `v` to `dst`; returns the number of chars written. */
static int net_stack_u32_dec(char* dst, uint32_t v) {
    char tmp[12];
    int t = 0;
    if (v == 0u) {
        tmp[t++] = '0';
    }
    while (v > 0u) {
        tmp[t++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    int n = t;
    while (t > 0) {
        *dst++ = tmp[--t];
    }
    return n;
}

/* Build a NUL-terminated PEM bundle holding only the certificates in `pem` (a
 * NUL-terminated PEM bundle) that THIS mbedTLS build can parse, so
 * altcp_tls_create_config_client (which rejects the whole bundle on any parse
 * failure) sees a clean input. An unparseable root could not anchor a chain
 * anyway. Returns a malloc'd buffer (caller frees), *out_len including the NUL. */
static uint8_t* net_stack_filter_ca_pem(const uint8_t* pem, uint32_t* out_len) {
    static const char kBegin[] = "-----BEGIN CERTIFICATE-----";
    static const char kEnd[] = "-----END CERTIFICATE-----";
    const char* s = (const char*)pem;
    uint32_t total = 0u;
    while (s[total] != '\0') {
        total++;
    }
    uint8_t* out = (uint8_t*)malloc(total + 1u); /* filtered is <= original */
    if (out == NULL) {
        return NULL;
    }
    uint32_t o = 0u;
    uint32_t kept = 0u;
    uint32_t dropped = 0u;
    const char* p = s;
    for (;;) {
        const char* b = strstr(p, kBegin);
        if (b == NULL) {
            break;
        }
        const char* e = strstr(b, kEnd);
        if (e == NULL) {
            break;
        }
        e += sizeof(kEnd) - 1u; /* past the END marker */
        while (*e == '\r' || *e == '\n') {
            e++; /* include the trailing newline(s) */
        }
        uint32_t block = (uint32_t)(e - b);
        uint8_t* one = (uint8_t*)malloc(block + 1u);
        if (one != NULL) {
            mbedtls_x509_crt c;
            int r;
            __builtin_memcpy(one, b, block);
            one[block] = 0u;
            mbedtls_x509_crt_init(&c);
            r = mbedtls_x509_crt_parse(&c, one, block + 1u);
            mbedtls_x509_crt_free(&c);
            free(one);
            if (r == 0) {
                __builtin_memcpy(out + o, b, block);
                o += block;
                kept++;
            } else {
                dropped++;
            }
        }
        p = e;
    }
    out[o] = 0u;
    *out_len = o + 1u; /* include NUL */
    if (g_api != NULL && g_api->console_write != NULL) {
        char buf[80];
        int i = 0;
        const char* pre = "[net-stack] tls: trust store kept ";
        for (const char* q = pre; *q != '\0'; ++q) {
            buf[i++] = *q;
        }
        i += net_stack_u32_dec(buf + i, kept);
        const char* mid = ", dropped ";
        for (const char* q = mid; *q != '\0'; ++q) {
            buf[i++] = *q;
        }
        i += net_stack_u32_dec(buf + i, dropped);
        buf[i++] = '\n';
        g_api->console_write(buf, i);
    }
    return out;
}

/* Build the shared verifying TLS client config on first use, once the hrng pool
 * is filled (ctr_drbg seeding calls mbedtls_hardware_poll synchronously) AND the
 * CA trust store has finished loading. The config carries the CA bundle, so the
 * handshake verifies the server chain (authmode VERIFY_REQUIRED, from
 * ALTCP_MBEDTLS_AUTHMODE). Returns the cached config, or NULL while it is still
 * waiting on entropy/CA and after a failure — a failure is latched in
 * g_tls_config_failed so it is not retried. If the CA store is unavailable TLS
 * is refused; there is no no-verify fallback. */
static struct altcp_tls_config* net_stack_ensure_tls_config(void) {
    if (g_tls_config != NULL) {
        return g_tls_config;
    }
    if (g_tls_config_failed || !g_hrng_seeded || g_entropy_pool_len == 0u) {
        return NULL;
    }
    if (!g_ca_loaded) {
        return NULL; /* wait for the async CA read to finish */
    }
    if (g_ca_bytes == NULL || g_ca_len == 0u) {
        /* CA read gave up: refuse TLS rather than silently skip verification. */
        if (!g_ca_missing_logged && g_api != NULL && g_api->console_write != NULL) {
            static const char msg[] = "[net-stack] tls: no CA trust store\n";
            g_api->console_write(msg, (int)(sizeof(msg) - 1));
            g_ca_missing_logged = 1u;
        }
        return NULL;
    }
    /* altcp_tls_create_config_client rejects the WHOLE bundle if mbedtls_x509_crt_parse
     * reports any failed cert (its check is `ret != 0`). A general trust store
     * (Mozilla) contains roots using curves/algorithms this trimmed mbedTLS build
     * omits, so a few always fail to parse. Filtering to the parseable certs
     * loses nothing — a chain to an unparseable root is unverifiable either way —
     * and gives the create a clean bundle. */
    uint32_t filtered_len = 0u;
    uint8_t* filtered = net_stack_filter_ca_pem(g_ca_bytes, &filtered_len);
    const uint8_t* ca;
    uint32_t ca_len;
    if (filtered != NULL && filtered_len > 1u) {
        /* The filtered copy is self-contained; free the raw bundle now so its
         * pages are available for the (memory-heavy) parse that follows.
         * g_ca_bytes is only needed to build the config this once. */
        free(g_ca_bytes);
        g_ca_bytes = NULL;
        g_ca_len = 0u;
        ca = filtered;
        ca_len = filtered_len;
    } else {
        ca = g_ca_bytes;
        ca_len = g_ca_len;
    }
    g_tls_config = altcp_tls_create_config_client(ca, ca_len);
    if (g_tls_config == NULL && g_api != NULL && g_api->console_write != NULL) {
        static const char msg[] = "[net-stack] tls: config create failed\n";
        g_api->console_write(msg, (int)(sizeof(msg) - 1));
    }
    if (filtered != NULL) {
        free(filtered); /* mbedtls_x509_crt_parse copied the certs into the config */
    }
    if (g_tls_config == NULL) {
        g_tls_config_failed = 1u;
    } else if (g_api != NULL && g_api->console_write != NULL) {
        static const char msg[] = "[net-stack] tls client config ready\n";
        g_api->console_write(msg, (int)(sizeof(msg) - 1));
    }
    return g_tls_config;
}

static int32_t net_stack_pcb_open(net_socket_t* socket, uint32_t open_flags) {
    if (socket == NULL) {
        return WASMOS_ERR_NET_INVALID;
    }
    /* A packet socket carries whole ethernet frames and has no lwIP protocol
     * control block: nothing above the link layer owns it. It is usable the
     * moment it is open -- there is no address to bind and no peer to connect
     * to -- so it goes straight to BOUND rather than waiting for either. */
    if (socket->family == NET_SOCKET_AF_PACKET) {
        if (socket->type != NET_SOCKET_RAW) {
            return WASMOS_ERR_NET_INVALID;
        }
        socket->pcb = NULL;
        socket->state = NET_SOCKET_BOUND;
        return WASMOS_ERR_NONE;
    }
    if (socket->family != NET_SOCKET_AF_INET) {
        return WASMOS_ERR_NET_INVALID;
    }
    if (socket->type == NET_SOCKET_DGRAM) {
        socket->pcb = udp_new_ip_type(IPADDR_TYPE_V4);
        if (socket->pcb != NULL) {
            udp_recv((struct udp_pcb*)socket->pcb, net_stack_udp_recv, socket);
        }
    } else if (socket->type == NET_SOCKET_STREAM) {
        if (open_flags & NET_SOCKET_OPEN_FLAG_TLS) {
            /* TLS stream: same altcp_* socket path, but the pcb is a TLS layer
             * over TCP. The handshake is driven by the connect/recv/sent
             * callbacks the CONNECT handler attaches, exactly as for plain TCP. */
            struct altcp_tls_config* cfg = net_stack_ensure_tls_config();
            if (cfg == NULL) {
                return WASMOS_ERR_NET_NOT_READY;
            }
            /* A hostname is mandatory: VERIFY_REQUIRED checks the chain but NOT
             * the name without one, which leaves a MITM hole. Refuse a TLS open
             * with no SNI. */
            if (socket->sni_len == 0u) {
                return WASMOS_ERR_NET_INVALID;
            }
            socket->pcb = altcp_tls_new(cfg, IPADDR_TYPE_V4);
            socket->tls = 1u;
            if (socket->pcb != NULL) {
                /* Set the SNI extension AND the name checked against the server
                 * cert CN/SAN. altcp_tls_new has already run mbedtls_ssl_setup, so
                 * the ssl_context is live; this must happen before altcp_connect
                 * (the CONNECT handler) starts the handshake. */
                mbedtls_ssl_context* ssl =
                    (mbedtls_ssl_context*)altcp_tls_context((struct altcp_pcb*)socket->pcb);
                if (ssl == NULL || mbedtls_ssl_set_hostname(ssl, (const char*)socket->sni) != 0) {
                    (void)altcp_close((struct altcp_pcb*)socket->pcb);
                    socket->pcb = NULL;
                    return WASMOS_ERR_NET_NO_MEM;
                }
            }
        } else {
            socket->pcb = altcp_tcp_new_ip_type(IPADDR_TYPE_V4);
        }
    }
    return socket->pcb != NULL ? WASMOS_ERR_NONE : WASMOS_ERR_NET_NO_MEM;
}

static int32_t net_stack_pcb_bind(net_socket_t* socket, uint16_t port, uint32_t addr_v4) {
    ip_addr_t address;
    err_t err;
    if (socket == NULL || socket->pcb == NULL) {
        return WASMOS_ERR_NET_INVALID;
    }
    ip_addr_set_ip4_u32(&address, addr_v4);
    if (socket->type == NET_SOCKET_DGRAM) {
        err = udp_bind((struct udp_pcb*)socket->pcb, &address, port);
    } else {
        err = altcp_bind((struct altcp_pcb*)socket->pcb, &address, port);
    }
    return err == ERR_OK ? WASMOS_ERR_NONE : WASMOS_ERR_NET_ADDR_IN_USE;
}

static int32_t net_stack_pcb_connect(net_socket_t* socket, uint16_t port, uint32_t addr_v4) {
    ip_addr_t address;
    err_t err;
    if (socket == NULL || socket->pcb == NULL) {
        return WASMOS_ERR_NET_INVALID;
    }
    ip_addr_set_ip4_u32(&address, addr_v4);
    if (socket->type == NET_SOCKET_DGRAM) {
        err = udp_connect((struct udp_pcb*)socket->pcb, &address, port);
        return err == ERR_OK ? WASMOS_ERR_NONE : WASMOS_ERR_NET_IO_ERROR;
    }
    /* TCP: install the per-socket callbacks and start the handshake. The reply
     * is deferred (WASMOS_ERR_NET_WOULD_BLOCK) and delivered from the connected or
     * error callback once the SYN exchange resolves. */
    struct altcp_pcb* pcb = (struct altcp_pcb*)socket->pcb;
    altcp_arg(pcb, socket);
    altcp_recv(pcb, net_stack_tcp_recv);
    altcp_sent(pcb, net_stack_tcp_sent);
    altcp_err(pcb, net_stack_tcp_err);
    err = altcp_connect(pcb, &address, port, net_stack_tcp_connected);
    return err == ERR_OK ? WASMOS_ERR_NET_WOULD_BLOCK : WASMOS_ERR_NET_IO_ERROR;
}

static void net_stack_pcb_close(net_socket_t* socket) {
    if (socket == NULL || socket->pcb == NULL) {
        return;
    }
    if (socket->type == NET_SOCKET_DGRAM) {
        udp_remove((struct udp_pcb*)socket->pcb);
    } else if (socket->state == NET_SOCKET_LISTENING) {
        /* A listen pcb has an accept callback, not recv/sent/err. */
        struct altcp_pcb* pcb = (struct altcp_pcb*)socket->pcb;
        altcp_arg(pcb, NULL);
        altcp_accept(pcb, NULL);
        (void)altcp_close(pcb);
    } else {
        /* Detach callbacks before closing: altcp_close may keep the pcb alive to
         * flush pending data / linger in TIME_WAIT, and the net_socket_t is
         * freed right after this. A late callback must never touch it. */
        struct altcp_pcb* pcb = (struct altcp_pcb*)socket->pcb;
        altcp_arg(pcb, NULL);
        altcp_recv(pcb, NULL);
        altcp_sent(pcb, NULL);
        altcp_err(pcb, NULL);
        if (altcp_close(pcb) != ERR_OK) {
            altcp_abort(pcb);
        }
    }
    socket->pcb = NULL;
}

/* Passive-open: turn a bound stream pcb into a listening pcb and install the
 * accept callback. altcp_listen swaps the inner pcb for a listen pcb, keeping
 * the same altcp wrapper. */
static int32_t net_stack_pcb_listen(net_socket_t* socket) {
    struct altcp_pcb* lpcb;
    if (socket == NULL || socket->pcb == NULL || socket->type != NET_SOCKET_STREAM) {
        return WASMOS_ERR_NET_INVALID;
    }
    lpcb = altcp_listen((struct altcp_pcb*)socket->pcb);
    if (lpcb == NULL) {
        return WASMOS_ERR_NET_NO_MEM;
    }
    socket->pcb = lpcb;
    altcp_arg(lpcb, socket);
    altcp_accept(lpcb, net_stack_tcp_accept);
    return WASMOS_ERR_NONE;
}

/* Lets the process owning `client_endpoint` ring the TX doorbell. Idempotent:
 * a process with several sockets holds one grant. Returns 0, or the kernel's
 * code (WASMOS_NOENT once the client's endpoint is gone, WASMOS_FULL at the
 * per-endpoint grant quota). */
static int32_t net_stack_grant_tx_doorbell(uint32_t client_endpoint) {
    return g_api->ipc_notify_grant(g_api->sched_current_pid(), g_tx_doorbell, client_endpoint);
}

/* Moves what a socket's TX ring holds into its transport; the ring type selects
 * the drain, and each drain ignores a socket in a state it cannot send from. */
static void net_stack_drain_socket_tx(net_socket_t* socket) {
    if (socket->family == NET_SOCKET_AF_PACKET) {
        net_stack_drain_packet_tx(socket);
    } else if (socket->type == NET_SOCKET_DGRAM) {
        net_stack_drain_udp_tx(socket);
    } else if (socket->type == NET_SOCKET_STREAM) {
        net_stack_drain_tcp_tx(socket);
    }
}

/* Takes the TX doorbell and, when it was rung, drains every socket whose TX
 * ring holds bytes. The take comes first: a ring that lands during the drain
 * raises the doorbell again, so the next turn drains what it announced. One
 * doorbell serves every client, so a ring names no socket. */
static void net_stack_take_tx_doorbell(void) {
    if (g_api->ipc_notification_take(g_api->sched_current_pid(), g_tx_doorbell) <= 0) {
        return;
    }
    for (uint32_t i = 0u; i < NET_SOCKET_MAX; ++i) {
        net_socket_t* socket = &g_socket_pool.sockets[i];
        if (socket->state == NET_SOCKET_LINGER) {
            (void)net_stack_linger_step(socket);
        } else if (socket->state != NET_SOCKET_FREE && !wasmos_ringbuf_is_empty(&socket->tx_ring)) {
            net_stack_drain_socket_tx(socket);
        }
    }
}

static void net_stack_handle_open(const nd_ipc_message_t* request) {
    net_socket_open_descriptor_v1_t* descriptor;
    void* tx_base;
    void* rx_base;
    uint32_t socket_id = 0u;
    uint32_t tx_borrow_id;
    uint32_t rx_borrow_id;
    uint32_t open_flags = 0u;
    int32_t status;

    if (g_api == NULL || g_api->xfer_buffer_map_borrowed == NULL ||
        g_api->xfer_buffer_unmap_borrowed == NULL || request->arg2 != sizeof(*descriptor)) {
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    /* Granted before the socket exists: a grant left by an open that fails
     * below is the same one the client's next open needs, and goes with its
     * process. */
    status = net_stack_grant_tx_doorbell(request->source);
    if (status != 0) {
        net_stack_reply_error(request, status);
        return;
    }
    descriptor = (net_socket_open_descriptor_v1_t*)g_api->xfer_buffer_map_borrowed(
        ND_BUFFER_KIND_XFER, request->arg0, request->arg1);
    if (descriptor == NULL) {
        net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
        return;
    }
    if ((descriptor->family != NET_SOCKET_AF_INET &&
         !(descriptor->family == NET_SOCKET_AF_PACKET && descriptor->type == NET_SOCKET_RAW)) ||
        descriptor->tx_bytes == 0u || descriptor->rx_bytes == 0u) {
        (void)g_api->xfer_buffer_unmap_borrowed(request->arg1);
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    /* TODO(#555): tx_bytes and rx_bytes are the client's claim; neither ring is
     * checked against what was lent (xfer_buffer_borrowed_size).
     * Capture the socket-open flags (e.g. NET_SOCKET_OPEN_FLAG_TLS) before the
     * descriptor buffer is unmapped below; pcb creation consumes them. */
    open_flags = descriptor->flags;
    tx_base = g_api->xfer_buffer_map_borrowed(
        ND_BUFFER_KIND_XFER, descriptor->tx_buffer_id, descriptor->tx_borrow_id);
    rx_base = g_api->xfer_buffer_map_borrowed(
        ND_BUFFER_KIND_XFER, descriptor->rx_buffer_id, descriptor->rx_borrow_id);
    tx_borrow_id = descriptor->tx_borrow_id;
    rx_borrow_id = descriptor->rx_borrow_id;
    if (tx_base == NULL || rx_base == NULL) {
        if (tx_base != NULL) {
            (void)g_api->xfer_buffer_unmap_borrowed(tx_borrow_id);
        }
        if (rx_base != NULL) {
            (void)g_api->xfer_buffer_unmap_borrowed(rx_borrow_id);
        }
        (void)g_api->xfer_buffer_unmap_borrowed(request->arg1);
        net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
        return;
    }
    status =
        net_socket_open(&g_socket_pool, request->source, descriptor, tx_base, rx_base, &socket_id);
    (void)g_api->xfer_buffer_unmap_borrowed(request->arg1);
    if (status != WASMOS_ERR_NONE) {
        (void)g_api->xfer_buffer_unmap_borrowed(tx_borrow_id);
        (void)g_api->xfer_buffer_unmap_borrowed(rx_borrow_id);
        net_stack_reply_error(request, status);
        return;
    }
    status = net_stack_pcb_open(&g_socket_pool.sockets[socket_id], open_flags);
    if (status != WASMOS_ERR_NONE) {
        (void)net_socket_close(&g_socket_pool, request->source, socket_id);
        (void)g_api->xfer_buffer_unmap_borrowed(tx_borrow_id);
        (void)g_api->xfer_buffer_unmap_borrowed(rx_borrow_id);
        net_stack_reply_error(request, status);
        return;
    }
    net_stack_send_reply(request, NET_IPC_RESP, (int32_t)socket_id, g_tx_doorbell, 0u, 0u);
}

/* Post an accept slot on a listening socket. Mirrors handle_open (client-owned
 * TX/RX rings arrive in a descriptor), but the descriptor is in arg1..arg3
 * (arg0 selects the listener) and the created socket has no pcb yet: it waits in
 * NET_SOCKET_ACCEPTING until net_stack_tcp_accept pairs it with a connection and
 * answers this request with the accepted socket id. */
static void net_stack_handle_accept(const nd_ipc_message_t* request) {
    net_socket_open_descriptor_v1_t* descriptor;
    net_socket_t* listener;
    net_socket_t* slot;
    void* tx_base;
    void* rx_base;
    uint32_t socket_id = 0u;
    uint32_t tx_borrow_id;
    uint32_t rx_borrow_id;
    int32_t status;

    if (g_api == NULL || g_api->xfer_buffer_map_borrowed == NULL ||
        g_api->xfer_buffer_unmap_borrowed == NULL || request->arg3 != sizeof(*descriptor)) {
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    if (request->arg0 >= NET_SOCKET_MAX) {
        net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
        return;
    }
    listener = &g_socket_pool.sockets[request->arg0];
    if (listener->owner_endpoint != request->source || listener->type != NET_SOCKET_STREAM ||
        listener->state != NET_SOCKET_LISTENING) {
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    status = net_stack_grant_tx_doorbell(request->source);
    if (status != 0) {
        net_stack_reply_error(request, status);
        return;
    }
    descriptor = (net_socket_open_descriptor_v1_t*)g_api->xfer_buffer_map_borrowed(
        ND_BUFFER_KIND_XFER, request->arg1, request->arg2);
    if (descriptor == NULL) {
        net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
        return;
    }
    if (descriptor->family != NET_SOCKET_AF_INET || descriptor->type != NET_SOCKET_STREAM ||
        descriptor->tx_bytes == 0u || descriptor->rx_bytes == 0u) {
        (void)g_api->xfer_buffer_unmap_borrowed(request->arg2);
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    tx_base = g_api->xfer_buffer_map_borrowed(
        ND_BUFFER_KIND_XFER, descriptor->tx_buffer_id, descriptor->tx_borrow_id);
    rx_base = g_api->xfer_buffer_map_borrowed(
        ND_BUFFER_KIND_XFER, descriptor->rx_buffer_id, descriptor->rx_borrow_id);
    tx_borrow_id = descriptor->tx_borrow_id;
    rx_borrow_id = descriptor->rx_borrow_id;
    if (tx_base == NULL || rx_base == NULL) {
        if (tx_base != NULL) {
            (void)g_api->xfer_buffer_unmap_borrowed(tx_borrow_id);
        }
        if (rx_base != NULL) {
            (void)g_api->xfer_buffer_unmap_borrowed(rx_borrow_id);
        }
        (void)g_api->xfer_buffer_unmap_borrowed(request->arg2);
        net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
        return;
    }
    status =
        net_socket_open(&g_socket_pool, request->source, descriptor, tx_base, rx_base, &socket_id);
    (void)g_api->xfer_buffer_unmap_borrowed(request->arg2);
    if (status != WASMOS_ERR_NONE) {
        (void)g_api->xfer_buffer_unmap_borrowed(tx_borrow_id);
        (void)g_api->xfer_buffer_unmap_borrowed(rx_borrow_id);
        net_stack_reply_error(request, status);
        return;
    }
    slot = &g_socket_pool.sockets[socket_id];
    slot->state = NET_SOCKET_ACCEPTING;
    slot->accept_listener_id = request->arg0;
    slot->connect_request_id = request->request_id;
    slot->connect_pending = 1u;
    /* Reply deferred to net_stack_tcp_accept once a connection arrives. */
}

/* Interface-address control plane (the `ip` tool). Each operation selects its
 * target by interface index; the default interface is only for route choice. */
static int32_t net_stack_active_index(void) {
    if (g_active_ifc == NULL) {
        return -1;
    }
    return (int32_t)(g_active_ifc - g_interfaces);
}

static void net_stack_handle_ifaddr_add(const nd_ipc_message_t* request) {
    net_interface_slot_t* interface;
    net_ifaddr_record_v1_t* rec;
    ip4_addr_t ip;
    ip4_addr_t mask;
    ip4_addr_t gw;
    if (g_api == NULL || g_api->xfer_buffer_map_borrowed == NULL ||
        g_api->xfer_buffer_unmap_borrowed == NULL || request->arg2 != sizeof(*rec)) {
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    rec = (net_ifaddr_record_v1_t*)g_api->xfer_buffer_map_borrowed(
        ND_BUFFER_KIND_XFER, request->arg0, request->arg1);
    if (rec == NULL) {
        net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
        return;
    }
    if (rec->version != NET_IFADDR_RECORD_VERSION) {
        (void)g_api->xfer_buffer_unmap_borrowed(request->arg1);
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    interface = net_stack_interface_from_index(rec->if_index);
    if (interface == NULL || !interface->netif_installed) {
        (void)g_api->xfer_buffer_unmap_borrowed(request->arg1);
        net_stack_reply_error(request, WASMOS_ERR_NET_NOT_READY);
        return;
    }
    ip4_addr_set_u32(&ip, rec->addr_v4);
    ip4_addr_set_u32(&mask, rec->netmask_v4);
    ip4_addr_set_u32(&gw, rec->gateway_v4);
    /* A manual address stops any DHCP client so the two do not fight. */
    if (interface->dhcp_active) {
        dhcp_stop(&interface->netif);
        interface->dhcp_active = 0u;
    }
    netif_set_addr(&interface->netif, &ip, &mask, &gw);
    (void)g_api->xfer_buffer_unmap_borrowed(request->arg1);
    net_stack_send_reply(request, NET_IPC_RESP, WASMOS_ERR_NONE, 0u, 0u, 0u);
}

static void net_stack_handle_if_set_state(const nd_ipc_message_t* request) {
    net_interface_slot_t* interface;
    /* arg0 = if_index, arg1 = 1 (up) / 0 (down). Administrative state only;
     * link state is driven by the driver's LINK_NOTIFY, not this. */
    interface = net_stack_interface_from_index(request->arg0);
    if (interface == NULL || !interface->netif_installed) {
        net_stack_reply_error(request, WASMOS_ERR_NET_NOT_READY);
        return;
    }
    if (request->arg1 != 0u) {
        netif_set_up(&interface->netif);
    } else {
        netif_set_down(&interface->netif);
    }
    net_stack_send_reply(request, NET_IPC_RESP, WASMOS_ERR_NONE, 0u, 0u, 0u);
}

static void net_stack_handle_ifaddr_del(const nd_ipc_message_t* request) {
    net_interface_slot_t* interface;
    ip4_addr_t zero;
    interface = net_stack_interface_from_index(request->arg0);
    if (interface == NULL || !interface->netif_installed) {
        net_stack_reply_error(request, WASMOS_ERR_NET_NOT_READY);
        return;
    }
    if (interface->dhcp_active) {
        dhcp_stop(&interface->netif);
        interface->dhcp_active = 0u;
    }
    ip4_addr_set_zero(&zero);
    netif_set_addr(&interface->netif, &zero, &zero, &zero);
    interface->addr_ready = 0u;
    net_stack_send_reply(request, NET_IPC_RESP, WASMOS_ERR_NONE, 0u, 0u, 0u);
}

static void net_stack_handle_dhcp_set(const nd_ipc_message_t* request) {
    net_interface_slot_t* interface;
    /* arg0 = if_index, arg1 = 1 (start) / 0 (stop). */
    interface = net_stack_interface_from_index(request->arg0);
    if (interface == NULL || !interface->netif_installed) {
        net_stack_reply_error(request, WASMOS_ERR_NET_NOT_READY);
        return;
    }
    if (request->arg1 != 0u) {
        ip4_addr_t zero;
        /* Clear any static address so the fresh lease is not shadowed, then
         * (re)start the client. dhcp_start is idempotent for an active client. */
        ip4_addr_set_zero(&zero);
        netif_set_addr(&interface->netif, &zero, &zero, &zero);
        interface->addr_ready = 0u;
        if (dhcp_start(&interface->netif) != ERR_OK) {
            net_stack_reply_error(request, WASMOS_ERR_NET_IO_ERROR);
            return;
        }
        interface->dhcp_active = 1u;
        interface->dhcp_started_tick = g_api->sched_ticks != NULL ? g_api->sched_ticks() : 0u;
        interface->dhcp_timeout_logged = 0u;
    } else {
        if (interface->dhcp_active) {
            dhcp_stop(&interface->netif);
            interface->dhcp_active = 0u;
        }
    }
    net_stack_send_reply(request, NET_IPC_RESP, WASMOS_ERR_NONE, 0u, 0u, 0u);
}

/* arg0 = count (0..NET_IFCFG_MAX_DNS), arg1/arg2 = server IPv4 network-order
 * words. Replaces the whole resolver list; count=0 clears it. Also mirrors the
 * choice onto the active interface so a later DHCP renew re-applies it. */
static void net_stack_handle_dns_set(const nd_ipc_message_t* request) {
    uint32_t count = request->arg0;
    uint32_t i;
    if (count > NET_IFCFG_MAX_DNS) {
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    for (i = 0u; i < NET_IFCFG_MAX_DNS; ++i) {
        uint32_t word = (i == 0u) ? request->arg1 : request->arg2;
        ip_addr_t server;
        if (i < count) {
            IP_ADDR4(&server,
                     word & 0xFFu,
                     (word >> 8) & 0xFFu,
                     (word >> 16) & 0xFFu,
                     (word >> 24) & 0xFFu);
        } else {
            IP_ADDR4(&server, 0u, 0u, 0u, 0u); /* clear the slot */
        }
        dns_setserver((uint8_t)i, &server);
    }
    if (g_active_ifc != NULL) {
        g_active_ifc->cfg_dns_count = (uint8_t)count;
        for (i = 0u; i < count && i < NET_IFCFG_MAX_DNS; ++i) {
            uint32_t word = (i == 0u) ? request->arg1 : request->arg2;
            g_active_ifc->cfg_dns[i][0] = (uint8_t)(word & 0xFFu);
            g_active_ifc->cfg_dns[i][1] = (uint8_t)((word >> 8) & 0xFFu);
            g_active_ifc->cfg_dns[i][2] = (uint8_t)((word >> 16) & 0xFFu);
            g_active_ifc->cfg_dns[i][3] = (uint8_t)((word >> 24) & 0xFFu);
        }
    }
    net_stack_send_reply(request, NET_IPC_RESP, WASMOS_ERR_NONE, 0u, 0u, 0u);
}

/* RESP arg1 = count, arg2/arg3 = server IPv4 network-order words. */
static void net_stack_handle_dns_list(const nd_ipc_message_t* request) {
    uint32_t words[NET_IFCFG_MAX_DNS] = {0u, 0u};
    uint32_t count = 0u;
    uint32_t i;
    for (i = 0u; i < NET_IFCFG_MAX_DNS; ++i) {
        const ip_addr_t* s = dns_getserver((uint8_t)i);
        uint32_t word = (s != NULL) ? ip4_addr_get_u32(ip_2_ip4(s)) : 0u;
        if (word != 0u && count < NET_IFCFG_MAX_DNS) {
            words[count++] = word;
        }
    }
    net_stack_send_reply(request, NET_IPC_RESP, WASMOS_ERR_NONE, count, words[0], words[1]);
}

/* Deferred DNS resolutions in flight. A slot survives until dns_gethostbyname's
 * callback fires (from dns_tmr via sys_check_timeouts in the main loop). */
#define NET_STACK_DNS_PENDING_MAX 8u
#define NET_STACK_DNS_HOSTNAME_MAX 256u
typedef struct {
    uint8_t in_use;
    uint32_t source;
    uint32_t request_id;
} net_dns_pending_t;
static net_dns_pending_t g_dns_pending[NET_STACK_DNS_PENDING_MAX];

static net_dns_pending_t* net_stack_dns_pending_alloc(uint32_t source, uint32_t request_id) {
    for (uint32_t i = 0u; i < NET_STACK_DNS_PENDING_MAX; ++i) {
        if (!g_dns_pending[i].in_use) {
            g_dns_pending[i].in_use = 1u;
            g_dns_pending[i].source = source;
            g_dns_pending[i].request_id = request_id;
            return &g_dns_pending[i];
        }
    }
    return NULL;
}

/* Reply to the original requester whose reply was deferred. */
static void net_stack_dns_reply(const net_dns_pending_t* slot, uint32_t type, int32_t status,
                                uint32_t addr_no) {
    nd_ipc_message_t stub;
    for (uint32_t i = 0u; i < sizeof(stub); ++i) {
        ((uint8_t*)&stub)[i] = 0u;
    }
    stub.source = slot->source;
    stub.request_id = slot->request_id;
    net_stack_send_reply(&stub, type, status, addr_no, 0u, 0u);
}

/* lwIP DNS completion: ipaddr == NULL means not found / timeout. */
static void net_stack_dns_found(const char* name, const ip_addr_t* ipaddr, void* arg) {
    net_dns_pending_t* slot = (net_dns_pending_t*)arg;
    (void)name;
    if (slot == NULL || !slot->in_use) {
        return;
    }
    if (ipaddr != NULL) {
        net_stack_dns_reply(
            slot, NET_IPC_RESP, WASMOS_ERR_NONE, ip4_addr_get_u32(ip_2_ip4(ipaddr)));
    } else {
        net_stack_dns_reply(slot, NET_IPC_ERROR, WASMOS_ERR_NET_TIMEOUT, 0u);
    }
    slot->in_use = 0u;
}

/* arg0 = name buffer_id, arg1 = borrow_id, arg2 = name length. The reply is
 * deferred (RESP arg1 = resolved IPv4 network-order word) unless the name is
 * already cached, in which case it is answered immediately. */
static void net_stack_handle_resolve(const nd_ipc_message_t* request) {
    void* name_base;
    char hostname[NET_STACK_DNS_HOSTNAME_MAX];
    uint32_t len = request->arg2;
    ip_addr_t addr;
    err_t err;
    net_dns_pending_t* slot;
    uint32_t i;

    if (g_api == NULL || g_api->xfer_buffer_map_borrowed == NULL ||
        g_api->xfer_buffer_unmap_borrowed == NULL || len == 0u ||
        len >= NET_STACK_DNS_HOSTNAME_MAX) {
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    name_base = g_api->xfer_buffer_map_borrowed(ND_BUFFER_KIND_XFER, request->arg0, request->arg1);
    if (name_base == NULL) {
        net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
        return;
    }
    for (i = 0u; i < len; ++i) {
        hostname[i] = ((const char*)name_base)[i];
    }
    hostname[len] = '\0';
    (void)g_api->xfer_buffer_unmap_borrowed(request->arg1);

    slot = net_stack_dns_pending_alloc(request->source, request->request_id);
    if (slot == NULL) {
        net_stack_reply_error(request, WASMOS_ERR_NET_QUEUE_FULL);
        return;
    }
    err = dns_gethostbyname(hostname, &addr, net_stack_dns_found, slot);
    if (err == ERR_OK) {
        slot->in_use = 0u; /* cached: answer now */
        net_stack_send_reply(
            request, NET_IPC_RESP, WASMOS_ERR_NONE, ip4_addr_get_u32(ip_2_ip4(&addr)), 0u, 0u);
    } else if (err == ERR_INPROGRESS) {
        /* Deferred: net_stack_dns_found() answers when the query completes. */
    } else {
        slot->in_use = 0u;
        net_stack_reply_error(request, WASMOS_ERR_NET_IO_ERROR);
    }
}

/* NET_IPC_IFADDR_LIST: fill the caller's buffer with one net_ifaddr_record_v1_t
 * per in-use interface slot.  arg0 = the client's buffer_id, arg1 = the borrow
 * it granted this service, arg2 = the buffer's byte capacity (which also caps
 * how many records are written; the excess is not reported).
 *
 * The success reply overloads the status word: arg0 carries the RECORD COUNT,
 * not WASMOS_ERR_NONE.  A client therefore reads arg0 as a count and must treat
 * only a negative arg0 as a failure.  An interface with no netif installed still
 * gets a record, with its three address words zero. */
static void net_stack_handle_ifaddr_list(const nd_ipc_message_t* request) {
    net_ifaddr_record_v1_t* out;
    uint32_t capacity;
    uint32_t count = 0u;
    if (g_api == NULL || g_api->xfer_buffer_map_borrowed == NULL ||
        g_api->xfer_buffer_unmap_borrowed == NULL || request->arg2 < sizeof(*out)) {
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        return;
    }
    out = (net_ifaddr_record_v1_t*)g_api->xfer_buffer_map_borrowed(
        ND_BUFFER_KIND_XFER, request->arg0, request->arg1);
    if (out == NULL) {
        net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
        return;
    }
    capacity = request->arg2 / (uint32_t)sizeof(*out);
    for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES && count < capacity; ++i) {
        if (!g_interfaces[i].in_use) {
            continue;
        }
        out[count].version = NET_IFADDR_RECORD_VERSION;
        out[count].if_index = i;
        out[count].flags = g_interfaces[i].link_up ? NET_IFADDR_FLAG_LINK_UP : 0u;
        if (g_interfaces[i].netif_installed) {
            if (netif_is_up(&g_interfaces[i].netif)) {
                out[count].flags |= NET_IFADDR_FLAG_ADMIN_UP;
            }
            if (g_interfaces[i].dhcp_active) {
                out[count].flags |= NET_IFADDR_FLAG_DHCP;
            }
            out[count].addr_v4 = ip4_addr_get_u32(ip_2_ip4(&g_interfaces[i].netif.ip_addr));
            out[count].netmask_v4 = ip4_addr_get_u32(ip_2_ip4(&g_interfaces[i].netif.netmask));
            out[count].gateway_v4 = ip4_addr_get_u32(ip_2_ip4(&g_interfaces[i].netif.gw));
        } else {
            out[count].addr_v4 = 0u;
            out[count].netmask_v4 = 0u;
            out[count].gateway_v4 = 0u;
        }
        count++;
    }
    (void)g_api->xfer_buffer_unmap_borrowed(request->arg1);
    net_stack_send_reply(request, NET_IPC_RESP, (int32_t)count, 0u, 0u, 0u);
}

static void net_stack_dispatch(const nd_ipc_message_t* request) {
    net_interface_slot_t* interface;
    int32_t status;
    if (request == NULL || request->source == 0u || request->source == 0xFFFFFFFFu) {
        return;
    }

    /* Driver replies and notification hints share this endpoint with socket
     * traffic. Keep them asynchronous: a blocking receive here could consume
     * and lose a socket request queued behind a netdrv reply. */
    interface = net_stack_interface_from_endpoint(request->source);
    if (interface != NULL) {
        if (request->type == NETDRV_IPC_RX_FRAME_NOTIFY) {
            net_stack_start_rx_poll(interface, 1u);
            return;
        }
        if (request->request_id == NET_STACK_RX_POLL_REQUEST_ID) {
            interface->rx_pending = 0u;
            if (request->type == NETDRV_IPC_RESP) {
                net_stack_deliver_rx(interface, request->arg0);
                /* Drain frames that the driver already queued without waiting
                 * for another notification. Empty responses wait for the
                 * timer cadence below, avoiding a request/reply spin loop. */
                if (request->arg1 != 0u)
                    net_stack_start_rx_poll(interface, 1u);
            }
            return;
        }
        if (request->request_id >= NET_STACK_TX_REQUEST_BASE) {
            uint32_t slot = request->request_id - NET_STACK_TX_REQUEST_BASE;
            if (slot < NET_STACK_TX_QUEUE_DEPTH)
                interface->tx_slots[slot].pending = 0u;
            return;
        }
        if (request->type == NETDRV_IPC_LINK_NOTIFY) {
            /* A link change updates the existing lwIP netif in place; it must
             * never re-add, re-register, or rebind the interface. The console
             * line reflects the netif transition and gives runtime tests an
             * observable signal without a source-text assertion. */
            if (interface->netif_ready) {
                if (request->arg0 != 0u) {
                    netif_set_link_up(&interface->netif);
                    if (g_api->console_write != NULL) {
                        static const char msg[] = "[net-stack] link up\n";
                        g_api->console_write(msg, (int)(sizeof(msg) - 1));
                    }
                    /* If the interface came up link-down and no config has been
                     * read yet, this up edge is the trigger to read it. */
                    net_stack_kick_ifcfg_load();
                } else {
                    netif_set_link_down(&interface->netif);
                    if (g_api->console_write != NULL) {
                        static const char msg[] = "[net-stack] link down\n";
                        g_api->console_write(msg, (int)(sizeof(msg) - 1));
                    }
                }
            }
            interface->link_up = request->arg0 != 0u;
            return;
        }
    }

    if (request->type == SVC_IPC_REGISTER_RESP) {
        net_stack_registered();
        return;
    }

    if (request->type == SVC_IPC_CLASS_EVENT) {
        if (request->arg0 == SVC_CLASS_EVENT_ADD) {
            net_interface_slot_t* slot = net_stack_interface_slot(request->arg2, request->arg1, 1u);
            if (g_active_ifc == NULL && slot != NULL)
                g_active_ifc = slot;
            if (slot != NULL && g_active_ifc == slot)
                g_netdrv_endpoint = request->arg2;
        } else if (request->arg0 == SVC_CLASS_EVENT_REMOVE) {
            net_stack_unbind_interface(request->arg2);
        }
        return;
    }

    switch (request->type) {
    case NET_IPC_SOCKET_OPEN:
        net_stack_handle_open(request);
        break;
    case NET_IPC_BIND:
        if (request->arg0 >= NET_SOCKET_MAX ||
            g_socket_pool.sockets[request->arg0].owner_endpoint != request->source) {
            net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
            break;
        }
        status = net_stack_pcb_bind(
            &g_socket_pool.sockets[request->arg0], (uint16_t)request->arg1, request->arg2);
        if (status == WASMOS_ERR_NONE) {
            status = net_socket_bind(&g_socket_pool,
                                     request->source,
                                     request->arg0,
                                     (uint16_t)request->arg1,
                                     request->arg2);
        }
        if (status == WASMOS_ERR_NONE) {
            net_stack_send_reply(request, NET_IPC_RESP, status, 0u, 0u, 0u);
        } else {
            net_stack_reply_error(request, status);
        }
        break;
    case NET_IPC_CONNECT: {
        net_socket_t* socket;
        if (request->arg0 >= NET_SOCKET_MAX ||
            g_socket_pool.sockets[request->arg0].owner_endpoint != request->source) {
            net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
            break;
        }
        socket = &g_socket_pool.sockets[request->arg0];
        /* Record the remote peer and advance the pool state (CONNECTING for a
         * stream socket, CONNECTED for a datagram socket). */
        status = net_socket_connect(
            &g_socket_pool, request->source, request->arg0, (uint16_t)request->arg1, request->arg2);
        if (status != WASMOS_ERR_NONE) {
            net_stack_reply_error(request, status);
            break;
        }
        /* Stash the request id so a deferred TCP reply can find it. */
        socket->connect_request_id = request->request_id;
        socket->connect_pending = 1u;
        status = net_stack_pcb_connect(socket, (uint16_t)request->arg1, request->arg2);
        if (status == WASMOS_ERR_NET_WOULD_BLOCK) {
            /* TCP handshake in flight: reply deferred to tcp_connected/tcp_err. */
            break;
        }
        socket->connect_pending = 0u;
        if (status == WASMOS_ERR_NONE) {
            net_stack_send_reply(request, NET_IPC_RESP, status, 0u, 0u, 0u);
        } else {
            net_stack_reply_error(request, status);
        }
        break;
    }
    case NET_IPC_LISTEN:
        if (request->arg0 >= NET_SOCKET_MAX ||
            g_socket_pool.sockets[request->arg0].owner_endpoint != request->source) {
            net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
            break;
        }
        /* net_socket_listen validates a BOUND stream socket and advances the
         * pool state; roll it back if the lwIP listen pcb cannot be created. */
        status = net_socket_listen(&g_socket_pool, request->source, request->arg0);
        if (status == WASMOS_ERR_NONE) {
            status = net_stack_pcb_listen(&g_socket_pool.sockets[request->arg0]);
            if (status != WASMOS_ERR_NONE) {
                g_socket_pool.sockets[request->arg0].state = NET_SOCKET_BOUND;
            }
        }
        if (status == WASMOS_ERR_NONE) {
            net_stack_send_reply(request, NET_IPC_RESP, status, 0u, 0u, 0u);
        } else {
            net_stack_reply_error(request, status);
        }
        break;
    case NET_IPC_ACCEPT:
        net_stack_handle_accept(request);
        break;
    case NET_IPC_CLOSE:
        /* arg0 = socket id, arg1 = the TX ring's write index at the close.
         * A lingering socket is net-stack's: no client may name it. */
        if (request->arg0 >= NET_SOCKET_MAX ||
            g_socket_pool.sockets[request->arg0].state == NET_SOCKET_LINGER ||
            g_socket_pool.sockets[request->arg0].owner_endpoint != request->source) {
            net_stack_reply_error(request, WASMOS_ERR_NET_DENIED);
            break;
        }
        /* The client's last write and its doorbell ring may still be pending:
         * the loop takes the TX doorbell only after this queue is served, so
         * the ring is drained here. A connected stream socket lingers until
         * its stream is in lwIP and the FIN queued behind it
         * (net_stack_linger_begin); the close is answered at once either
         * way. */
        if (net_stack_linger_begin(
                &g_socket_pool.sockets[request->arg0], request->source, request->arg1)) {
            net_stack_send_reply(request, NET_IPC_RESP, WASMOS_ERR_NONE, 0u, 0u, 0u);
            break;
        }
        /* Every other socket closes at once. A record ring (UDP, packet) is
         * drained in one pass: its drain is bounded by no send buffer.
         * TODO(#1125): records beyond the driver's free TX slots are dropped
         * by that pass rather than sent once a slot frees. A stream
         * socket still connecting has sent nothing, a listener has no data
         * ring in use, and one lwIP holds a refused segment for is reset by
         * the close (tcp_close_shutdown), which drops what was drained. */
        uint32_t tx_borrow_id = g_socket_pool.sockets[request->arg0].tx_borrow_id;
        uint32_t rx_borrow_id = g_socket_pool.sockets[request->arg0].rx_borrow_id;
        net_stack_drain_socket_tx(&g_socket_pool.sockets[request->arg0]);
        net_stack_pcb_close(&g_socket_pool.sockets[request->arg0]);
        status = net_socket_close(&g_socket_pool, request->source, request->arg0);
        if (status == WASMOS_ERR_NONE) {
            (void)g_api->xfer_buffer_unmap_borrowed(tx_borrow_id);
            (void)g_api->xfer_buffer_unmap_borrowed(rx_borrow_id);
            net_stack_send_reply(request, NET_IPC_RESP, status, 0u, 0u, 0u);
        } else {
            net_stack_reply_error(request, status);
        }
        break;
    case NET_IPC_IFADDR_ADD:
        net_stack_handle_ifaddr_add(request);
        break;
    case NET_IPC_IFADDR_DEL:
        net_stack_handle_ifaddr_del(request);
        break;
    case NET_IPC_IFADDR_LIST:
        net_stack_handle_ifaddr_list(request);
        break;
    case NET_IPC_IF_SET_STATE:
        net_stack_handle_if_set_state(request);
        break;
    case NET_IPC_DHCP_SET:
        net_stack_handle_dhcp_set(request);
        break;
    case NET_IPC_DNS_SET:
        net_stack_handle_dns_set(request);
        break;
    case NET_IPC_DNS_LIST:
        net_stack_handle_dns_list(request);
        break;
    case NET_IPC_RESOLVE:
        net_stack_handle_resolve(request);
        break;
    case NET_IPC_SEND:
    case NET_IPC_RECV:
    case NET_IPC_POLL:
    case NET_IPC_STACK_CREATE:
    case NET_IPC_STACK_DESTROY:
    case NET_IPC_STACK_SELECT:
    case NET_IPC_IF_HWADDR: {
        /* The client owns the ethernet header on a packet socket, so it needs a
         * real source address to put in it. Two words rather than a descriptor
         * because six bytes fit exactly and the answer never grows. */
        net_interface_slot_t* interface = NULL;
        uint32_t lo = 0u;
        uint32_t hi = 0u;
        for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
            if (g_interfaces[i].in_use && g_interfaces[i].endpoint != 0u) {
                interface = &g_interfaces[i];
                break;
            }
        }
        if (interface == NULL) {
            net_stack_reply_error(request, WASMOS_ERR_NET_NOT_READY);
            break;
        }
        lo = (uint32_t)interface->netif.hwaddr[0] | ((uint32_t)interface->netif.hwaddr[1] << 8) |
             ((uint32_t)interface->netif.hwaddr[2] << 16) |
             ((uint32_t)interface->netif.hwaddr[3] << 24);
        hi = (uint32_t)interface->netif.hwaddr[4] | ((uint32_t)interface->netif.hwaddr[5] << 8);
        net_stack_send_reply(request, NET_IPC_RESP, (int32_t)lo, hi, 0u, 0u);
        break;
    }
    case NET_IPC_RX_NOTIFY:
        net_stack_reply_error(request, WASMOS_ERR_NET_NOT_READY);
        break;
    default:
        net_stack_reply_error(request, WASMOS_ERR_NET_INVALID);
        break;
    }
}

/* The reply endpoint has one correlated LINK_GET request plus recurring driver
 * notifications. Event-loop intent matching consumes the former before this
 * handler runs; registered notification and default paths retain the latter. */
static void net_stack_netdrv_event(void* user, const nd_ipc_message_t* request) {
    (void)user;
    net_stack_dispatch(request);
}

/* Bound the idle block by lwIP's next timer so TCP/DHCP timers still fire,
 * and by the fs channel's next deadline so the poll that expires it runs then,
 * but never longer than the empty-RX poll cadence, and never 0 (which
 * ipc_select_wait treats as "block forever"). */
static uint32_t net_stack_idle_wait_ms(void) {
    uint32_t ms = sys_timeouts_sleeptime();
    uint32_t tick = 0u;
    if (ms > NET_STACK_IDLE_WAIT_MS) {
        ms = NET_STACK_IDLE_WAIT_MS;
    }
    if (g_fs_client_ready && g_api->sched_ticks != NULL &&
        wasmos_sys_chan_client_next_deadline(&g_fs_client, &tick)) {
        int32_t left = (int32_t)(tick - g_api->sched_ticks());
        uint32_t until =
            left <= 0 ? 0u
                      : (uint32_t)(((uint64_t)(uint32_t)left * 1000u + WASMOS_SCHED_TICK_HZ - 1u) /
                                   WASMOS_SCHED_TICK_HZ);
        if (until < ms) {
            ms = until;
        }
    }
    if (ms == 0u) {
        ms = 1u;
    }
    return ms;
}

/* Service idle hook. The pump calls this on the kernel-thread stack after the
 * root coroutine yields, so blocking here suspends the thread with a valid rsp.
 * Block on the watched endpoints only when the root reported the runtime idle;
 * otherwise cooperatively yield so ready child coroutines still get scheduled. */
static void net_stack_idle(void* user) {
    (void)user;
    if (g_net_want_block && g_select_ready && g_api != NULL && g_api->ipc_select_wait != NULL) {
        uint32_t ready_ep = 0u;
        int rc;
        rc = g_api->ipc_select_wait(
            g_select_id, g_api->sched_current_pid(), &ready_ep, net_stack_idle_wait_ms());
        (void)rc;
    } else if (g_api != NULL && g_api->sched_yield != NULL) {
        g_api->sched_yield();
    }
}

/* Native async root. libsys's async_initialize is the ELF entry and invokes
 * this inside the predefined root coroutine. */
int32_t wasmos_async_main(wasmos_driver_api_t* driver_api,
                          wasmos_native_coroutine_runtime_t* runtime, void* user) {
    (void)user;

    g_api = driver_api;
    if (driver_api == NULL || driver_api->abi_magic != WASMOS_NATIVE_ABI_MAGIC ||
        driver_api->abi_version != WASMOS_NATIVE_ABI_VERSION) {
        return WASMOS_ERR_DRIVER_ABI_MISMATCH;
    }
    /* Bind the native slab allocator to the driver_api page hooks before any
     * malloc/free/calloc/realloc (mbedTLS uses these). */
    wasmos_native_heap_init(driver_api);

    /* Kick the TLS CA trust-store load. It defers until the fs
     * service endpoint is discovered by the interfaces loader on link-up, then
     * reads /boot/system/net/certificates/ca-certs.pem once. */
    g_ca_kicked = 1u;

    /* Bring up the lwIP core (raw API, NO_SYS). This allocates the static
     * memory pools sized by lwipopts.h. No netif is added yet. */
    lwip_init();
    net_socket_pool_init(&g_socket_pool);

    if (driver_api->console_write != NULL) {
        static const char msg[] = "[net-stack] lwip_init ok\n";
        driver_api->console_write(msg, (int)(sizeof(msg) - 1));
    }

    wasmos_spawn_info_t spawn_info;
    if (driver_api->spawn_info == NULL || driver_api->spawn_info(&spawn_info, NULL, 0u) != 0 ||
        spawn_info.magic != WASMOS_SPAWN_INFO_MAGIC ||
        spawn_info.version != WASMOS_SPAWN_INFO_VERSION || spawn_info.proc_endpoint == 0u) {
        return WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;
    }
    g_endpoint = driver_api->ipc_create_endpoint();
    if (g_endpoint == 0xFFFFFFFFu) {
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }

    g_control_endpoint = driver_api->ipc_create_endpoint();
    if (g_control_endpoint == 0xFFFFFFFFu) {
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }
    g_netdrv_reply_endpoint = driver_api->ipc_create_endpoint();
    if (g_netdrv_reply_endpoint == 0xFFFFFFFFu) {
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }
    if (driver_api->ipc_notification_create(&g_tx_doorbell) != 0) {
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }
    g_proc_endpoint = spawn_info.proc_endpoint;
    /* Device-manager starts bootstrap services synchronously. Release that spawn
     * before asking the process manager to service this registration: the PM
     * cannot reply while it is still waiting for this service's ready ack. */
    if (driver_api->proc_notify_ready != NULL) {
        driver_api->proc_notify_ready();
    }
    wasmos_sys_native_event_loop_init(
        &g_control_loop, driver_api, g_control_endpoint, NET_STACK_REGISTER_REQUEST_ID);
    wasmos_sys_native_event_loop_init(&g_netdrv_loop,
                                      driver_api,
                                      g_netdrv_reply_endpoint,
                                      NET_STACK_TX_REQUEST_BASE + NET_STACK_TX_QUEUE_DEPTH);
    if (wasmos_sys_native_event_register(
            &g_netdrv_loop, NETDRV_IPC_RX_FRAME_NOTIFY, net_stack_netdrv_event, NULL) != 0 ||
        wasmos_sys_native_event_register(
            &g_netdrv_loop, NETDRV_IPC_LINK_NOTIFY, net_stack_netdrv_event, NULL) != 0 ||
        wasmos_sys_native_event_set_default(&g_netdrv_loop, net_stack_netdrv_event, NULL) != 0) {
        return WASMOS_ERR_DRIVER_EVENT_LOOP;
    }
    g_control_runtime = runtime;

    /* The fs channel's client core: its doorbell is created here and watched
     * below, and fs-manager's end comes to g_control_endpoint, which the
     * control loop hands to the core through the hangup hook. A core that
     * cannot be made (no doorbell) leaves the loaders without a channel: each
     * gives up at its first turn and logs it, so the interface stays
     * unconfigured and TLS has no trust store. */
    if (wasmos_sys_native_chan_client_init(&g_fs_client, driver_api, g_control_endpoint) == 0) {
        g_fs_hangup_hook.on_hangup = net_stack_fs_hangup;
        g_fs_hangup_hook.user = NULL;
        if (wasmos_sys_native_event_loop_add_hangup_hook(&g_control_loop, &g_fs_hangup_hook) == 0) {
            g_fs_client_ready = 1u;
        }
    }
    if (!g_fs_client_ready && driver_api->console_write != NULL) {
        static const char msg[] = "[net-stack] no fs channel client\n";
        driver_api->console_write(msg, (int)(sizeof(msg) - 1));
    }

    /* Watch the three endpoints net-stack listens on, the TX doorbell and the
     * fs channel's doorbell so the idle path can block on the set rather than
     * yield-spinning; the set reports a doorbell ready until the main loop
     * takes it. A failure here is non-fatal: the loop falls back to
     * cooperative yielding. */
    if (driver_api->ipc_select_listen != NULL) {
        const uint32_t endpoints[5] = {g_endpoint,
                                       g_control_endpoint,
                                       g_netdrv_reply_endpoint,
                                       g_tx_doorbell,
                                       g_fs_client.doorbell};
        const uint32_t count = g_fs_client_ready ? 5u : 4u;
        if (driver_api->ipc_select_listen(
                driver_api->sched_current_pid(), endpoints, count, &g_select_id) == ND_IPC_OK) {
            g_select_ready = 1u;
        }
    }

    /* Drain socket requests and both native event loops before blocking. A
     * service must not assume a later readiness edge will re-signal work that
     * was already queued. */
    for (;;) {
        nd_ipc_message_t request;
        int drained = 0;
        net_stack_reap_interfaces();
        for (;;) {
            int rc = driver_api->ipc_recv(driver_api->sched_current_pid(), g_endpoint, &request);
            if (rc == ND_IPC_EMPTY) {
                break;
            }
            if (rc != ND_IPC_OK) {
                return WASMOS_ERR_DRIVER_EVENT_LOOP;
            }
            drained = 1;
            net_stack_dispatch(&request);
        }
        if (wasmos_sys_native_event_loop_poll(&g_control_loop, 8u) < 0) {
            return WASMOS_ERR_DRIVER_EVENT_LOOP;
        }
        if (wasmos_sys_native_event_loop_poll(&g_netdrv_loop, 8u) < 0) {
            return WASMOS_ERR_DRIVER_EVENT_LOOP;
        }
        net_stack_take_tx_doorbell();
        /* The fs channel's turn: take its doorbell, settle its open and its
         * completions, expire its deadlines. */
        if (g_fs_client_ready) {
            wasmos_sys_chan_client_poll(&g_fs_client);
        }
        net_stack_begin_registration();
        net_stack_try_seed_random();
        net_stack_try_discover_interfaces();
        net_stack_try_bind_interfaces();
        net_stack_try_load_ifcfg();
        net_stack_try_load_ca();
        sys_check_timeouts();
        for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
            net_interface_slot_t* interface = &g_interfaces[i];
            if (interface->in_use && interface->dhcp_active && !interface->addr_ready &&
                !interface->dhcp_timeout_logged && g_api->sched_ticks != NULL &&
                (uint32_t)(g_api->sched_ticks() - interface->dhcp_started_tick) >
                    NET_STACK_DHCP_TIMEOUT_TICKS) {
                /* Strict: no lease within the timeout leaves the interface
                 * unconfigured. lwIP keeps retrying, so a late lease still binds. */
                interface->dhcp_timeout_logged = 1u;
                if (driver_api->console_write != NULL) {
                    static const char msg[] = "[net-stack] dhcp: no lease\n";
                    driver_api->console_write(msg, (int)(sizeof(msg) - 1));
                }
            }
        }
        for (uint32_t i = 0u; i < NET_STACK_MAX_INTERFACES; ++i) {
            if (g_interfaces[i].in_use && g_interfaces[i].netif_ready) {
                net_stack_start_rx_poll(&g_interfaces[i], 0u);
            }
        }
        (void)drained;
        /* Record whether the runtime is idle (no runnable child coroutine) while
         * that is still observable accurately - the root is RUNNING here, so
         * has_ready() reflects only other coroutines. The service idle hook,
         * which runs on the kernel-thread stack after this yield, uses the flag
         * to decide whether to block on the endpoints or keep cooperating.
         * The blocking wait must NOT happen here: it would run on the coroutine
         * stack and the scheduler rejects a thread suspended with that rsp. */
        g_net_want_block = !wasmos_native_coroutine_runtime_has_ready(runtime);
        wasmos_native_coroutine_yield();
    }

    /* Not reached. */
    return 0;
}
