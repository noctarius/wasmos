/* virtio_net.c - Minimal VirtIO network WASM driver.
 * Serves the adapter-neutral netdrv protocol: one network stack attaches
 * (NETDRV_IPC_ATTACH_REQ) and frames then move between the device's virtqueues
 * and the stack's two frame rings (docs/architecture/22, "Driver Frame
 * Transport"), with link changes pushed as NETDRV_IPC_LINK_NOTIFY.
 *
 * The device is driven over the virtio 1.x PCI transport (virtio_modern.h): its
 * registers are device memory in BAR 4, granted as region 0 by the manifest's
 * [[regions]] entry, and located through the device's own capability list. */
#include <stdint.h>
#include <stdio.h>
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/ringbuf.h"
#include "wasmos/startup.h"
#include "wasmos/virtio_modern.h"
#include "wasmos/vring.h"
#include "wasmos_driver_abi.h"

/* PCI identity of a virtio-net function. 0x1AF4 is the Red Hat / virtio vendor
 * id. A transitional device reports 0x1000, a modern-only one 0x1041 (0x1040 +
 * virtio device type 1 = network); both offer the modern interface this driver
 * uses. */
#define VIRTIO_PCI_VENDOR_ID 0x1AF4u
#define VIRTIO_NET_DEV_LEGACY 0x1000u
#define VIRTIO_NET_DEV_TRANSITIONAL 0x1041u

/* The BAR holding the virtio structures, and the region the manifest grants it
 * as. QEMU places every modern structure in BAR 4; a device that does not is
 * refused by virtio_modern_probe. */
#define VIRTIO_NET_BAR 4u
#define VIRTIO_NET_REGION 0

/* virtio_net_config (virtio 1.2 §5.1.4): the MAC address, then the 16-bit link
 * status word (valid with VIRTIO_NET_F_STATUS). */
#define VIRTIO_NET_CFG_MAC_OFF 0x00u
#define VIRTIO_NET_CFG_STATUS_OFF 0x06u

/* MSI-X table entries this driver uses, one per interrupt source, so each
 * source raises its own vector; INTx gives every source one shared wire. The
 * MSI event does not name the entry that fired (TODO(#1098) at net_handle_msi). */
#define VIRTIO_NET_MSIX_ENTRY_RX 0u
#define VIRTIO_NET_MSIX_ENTRY_TX 1u
#define VIRTIO_NET_MSIX_ENTRY_CONFIG 2u
#define VIRTIO_NET_MSIX_ENTRIES 3u

/* ISR status bit 0 (virtio 1.2 §4.1.4.5): the device signalled a used buffer on
 * one of its queues. Meaningful on the INTx path only. */
#define VIRTIO_NET_ISR_QUEUE 0x01u

/* Queue indices are fixed by the virtio-net device type: queue 0 is receive,
 * queue 1 is transmit, both named from the DRIVER's point of view. */
#define VIRTIO_NET_RX_QUEUE 0u
#define VIRTIO_NET_TX_QUEUE 1u

/* virtio_net_hdr prepended to every RX/TX buffer; the device writes it on RX
 * and reads it on TX. Under VIRTIO_F_VERSION_1 it always carries num_buffers,
 * so it is 12 bytes whether or not MRG_RXBUF is negotiated (virtio 1.2
 * §5.1.6); the legacy layout without MRG_RXBUF was 10. */
#define VIRTIO_NET_HDR_LEN 12u
#define VIRTIO_NET_RX_BUF_SIZE 2048u /* hdr + up to 1514-byte Ethernet frame */
#define VIRTIO_NET_RX_BUF_COUNT 64u  /* pre-posted receive buffers */
#define VIRTIO_NET_TX_BUF_SIZE 2048u
#define VIRTIO_NET_TX_BUF_COUNT 64u /* in-flight transmit buffers */
#define VIRTIO_NET_MAX_QUEUE 256u   /* max supported queue size (desc map) */
#define VIRTIO_NET_MAX_FRAME 1514u  /* Ethernet frame w/o FCS */
#define NET_RX_POLL_INTERVAL_MS 10  /* timer-driven RX drain cadence (INTx workaround) */
/* Ring room one received frame needs: its record's length prefix and the
 * largest frame. A used buffer is taken from the device only when the stack's
 * rx ring has this much room, so a full ring leaves frames in the device. */
#define VIRTIO_NET_RX_RECORD_MAX (4u + VIRTIO_NET_MAX_FRAME)

/* Kernel delivers a routed hardware IRQ as an IPC message of this type, with
 * arg0/request_id = irq line and source = IPC_ENDPOINT_NONE (see
 * src/kernel/arch/x86_64/irq_x86_64.c). The line stays masked until irq_ack.
 * An MSI arrives as WASMOS_IPC_MSI_EVENT_TYPE instead (no ack owed; see
 * net_handle_msi for what arg0 carries); the two never both apply, because
 * binding an MSI vector sets the device's INTX_DISABLE. */

/* virtio-net feature bits this driver understands. F_MAC means the device
 * supplies a MAC address in its config region (without it the driver would have
 * to invent one); F_STATUS means the config region carries a live link-status
 * word. VIRTIO_NET_FEATURES_DRIVER is the mask offered back to the device, so a
 * bit absent here is declined even when the device advertises it -- notably
 * MRG_RXBUF, whose absence means every received frame fits one buffer.
 * VIRTIO_F_VERSION_1 is accepted by the transport itself. */
#define VIRTIO_NET_F_MAC (1u << 5)
#define VIRTIO_NET_F_STATUS (1u << 16)
#define VIRTIO_NET_FEATURES_DRIVER (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS)

/* Bit 0 of the config status word (valid only when F_STATUS was negotiated):
 * set means the link is up. VIRTIO_NET_MTU_BASELINE is the standard Ethernet
 * payload MTU reported to clients; it is the frame limit
 * (VIRTIO_NET_MAX_FRAME, 1514) less the 14-byte Ethernet header. */
#define VIRTIO_NET_S_LINK_UP 1u
#define VIRTIO_NET_MTU_BASELINE 1500u

typedef struct {
    uint8_t present;
    uint8_t ready;
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t irq;
    uint16_t vendor_id;
    uint16_t device_id;
    uint32_t device_features; /* low 32 feature bits the device offered */
    uint32_t driver_features; /* low 32 feature bits accepted */
    uint16_t status_word;
    uint8_t mac[6];
    uint8_t msix_enabled;                           /* MSI-X bound: INTx is off */
    uint32_t msix_vectors[VIRTIO_NET_MSIX_ENTRIES]; /* kernel vectors, for release */
    virtio_modern_t vm; /* the transport: where the device's structures are */
} virtio_net_device_t;

static int32_t g_endpoint = -1;
static int32_t g_pci_endpoint = -1; /* pci-bus: owns config space, programs MSI-X */
static virtio_net_device_t g_dev;
/* On the INTx path the function may still be quiesced from a previous driver's
 * end -- bus mastering off, INTx disabled -- until pci-bus answers
 * PCI_IPC_INTX_ENABLE_REQ. The request goes out from g_endpoint before the
 * service registers, and its answer is consumed by the request loop. Until then
 * frames stay in the stack's tx ring. A request that cannot be sent, or that
 * pci-bus refuses, ends the driver: the function cannot be armed, and the
 * supervisor's restart is the retry. */
#define NET_INTX_ENABLE_REQ_ID 0x7B30
static uint8_t g_function_armed = 1u;
static netdrv_stats_t g_stats;

/* One configured virtqueue: the vring core state plus the device queue index
 * (needed by the doorbell notify callback). */
typedef struct {
    vring_t vq;
    uint16_t queue_idx;
    uint8_t ready;
    uint32_t notify; /* the queue's doorbell offset in region 0 */
} virtio_net_queue_t;

