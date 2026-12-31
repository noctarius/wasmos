/* virtio_serial.c - virtio-console driver: the kernel-log port and named ports.
 *
 * One instance drives one virtio console (virtio 1.2 §5.3) and does two jobs:
 *
 *   - The kernel-log port. Port 0 carries the kernel log, which the QEMU
 *     configuration connects to a host file. It replaces the second UART
 *     (log.serial=com2, still available on x86_64): the kernel itself drives no
 *     device for it. The driver subscribes to the kmsg ring (kmsg_subscribe /
 *     WASMOS_IPC_KMSG_NOTIFY), replays it from the oldest retained byte when it
 *     starts, and then writes every new record, so the port carries the
 *     complete, in-order kernel log from boot on as long as the ring has not
 *     overwritten anything before the driver read it. Bytes it did overwrite
 *     are reported in place by a "[virtio-serial] N bytes ..." line
 *     (logger_stage.c, shared with the logger service). Port 0 is written from
 *     DRIVER_OK on, before the control handshake below: the device delivers
 *     transmitq0 to a console whose host side is open whatever the control
 *     state (QEMU: a virtconsole is host-connected from realize, and
 *     handle_output checks only that), so the replay loses nothing to the
 *     handshake.
 *   - Named ports. With VIRTIO_CONSOLE_F_MULTIPORT the device announces its
 *     ports on the control receive queue (DEVICE_ADD, PORT_NAME, CONSOLE_PORT,
 *     PORT_OPEN for the host side), and a client opens a port by name through
 *     the virtio_serial protocol (VIRTIO_SERIAL_IPC_*, wasmos_driver_abi.h,
 *     docs/architecture/21): every request is a virtio_serial_request_t in a
 *     transfer buffer the client owns and has lent to this driver. One client
 *     holds a port at a time; OPEN sends PORT_OPEN(1) for it, CLOSE (or the
 *     client's end, seen as WASMOS_IPC_HANGUP naming its context) PORT_OPEN(0).
 *     A READ is answered once bytes are buffered for the port, a WRITE once a
 *     transmit buffer takes its bytes; neither waits inside the loop. A console
 *     port (port 0, and any port the device marks CONSOLE_PORT) is not opened
 *     by clients; the driver answers CONSOLE_PORT with PORT_OPEN(1), as
 *     virtio 1.2 §5.3.6.2 requires, and its guest side stays open.
 *
 * Without MULTIPORT the device has port 0 and no control queues: the kernel log
 * is written exactly as above, and every OPEN is refused with NO_MULTIPORT.
 *
 * What the kernel-log port cannot carry: output after the driver is gone -- a
 * panic, the end of a shutdown -- and anything older than the 64 KiB ring when
 * the driver starts. Panic output still reaches COM1, and log.serial=com2 is
 * the port for a boot that never reaches user space.
 *
 * Queues (virtio 1.2 §5.3.2): receiveq0 0, transmitq0 1, control receiveq 2,
 * control transmitq 3, and port n >= 1 receiveq 2(n+1), transmitq 2(n+1)+1.
 * Every queue the device has is set up before DRIVER_OK, as the spec orders;
 * receiveq0 is left unconfigured, since nothing is read from the console. The
 * rings are small (VS_PORT_QUEUE entries per port queue) and share one pinned
 * region sized from max_nr_ports at bring-up. A named port's buffers -- one
 * pinned page of receive buffers and one of transmit buffers -- are allocated
 * the first time a client opens it and kept for the port after (region_alloc
 * has no free); the receive buffers stay posted from then on. A received buffer
 * stays the driver's until a READ has taken all its bytes, so a client that
 * stops reading leaves the device with no buffer to fill and the host is held
 * back (QEMU's chardev stops reading) rather than bytes being dropped.
 *
 * Transmit buffers are never shared between ports: transmitq0 has the kernel
 * log's pool (TX_BUF_COUNT buffers) to itself, and a named port writes from its
 * own VS_PORT_TX_BUFS. A host side that stops reading holds back its own port's
 * WRITEs and nothing else -- not the kernel log, not another port.
 *
 * Answers are never dropped for a full client queue: a deferred answer (READ,
 * WRITE, and the error that ends a waiting request) stays in its request slot
 * until the send is taken, retried on the loop's retry tick, and the slot takes
 * no new request until then. A port its client closed is released to the next
 * OPEN once those answers are delivered. An answer sent in the same turn as its
 * request is a single send, as every service answers (fs-manager's
 * reply_to_client): its sender is waiting on it, so its queue has room unless
 * the client floods itself.
 *
 * Interrupts: one MSI-X vector (table entry 0) for the control receive queue
 * and every port receive queue, bound through pci-bus; without MSI-X the INTx
 * line, armed by pci-bus and routed here, whose every assertion is
 * acknowledged (ISR read and irq_ack) -- under QEMU it can be shared with a
 * virtio-blk disk, and an unacknowledged level re-fires for the driver that
 * shares it. Transmit queues raise nothing (VIRTIO_MSI_NO_VECTOR, and the
 * avail-ring hint for INTx): completions are reclaimed when a buffer is needed,
 * and a full transmit queue is retried on a short loop tick. With neither
 * interrupt kind the loop ticks and polls.
 *
 * Transport: virtio 1.x PCI (virtio_modern.h), registers in BAR 4, granted as
 * region 0. Everything runs on one event loop: kmsg notifications, interrupt
 * events, client requests and the pci-bus exchanges are messages on the
 * service endpoint, and the device's queues are serviced after every turn
 * (vs_pump). No exchange with another process waits for its answer
 * (AGENTS.md): pci-bus is found through a service watch, MSI-X is queried and
 * bound through intents, and registration and READY are intents too.
 *
 * Registration: the process manager binds the service name (and tells the
 * name's watchers) before it answers the registration, so a client can reach
 * the driver before the answer does. Requests are served unless the answer was
 * a refusal: a refused instance's endpoint was never bound to the name.
 *
 * TODO(#1274): only the instance that registers "virtio-serial" first serves
 * named ports; a second console's ports cannot be opened.
 * TODO(#1275): RESIZE is ignored and a console port is never read. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "logger_stage.h"
#include "wasmos/api.h"
#include "wasmos/ipc.h"
#include "wasmos/libsys.h"
#include "wasmos/startup.h"
#include "wasmos/virtio_modern.h"
#include "wasmos/vring.h"
#include "wasmos_driver_abi.h"

/* PCI identity of a virtio console: 0x1AF4 is the Red Hat / virtio vendor id,
 * 0x1003 the transitional device and 0x1043 the modern-only one (0x1040 +
 * virtio device type 3). Both offer the modern interface this driver uses. */
#define VIRTIO_PCI_VENDOR_ID 0x1AF4u
#define VIRTIO_CONSOLE_DEV_TRANSITIONAL 0x1003u
#define VIRTIO_CONSOLE_DEV_MODERN 0x1043u

/* The BAR holding the virtio structures, and the region the manifest grants it
 * as. QEMU places every modern structure in BAR 4; a device that does not is
 * refused by virtio_modern_probe. */
#define VIRTIO_CONSOLE_BAR 4u
#define VIRTIO_CONSOLE_REGION 0

/* Feature bit (virtio 1.2 §5.3.3) and the device configuration (§5.3.4):
 * le16 cols, le16 rows, le32 max_nr_ports, le32 emerg_wr. */
#define VIRTIO_CONSOLE_F_MULTIPORT (1ull << 1)
#define VIRTIO_CONSOLE_CFG_MAX_NR_PORTS 4u

/* Queue numbers (§5.3.2). */
#define VS_Q_PORT0_TX 1u
#define VS_Q_CTRL_RX 2u
#define VS_Q_CTRL_TX 3u

/* Control events (§5.3.6.2): struct { le32 id; le16 event; le16 value; }, a
 * PORT_NAME's name bytes following in the same buffer. */
#define VS_CTRL_DEVICE_READY 0u
#define VS_CTRL_DEVICE_ADD 1u
#define VS_CTRL_DEVICE_REMOVE 2u
#define VS_CTRL_PORT_READY 3u
#define VS_CTRL_CONSOLE_PORT 4u
#define VS_CTRL_RESIZE 5u
#define VS_CTRL_PORT_OPEN 6u
#define VS_CTRL_PORT_NAME 7u
#define VS_CTRL_HDR 8u

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint16_t event;
    uint16_t value;
} vs_ctrl_msg_t;
_Static_assert(sizeof(vs_ctrl_msg_t) == VS_CTRL_HDR, "virtio_console_control is 8 bytes");

/* Ring sizes the driver asks for (capped by what the device offers; both are
 * powers of two, so the minimum is one too). VS_QUEUE_MAX bounds every one of
 * them and sizes the per-queue descriptor-to-buffer map. */
#define VS_QUEUE_MAX 32u
#define VS_PORT0_TX_QUEUE 16u
#define VS_CTRL_RX_QUEUE 32u
#define VS_CTRL_TX_QUEUE 16u
#define VS_PORT_QUEUE 8u
/* Rings are laid out back to back in one region: a descriptor table needs 16-
 * byte alignment and the used ring 4 (virtio 1.2 §2.7), and the modern
 * transport takes each area's address separately, so no ring needs the legacy
 * 4 KiB used-ring alignment. */