static virtio_net_queue_t g_rxq; /* queue 0: device -> driver */
static virtio_net_queue_t g_txq; /* queue 1: driver -> device */

/* RX packet pool: a pinned DMA region carved into VIRTIO_NET_RX_BUF_COUNT
 * fixed-size buffers, each posted to the RX queue as a device-writable
 * descriptor. g_rx_pool is the driver's linmem view; g_rx_pool_phys the device
 * address programmed into descriptors. */
static uint8_t* g_rx_pool;
static uint64_t g_rx_pool_phys;

/* TX packet pool. Buffers are handed out from a free stack; g_tx_desc_buf maps
 * an in-flight descriptor id back to its buffer index so completed transmits
 * can be reaped and their buffers returned. */
static uint8_t* g_tx_pool;
static uint64_t g_tx_pool_phys;
static uint16_t g_tx_buf_free[VIRTIO_NET_TX_BUF_COUNT];
static uint32_t g_tx_buf_top;
static uint16_t g_tx_desc_buf[VIRTIO_NET_MAX_QUEUE];
static uint32_t g_tx_completed; /* completed transmits reaped from the used ring */

/* The attached network stack (NETDRV_IPC_ATTACH_REQ; docs/architecture/22,
 * "Driver Frame Transport"). The stack owns both rings and lent them; this
 * driver holds a READ|WRITE window on each for the attachment's life and owns
 * no shared buffer. `rx` is this driver's producer handle on the wire-to-stack
 * ring, `tx` its consumer handle on the stack-to-wire ring. The attachment ends
 * when the stack's process ends (its hangup, requested at attach) or when the
 * same process attaches again; the stack's release of the rings revokes the
 * windows by itself, and until the hangup arrives a revoked window reads as a
 * corrupt ring, which moves nothing. */
typedef struct {
    uint8_t active;
    int32_t stack_endpoint; /* the attach's sender: LINK_NOTIFY goes here */
    int32_t stack_context;  /* its process */
    int32_t stack_doorbell; /* the stack's notification endpoint, granted to us */
    int32_t rx_borrow;
    int32_t tx_borrow;
    wasmos_ringbuf_t rx;
    wasmos_ringbuf_t tx;
    uint8_t tx_broken; /* the tx ring held bytes no correct producer publishes */
} net_attachment_t;
static net_attachment_t g_att;
/* This driver's doorbell: a notification endpoint in its select set, granted to
 * the attached stack, which rings it after publishing frames onto a tx ring
 * this driver had read to the end and after freeing rx room this driver armed a
 * wait for. */
static uint32_t g_doorbell;

static int is_virtio_net_device(uint16_t vendor_id, uint16_t device_id) {
    if (vendor_id != VIRTIO_PCI_VENDOR_ID) {
        return 0;
    }
    return device_id == VIRTIO_NET_DEV_LEGACY || device_id == VIRTIO_NET_DEV_TRANSITIONAL;
}

static int parse_hex_n(const char* s, uint32_t digits, uint32_t* out) {
    uint32_t value = 0;
    if (!s || !out || digits == 0u) {
        return -1;
    }
    for (uint32_t i = 0; i < digits; ++i) {
        char ch = s[i];
        uint32_t nibble = 0;
        if (ch >= '0' && ch <= '9') {
            nibble = (uint32_t)(ch - '0');
        } else if (ch >= 'A' && ch <= 'F') {
            nibble = 10u + (uint32_t)(ch - 'A');
        } else if (ch >= 'a' && ch <= 'f') {
            nibble = 10u + (uint32_t)(ch - 'a');
        } else {
            return -1;
        }
        value = (value << 4) | nibble;
    }
    *out = value;
    return 0;
}

static const char* find_token_value(const char* args, const char* key) {
    uint32_t i = 0;
    uint32_t key_len = 0;
    if (!args || !key || key[0] == '\0') {
        return 0;
    }
    while (key[key_len] != '\0') {
        key_len++;
    }
    for (;;) {
        uint32_t j = 0;
        while (args[i] == ' ') {
            i++;
        }
        if (args[i] == '\0') {
            return 0;
        }
        while (key[j] != '\0' && args[i + j] == key[j]) {
            j++;
        }
        if (j == key_len) {
            return &args[i + key_len];
        }
        while (args[i] != '\0' && args[i] != ' ') {
            i++;
        }
    }
}

/* Startup args carry the device identity: pci=BB:SS.FF vendor= device= io= irq=
 * The driver is bound to that device and to no other. */
static int probe_virtio_net_from_startup_args(void) {
    char args[128];
    const char* pci = 0;
    const char* vendor = 0;
    const char* device = 0;
    const char* irq = 0;
    uint32_t bus = 0, slot = 0, function = 0;
    uint32_t vendor_id = 0, device_id = 0, irq_line = 0;

    if (wasmos_startup_args(args, sizeof(args)) == 0u) {
        return -1;
    }
    pci = find_token_value(args, "pci=");
    vendor = find_token_value(args, "vendor=");
    device = find_token_value(args, "device=");
    irq = find_token_value(args, "irq=");
    if (!pci || !vendor || !device || !irq) {
        return -1;
    }
    if (parse_hex_n(pci, 2u, &bus) != 0 || pci[2] != ':' || parse_hex_n(pci + 3, 2u, &slot) != 0 ||
        pci[5] != '.' || parse_hex_n(pci + 6, 2u, &function) != 0 ||
        parse_hex_n(vendor, 4u, &vendor_id) != 0 || parse_hex_n(device, 4u, &device_id) != 0 ||
        parse_hex_n(irq, 2u, &irq_line) != 0) {
        return -1;
    }
    if (!is_virtio_net_device((uint16_t)vendor_id, (uint16_t)device_id)) {
        return -1;
    }
    g_dev.present = 1u;
    g_dev.bus = (uint8_t)bus;
    g_dev.slot = (uint8_t)slot;
    g_dev.function = (uint8_t)function;
    g_dev.irq = (uint8_t)irq_line;
    g_dev.vendor_id = (uint16_t)vendor_id;
    g_dev.device_id = (uint16_t)device_id;
    return 0;
}

/* The MAC address, read as one consistent snapshot of the device-specific
 * config (a refused read must not become a plausible-looking MAC). Returns 0,
 * or -1 when the device config cannot be read. */
static int read_mac(void) {
    return virtio_modern_device_read(&g_dev.vm, VIRTIO_NET_CFG_MAC_OFF, g_dev.mac, 6u) == 0 ? 0
                                                                                            : -1;
}

static uint16_t read_status_word(void) {
    return virtio_modern_device_read16(&g_dev.vm, VIRTIO_NET_CFG_STATUS_OFF);
}

/* vring doorbell: tell the device which queue has new available buffers. */
static void virtio_net_notify(void* user) {
    virtio_net_queue_t* q = (virtio_net_queue_t*)user;
    virtio_modern_notify(&g_dev.vm, q->notify, q->queue_idx);
}

/* Configure one virtqueue: read its size, allocate a pinned, contiguous DMA
 * region for the ring, lay the vring out over it, and hand it to the device
 * bound to its own MSI-X entry (so a completion raises a vector that names the
 * queue) when MSI-X is live. Returns the queue size on success, or -1 if the
 * queue is absent or setup fails. */
static int setup_queue(virtio_net_queue_t* q, uint16_t idx) {
    uint16_t qsize = virtio_modern_queue_size(&g_dev.vm, idx);
    if (qsize == 0u) {
        return -1; /* queue absent */
    }
    if (qsize > VIRTIO_NET_MAX_QUEUE) {
        qsize = VIRTIO_NET_MAX_QUEUE; /* a modern device accepts a smaller size */
    }

    uint64_t ring_bytes = vring_size(qsize, VIRTIO_MODERN_VRING_ALIGN);
    int32_t pages = (int32_t)((ring_bytes + 0xFFFu) / 0x1000u);

    uint64_t ring_phys = 0;
    int32_t off = wasmos_region_alloc(pages, WASMOS_REGION_CACHE_WB, &ring_phys);
    if (off < 0) {
        return -1; /* region_alloc failed (cap/window/no-linmem-window) */
    }
    /* In wasm32 a pointer is the linear-memory byte offset region_alloc returned. */
    uint8_t* ring = ptr_cast(uint8_t, (uint32_t)off);
    if (vring_layout(
            &q->vq, ring, ring_phys, (uint64_t)pages * 0x1000u, qsize, VIRTIO_MODERN_VRING_ALIGN) !=
        0) {
        return -1;
    }
    q->queue_idx = idx;
    vring_set_notify(&q->vq, virtio_net_notify, q);

    uint16_t entry = VIRTIO_MSI_NO_VECTOR;
    if (g_dev.msix_enabled) {
        entry = (idx == (uint16_t)VIRTIO_NET_RX_QUEUE) ? VIRTIO_NET_MSIX_ENTRY_RX
                                                       : VIRTIO_NET_MSIX_ENTRY_TX;
    }
    if (virtio_modern_queue_enable(&g_dev.vm, idx, &q->vq, entry, &q->notify) != 0) {
        (void)printf("[virtio-net] msix queue vector refused q=%u\n", (unsigned)idx);
        return -1;
    }
    q->ready = 1u;
    return (int)qsize;
}

/* Allocate the RX packet pool and post every buffer to the RX queue as a
 * device-writable descriptor, then kick so the device can start filling them.
 * Returns the number of buffers posted, or -1 on failure. */
static int rx_arm(void) {
    int32_t pages =
        (int32_t)(((uint64_t)VIRTIO_NET_RX_BUF_COUNT * VIRTIO_NET_RX_BUF_SIZE + 0xFFFu) / 0x1000u);
    uint64_t phys = 0;
    int32_t off = wasmos_region_alloc(pages, WASMOS_REGION_CACHE_WB, &phys);
    if (off < 0) {
        return -1;
    }
    g_rx_pool = ptr_cast(uint8_t, (uint32_t)off);
    g_rx_pool_phys = phys;

    for (uint32_t i = 0; i < VIRTIO_NET_RX_BUF_COUNT; ++i) {
        int32_t d = vring_alloc_desc(&g_rxq.vq,
                                     phys + (uint64_t)i * VIRTIO_NET_RX_BUF_SIZE,
                                     VIRTIO_NET_RX_BUF_SIZE,
                                     VRING_DESC_F_WRITE);
        if (d < 0) {
            return -1;
        }
        vring_publish(&g_rxq.vq, (uint16_t)d);
    }
    vring_kick(&g_rxq.vq);
    return (int)VIRTIO_NET_RX_BUF_COUNT;
}

/* Allocate the TX packet pool and initialise the free-buffer stack. */
static int tx_arm(void) {
    int32_t pages =
        (int32_t)(((uint64_t)VIRTIO_NET_TX_BUF_COUNT * VIRTIO_NET_TX_BUF_SIZE + 0xFFFu) / 0x1000u);
    uint64_t phys = 0;
    int32_t off = wasmos_region_alloc(pages, WASMOS_REGION_CACHE_WB, &phys);
    if (off < 0) {
        return -1;
    }
    g_tx_pool = ptr_cast(uint8_t, (uint32_t)off);
    g_tx_pool_phys = phys;
    for (uint32_t i = 0; i < VIRTIO_NET_TX_BUF_COUNT; ++i) {
        g_tx_buf_free[i] = (uint16_t)i;
    }
    g_tx_buf_top = VIRTIO_NET_TX_BUF_COUNT;
    return 0;
}

/* Reclaim completed transmits: free each used descriptor, return its buffer to
 * the free stack, and count the completion. */
static void tx_reap(void) {
    uint32_t used_len = 0;
    int32_t id;
    while ((id = vring_get_used(&g_txq.vq, &used_len)) >= 0) {
        uint16_t b = g_tx_desc_buf[id];
        if (b < VIRTIO_NET_TX_BUF_COUNT && g_tx_buf_top < VIRTIO_NET_TX_BUF_COUNT) {
            g_tx_buf_free[g_tx_buf_top++] = b;
        }
        vring_free_desc(&g_txq.vq, (uint16_t)id);
        g_tx_completed++;
    }
}

/* Take a free TX buffer; returns its index or -1 if the pool is exhausted. */
static int32_t tx_take_buf(void) {
    tx_reap();
    if (g_tx_buf_top == 0u) {
        return -1;
    }
    return (int32_t)g_tx_buf_free[--g_tx_buf_top];
}

/* Post TX buffer b (already holding hdr+payload of total_len) as a device-
 * readable descriptor, kicking the device when `kick` is set; a batch kicks
 * once after its last post. On ring-full, returns the buffer to the free stack
 * and returns -1. */
static int tx_post(uint16_t b, uint32_t total_len, int kick) {
    int32_t d = vring_alloc_desc(&g_txq.vq,
                                 g_tx_pool_phys + (uint64_t)b * VIRTIO_NET_TX_BUF_SIZE,
                                 total_len,
                                 0 /* device-readable */);
    if (d < 0) {
        g_tx_buf_free[g_tx_buf_top++] = b;
        return -1;
    }
    g_tx_desc_buf[d] = (uint16_t)b;
    vring_publish(&g_txq.vq, (uint16_t)d);
    if (kick) {
        vring_kick(&g_txq.vq);
    }
    g_stats.tx_packets++;
    return 0;
}

/* Transmit a driver-local frame (used by the ARP self-probe). Returns 0 or -1. */
static int tx_post_local(const uint8_t* frame, uint32_t frame_len) {
    int32_t b = tx_take_buf();
    if (b < 0) {
        return -1;
    }
    uint8_t* buf = g_tx_pool + (uint64_t)b * VIRTIO_NET_TX_BUF_SIZE;
    for (uint32_t i = 0; i < VIRTIO_NET_HDR_LEN; ++i) {
        buf[i] = 0;
    }
    __builtin_memcpy(buf + VIRTIO_NET_HDR_LEN, frame, frame_len);
    return tx_post((uint16_t)b, VIRTIO_NET_HDR_LEN + frame_len, 1);
}

/* Connectivity probe: broadcast an ARP request for the SLIRP gateway (10.0.2.2)
 * from the device MAC. The reply is delivered asynchronously via the device IRQ (see
 * net_handle_irq). Exercises the whole path — region_alloc'd rings, vring
 * publish/kick, the device doorbell, and TX DMA read. */
static void net_probe_send(void) {
    static const uint8_t sender_ip[4] = {10, 0, 2, 15}; /* SLIRP default guest IP */
    static const uint8_t target_ip[4] = {10, 0, 2, 2};  /* SLIRP gateway */
    uint8_t frame[42];
    uint32_t p = 0;
    int i;

    /* Ethernet header: dst broadcast, src the device MAC, ethertype ARP. */
    for (i = 0; i < 6; ++i)
        frame[p++] = 0xFFu;
    for (i = 0; i < 6; ++i)
        frame[p++] = g_dev.mac[i];
    frame[p++] = 0x08u;
    frame[p++] = 0x06u;
    /* ARP request: Ethernet/IPv4, oper=1. */
    frame[p++] = 0x00u;
    frame[p++] = 0x01u; /* htype */
    frame[p++] = 0x08u;
    frame[p++] = 0x00u; /* ptype */
    frame[p++] = 0x06u;
    frame[p++] = 0x04u; /* hlen, plen */
    frame[p++] = 0x00u;
    frame[p++] = 0x01u; /* oper=request */
    for (i = 0; i < 6; ++i)
        frame[p++] = g_dev.mac[i]; /* sender MAC */
    for (i = 0; i < 4; ++i)
        frame[p++] = sender_ip[i]; /* sender IP */
    for (i = 0; i < 6; ++i)
        frame[p++] = 0x00u; /* target MAC (unknown) */
    for (i = 0; i < 4; ++i)
        frame[p++] = target_ip[i]; /* target IP */

    if (tx_post_local(frame, p) != 0) {
        (void)printf("[virtio-net] arp probe tx failed\n");
        return;
    }
    (void)printf("[virtio-net] arp request sent len=%u\n", (unsigned)p);
}