#define VS_RING_ALIGN 16u
#define VS_SLICE_ALIGN 64u

/* A control receive buffer: the header and a port name of up to
 * VIRTIO_SERIAL_NAME_MAX bytes. A longer name arrives cut (the device copies
 * what fits) and the port is not openable. */
#define VS_CTRL_RX_BUF (VS_CTRL_HDR + VIRTIO_SERIAL_NAME_MAX)
#define VS_CTRL_TX_BUF 16u

/* The kernel log's transmit buffers, transmitq0's alone: each carries one
 * staged chunk of kernel log (a loss marker plus up to LOGGER_CHUNK bytes). */
#define TX_BUF_SIZE 4096u
#define TX_BUF_COUNT 16u
_Static_assert(TX_BUF_SIZE >= LOGGER_MARKER_MAX + LOGGER_CHUNK, "a staged chunk fits one buffer");

/* A named port's buffers, two pinned pages: four receive buffers, the most
 * bytes buffered for a port that nobody reads, then two transmit buffers, the
 * most bytes of the port's WRITEs the device holds. A WRITE takes up to one
 * transmit buffer. */
#define VS_RX_BUF_SIZE 1024u
#define VS_RX_BUFS 4u
#define VS_PORT_TX_BUF_SIZE 2048u
#define VS_PORT_TX_BUFS 2u
#define VS_PORT_POOL_PAGES 2
_Static_assert(VS_RX_BUFS* VS_RX_BUF_SIZE == 4096u, "a port's receive buffers fill one page");
_Static_assert(VS_PORT_TX_BUFS* VS_PORT_TX_BUF_SIZE == 4096u,
               "a port's transmit buffers fill one page");
_Static_assert(VS_RX_BUFS <= VS_PORT_QUEUE, "every receive buffer has a descriptor");

/* Interrupt delivery on the service endpoint: a routed INTx line arrives as
 * WASMOS_IPC_IRQ_EVENT_TYPE and owes an ack, MSI-X as WASMOS_IPC_MSI_EVENT_TYPE.
 * Both carry the interrupt id as their request_id, so the loop's own request
 * ids start far above any interrupt id. */
#define VS_LOOP_REQ_BASE 0x7B0000
#define VS_MSIX_ENTRY 0u

/* Loop ticks. Bring-up waits at most VS_PCI_WAIT_MS for pci-bus and ticks to
 * expire that wait; kernel log waiting for a transmit buffer, an unsent control
 * message, a WRITE waiting for its port's transmit buffer, or an answer the
 * client's full queue refused is retried every VS_RETRY_MS; a device with no
 * interrupt is polled every VS_POLL_MS. Otherwise the loop parks until a
 * message arrives. */
#define VS_PCI_WAIT_MS 2000
#define VS_BRINGUP_TICK_MS 250
#define VS_RETRY_MS 10
#define VS_POLL_MS 50

/* The service name clients await (docs/architecture/21). */
#define VS_SERVICE_NAME "virtio-serial"

/* One virtqueue of the device: its ring, doorbell, queue number and, per
 * descriptor, the buffer it carries. `num` is 0 for a queue that is not set
 * up. */
typedef struct {
    vring_t vq;
    uint32_t notify;
    uint16_t index;
    uint16_t num;
    uint16_t desc_buf[VS_QUEUE_MAX];
} vs_queue_t;

/* A READ or WRITE slot of a port. WAITING: a request is taken and not yet
 * answered. ANSWERED: its answer (answer_type, answer_a0) is decided and the
 * client's queue has not taken it yet; it is sent again on the retry tick.
 * Either way the slot takes no new request (BUSY). */
#define VS_REQ_IDLE 0u
#define VS_REQ_WAITING 1u
#define VS_REQ_ANSWERED 2u

typedef struct {
    uint8_t state;
    int32_t endpoint;
    int32_t request_id;
    int32_t buffer_id;
    uint32_t offset;
    uint32_t len;
    int32_t answer_type;
    int32_t answer_a0;
} vs_pending_t;

/* One port the device may announce. `present` between DEVICE_ADD and
 * DEVICE_REMOVE. `owner_context` is the client holding it (0: none);
 * `removed` says the device removed it under that client, whose requests are
 * answered PORT_REMOVED until it closes the handle, ends, or the device adds
 * the id again. `closing` says the client's handle names nothing any more (a
 * CLOSE, or a re-added id) while answers are still owed to it; the port opens
 * to the next client once they are delivered. */
typedef struct {
    vs_queue_t rxq;
    vs_queue_t txq;
    uint8_t present;
    uint8_t console;
    uint8_t host_connected;
    uint8_t removed;
    uint8_t ready_owed; /* PORT_READY not yet sent */
    uint8_t ready_value;
    uint8_t open_owed; /* PORT_OPEN(guest_open) not yet sent */
    uint8_t guest_open;
    uint8_t closing;
    uint8_t name_too_long;
    uint32_t name_len;
    char name[VIRTIO_SERIAL_NAME_MAX];
    /* Receive buffers (one page) then transmit buffers (one page), 0 until the
     * first OPEN. */
    uint8_t* rx_pool;
    uint64_t rx_phys;
    uint8_t rx_posted;
    uint8_t* tx_pool;
    uint64_t tx_phys;
    uint16_t tx_free[VS_PORT_TX_BUFS];
    uint32_t tx_free_top;
    /* Received buffers not yet read, oldest first; rx_taken bytes of the oldest
     * are read already. */
    uint8_t fill_buf[VS_RX_BUFS];
    uint16_t fill_len[VS_RX_BUFS];
    uint32_t fill_head;
    uint32_t fill_count;
    uint32_t rx_taken;
    int32_t owner_context;
    vs_pending_t read;
    vs_pending_t write;
} vs_port_t;

typedef struct {
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint8_t irq;
    uint16_t device_id;
    uint8_t msix_enabled;
    uint8_t irq_routed;
    uint32_t msix_vector;
    virtio_modern_t vm;
} vs_device_t;

static int32_t g_proc_ep = -1;
static int32_t g_ep = -1;
static int32_t g_pci_ep = -1;
static wasmos_sys_event_loop_t g_loop;
static wasmos_sys_svc_watch_set_t g_watches;
static wasmos_sys_svc_watch_t g_pci_watch;
static int32_t g_register_bid = -1;
static uint8_t g_bringup_done;
static uint8_t g_live;
/* The registration's answer: requests are served unless it was a refusal. */
#define VS_REG_PENDING 0u
#define VS_REG_SERVING 1u
#define VS_REG_REFUSED 2u
static uint8_t g_registration;
static vs_device_t g_dev;
static logger_stage_t g_stage;

static uint8_t g_multiport;
static uint32_t g_max_ports; /* ports the device may announce; 1 without MULTIPORT */
static vs_port_t* g_ports;   /* g_max_ports entries */
static vs_queue_t g_ctrl_rxq;
static vs_queue_t g_ctrl_txq;
static uint8_t* g_ctrl_rx_bufs;
static uint64_t g_ctrl_rx_phys;
static uint8_t* g_ctrl_tx_bufs;
static uint64_t g_ctrl_tx_phys;
static uint16_t g_ctrl_tx_free[VS_QUEUE_MAX];
static uint32_t g_ctrl_tx_free_top;
static uint8_t g_device_ready_owed;

static uint8_t* g_tx_pool;
static uint64_t g_tx_pool_phys;
static uint16_t g_tx_free[TX_BUF_COUNT];
static uint32_t g_tx_free_top;

/* Work the loop must come back to without a message: the kernel log or a WRITE
 * stopped for want of a transmit buffer, or a control message or an answer is
 * still owed. */
static uint8_t g_retry;

static uint32_t vs_bdf(void) {
    return ((uint32_t)g_dev.bus << 8) | ((uint32_t)g_dev.slot << 3) | (uint32_t)g_dev.function;
}