/* The boot data-path report: one "irq rx" line naming the first frame the
 * device delivered, printed once a device interrupt has also reached this
 * driver with that frame in hand. The two facts are recorded independently
 * because neither order is fixed: RX_POLL (pull) and the interrupt (push) both
 * drain the ring, so the first frame may be drained by a subscriber's poll
 * before the interrupt that announced it is dispatched. Whether a subscriber
 * exists has no bearing on the report; the frame is delivered to subscribers
 * either way. */
typedef struct {
    uint8_t frame_seen; /* first[] and first_len hold the first frame */
    uint8_t irq_seen;   /* an interrupt was dispatched after frame_seen */
    uint8_t reported;
    uint16_t first_len;
    uint8_t first[14]; /* the first frame's Ethernet header */
} net_rx_report_t;
static net_rx_report_t g_rx_report;

static void net_rx_report_emit(void) {
    const uint8_t* f = g_rx_report.first;
    if (g_rx_report.reported || !g_rx_report.frame_seen || !g_rx_report.irq_seen) {
        return;
    }
    g_rx_report.reported = 1u;
    (void)printf("[virtio-net] irq rx=%u ethertype=0x%04X "
                 "gw_mac=%02X:%02X:%02X:%02X:%02X:%02X\n",
                 (unsigned)g_rx_report.first_len,
                 ((unsigned)f[12] << 8) | (unsigned)f[13],
                 f[6],
                 f[7],
                 f[8],
                 f[9],
                 f[10],
                 f[11]);
}

/* Record the first frame received; later frames leave the record alone. */
static void net_rx_report_frame(const uint8_t* frame, int len) {
    if (g_rx_report.frame_seen || len < (int)sizeof g_rx_report.first) {
        return;
    }
    __builtin_memcpy(g_rx_report.first, frame, sizeof g_rx_report.first);
    g_rx_report.first_len = (uint16_t)len;
    g_rx_report.frame_seen = 1u;
}

/* Record a device interrupt the driver dispatched, after the handler drained
 * the rings. It counts only once the first frame is in hand, whatever its
 * source: an MSI event does not name its vector (#1098), so a TX completion
 * dispatched after the frame counts as well. The device raises the receive
 * interrupt after it has published the frame and the driver never suppresses
 * interrupts, so the frame's own receive interrupt always qualifies; one
 * dispatched before any frame was received does not. */
static void net_rx_report_irq(void) {
    if (!g_rx_report.frame_seen) {
        return;
    }
    g_rx_report.irq_seen = 1u;
    net_rx_report_emit();
}

/* Ring the attached stack's doorbell. A refused ring (the stack is ending)
 * changes nothing: its hangup detaches the rings. */
static void net_ring_stack(void) {
    if (g_att.active && g_att.stack_doorbell >= 0) {
        (void)wasmos_ipc_notify(g_att.stack_doorbell);
    }
}

/* Move received frames from the RX virtqueue into the stack's rx ring, one
 * record per frame, and re-post each buffer to the device. A buffer is taken
 * from the device only when the ring has room for the largest frame; a full
 * ring arms a wait for room, which the stack answers by ringing this driver's
 * doorbell, and the frames wait in the device meanwhile. Without an attached
 * stack (the boot ARP probe's reply, typically) a frame is dropped. The batch
 * is published once, and the stack's doorbell rung only when it had read the
 * ring to the end (wasmos_ringbuf_publish_wake). */
static void net_drain_rx(void) {
    uint32_t since = g_att.rx.my_write;
    int reposted = 0;
    while (vring_has_used(&g_rxq.vq)) {
        if (g_att.active) {
            int32_t room = wasmos_ringbuf_space(&g_att.rx, 1u);
            if (room < (int32_t)VIRTIO_NET_RX_RECORD_MAX &&
                wasmos_ringbuf_arm_space(&g_att.rx) < VIRTIO_NET_RX_RECORD_MAX) {
                break;
            }
        }
        uint32_t used_len = 0;
        int32_t id = vring_get_used(&g_rxq.vq, &used_len);
        if (id < 0) {
            continue; /* a corrupt used element, skipped by the vring core */
        }
        uint64_t addr = g_rxq.vq.desc[id].addr;
        uint32_t bidx = (uint32_t)((addr - g_rx_pool_phys) / VIRTIO_NET_RX_BUF_SIZE);
        if (bidx < VIRTIO_NET_RX_BUF_COUNT && used_len > VIRTIO_NET_HDR_LEN &&
            used_len <= VIRTIO_NET_RX_BUF_SIZE) {
            uint32_t len = used_len - VIRTIO_NET_HDR_LEN;
            const uint8_t* frame =
                g_rx_pool + (uint64_t)bidx * VIRTIO_NET_RX_BUF_SIZE + VIRTIO_NET_HDR_LEN;
            if (len > VIRTIO_NET_MAX_FRAME) {
                len = VIRTIO_NET_MAX_FRAME;
            }
            g_stats.rx_packets++;
            net_rx_report_frame(frame, (int)len);
            if (g_att.active && wasmos_ringbuf_write_record_deferred(&g_att.rx, frame, len) < 0) {
                g_stats.rx_drops++; /* a corrupt ring: nothing moves through it */
            }
        }
        vring_publish(&g_rxq.vq, (uint16_t)id);
        reposted = 1;
    }
    if (reposted) {
        vring_kick(&g_rxq.vq);
    }
    if (g_att.active && wasmos_ringbuf_publish_wake(&g_att.rx, since)) {
        net_ring_stack();
    }
}

/* Move frames from the stack's tx ring into free TX buffers and post them to
 * the device, kicking once for the batch. The records stay in the ring while
 * every TX buffer is in flight; a completion interrupt (or the INTx timed
 * drain) runs this again. Answers a wait for room the stack armed. A record
 * longer than a frame is skipped and counted in tx_drops. */
static void net_drain_tx(void) {
    int posted = 0;
    int took = 0;
    if (!g_att.active || !g_function_armed) {
        return;
    }
    for (;;) {
        uint32_t len = 0;
        int32_t b = tx_take_buf();
        if (b < 0) {
            break;
        }
        uint8_t* buf = g_tx_pool + (uint64_t)b * VIRTIO_NET_TX_BUF_SIZE;
        int32_t got = wasmos_ringbuf_read_record(
            &g_att.tx, buf + VIRTIO_NET_HDR_LEN, VIRTIO_NET_MAX_FRAME, &len);
        if (got <= 0) {
            g_tx_buf_free[g_tx_buf_top++] = (uint16_t)b;
            if (got == WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE) {
                (void)wasmos_ringbuf_skip(&g_att.tx, len + 4u);
                g_stats.tx_drops++;
                took = 1;
                continue;
            }
            if (got == 0) {
                took = 1;
                continue; /* an empty record carries no frame */
            }
            if (got == WASMOS_ERR_LIBSYS_RING_CORRUPT) {
                g_att.tx_broken = 1u;
            }
            break;
        }
        took = 1;
        for (uint32_t i = 0; i < VIRTIO_NET_HDR_LEN; ++i) {
            buf[i] = 0;
        }
        if (tx_post((uint16_t)b, VIRTIO_NET_HDR_LEN + (uint32_t)got, 0) != 0) {
            g_stats.tx_drops++;
            break;
        }
        posted = 1;
    }
    if (posted) {
        vring_kick(&g_txq.vq);
    }
    if (took && wasmos_ringbuf_space_waiter(&g_att.tx)) {
        net_ring_stack();
    }
}

/* Reap completed TX, then move frames both ways. Shared by the interrupt
 * handlers, the doorbell and the INTx timed drain (see the main loop). */
static void net_service_rings(void) {
    tx_reap();
    net_drain_tx();
    net_drain_rx();
}

/* 1 when the loop may park: no stack attached, every TX buffer in flight (a
 * completion wakes the loop), a tx ring that turned out corrupt (it moves
 * nothing until the stack attaches again), or the tx ring found empty by the
 * pre-park check that pairs with the stack's wasmos_ringbuf_publish_wake. */
static int net_may_park(void) {
    if (!g_att.active || !g_function_armed || g_att.tx_broken) {
        return 1;
    }
    tx_reap();
    if (g_tx_buf_top == 0u) {
        return 1;
    }
    return wasmos_ringbuf_park_ready(&g_att.tx);
}

/* Device interrupt handler (WASMOS_IPC_IRQ_EVENT_TYPE for this device's line). Reading
 * the ISR status register de-asserts the (level-triggered) device interrupt;
 * the queues are then serviced and irq_ack unmasks.
 *
 * NOTE: on QEMU's legacy PCI-INTx path this IRQ reliably fires only for the
 * FIRST assertion — QEMU's emulated I/O APIC does not re-deliver a reasserted
 * level line on a steadily-unmasked RTE (confirmed via -d int: vector is
 * injected once, never again). Continuous RX therefore relies on the
 * timer-driven poll in the main loop; this handler covers the first frame and
 * any that happen to coincide with the mask->unmask window.
 *
 * This path is the FALLBACK, taken only when the device has no usable MSI-X
 * (see net_setup_msix): message-signalled vectors bypass the I/O APIC pin,
 * Remote-IRR and level re-sample entirely, so they re-deliver per notification. */
static void net_handle_irq(void) {
    /* Ack the device: reading ISR clears its interrupt-asserted bit. Bit 0 says
     * the device signalled a used buffer; an event without it was another
     * device's on the shared line, or this device's configuration change (bit
     * 1, published by the main loop's link poll). */
    uint8_t isr = virtio_modern_isr(&g_dev.vm);
    net_service_rings();
    if ((isr & VIRTIO_NET_ISR_QUEUE) != 0u) {
        net_rx_report_irq();
    }
    /* Unmask the line now the device register has been read. */
    (void)wasmos_irq_ack((int32_t)g_dev.irq);
}

static void net_publish_link_change(void);

/* MSI event: the vector is edge-triggered and owned by this driver alone, so
 * there is no ISR register to read and nothing to ack. Every event services
 * every source -- link status, and both used rings -- because the event does
 * not say which of the three vectors fired.
 * TODO(#1098): arg0 carries the kernel's global vector slot, not the table
 * entry abi/opcodes.yaml documents, so it matches VIRTIO_NET_MSIX_ENTRY_* only
 * when this driver allocated the first vectors; until the event identifies its
 * source, RX, TX and config interrupts cannot be handled separately. */
static void net_handle_msi(int32_t entry) {
    (void)entry;
    net_publish_link_change();
    net_service_rings();
    net_rx_report_irq();
}

/* Ask pci-bus what interrupt style this function supports and, if it is MSI-X,
 * take one kernel vector per source and have pci-bus write them into the
 * device's table.
 *
 * The three-way split is deliberate. The kernel owns the vector namespace and
 * will only bind a vector to an endpoint the caller owns, so it must be this
 * driver that calls wasmos_msi_alloc. Writing the table is a config-space and
 * BAR access this driver has no capability for, so pci-bus does that half. And
 * telling the device which vector serves which queue is a virtio register write
 * in this driver's own I/O window, so that half is back here.
 *
 * Must run after feature negotiation and before queue setup, which binds each
 * queue to its entry. Returns 0 when MSI-X is live.
 *
 * TODO(#139): the pci-bus requests here are synchronous wasmos_ipc_call round
 * trips, which AGENTS.md no longer allows for new code; they predate that rule
 * and move to a future together with the driver's bring-up. */
static int net_setup_msix(void) {
    if (g_pci_endpoint < 0) {
        return -1;
    }
    uint32_t bdf =
        ((uint32_t)g_dev.bus << 8) | ((uint32_t)g_dev.slot << 3) | (uint32_t)g_dev.function;
    wasmos_ipc_message_t reply;

    if (wasmos_ipc_call(
            g_pci_endpoint, g_endpoint, PCI_IPC_MSI_QUERY, 1, (int32_t)bdf, 0, 0, 0, &reply) != 0 ||
        reply.type != PCI_IPC_RESP) {
        return -1;
    }
    if (reply.arg0 != WASMOS_PCI_MSI_KIND_MSIX || (uint32_t)reply.arg1 < VIRTIO_NET_MSIX_ENTRIES) {
        /* Plain MSI would work for a single source, but virtio needs a distinct
         * vector per queue to be worth the switch — fall back to INTx. */
        return -1;
    }

    uint32_t bound = 0;
    for (uint32_t entry = 0; entry < VIRTIO_NET_MSIX_ENTRIES; ++entry) {
        wasmos_msi_desc_t desc;
        g_dev.msix_vectors[entry] = 0;
        if (wasmos_msi_alloc(g_endpoint, &desc) != 0) {
            break;
        }
        g_dev.msix_vectors[entry] = desc.vector;
        int32_t arg0 = (int32_t)((bdf << 8) | entry);
        if (wasmos_ipc_call(g_pci_endpoint,
                            g_endpoint,
                            PCI_IPC_MSI_BIND,
                            (int32_t)(2u + entry),
                            arg0,
                            (int32_t)desc.address_lo,
                            (int32_t)desc.address_hi,
                            (int32_t)desc.data,
                            &reply) != 0 ||
            reply.type != PCI_IPC_RESP) {
            (void)wasmos_msi_free((int32_t)desc.vector);
            g_dev.msix_vectors[entry] = 0;
            break;
        }
        bound++;
    }
    if (bound < VIRTIO_NET_MSIX_ENTRIES) {
        /* All or nothing: a partially programmed table would leave some sources
         * silently undelivered, which is worse than plain INTx. */
        for (uint32_t entry = 0; entry < bound; ++entry) {
            int32_t arg0 = (int32_t)((bdf << 8) | entry);
            (void)wasmos_ipc_call(
                g_pci_endpoint, g_endpoint, PCI_IPC_MSI_UNBIND, 100, arg0, 0, 0, 0, &reply);
            (void)wasmos_msi_free((int32_t)g_dev.msix_vectors[entry]);
            g_dev.msix_vectors[entry] = 0;
        }
        return -1;
    }

    g_dev.msix_enabled = 1u;
    /* Tell the device which entry serves config changes. Virtio requires the
     * readback: the device reports refusal by returning NO_VECTOR. */
    if (virtio_modern_set_config_vector(&g_dev.vm, VIRTIO_NET_MSIX_ENTRY_CONFIG) != 0) {
        (void)printf("[virtio-net] msix config vector refused\n");
    }
    return 0;
}

/* Brings the device up over the modern transport: locate its structures,
 * negotiate F_MAC/F_STATUS (plus VERSION_1), bind MSI-X, read MAC and link
 * status, configure both queues, then DRIVER_OK and arm the buffers. */