static int parse_hex_n(const char* s, uint32_t digits, uint32_t* out) {
    uint32_t value = 0;
    if (!s || !out || digits == 0u) {
        return -1;
    }
    for (uint32_t i = 0; i < digits; ++i) {
        char ch = s[i];
        uint32_t nibble;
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
    uint32_t key_len = (uint32_t)strlen(key);
    uint32_t i = 0;
    for (;;) {
        while (args[i] == ' ') {
            i++;
        }
        if (args[i] == '\0') {
            return 0;
        }
        if (strncmp(&args[i], key, key_len) == 0) {
            return &args[i + key_len];
        }
        while (args[i] != '\0' && args[i] != ' ') {
            i++;
        }
    }
}

/* A PCI-rule spawn names the matched function and its INTx line in the startup
 * args; the driver is spawned for exactly that device. */
static int probe_from_startup_args(void) {
    char args[128];
    uint32_t bus = 0, slot = 0, function = 0, vendor_id = 0, device_id = 0, irq = 0;
    if (wasmos_startup_args(args, sizeof(args)) == 0u) {
        return -1;
    }
    const char* pci = find_token_value(args, "pci=");
    const char* vendor = find_token_value(args, "vendor=");
    const char* device = find_token_value(args, "device=");
    const char* irq_arg = find_token_value(args, "irq=");
    if (!pci || !vendor || !device || !irq_arg || parse_hex_n(pci, 2u, &bus) != 0 ||
        pci[2] != ':' || parse_hex_n(pci + 3, 2u, &slot) != 0 || pci[5] != '.' ||
        parse_hex_n(pci + 6, 2u, &function) != 0 || parse_hex_n(vendor, 4u, &vendor_id) != 0 ||
        parse_hex_n(device, 4u, &device_id) != 0 || parse_hex_n(irq_arg, 2u, &irq) != 0) {
        return -1;
    }
    if (vendor_id != VIRTIO_PCI_VENDOR_ID ||
        (device_id != VIRTIO_CONSOLE_DEV_TRANSITIONAL && device_id != VIRTIO_CONSOLE_DEV_MODERN)) {
        return -1;
    }
    g_dev.bus = (uint8_t)bus;
    g_dev.slot = (uint8_t)slot;
    g_dev.function = (uint8_t)function;
    g_dev.irq = (uint8_t)irq;
    g_dev.device_id = (uint16_t)device_id;
    return 0;
}

static void vs_fatal(const char* msg, int32_t status) {
    (void)printf("%s", msg);
    (void)virtio_modern_reset(&g_dev.vm);
    (void)wasmos_proc_exit(status);
    __builtin_trap();
}

// ------------------------------------------------------------------- queues

static void vs_queue_notify(void* user) {
    const vs_queue_t* q = (const vs_queue_t*)user;
    virtio_modern_notify(&g_dev.vm, q->notify, q->index);
}

/* Bytes of the ring region a queue of `num` entries takes. */
static uint32_t vs_slice_bytes(uint16_t num) {
    return (uint32_t)vring_align_up(vring_size(num, VS_RING_ALIGN), VS_SLICE_ALIGN);
}

/* The ring size to use for queue `index`: `want` capped by what the device
 * offers, 0 for a queue the device does not have. */
static uint16_t vs_queue_num(uint16_t index, uint16_t want) {
    uint16_t offered = virtio_modern_queue_size(&g_dev.vm, index);
    if (offered == 0u) {
        return 0;
    }
    return offered < want ? offered : want;
}

/* Lays queue `q` out at *cursor of the ring region and hands it to the device,
 * bound to the MSI-X entry when `interrupts` and MSI-X is live. A queue that
 * raises no interrupt also carries the avail-ring hint, which is what keeps an
 * INTx device quiet for it. Returns 0, or -1 when the device refuses. */
static int vs_queue_setup(vs_queue_t* q, uint16_t index, uint16_t num, uint8_t* region,
                          uint64_t region_phys, uint32_t* cursor, int interrupts) {
    uint32_t bytes = vs_slice_bytes(num);
    q->index = index;
    if (vring_layout(&q->vq, region + *cursor, region_phys + *cursor, bytes, num, VS_RING_ALIGN) !=
        0) {
        return -1;
    }
    *cursor += bytes;
    vring_set_notify(&q->vq, vs_queue_notify, q);
    if (!interrupts || (!g_dev.msix_enabled && !g_dev.irq_routed)) {
        vring_disable_interrupts(&q->vq);
    }
    uint16_t entry = (interrupts && g_dev.msix_enabled) ? (uint16_t)VS_MSIX_ENTRY
                                                        : (uint16_t)VIRTIO_MSI_NO_VECTOR;
    if (virtio_modern_queue_enable(&g_dev.vm, index, &q->vq, entry, &q->notify) != 0) {
        return -1;
    }
    q->num = num;
    return 0;
}

/* Gives receive buffer `b` (of `size` bytes at `phys`) to queue `q`. Every
 * receive queue has at least as many descriptors as buffers, so one is free. */
static void vs_rx_post(vs_queue_t* q, uint16_t b, uint64_t phys, uint32_t size) {
    int32_t d = vring_alloc_desc(&q->vq, phys, size, VRING_DESC_F_WRITE);
    if (d < 0) {
        return;
    }
    q->desc_buf[d] = b;
    vring_publish(&q->vq, (uint16_t)d);
}

/* Sets up every queue the device has and the control receive buffers, in one
 * region. Returns 0, or -1 (the caller marks the device FAILED). */
static int vs_setup_queues(void) {
    uint16_t nums[2];
    uint16_t tx0 = vs_queue_num((uint16_t)VS_Q_PORT0_TX, VS_PORT0_TX_QUEUE);
    uint16_t crx = 0, ctx = 0;
    uint32_t bytes;
    if (tx0 == 0u) {
        return -1;
    }
    bytes = vs_slice_bytes(tx0);
    if (g_multiport) {
        crx = vs_queue_num((uint16_t)VS_Q_CTRL_RX, VS_CTRL_RX_QUEUE);
        ctx = vs_queue_num((uint16_t)VS_Q_CTRL_TX, VS_CTRL_TX_QUEUE);
        if (crx == 0u || ctx == 0u) {
            return -1;
        }
        bytes += vs_slice_bytes(crx) + vs_slice_bytes(ctx);
        for (uint32_t n = 1; n < g_max_ports; ++n) {
            nums[0] = vs_queue_num((uint16_t)(2u * (n + 1u)), VS_PORT_QUEUE);
            nums[1] = vs_queue_num((uint16_t)(2u * (n + 1u) + 1u), VS_PORT_QUEUE);
            bytes +=
                (nums[0] ? vs_slice_bytes(nums[0]) : 0u) + (nums[1] ? vs_slice_bytes(nums[1]) : 0u);
        }
        bytes += (uint32_t)vring_align_up((uint64_t)ctx * VS_CTRL_TX_BUF, VS_SLICE_ALIGN);
        bytes += (uint32_t)crx * VS_CTRL_RX_BUF;
    }
    int32_t pages = (int32_t)((bytes + 0xFFFu) / 0x1000u);
    uint64_t phys = 0;
    int32_t off = wasmos_region_alloc(pages, WASMOS_REGION_CACHE_WB, &phys);
    int32_t pool_off = wasmos_region_alloc(
        (int32_t)((TX_BUF_COUNT * TX_BUF_SIZE) / 0x1000u), WASMOS_REGION_CACHE_WB, &g_tx_pool_phys);
    if (off < 0 || pool_off < 0) {
        (void)printf("[virtio-serial] ring or transmit pool allocation failed (%d, %d)\n",
                     (int)off,
                     (int)pool_off);
        return -1;
    }
    uint8_t* region = ptr_cast(uint8_t, (uint32_t)off);
    uint32_t cursor = 0;
    g_tx_pool = ptr_cast(uint8_t, (uint32_t)pool_off);
    for (uint32_t i = 0; i < TX_BUF_COUNT; ++i) {
        g_tx_free[i] = (uint16_t)i;
    }
    g_tx_free_top = TX_BUF_COUNT;

    if (vs_queue_setup(&g_ports[0].txq, (uint16_t)VS_Q_PORT0_TX, tx0, region, phys, &cursor, 0) !=
        0) {
        return -1;
    }
    if (!g_multiport) {
        return 0;
    }
    if (vs_queue_setup(&g_ctrl_rxq, (uint16_t)VS_Q_CTRL_RX, crx, region, phys, &cursor, 1) != 0 ||
        vs_queue_setup(&g_ctrl_txq, (uint16_t)VS_Q_CTRL_TX, ctx, region, phys, &cursor, 0) != 0) {
        return -1;
    }
    for (uint32_t n = 1; n < g_max_ports; ++n) {
        vs_port_t* p = &g_ports[n];
        uint16_t rx_index = (uint16_t)(2u * (n + 1u));
        uint16_t rx = vs_queue_num(rx_index, VS_PORT_QUEUE);
        uint16_t tx = vs_queue_num((uint16_t)(rx_index + 1u), VS_PORT_QUEUE);
        if ((rx != 0u && vs_queue_setup(&p->rxq, rx_index, rx, region, phys, &cursor, 1) != 0) ||
            (tx != 0u &&
             vs_queue_setup(&p->txq, (uint16_t)(rx_index + 1u), tx, region, phys, &cursor, 0) !=
                 0)) {
            return -1;
        }
    }
    g_ctrl_tx_bufs = region + cursor;
    g_ctrl_tx_phys = phys + cursor;
    cursor += (uint32_t)vring_align_up((uint64_t)ctx * VS_CTRL_TX_BUF, VS_SLICE_ALIGN);
    for (uint32_t i = 0; i < ctx; ++i) {
        g_ctrl_tx_free[i] = (uint16_t)i;
    }
    g_ctrl_tx_free_top = ctx;
    g_ctrl_rx_bufs = region + cursor;
    g_ctrl_rx_phys = phys + cursor;
    for (uint16_t b = 0; b < crx; ++b) {
        vs_rx_post(&g_ctrl_rxq, b, g_ctrl_rx_phys + (uint64_t)b * VS_CTRL_RX_BUF, VS_CTRL_RX_BUF);
    }
    return 0;
}

/* Returns every transmit buffer the device has finished with on queue `q` to
 * `free_stack`. */
static void vs_tx_reclaim(vs_queue_t* q, uint16_t* free_stack, uint32_t* top, uint32_t cap) {
    uint32_t len = 0;
    int32_t id;
    if (q->num == 0u) {
        return;
    }
    while ((id = vring_get_used(&q->vq, &len)) >= 0) {
        if ((uint32_t)id < q->num && *top < cap) {
            free_stack[(*top)++] = q->desc_buf[id];
        }
        vring_free_desc(&q->vq, (uint16_t)id);
    }
}

static void vs_tx_reclaim_all(void) {
    vs_tx_reclaim(&g_ports[0].txq, g_tx_free, &g_tx_free_top, TX_BUF_COUNT);
    if (!g_multiport) {
        return;
    }
    vs_tx_reclaim(&g_ctrl_txq, g_ctrl_tx_free, &g_ctrl_tx_free_top, g_ctrl_txq.num);
    for (uint32_t n = 1; n < g_max_ports; ++n) {
        vs_port_t* p = &g_ports[n];
        if (p->tx_pool) {
            vs_tx_reclaim(&p->txq, p->tx_free, &p->tx_free_top, VS_PORT_TX_BUFS);
        }
    }
}

/* A free buffer of `free_stack` and a descriptor on `q` for it, or -1 when
 * either is missing (the device still has them). */
static int32_t vs_tx_take(vs_queue_t* q, uint16_t* free_stack, uint32_t* top) {
    if (*top == 0u || q->num == 0u || q->vq.num_free == 0u) {
        return -1;
    }
    return (int32_t)free_stack[--(*top)];
}

/* Hands buffer `b` of `free_stack`, `len` bytes at `phys`, to queue `q`. */
static void vs_tx_submit(vs_queue_t* q, uint16_t b, uint64_t phys, uint32_t len,
                         uint16_t* free_stack, uint32_t* top) {
    int32_t d = vring_alloc_desc(&q->vq, phys, len, 0u);
    if (d < 0) {
        free_stack[(*top)++] = b;
        return;
    }
    q->desc_buf[d] = b;
    vring_publish(&q->vq, (uint16_t)d);
    vring_kick(&q->vq);
}

// ---------------------------------------------------------------- kernel log

static int32_t stage_read(void* user, uint8_t* dst, int32_t len, uint64_t* seq) {
    (void)user;
    return wasmos_kmsg_read(dst, len, seq);
}

/* Writes everything the ring holds past the last byte written, as far as
 * transmit buffers allow. A chunk is staged only with a buffer in hand, so
 * nothing read from the ring waits outside it; when the buffers run out the
 * rest stays in the ring and g_retry brings the loop back. */
static void vs_drain_kernel_log(void) {
    vs_queue_t* q = &g_ports[0].txq;
    for (;;) {
        int32_t b = vs_tx_take(q, g_tx_free, &g_tx_free_top);
        if (b < 0) {
            g_retry = 1;
            return;
        }
        int32_t n = logger_stage_next(&g_stage, stage_read, 0);
        if (n <= 0) {
            g_tx_free[g_tx_free_top++] = (uint16_t)b;
            return;
        }
        memcpy(g_tx_pool + (uint32_t)b * TX_BUF_SIZE, g_stage.out, (uint32_t)n);
        vs_tx_submit(q,
                     (uint16_t)b,
                     g_tx_pool_phys + (uint64_t)b * TX_BUF_SIZE,
                     (uint32_t)n,
                     g_tx_free,
                     &g_tx_free_top);
    }
}

// ------------------------------------------------------------ control queue

/* Sends what the control protocol owes the device, as far as control transmit
 * buffers allow: DEVICE_READY first, then each port's PORT_READY before its
 * PORT_OPEN. Owed messages are flags on the port, so a client that opens and
 * closes faster than the device answers coalesces into the last state. */
static void vs_ctrl_send(uint32_t id, uint16_t event, uint16_t value) {
    uint16_t b = g_ctrl_tx_free[--g_ctrl_tx_free_top];
    vs_ctrl_msg_t msg = {id, event, value};
    memcpy(g_ctrl_tx_bufs + (uint32_t)b * VS_CTRL_TX_BUF, &msg, sizeof(msg));
    int32_t d = vring_alloc_desc(
        &g_ctrl_txq.vq, g_ctrl_tx_phys + (uint64_t)b * VS_CTRL_TX_BUF, VS_CTRL_HDR, 0u);
    if (d < 0) {
        g_ctrl_tx_free[g_ctrl_tx_free_top++] = b;
        return;
    }
    g_ctrl_txq.desc_buf[d] = b;
    vring_publish(&g_ctrl_txq.vq, (uint16_t)d);
}

static int vs_ctrl_room(void) {
    return g_ctrl_tx_free_top > 0u && g_ctrl_txq.vq.num_free > 0u;
}

static void vs_ctrl_flush(void) {
    int sent = 0;
    if (!g_multiport || !g_live) {
        return;
    }
    if (g_device_ready_owed) {
        if (!vs_ctrl_room()) {
            g_retry = 1;
            return;
        }
        vs_ctrl_send(0u, (uint16_t)VS_CTRL_DEVICE_READY, 1u);
        g_device_ready_owed = 0;
        sent = 1;
    }
    for (uint32_t n = 0; n < g_max_ports; ++n) {
        vs_port_t* p = &g_ports[n];
        if (p->ready_owed) {
            if (!vs_ctrl_room()) {
                g_retry = 1;
                break;
            }
            vs_ctrl_send(n, (uint16_t)VS_CTRL_PORT_READY, p->ready_value);
            p->ready_owed = 0;
            sent = 1;
        }
        if (p->open_owed && !p->ready_owed) {
            if (!vs_ctrl_room()) {
                g_retry = 1;
                break;
            }
            vs_ctrl_send(n, (uint16_t)VS_CTRL_PORT_OPEN, p->guest_open);
            p->open_owed = 0;
            sent = 1;
        }
    }
    if (sent) {
        vring_kick(&g_ctrl_txq.vq);
    }
}

/* Sends the decided answer of slot `req`. A full client queue keeps it
 * ANSWERED for the retry tick; once the send is taken -- or refused for good,
 * the client's endpoint being gone (its hangup closes the port) -- the slot is
 * free. */
static void vs_deliver(vs_pending_t* req) {
    if (req->state != VS_REQ_ANSWERED) {
        return;
    }
    int32_t rc = wasmos_ipc_send(
        req->endpoint, g_ep, req->answer_type, req->request_id, req->answer_a0, 0, 0, 0);
    if (rc == WASMOS_FULL) {
        g_retry = 1;
        return;
    }
    req->state = VS_REQ_IDLE;
}

/* Decides the answer of the waiting request in `req` and sends it. */
static void vs_settle(vs_pending_t* req, int32_t type, int32_t a0) {
    req->state = VS_REQ_ANSWERED;
    req->answer_type = type;
    req->answer_a0 = a0;
    vs_deliver(req);
}

/* Answers the waiting request in `req`, if any, with `code`. An answer already
 * decided stands. */
static void vs_fail_pending(vs_pending_t* req, int32_t code) {
    if (req->state == VS_REQ_WAITING) {
        vs_settle(req, VIRTIO_SERIAL_IPC_ERROR, code);
    }
}

/* Hands a port its client CLOSEd (or lost to a re-added id) to the next OPEN
 * once every answer owed to that client is delivered. */
static void vs_release_if_done(vs_port_t* p) {
    if (p->closing && p->read.state == VS_REQ_IDLE && p->write.state == VS_REQ_IDLE) {
        p->owner_context = 0;
        p->closing = 0;
    }
}

/* A port a client can open: it has both queues, and its receive queue a
 * descriptor for every receive buffer. */
static int vs_port_usable(const vs_port_t* p) {
    return p->rxq.num >= VS_RX_BUFS && p->txq.num != 0u;
}

/* Gives every received buffer of `p` that no READ has taken back to the
 * device. */
static void vs_rx_discard(vs_port_t* p) {
    while (p->fill_count > 0u) {
        uint8_t b = p->fill_buf[p->fill_head];
        vs_rx_post(&p->rxq, b, p->rx_phys + (uint64_t)b * VS_RX_BUF_SIZE, VS_RX_BUF_SIZE);
        p->fill_head = (p->fill_head + 1u) % VS_RX_BUFS;
        p->fill_count--;
    }
    p->rx_taken = 0;
    if (p->rxq.num != 0u) {
        vring_kick(&p->rxq.vq);
    }
}

static void vs_on_ctrl(const uint8_t* buf, uint32_t len) {
    vs_ctrl_msg_t msg;
    if (len < VS_CTRL_HDR) {
        return;
    }
    memcpy(&msg, buf, sizeof(msg));
    if (msg.id >= g_max_ports) {
        /* An id past max_nr_ports, which the device must not announce
         * (virtio 1.2 §5.3.6.2): it has no queues and no entry, and the message
         * is dropped unanswered. */
        if (msg.event == VS_CTRL_DEVICE_ADD) {
            (void)printf("[virtio-serial] port %u is beyond max_nr_ports %u\n",
                         (unsigned)msg.id,
                         (unsigned)g_max_ports);
        }
        return;
    }
    vs_port_t* p = &g_ports[msg.id];
    switch (msg.event) {
    case VS_CTRL_DEVICE_ADD:
        /* A port the device adds is a new port. A client still holding the id
         * -- removed under it, or (against the spec) never removed -- keeps
         * nothing: what it has waiting is answered PORT_REMOVED, its handle
         * names nothing from here on (BAD_HANDLE), and the port opens to the
         * next client once those answers are delivered. */
        if (p->owner_context != 0 && !p->closing) {
            vs_fail_pending(&p->read, WASMOS_ERR_VSERIAL_PORT_REMOVED);
            vs_fail_pending(&p->write, WASMOS_ERR_VSERIAL_PORT_REMOVED);
            vs_rx_discard(p);
            p->closing = 1;
            vs_release_if_done(p);
        }
        p->removed = 0;
        p->present = 1;
        p->console = 0;
        p->host_connected = 0;
        p->guest_open = 0;
        p->open_owed = 0;
        p->name_len = 0;
        p->name_too_long = 0;
        /* Port 0 is the console, whose transmit queue is all it needs; any
         * other port is usable only with both its queues (§5.3.6.1: a port the
         * driver cannot use is answered PORT_READY(0)). */
        p->ready_value = (msg.id == 0u || vs_port_usable(p)) ? 1u : 0u;
        p->ready_owed = 1;
        break;
    case VS_CTRL_DEVICE_REMOVE:
        /* Nothing more is owed to a removed port: no PORT_READY, no PORT_OPEN. */
        p->present = 0;
        p->console = 0;
        p->host_connected = 0;
        p->guest_open = 0;
        p->ready_owed = 0;
        p->open_owed = 0;
        p->name_len = 0;
        if (p->owner_context != 0 && !p->closing) {
            p->removed = 1;
            vs_fail_pending(&p->read, WASMOS_ERR_VSERIAL_PORT_REMOVED);
            vs_fail_pending(&p->write, WASMOS_ERR_VSERIAL_PORT_REMOVED);
        }
        vs_rx_discard(p);
        break;
    case VS_CTRL_CONSOLE_PORT:
        /* §5.3.6.2: the driver MUST answer CONSOLE_PORT with PORT_OPEN(1). A
         * console's guest side stays open; it carries the kernel log. */
        p->console = msg.value != 0u;
        if (p->console && p->present) {
            p->guest_open = 1;
            p->open_owed = 1;
        }
        break;
    case VS_CTRL_PORT_OPEN:
        p->host_connected = msg.value != 0u;
        break;
    case VS_CTRL_PORT_NAME: {
        /* The name is the bytes after the header up to the first NUL, if any:
         * the spec sends it without a terminator (§5.3.6.2), QEMU 8.2
         * appends one (hw/char/virtio-serial-bus.c, buffer_len =
         * sizeof(cpkt) + strlen(name) + 1). */
        const uint8_t* name = buf + VS_CTRL_HDR;
        uint32_t name_len = 0;
        while (name_len < len - VS_CTRL_HDR && name[name_len] != 0u) {
            name_len++;
        }
        if (name_len >= VIRTIO_SERIAL_NAME_MAX) {
            /* A name filling the buffer may have been cut by the device. */
            p->name_too_long = 1;
            p->name_len = 0;
        } else {
            p->name_too_long = 0;
            p->name_len = name_len;
            memcpy(p->name, name, name_len);
        }
        break;
    }
    case VS_CTRL_RESIZE:
        /* TODO(#1275): console geometry is not tracked. */
    default:
        break;
    }
}

static void vs_drain_ctrl(void) {
    uint32_t len = 0;
    int32_t id;
    int reposted = 0;
    if (!g_multiport) {
        return;
    }
    while ((id = vring_get_used(&g_ctrl_rxq.vq, &len)) >= 0) {
        uint16_t b = (uint32_t)id < g_ctrl_rxq.num ? g_ctrl_rxq.desc_buf[id] : 0xFFFFu;
        vring_free_desc(&g_ctrl_rxq.vq, (uint16_t)id);
        if (b >= g_ctrl_rxq.num) {
            continue;
        }
        vs_on_ctrl(g_ctrl_rx_bufs + (uint32_t)b * VS_CTRL_RX_BUF,
                   len < VS_CTRL_RX_BUF ? len : VS_CTRL_RX_BUF);
        vs_rx_post(&g_ctrl_rxq, b, g_ctrl_rx_phys + (uint64_t)b * VS_CTRL_RX_BUF, VS_CTRL_RX_BUF);
        reposted = 1;
    }
    if (reposted) {
        vring_kick(&g_ctrl_rxq.vq);
    }
}

// ------------------------------------------------------------------ receive

/* Moves every receive buffer the device filled for `p` onto its queue of
 * unread buffers. One that arrives while no client holds the port -- bytes in
 * flight across a CLOSE -- goes straight back to the device. */
static void vs_drain_port_rx(vs_port_t* p) {
    uint32_t len = 0;
    int32_t id;
    int reposted = 0;
    if (p->rxq.num == 0u || !p->rx_posted) {
        return;
    }
    while ((id = vring_get_used(&p->rxq.vq, &len)) >= 0) {
        uint16_t b = (uint32_t)id < p->rxq.num ? p->rxq.desc_buf[id] : 0xFFFFu;
        vring_free_desc(&p->rxq.vq, (uint16_t)id);
        if (b >= VS_RX_BUFS) {
            continue;
        }
        if (p->owner_context == 0 || p->closing || p->removed || len == 0u ||
            p->fill_count >= VS_RX_BUFS) {
            vs_rx_post(&p->rxq, b, p->rx_phys + (uint64_t)b * VS_RX_BUF_SIZE, VS_RX_BUF_SIZE);
            reposted = 1;
            continue;
        }
        uint32_t slot = (p->fill_head + p->fill_count) % VS_RX_BUFS;
        p->fill_buf[slot] = (uint8_t)b;
        p->fill_len[slot] = (uint16_t)(len < VS_RX_BUF_SIZE ? len : VS_RX_BUF_SIZE);
        p->fill_count++;
    }
    if (reposted) {
        vring_kick(&p->rxq.vq);
    }
}

/* Answers the waiting READ of `p` when bytes are buffered: copies up to its
 * length into the client's buffer, gives the emptied receive buffers back to
 * the device, and answers with the count. A copy that fails answers with its
 * code and leaves every byte buffered for the next READ. */
static void vs_serve_read(vs_port_t* p) {
    vs_pending_t* r = &p->read;
    if (r->state != VS_REQ_WAITING || p->fill_count == 0u) {
        return;
    }
    uint32_t done = 0;
    uint32_t taken = p->rx_taken;
    uint32_t i = 0;
    while (done < r->len && i < p->fill_count) {
        uint32_t slot = (p->fill_head + i) % VS_RX_BUFS;
        uint32_t avail = p->fill_len[slot] - taken;
        uint32_t chunk = avail < r->len - done ? avail : r->len - done;
        int32_t rc = wasmos_xfer_buffer_write(
            r->buffer_id,
            p->rx_pool + (uint32_t)p->fill_buf[slot] * VS_RX_BUF_SIZE + taken,
            (int32_t)chunk,
            (int32_t)(r->offset + done));
        if (rc < 0) {
            vs_fail_pending(r, rc);
            return;
        }
        done += chunk;
        taken += chunk;
        if (taken == p->fill_len[slot]) {
            taken = 0;
            i++;
        }
    }
    for (uint32_t k = 0; k < i; ++k) {
        uint8_t b = p->fill_buf[p->fill_head];
        vs_rx_post(&p->rxq, b, p->rx_phys + (uint64_t)b * VS_RX_BUF_SIZE, VS_RX_BUF_SIZE);
        p->fill_head = (p->fill_head + 1u) % VS_RX_BUFS;
        p->fill_count--;
    }
    p->rx_taken = taken;
    if (i > 0u) {
        vring_kick(&p->rxq.vq);
    }
    vs_settle(r, VIRTIO_SERIAL_IPC_RESP, (int32_t)done);
}

/* Answers the waiting WRITE of `p` once one of the port's transmit buffers is
 * free: copies up to one buffer of the client's bytes into it, hands it to the
 * port's transmit queue, and answers with the count. */
static void vs_serve_write(vs_port_t* p) {
    vs_pending_t* w = &p->write;
    if (w->state != VS_REQ_WAITING) {
        return;
    }
    if (!p->host_connected) {
        vs_fail_pending(w, WASMOS_ERR_VSERIAL_NOT_CONNECTED);
        return;
    }
    int32_t b = vs_tx_take(&p->txq, p->tx_free, &p->tx_free_top);
    if (b < 0) {
        g_retry = 1;
        return;
    }
    uint32_t n = w->len < VS_PORT_TX_BUF_SIZE ? w->len : VS_PORT_TX_BUF_SIZE;
    uint8_t* dst = p->tx_pool + (uint32_t)b * VS_PORT_TX_BUF_SIZE;
    int32_t rc = wasmos_xfer_buffer_read(w->buffer_id, dst, (int32_t)n, (int32_t)w->offset);
    if (rc < 0) {
        p->tx_free[p->tx_free_top++] = (uint16_t)b;
        vs_fail_pending(w, rc);
        return;
    }
    vs_tx_submit(&p->txq,
                 (uint16_t)b,
                 p->tx_phys + (uint64_t)b * VS_PORT_TX_BUF_SIZE,
                 n,
                 p->tx_free,
                 &p->tx_free_top);
    vs_settle(w, VIRTIO_SERIAL_IPC_RESP, (int32_t)n);
}

/* Services the device after every loop turn: reclaims transmit buffers, takes
 * control and port receive completions, sends what the control protocol owes,
 * writes the kernel log, and answers the READs and WRITEs that can now be
 * answered. The kernel log goes before client WRITEs, so a client cannot hold
 * the log back. */
static void vs_pump(void) {
    if (!g_live) {
        return;
    }
    g_retry = 0;
    if (!g_dev.msix_enabled && !g_dev.irq_routed) {
        /* Polled: a device that raised INTx despite the avail-ring hint is
         * de-asserted by the ISR read. */
        (void)virtio_modern_isr(&g_dev.vm);
    }
    vs_tx_reclaim_all();
    vs_drain_ctrl();
    vs_ctrl_flush();
    vs_drain_kernel_log();
    for (uint32_t n = 1; g_multiport && n < g_max_ports; ++n) {
        vs_port_t* p = &g_ports[n];
        vs_drain_port_rx(p);
        if (p->owner_context == 0) {
            continue;
        }
        vs_deliver(&p->read);
        vs_deliver(&p->write);
        vs_serve_write(p);
        vs_serve_read(p);
        vs_release_if_done(p);
    }
}

// ------------------------------------------------------------------ clients

/* Ends `p`'s client: answers whatever it has waiting with `code`, gives its
 * unread bytes back to the device, and tells the device the guest side is
 * closed (a removed port's guest side ended with it). The handle names nothing
 * from here on; the port opens to the next client once the answers owed to
 * this one are delivered. */
static void vs_close_port(vs_port_t* p, int32_t code) {
    vs_fail_pending(&p->read, code);
    vs_fail_pending(&p->write, code);
    vs_rx_discard(p);
    if (p->guest_open) {
        p->open_owed = 1;
    }
    p->guest_open = 0;
    p->removed = 0;
    p->closing = 1;
    vs_release_if_done(p);
    vs_ctrl_flush();
}

/* Allocates `p`'s buffers (receive page, transmit page) the first time a
 * client opens it and posts the receive buffers, which stay posted from then
 * on. Returns 0 or the region allocation's code. */
static int32_t vs_rx_prepare(vs_port_t* p) {
    if (p->rx_posted) {
        return 0;
    }
    if (!p->rx_pool) {
        uint64_t phys = 0;
        int32_t off = wasmos_region_alloc(VS_PORT_POOL_PAGES, WASMOS_REGION_CACHE_WB, &phys);
        if (off < 0) {
            return off;
        }
        p->rx_pool = ptr_cast(uint8_t, (uint32_t)off);
        p->rx_phys = phys;
        p->tx_pool = p->rx_pool + VS_RX_BUFS * VS_RX_BUF_SIZE;
        p->tx_phys = phys + (uint64_t)VS_RX_BUFS * VS_RX_BUF_SIZE;
        for (uint16_t b = 0; b < VS_PORT_TX_BUFS; ++b) {
            p->tx_free[b] = b;
        }
        p->tx_free_top = VS_PORT_TX_BUFS;
    }
    for (uint16_t b = 0; b < VS_RX_BUFS; ++b) {
        vs_rx_post(&p->rxq, b, p->rx_phys + (uint64_t)b * VS_RX_BUF_SIZE, VS_RX_BUF_SIZE);
    }
    vring_kick(&p->rxq.vq);
    p->rx_posted = 1;
    return 0;
}

/* Whether `len` bytes at `offset` lie inside a transfer buffer of `size`
 * bytes, without overflow. */
static int vs_range_ok(uint32_t offset, uint32_t len, uint32_t size) {
    return len <= size && offset <= size - len;
}

/* The request a message carries, checked: its buffer lent by the sender with
 * `rights`, its descriptor inside the buffer, readable and well formed, and
 * the data range it names inside the buffer too -- every transfer buffer has
 * the capacity xfer_buffer_size reports, so a range checked here never fails a
 * copy halfway for being out of range, and every offset fits an int32. Returns
 * 0 with *req and *context set, or the code to answer with. */
static int32_t vs_take_request(const wasmos_ipc_message_t* msg, int32_t rights,
                               virtio_serial_request_t* req, int32_t* context) {
    int32_t bid = (int32_t)msg->arg0;
    int32_t size = wasmos_xfer_buffer_size();
    *context = wasmos_ipc_endpoint_owner((int32_t)msg->source);
    if (*context <= 0) {
        return WASMOS_ERR_VSERIAL_NOT_LENT;
    }
    if (size <= 0 || (uint32_t)msg->arg2 < sizeof(*req) ||
        !vs_range_ok((uint32_t)msg->arg1, (uint32_t)sizeof(*req), (uint32_t)size)) {
        return WASMOS_ERR_VSERIAL_BAD_REQUEST;
    }
    if (bid <= 0 || wasmos_xfer_buffer_lent_by(bid, *context, rights) != 0) {
        return WASMOS_ERR_VSERIAL_NOT_LENT;
    }
    int32_t rc = wasmos_xfer_buffer_read(bid, req, (int32_t)sizeof(*req), (int32_t)msg->arg1);
    if (rc < 0) {
        return rc;
    }
    if (req->version != VIRTIO_SERIAL_REQUEST_VERSION || req->flags != 0u ||
        !vs_range_ok(req->data_offset, req->data_len, (uint32_t)size)) {
        return WASMOS_ERR_VSERIAL_BAD_REQUEST;
    }
    return 0;
}

/* The port `handle` names for the client `context`, or the code to answer
 * with. */
static int32_t vs_port_of(uint32_t handle, int32_t context, vs_port_t** out) {
    if (handle == 0u || handle > g_max_ports || g_ports[handle - 1u].owner_context != context ||
        g_ports[handle - 1u].closing) {
        return WASMOS_ERR_VSERIAL_BAD_HANDLE;
    }
    *out = &g_ports[handle - 1u];
    return (*out)->removed ? WASMOS_ERR_VSERIAL_PORT_REMOVED : 0;
}

static void vs_answer(const wasmos_ipc_message_t* msg, int32_t type, int32_t a0, int32_t a1) {
    (void)wasmos_ipc_send((int32_t)msg->source, g_ep, type, (int32_t)msg->request_id, a0, a1, 0, 0);
}

static void vs_on_open(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    virtio_serial_request_t req;
    int32_t context = 0;
    char name[VIRTIO_SERIAL_NAME_MAX];
    int32_t rc = g_registration != VS_REG_REFUSED ? 0 : WASMOS_ERR_VSERIAL_NOT_SERVING;
    if (rc == 0) {
        rc = vs_take_request(msg, WASMOS_BUFFER_GRANT_READ, &req, &context);
    }
    if (rc == 0 &&
        (req.handle != 0u || req.data_len == 0u || req.data_len > VIRTIO_SERIAL_NAME_MAX)) {
        rc = WASMOS_ERR_VSERIAL_BAD_REQUEST;
    }
    if (rc == 0) {
        rc = wasmos_xfer_buffer_read(
            (int32_t)msg->arg0, name, (int32_t)req.data_len, (int32_t)req.data_offset);
    }
    if (rc == 0 && !g_multiport) {
        rc = WASMOS_ERR_VSERIAL_NO_MULTIPORT;
    }
    vs_port_t* p = 0;
    uint32_t id = 0;
    if (rc == 0) {
        for (id = 0; id < g_max_ports; ++id) {
            vs_port_t* q = &g_ports[id];
            if (q->present && q->name_len == req.data_len &&
                memcmp(q->name, name, req.data_len) == 0) {
                p = q;
                break;
            }
        }
        if (!p) {
            rc = WASMOS_ERR_VSERIAL_NO_SUCH_PORT;
        } else if (id == 0u || p->console) {
            rc = WASMOS_ERR_VSERIAL_CONSOLE_PORT;
        } else if (p->owner_context != 0) {
            rc = WASMOS_ERR_VSERIAL_PORT_IN_USE;
        } else if (!vs_port_usable(p)) {
            rc = WASMOS_ERR_VSERIAL_NO_SUCH_PORT;
        }
    }
    if (rc == 0) {
        rc = vs_rx_prepare(p);
    }
    if (rc != 0) {
        vs_answer(msg, VIRTIO_SERIAL_IPC_ERROR, rc, 0);
        return;
    }
    p->owner_context = context;
    p->removed = 0;
    p->closing = 0;
    p->read.state = VS_REQ_IDLE;
    p->write.state = VS_REQ_IDLE;
    p->guest_open = 1;
    p->open_owed = 1;
    vs_ctrl_flush();
    vs_answer(msg, VIRTIO_SERIAL_IPC_RESP, (int32_t)(id + 1u), p->host_connected ? 1 : 0);
}

/* READ and WRITE: record the request; vs_pump answers it when it can. */
static void vs_on_transfer(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    virtio_serial_request_t req;
    int32_t context = 0;
    int is_read = msg->type == VIRTIO_SERIAL_IPC_READ_REQ;
    int32_t rights =
        is_read ? (WASMOS_BUFFER_GRANT_READ | WASMOS_BUFFER_GRANT_WRITE) : WASMOS_BUFFER_GRANT_READ;
    vs_port_t* p = 0;
    int32_t rc = g_registration != VS_REG_REFUSED ? vs_take_request(msg, rights, &req, &context)
                                                  : WASMOS_ERR_VSERIAL_NOT_SERVING;
    if (rc == 0) {
        rc = vs_port_of(req.handle, context, &p);
    }
    if (rc == 0 && req.data_len == 0u) {
        rc = WASMOS_ERR_VSERIAL_BAD_REQUEST;
    }
    vs_pending_t* slot = (rc == 0) ? (is_read ? &p->read : &p->write) : 0;
    if (rc == 0 && slot->state != VS_REQ_IDLE) {
        rc = WASMOS_ERR_VSERIAL_BUSY;
    }
    if (rc == 0 && !is_read && !p->host_connected) {
        rc = WASMOS_ERR_VSERIAL_NOT_CONNECTED;
    }
    if (rc != 0) {
        vs_answer(msg, VIRTIO_SERIAL_IPC_ERROR, rc, 0);
        return;
    }
    slot->state = VS_REQ_WAITING;
    slot->endpoint = (int32_t)msg->source;
    slot->request_id = (int32_t)msg->request_id;
    slot->buffer_id = (int32_t)msg->arg0;
    slot->offset = req.data_offset;
    slot->len = req.data_len;
}

static void vs_on_close(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    virtio_serial_request_t req;
    int32_t context = 0;
    vs_port_t* p = 0;
    int32_t rc = g_registration != VS_REG_REFUSED
                     ? vs_take_request(msg, WASMOS_BUFFER_GRANT_READ, &req, &context)
                     : WASMOS_ERR_VSERIAL_NOT_SERVING;
    if (rc == 0) {
        rc = vs_port_of(req.handle, context, &p);
        if (rc == WASMOS_ERR_VSERIAL_PORT_REMOVED) {
            rc = 0; /* a removed port is still the client's to close */
        }
    }
    if (rc != 0) {
        vs_answer(msg, VIRTIO_SERIAL_IPC_ERROR, rc, 0);
        return;
    }
    vs_close_port(p, WASMOS_ERR_VSERIAL_CLOSED);
    vs_answer(msg, VIRTIO_SERIAL_IPC_RESP, 0, 0);
}

/* A process ended (arg1 names its context): close every port it held. Its
 * endpoints are gone, so nothing it had outstanding is answered, and every port
 * it held opens to the next client at once. A hangup may arrive more than once
 * for one context; the second finds nothing. */
static void vs_on_hangup(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    int32_t context = (int32_t)msg->arg1;
    if (context <= 0 || !g_ports) {
        return;
    }
    for (uint32_t n = 1; n < g_max_ports; ++n) {
        vs_port_t* p = &g_ports[n];
        if (p->owner_context == context) {
            p->read.state = VS_REQ_IDLE;
            p->write.state = VS_REQ_IDLE;
            vs_close_port(p, WASMOS_ERR_VSERIAL_CLOSED);
        }
    }
}

// ---------------------------------------------------------------- interrupts

static void vs_on_msi(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

/* A routed INTx line: reading the ISR de-asserts it, and the kernel keeps the
 * line masked until irq_ack, so both are owed on every event -- including one
 * that arrives before the queues exist. The queues are serviced by vs_pump
 * after this turn. */
static void vs_on_intx(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
    if (!g_dev.irq_routed) {
        return;
    }
    (void)virtio_modern_isr(&g_dev.vm);
    (void)wasmos_irq_ack((int32_t)g_dev.irq);
}

/* Messages no intent or handler claims: kernel-log notifications are handled
 * by type; anything else is nobody's request to answer. */
static void vs_on_unclaimed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

static void vs_on_kmsg(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

// ----------------------------------------------------------------- bring-up

static void vs_on_ignored_reply(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    (void)msg;
}

/* The registration's answer. A refusal leaves the instance writing the kernel
 * log and refusing named-port requests with NOT_SERVING: the name belongs to
 * another console's instance (#1274). */
static void vs_on_registered(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (g_register_bid >= 0) {
        (void)wasmos_xfer_buffer_release(g_register_bid);
        g_register_bid = -1;
    }
    if (msg->type == SVC_IPC_REGISTER_RESP) {
        g_registration = VS_REG_SERVING;
        return;
    }
    g_registration = VS_REG_REFUSED;
    (void)printf("[virtio-serial] service name refused (%d); serving the kernel log only\n",
                 (int)msg->arg0);
}

/* Registers "virtio-serial", then reports READY. The process manager serves one
 * sender in order, so the name is bound by the time anyone sees READY. */
static void vs_register(void) {
    svc_register_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.version = WASMOS_SVC_REGISTER_DESC_VERSION;
    desc.service_endpoint = (uint32_t)g_ep;
    memcpy(desc.name, VS_SERVICE_NAME, sizeof(VS_SERVICE_NAME));
    g_register_bid = wasmos_xfer_stage(&desc, (int32_t)sizeof(desc));
    if (g_register_bid < 0 || wasmos_sys_intent_send(&g_loop,
                                                     g_proc_ep,
                                                     g_ep,
                                                     SVC_IPC_REGISTER_DESC_REQ,
                                                     0,
                                                     (int32_t)sizeof(desc),
                                                     g_register_bid,
                                                     0,
                                                     vs_on_registered,
                                                     0,
                                                     0) != 0) {
        vs_fatal("[virtio-serial] cannot register the service\n", WASMOS_ERR_DRIVER_REGISTER);
    }
    (void)wasmos_sys_intent_send(
        &g_loop, g_proc_ep, g_ep, PROC_IPC_NOTIFY_READY, 0, 0, 0, 0, vs_on_ignored_reply, 0, 0);
}

/* The interrupt is settled (MSI-X bound, or INTx armed and routed, or neither
 * and the loop polls): set up the queues, go DRIVER_OK, start the control
 * handshake and the kernel-log replay, and register. Runs once. */
static void vs_finish_bringup(void) {
    uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK;
    if (g_bringup_done) {
        return;
    }
    g_bringup_done = 1;
    if (!g_dev.msix_enabled && g_dev.irq != WASMOS_PCI_IRQ_NOT_ROUTED) {
        if (wasmos_irq_route_ipc((int32_t)g_dev.irq, g_ep) == 0) {
            g_dev.irq_routed = 1;
        }
    }
    if (vs_setup_queues() != 0) {
        virtio_modern_set_status(&g_dev.vm, (uint8_t)(status | VIRTIO_STATUS_FAILED));
        vs_fatal("[virtio-serial] queue setup failed\n", WASMOS_ERR_DRIVER_DEVICE_INIT);
    }
    virtio_modern_set_status(&g_dev.vm, (uint8_t)(status | VIRTIO_STATUS_DRIVER_OK));
    g_live = 1;
    if (g_multiport) {
        vring_kick(&g_ctrl_rxq.vq);
        g_device_ready_owed = 1;
    }
    memset(&g_stage, 0, sizeof(g_stage));
    g_stage.tag = "[virtio-serial]";
    /* Subscribe before the first drain, so nothing logged between the replay
     * and the subscription goes unannounced. */
    int32_t rc = wasmos_kmsg_subscribe(g_ep);
    if (rc != 0) {
        (void)printf("[virtio-serial] kmsg_subscribe failed rc=%d\n", (int)rc);
        vs_fatal("", WASMOS_ERR_DRIVER_DEVICE_INIT);
    }
    (void)printf("[virtio-serial] kernel log on virtio console bus=%u slot=%u dev=0x%04X irq=%s "
                 "ports=%u%s\n",
                 (unsigned)g_dev.bus,
                 (unsigned)g_dev.slot,
                 (unsigned)g_dev.device_id,
                 g_dev.msix_enabled ? "msi-x" : (g_dev.irq_routed ? "intx" : "polled"),
                 (unsigned)g_max_ports,
                 g_multiport ? " multiport" : "");
    vs_register();
    vs_pump();
}

static void vs_on_intx_armed(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != PCI_IPC_RESP) {
        vs_fatal("[virtio-serial] pci-bus refused intx enable; ending\n",
                 WASMOS_ERR_DRIVER_DEVICE_INIT);
    }
    vs_finish_bringup();
}

/* No MSI-X: ask pci-bus to arm the function for INTx. The kernel quiesces a
 * function when its driver ends, and only an MSI bind or this request undoes
 * that, so the queues wait for the answer. Without pci-bus there is nobody to
 * ask and the function keeps the firmware's state. */
static void vs_fall_back_to_intx(void) {
    if (g_pci_ep < 0) {
        vs_finish_bringup();
        return;
    }
    if (wasmos_sys_intent_send(&g_loop,
                               g_pci_ep,
                               g_ep,
                               PCI_IPC_INTX_ENABLE_REQ,
                               (int32_t)vs_bdf(),
                               0,
                               0,
                               0,
                               vs_on_intx_armed,
                               0,
                               0) != 0) {
        vs_fatal("[virtio-serial] intx enable request could not be sent\n",
                 WASMOS_ERR_DRIVER_DEVICE_INIT);
    }
}

static void vs_on_msi_bound(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    if (msg->type != PCI_IPC_RESP) {
        (void)wasmos_msi_free((int32_t)g_dev.msix_vector);
        g_dev.msix_vector = 0;
        vs_fall_back_to_intx();
        return;
    }
    g_dev.msix_enabled = 1u;
    vs_finish_bringup();
}

/* pci-bus answered PCI_IPC_MSI_QUERY: with MSI-X on offer, take a kernel vector
 * bound to the service endpoint and have pci-bus program it into table entry
 * 0. The kernel owns the vector namespace, pci-bus owns config space; this
 * driver only carries the address/data pair between them. */
static void vs_on_msi_query(void* user, const wasmos_ipc_message_t* msg) {
    (void)user;
    wasmos_msi_desc_t desc;
    if (msg->type != PCI_IPC_RESP || msg->arg0 != WASMOS_PCI_MSI_KIND_MSIX || msg->arg1 < 1 ||
        wasmos_msi_alloc(g_ep, &desc) != 0) {
        vs_fall_back_to_intx();
        return;
    }
    g_dev.msix_vector = desc.vector;
    int32_t entry = (int32_t)((vs_bdf() << 8) | VS_MSIX_ENTRY);
    if (wasmos_sys_intent_send(&g_loop,
                               g_pci_ep,
                               g_ep,
                               PCI_IPC_MSI_BIND,
                               entry,
                               (int32_t)desc.address_lo,
                               (int32_t)desc.address_hi,
                               (int32_t)desc.data,
                               vs_on_msi_bound,
                               0,
                               0) != 0) {
        (void)wasmos_msi_free((int32_t)desc.vector);
        g_dev.msix_vector = 0;
        vs_fall_back_to_intx();
    }
}

static void vs_on_pci_bound(void* user, wasmos_sys_svc_watch_t* watch, int32_t endpoint) {
    (void)user;
    (void)watch;
    /* Only the first bind matters: the interrupt is decided once, at bring-up.
     * A later pci-bus restart rebinds the name, and is ignored. */
    if (g_bringup_done || g_pci_ep >= 0) {
        return;
    }
    g_pci_ep = endpoint;
    if (wasmos_sys_intent_send(&g_loop,
                               g_pci_ep,
                               g_ep,
                               PCI_IPC_MSI_QUERY,
                               (int32_t)vs_bdf(),
                               0,
                               0,
                               0,
                               vs_on_msi_query,
                               0,
                               0) != 0) {
        vs_fall_back_to_intx();
    }
}

static void vs_on_pci_failed(void* user, wasmos_sys_svc_watch_t* watch, int32_t status) {
    (void)user;
    (void)watch;
    (void)status;
    vs_fall_back_to_intx();
}

/* Locates the structures and negotiates VERSION_1 plus MULTIPORT when offered,
 * then sizes the port table from max_nr_ports. Leaves the device at
 * FEATURES_OK: queues and DRIVER_OK wait for the interrupt decision
 * (vs_finish_bringup), since a queue is bound to its vector when it is
 * enabled. Returns 0 or a packed WASMOS_ERR_DRIVER_* code. */
static int32_t vs_probe_device(void) {
    uint64_t accepted = 0;
    if (virtio_modern_probe(&g_dev.vm, vs_bdf(), VIRTIO_CONSOLE_BAR, VIRTIO_CONSOLE_REGION) != 0) {
        (void)printf("[virtio-serial] no virtio-modern structures in BAR %u\n",
                     (unsigned)VIRTIO_CONSOLE_BAR);
        return WASMOS_ERR_DRIVER_DEVICE_INIT;
    }
    if (virtio_modern_negotiate(&g_dev.vm, VIRTIO_CONSOLE_F_MULTIPORT, 0, &accepted) != 0) {
        (void)printf("[virtio-serial] feature negotiation failed\n");
        return WASMOS_ERR_DRIVER_DEVICE_INIT;
    }
    g_multiport = (accepted & VIRTIO_CONSOLE_F_MULTIPORT) != 0u;
    g_max_ports = 1;
    if (g_multiport) {
        uint32_t max = 0;
        if (virtio_modern_device_read(
                &g_dev.vm, VIRTIO_CONSOLE_CFG_MAX_NR_PORTS, (uint8_t*)&max, sizeof(max)) != 0 ||
            max == 0u) {
            (void)printf("[virtio-serial] max_nr_ports unreadable\n");
            return WASMOS_ERR_DRIVER_DEVICE_INIT;
        }
        g_max_ports = max;
    }
    g_ports = (vs_port_t*)calloc(g_max_ports, sizeof(vs_port_t));
    if (!g_ports) {
        (void)printf("[virtio-serial] no memory for %u ports\n", (unsigned)g_max_ports);
        return WASMOS_ERR_DRIVER_DEVICE_INIT;
    }
    return 0;
}

/* The loop's park bound: the bring-up tick until the device is live, then the
 * retry tick while work waits on the device, the poll tick for a device that
 * raises no interrupt, and otherwise none. */
static int32_t vs_park_ms(void) {
    if (!g_live) {
        return VS_BRINGUP_TICK_MS;
    }
    if (g_retry) {
        return VS_RETRY_MS;
    }
    if (!g_dev.msix_enabled && !g_dev.irq_routed) {
        return VS_POLL_MS;
    }
    return 0;
}

/* Driver entry point. Returns only on a bring-up failure, with a packed
 * WASMOS_ERR_DRIVER_* code; once the loop runs, a fatal failure exits from
 * vs_fatal with the same kind of code. */
WASMOS_WASM_EXPORT int32_t initialize(void) {
    g_proc_ep = wasmos_startup_proc_endpoint();
    if (g_proc_ep < 0) {
        return WASMOS_ERR_DRIVER_NO_PROC_ENDPOINT;
    }
    if (probe_from_startup_args() != 0) {
        (void)printf("[virtio-serial] startup args name no virtio console\n");
        return WASMOS_ERR_DRIVER_NO_DEVICE_IDENTITY;
    }
    int32_t rc = vs_probe_device();
    if (rc != 0) {
        return rc;
    }
    g_ep = wasmos_ipc_create_endpoint();
    if (g_ep < 0) {
        return WASMOS_ERR_DRIVER_ENDPOINT_CREATE;
    }
    wasmos_sys_event_loop_init(&g_loop, g_ep, VS_LOOP_REQ_BASE);
    if (g_loop.select_id < 0) {
        return WASMOS_ERR_DRIVER_SELECT_SETUP;
    }
    (void)wasmos_sys_event_set_default(&g_loop, vs_on_unclaimed, 0);
    if (wasmos_sys_event_register(&g_loop, WASMOS_IPC_KMSG_NOTIFY, vs_on_kmsg, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, WASMOS_IPC_MSI_EVENT_TYPE, vs_on_msi, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, WASMOS_IPC_IRQ_EVENT_TYPE, vs_on_intx, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, WASMOS_IPC_HANGUP, vs_on_hangup, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, VIRTIO_SERIAL_IPC_OPEN_REQ, vs_on_open, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, VIRTIO_SERIAL_IPC_READ_REQ, vs_on_transfer, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, VIRTIO_SERIAL_IPC_WRITE_REQ, vs_on_transfer, 0) != 0 ||
        wasmos_sys_event_register(&g_loop, VIRTIO_SERIAL_IPC_CLOSE_REQ, vs_on_close, 0) != 0 ||
        wasmos_sys_svc_watch_set_init(&g_watches, &g_loop, g_proc_ep) != 0) {
        return WASMOS_ERR_DRIVER_EVENT_LOOP;
    }
    memset(&g_pci_watch, 0, sizeof(g_pci_watch));
    if (wasmos_sys_svc_watch_start(&g_watches,
                                   &g_pci_watch,
                                   "pci",
                                   VS_PCI_WAIT_MS,
                                   vs_on_pci_bound,
                                   vs_on_pci_failed,
                                   0) != 0) {
        vs_fall_back_to_intx();
    }

    for (;;) {
        g_loop.poll_timeout_ms = vs_park_ms();
        (void)wasmos_sys_event_loop_poll(&g_loop, 16);
        wasmos_sys_svc_watch_set_expire(&g_watches);
        vs_pump();
    }
    return 0;
}