static int initialize_device(void) {
    uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK;
    uint64_t offered = 0;
    uint64_t accepted = 0;
    uint32_t bdf =
        ((uint32_t)g_dev.bus << 8) | ((uint32_t)g_dev.slot << 3) | (uint32_t)g_dev.function;
    if (!g_dev.present) {
        return -1;
    }
    if (virtio_modern_probe(&g_dev.vm, bdf, VIRTIO_NET_BAR, VIRTIO_NET_REGION) != 0) {
        (void)printf("[virtio-net] no virtio-modern structures in BAR %u\n",
                     (unsigned)VIRTIO_NET_BAR);
        return -1;
    }
    if (virtio_modern_negotiate(&g_dev.vm, VIRTIO_NET_FEATURES_DRIVER, &offered, &accepted) != 0) {
        (void)printf("[virtio-net] feature negotiation failed\n");
        return -1;
    }
    g_dev.device_features = (uint32_t)offered;
    g_dev.driver_features = (uint32_t)accepted;

    if ((g_dev.driver_features & VIRTIO_NET_F_MAC) == 0u) {
        virtio_modern_set_status(&g_dev.vm, (uint8_t)(status | VIRTIO_STATUS_FAILED));
        return -1;
    }

    /* Before queue setup, which binds each queue to its MSI-X entry. */
    if (net_setup_msix() == 0) {
        (void)printf("[virtio-net] msix enabled vectors rx=%u tx=%u cfg=%u\n",
                     (unsigned)g_dev.msix_vectors[VIRTIO_NET_MSIX_ENTRY_RX],
                     (unsigned)g_dev.msix_vectors[VIRTIO_NET_MSIX_ENTRY_TX],
                     (unsigned)g_dev.msix_vectors[VIRTIO_NET_MSIX_ENTRY_CONFIG]);
    } else {
        (void)printf("[virtio-net] msix unavailable; falling back to intx line=%u\n",
                     (unsigned)g_dev.irq);
    }

    int mac_rc = read_mac();
    if (mac_rc != 0) {
        (void)printf("[virtio-net] mac read refused rc=%d\n", mac_rc);
        virtio_modern_set_status(&g_dev.vm, (uint8_t)(status | VIRTIO_STATUS_FAILED));
        return mac_rc;
    }
    if ((g_dev.driver_features & VIRTIO_NET_F_STATUS) != 0u) {
        g_dev.status_word = read_status_word();
    } else {
        g_dev.status_word = 0u;
    }
    /* Set up the RX and TX virtqueues over driver-owned pinned DMA regions
     * before signalling DRIVER_OK, so the device sees valid rings once live.
     * This only lays out the rings and programs their physical addresses; the
     * buffers are posted by rx_arm/tx_arm below. */
    int rx_size = setup_queue(&g_rxq, (uint16_t)VIRTIO_NET_RX_QUEUE);
    int tx_size = setup_queue(&g_txq, (uint16_t)VIRTIO_NET_TX_QUEUE);
    if (rx_size < 0 || tx_size < 0) {
        virtio_modern_set_status(&g_dev.vm, (uint8_t)(status | VIRTIO_STATUS_FAILED));
        return -1;
    }

    status |= VIRTIO_STATUS_DRIVER_OK;
    virtio_modern_set_status(&g_dev.vm, status);
    g_dev.ready = 1u;
    (void)printf("[virtio-net] vq ready rx=%d tx=%d rx_phys=0x%08X tx_phys=0x%08X\n",
                 rx_size,
                 tx_size,
                 (unsigned)(g_rxq.vq.region_phys & 0xFFFFFFFFu),
                 (unsigned)(g_txq.vq.region_phys & 0xFFFFFFFFu));

    /* Post the receive buffers now that the device is live (RX buffers may be
     * added after DRIVER_OK). */
    int rx_bufs = rx_arm();
    if (rx_bufs < 0) {
        (void)printf("[virtio-net] rx arm failed\n");
        return -1;
    }
    (void)printf("[virtio-net] rx armed bufs=%d rx_pool=0x%08X\n",
                 rx_bufs,
                 (unsigned)(g_rx_pool_phys & 0xFFFFFFFFu));

    if (tx_arm() != 0) {
        (void)printf("[virtio-net] tx arm failed\n");
        return -1;
    }
    (void)printf("[virtio-net] tx armed bufs=%u tx_pool=0x%08X\n",
                 (unsigned)VIRTIO_NET_TX_BUF_COUNT,
                 (unsigned)(g_tx_pool_phys & 0xFFFFFFFFu));
    return 0;
}

static void send_error(int32_t dest, int32_t request_id, int32_t code) {
    (void)wasmos_ipc_send(dest, g_endpoint, NETDRV_IPC_ERROR, request_id, code, 0, 0, 0);
}

/* End the attachment: detach both ring windows. The borrows stay the stack's
 * to withdraw, and its grant of this driver's doorbell lapses with its
 * process. */
static void net_detach(void) {
    if (!g_att.active) {
        return;
    }
    (void)wasmos_xfer_buffer_unmap_borrow(g_att.rx_borrow);
    (void)wasmos_xfer_buffer_unmap_borrow(g_att.tx_borrow);
    __builtin_memset(&g_att, 0, sizeof(g_att));
    g_att.stack_endpoint = -1;
    g_att.stack_doorbell = -1;
    (void)printf("[virtio-net] stack detached\n");
}

/* Map one ring the stack lent: the borrow the stack's process granted on
 * `buffer_id`, at least `bytes` long, as a READ|WRITE window holding an
 * initialised ring. Returns 0 with the borrow in *out_borrow, or a negative
 * packed code; a window mapped before a failure is unmapped. */
static int32_t net_map_ring(int32_t context, uint32_t buffer_id, uint32_t bytes,
                            wasmos_ringbuf_t* ring, int32_t* out_borrow) {
    const int32_t rights = WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE;
    int32_t borrow = wasmos_xfer_buffer_lent_borrow((int32_t)buffer_id, context, rights);
    if (borrow <= 0) {
        return borrow < 0 ? borrow : WASMOS_ERR_NET_INVALID;
    }
    /* The object is whole pages; the ring is the first `bytes` of it. */
    int32_t size = wasmos_xfer_buffer_borrow_size(borrow);
    if (size < 0) {
        return size;
    }
    if ((uint32_t)size < bytes) {
        return WASMOS_ERR_NET_INVALID;
    }
    int32_t off = wasmos_xfer_buffer_map_borrow(borrow, rights);
    if (off < 0) {
        return off;
    }
    if (wasmos_ringbuf_attach(ring, ptr_cast(uint8_t, (uint32_t)off), bytes) != 0) {
        (void)wasmos_xfer_buffer_unmap_borrow(borrow);
        return WASMOS_ERR_NET_INVALID;
    }
    *out_borrow = borrow;
    return 0;
}

/* NETDRV_IPC_ATTACH_REQ: arg0 = the stack's descriptor buffer, arg1 = the
 * descriptor's offset in it, arg2 = its size (abi/opcodes.yaml). Maps both
 * rings, takes the stack's doorbell, grants this driver's, asks for the
 * stack's hangup, and writes the driver's half of the descriptor back. */
static void handle_attach(const wasmos_ipc_message_t* msg) {
    int32_t source = msg->source;
    int32_t request_id = msg->request_id;
    int32_t buffer_id = msg->arg0;
    int32_t offset = msg->arg1;
    netdrv_attach_descriptor_v1_t desc;
    net_attachment_t next;
    int32_t rc;

    if (!g_dev.present || !g_dev.ready) {
        send_error(source, request_id, WASMOS_ERR_NET_NOT_READY);
        return;
    }
    int32_t context = wasmos_ipc_endpoint_owner(source);
    if (context <= 0 || msg->arg2 != (int32_t)sizeof(desc) ||
        wasmos_sys_buffer_read(buffer_id, &desc, (int32_t)sizeof(desc), offset) != 0 ||
        desc.version != NETDRV_ATTACH_DESCRIPTOR_VERSION || desc.bytes != sizeof(desc)) {
        send_error(source, request_id, WASMOS_ERR_NET_INVALID);
        return;
    }
    /* One stack at a time. Another process's attach is refused while the
     * attached stack's process lives; the same process's replaces it. */
    if (g_att.active && g_att.stack_context != context &&
        wasmos_ipc_endpoint_owner(g_att.stack_endpoint) == g_att.stack_context) {
        send_error(source, request_id, WASMOS_ERR_NET_ADDR_IN_USE);
        return;
    }
    net_detach();

    __builtin_memset(&next, 0, sizeof(next));
    rc = net_map_ring(context, desc.rx_buffer_id, desc.rx_bytes, &next.rx, &next.rx_borrow);
    if (rc == 0) {
        rc = net_map_ring(context, desc.tx_buffer_id, desc.tx_bytes, &next.tx, &next.tx_borrow);
        if (rc != 0) {
            (void)wasmos_xfer_buffer_unmap_borrow(next.rx_borrow);
        }
    }
    if (rc == 0) {
        rc = wasmos_ipc_notify_grant((int32_t)g_doorbell, source);
        if (rc == 0) {
            rc = wasmos_ipc_peer_await(g_endpoint, source);
        }
        if (rc != 0) {
            (void)wasmos_xfer_buffer_unmap_borrow(next.rx_borrow);
            (void)wasmos_xfer_buffer_unmap_borrow(next.tx_borrow);
        }
    }
    if (rc != 0) {
        send_error(source, request_id, rc);
        return;
    }
    desc.driver_doorbell = g_doorbell;
    desc.link_up = ((g_dev.status_word & VIRTIO_NET_S_LINK_UP) != 0u) ? 1u : 0u;
    desc.status_word = g_dev.status_word;
    desc.mtu = VIRTIO_NET_MTU_BASELINE;
    __builtin_memcpy(desc.mac, g_dev.mac, sizeof(desc.mac));
    rc = wasmos_sys_buffer_write(buffer_id, &desc, (int32_t)sizeof(desc), offset);
    if (rc != 0) {
        (void)wasmos_xfer_buffer_unmap_borrow(next.rx_borrow);
        (void)wasmos_xfer_buffer_unmap_borrow(next.tx_borrow);
        send_error(source, request_id, rc);
        return;
    }
    next.active = 1u;
    next.stack_endpoint = source;
    next.stack_context = context;
    next.stack_doorbell = (int32_t)desc.stack_doorbell;
    g_att = next;
    (void)printf("[virtio-net] stack attached\n");
    (void)wasmos_ipc_send(
        source, g_endpoint, NETDRV_IPC_RESP, request_id, WASMOS_ERR_NONE, 0, 0, 0);
}

static void net_publish_link_change(void) {
    uint16_t status_word;
    if (!g_dev.present || !g_dev.ready || (g_dev.driver_features & VIRTIO_NET_F_STATUS) == 0u) {
        return;
    }
    status_word = read_status_word();
    if (status_word == g_dev.status_word) {
        return;
    }
    g_dev.status_word = status_word;
    if (g_att.active) {
        (void)wasmos_ipc_send(g_att.stack_endpoint,
                              g_endpoint,
                              NETDRV_IPC_LINK_NOTIFY,
                              0,
                              (status_word & VIRTIO_NET_S_LINK_UP) != 0u ? 1 : 0,
                              (int32_t)status_word,
                              (int32_t)VIRTIO_NET_MTU_BASELINE,
                              0);
    }
}

static void handle_stats_get(int32_t source, int32_t request_id, int32_t buffer_id) {
    if (!g_dev.present || !g_dev.ready) {
        send_error(source, request_id, WASMOS_ERR_NET_NOT_READY);
        return;
    }
    if (wasmos_sys_buffer_write(buffer_id, &g_stats, (int32_t)sizeof(g_stats), 0) != 0) {
        send_error(source, request_id, WASMOS_ERR_NET_IO_ERROR);
        return;
    }
    (void)wasmos_ipc_send(
        source, g_endpoint, NETDRV_IPC_RESP, request_id, WASMOS_ERR_NONE, 0, 0, 0);
}

/* Ask pci-bus to arm the function for INTx (PCI_IPC_INTX_ENABLE_REQ), without
 * waiting. The kernel quiesced the function when a previous driver of it ended,
 * and only an MSI bind or this request undoes that. initialize_device reset the
 * device first, so it names none of the previous driver's frames once it can
 * master again. Returns 0, or -1 when the request could not be sent. Without a
 * pci service nothing can be asked, and the function keeps the firmware's
 * state. */
static int net_request_intx_enable(void) {
    uint32_t bdf =
        ((uint32_t)g_dev.bus << 8) | ((uint32_t)g_dev.slot << 3) | (uint32_t)g_dev.function;
    if (g_pci_endpoint < 0) {
        (void)printf("[virtio-net] no pci service; intx left as the firmware set it\n");
        return 0;
    }
    if (wasmos_ipc_send(g_pci_endpoint,
                        g_endpoint,
                        PCI_IPC_INTX_ENABLE_REQ,
                        NET_INTX_ENABLE_REQ_ID,
                        (int32_t)bdf,
                        0,
                        0,
                        0) != 0) {
        (void)printf("[virtio-net] intx enable request could not be sent\n");
        return -1;
    }
    g_function_armed = 0u;
    return 0;
}

/* Consume pci-bus's answer to PCI_IPC_INTX_ENABLE_REQ. Returns 0 when `msg` is
 * not it, 1 when the function is armed -- the ARP self-probe held back for the
 * answer is sent then -- and -1 when pci-bus refused, after resetting the
 * device so it holds none of this driver's frames when the driver ends. */
static int net_intx_enable_event(const wasmos_ipc_message_t* msg) {
    if ((msg->type != PCI_IPC_RESP && msg->type != PCI_IPC_ERROR) ||
        msg->request_id != NET_INTX_ENABLE_REQ_ID || msg->source != g_pci_endpoint) {
        return 0;
    }
    if (msg->type != PCI_IPC_RESP) {
        (void)printf("[virtio-net] pci-bus refused intx enable status=%d; ending\n",
                     (int)msg->arg1);
        (void)virtio_modern_reset(&g_dev.vm);
        return -1;
    }
    (void)printf("[virtio-net] function armed for intx\n");
    g_function_armed = 1u;
    net_probe_send();
    return 1;
}

WASMOS_WASM_EXPORT int32_t initialize(void) {
    /* proc.endpoint comes from the spawn-info contract, not an entry arg. */
    int32_t proc_endpoint = wasmos_startup_proc_endpoint();
    if (proc_endpoint < 0) {
        return WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;
    }

    g_endpoint = wasmos_ipc_create_endpoint();
    if (g_endpoint < 0) {
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }

    g_dev.present = 0u;
    g_dev.ready = 0u;
    g_dev.status_word = 0u;
    if (probe_virtio_net_from_startup_args() != 0) {
        (void)printf("[virtio-net] no device identity in startup args\n");
        return WASMOS_ERR_DRIVER_NO_DEVICE_IDENTITY;
    }
    /* pci-bus owns config space and is the only party that can program this
     * device's MSI-X table. Its absence is not fatal — initialize_device falls back to
     * the shared INTx line. Looked up before device init because enabling MSI-X
     * changes the register layout the rest of init uses. */
    g_pci_endpoint = wasmos_sys_svc_lookup_retry(proc_endpoint, g_endpoint, "pci", 1, 1024);
    if (g_pci_endpoint < 0) {
        (void)printf("[virtio-net] pci service unavailable; msi-x disabled\n");
    }
    if (initialize_device() != 0) {
        (void)printf("[virtio-net] init failed dev=0x%04X\n", (unsigned)g_dev.device_id);
        return WASMOS_ERR_DRIVER_DEVICE_INIT;
    }
    (void)printf("[virtio-net] probe ok bus=%u slot=%u dev=0x%04X irq=%u\n",
                 (unsigned)g_dev.bus,
                 (unsigned)g_dev.slot,
                 (unsigned)g_dev.device_id,
                 (unsigned)g_dev.irq);
    (void)printf("[virtio-net] mac %02X:%02X:%02X:%02X:%02X:%02X modern\n",
                 (unsigned)g_dev.mac[0],
                 (unsigned)g_dev.mac[1],
                 (unsigned)g_dev.mac[2],
                 (unsigned)g_dev.mac[3],
                 (unsigned)g_dev.mac[4],
                 (unsigned)g_dev.mac[5]);
    (void)printf("[virtio-net] features dev=0x%08X drv=0x%08X\n",
                 (unsigned)g_dev.device_features,
                 (unsigned)g_dev.driver_features);
    (void)printf("[virtio-net] driver ok link=%s mtu=%u\n",
                 ((g_dev.status_word & VIRTIO_NET_S_LINK_UP) != 0u) ? "up" : "down",
                 (unsigned)VIRTIO_NET_MTU_BASELINE);

    /* With MSI-X the vectors were bound during device init and the device's
     * INTx is disabled, so routing the shared line would only subscribe this
     * driver to other devices' interrupts. Route it only on the fallback path,
     * where the function is first armed for its pin. */
    if (!g_dev.msix_enabled) {
        if (net_request_intx_enable() != 0) {
            (void)virtio_modern_reset(&g_dev.vm);
            return WASMOS_ERR_DRIVER_DEVICE_INIT;
        }
        if (wasmos_irq_route_ipc((int32_t)g_dev.irq, g_endpoint) == 0) {
            (void)printf("[virtio-net] irq routed line=%u\n", (unsigned)g_dev.irq);
        } else {
            (void)printf("[virtio-net] irq route failed line=%u\n", (unsigned)g_dev.irq);
        }
    }
    if (g_function_armed) {
        net_probe_send();
    }

    /* Finish all local setup before publishing the endpoint. A stack may send
     * NETDRV_IPC_ATTACH_REQ as soon as registration completes, so no startup
     * operation may run between publication and the handler loop that drains
     * it. */
    __builtin_memset(&g_att, 0, sizeof(g_att));
    g_att.stack_endpoint = -1;
    g_att.stack_doorbell = -1;
    if (wasmos_ipc_notification_create(&g_doorbell) != 0) {
        (void)printf("[virtio-net] doorbell create failed\n");
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }
    /* The class instance is the PCI function, so a restarted driver registers
     * the instance its predecessor held and net-stack rebinds that interface to
     * it; two NICs never claim the same instance. */
    uint32_t instance =
        ((uint32_t)g_dev.bus << 8) | ((uint32_t)g_dev.slot << 3) | (uint32_t)g_dev.function;
    if (wasmos_svc_register_class(proc_endpoint, g_endpoint, "virtio.net", "net.ifc", instance, 1) <
        0) {
        (void)printf("[virtio-net] register failed\n");
        return WASMOS_ERR_DRIVER_REGISTER;
    }
    wasmos_sys_notify_ready(proc_endpoint, g_endpoint);

    /* Wait strategy follows the interrupt style. Under MSI-X the vector
     * re-delivers per notification, so the loop is a plain blocking wait. Under
     * INTx it cannot be: QEMU's legacy path re-fires reliably only for the first
     * assertion (see net_handle_irq), so continuous RX falls back to draining
     * the ring on a bounded timeout — a timer, not a spin. The doorbell is in
     * the set as well: the stack rings it for frames to send and for rx room. */
    int32_t sel = wasmos_ipc_select_create();
    if (sel < 0 || wasmos_ipc_select_add(sel, g_endpoint) != 0 ||
        wasmos_ipc_select_add(sel, (int32_t)g_doorbell) != 0) {
        (void)printf("[virtio-net] select setup failed\n");
        return WASMOS_ERR_DRIVER_SELECT_SETUP;
    }

    for (;;) {
        wasmos_ipc_message_t msg;
        /* The doorbell is taken before the rings are serviced below, so a ring
         * that lands while they are keeps the select set ready. */
        (void)wasmos_ipc_notification_take((int32_t)g_doorbell);
        /* Handler loop: drain and dispatch EVERY pending message each iteration,
         * unconditionally. wasmos_ipc_select_wait_timeout only reports
         * edge-signalled readiness (a single latched ready_ep), so a request
         * that arrived without an edge — or while RX was being serviced — must be
         * picked up here rather than stranded until some future signal. */
        while (wasmos_ipc_try_recv_message(g_endpoint, &msg) > 0) {
            /* Hardware IRQ arrives as WASMOS_IPC_IRQ_EVENT_TYPE with source=NONE (< 0),
             * so handle it before the source check that guards request traffic. */
            if (msg.type == WASMOS_IPC_IRQ_EVENT_TYPE) {
                net_handle_irq();
                continue;
            }
            if (msg.type == WASMOS_IPC_MSI_EVENT_TYPE) {
                net_handle_msi(msg.arg0);
                continue;
            }
            /* The attached stack's process ended (requested at attach): its
             * rings are already revoked.
             * TODO(#1330): no test ends net-stack and attaches a successor:
             * net-stack is not a supervised unit, so nothing restarts it. */
            if (msg.type == WASMOS_IPC_HANGUP) {
                if (g_att.active && (int32_t)msg.arg0 == g_att.stack_endpoint) {
                    net_detach();
                }
                continue;
            }
            if (msg.source < 0) {
                continue;
            }
            int armed = net_intx_enable_event(&msg);
            if (armed < 0) {
                return WASMOS_ERR_DRIVER_DEVICE_INIT;
            }
            if (armed > 0) {
                continue;
            }
            /* STATS_GET's arg0 is the id of a buffer the client lent WRITE. */
            if (msg.type == NETDRV_IPC_ATTACH_REQ) {
                handle_attach(&msg);
            } else if (msg.type == NETDRV_IPC_STATS_GET) {
                handle_stats_get(msg.source, msg.request_id, msg.arg0);
            } else {
                send_error(msg.source, msg.request_id, WASMOS_ERR_NET_INVALID);
            }
        }
        net_publish_link_change();
        /* Every wake services both rings, whatever woke the loop: the
         * doorbell, a completion, or a message. */
        net_service_rings();
        if (!net_may_park()) {
            continue;
        }
        if (g_dev.msix_enabled) {
            /* The vector fires for every completion, so block outright. */
            (void)wasmos_ipc_select_wait(sel);
        } else {
            /* Idle: block until the next message, doorbell or the poll deadline,
             * after which the rings are serviced again (INTx re-delivery
             * workaround). */
            if (!wasmos_sys_wait_parked(
                    wasmos_ipc_select_wait_timeout(sel, NET_RX_POLL_INTERVAL_MS))) {
                /* A failed wait returns immediately, so this poll loop stops
                 * being a poll. Yield explicitly rather than tightening into a
                 * hot loop -- and do NOT exit: losing the interface outright is
                 * worse than polling badly.
                 * FIXME: with a dead select set there is nothing left to park
                 * on, so this is still a yield loop. The real fix is not to
                 * lose the set; nothing currently reports that it happened. */
                (void)wasmos_sched_yield();
            }
        }
    }
    return 0;
}
