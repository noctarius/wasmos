## Networking via Virtio-Net and User-Space Stack

> **Documentation status: Mixed reference and proposal.** The virtio-net
> driver, the net-stack service, UDP, TCP (client and server), packet sockets,
> DHCP, DNS resolution, and a verifying TLS 1.2 client are implemented and
> covered by the `networking` test battery. IPv6, multiple addresses per
> interface, multiple stack instances, and the DMA fast path are proposals;
> they are marked as such below and collected under
> [Deferred / Future Work](#deferred--future-work).

### Goal
Introduce a deterministic, minimal networking baseline for WASMOS using:
- a dedicated `virtio-net` driver process for device transport
- a separate user-space network stack service for L2/L3/L4 protocol state
- IPC-based socket-style APIs for apps/services

This preserves the microkernel split (mechanism in kernel, policy/protocol in
user space) and aligns with the existing device-manager and service-registry
startup model.

### Scope and Non-Goals
In scope:
- explicit QEMU NIC/network configuration for deterministic bring-up
- `virtio-net` PCI driver (feature negotiation, queue init, RX/TX)
- network stack service (ARP, IPv4, ICMP echo, UDP, TCP, DHCP, DNS)
- app-facing IPC contract for datagram, stream, and packet sockets
- boot-time integration through existing `device-manager` policy rules
- design only, not implemented: IPv6, a multi-address interface model
  (multiple IPv4 and IPv6 addresses per NIC), and multi-stack instances
  (independent network stack contexts for isolation)

TLS: a user-space TLS 1.2 client layers on via lwIP `altcp_tls` + mbedTLS 3.6
embedded in `net-stack` (opt-in per socket with `NET_SOCKET_OPEN_FLAG_TLS`). It
verifies the server certificate chain and hostname against an FS-loaded PEM CA
trust store (`/wasmos/system/net/certificates/ca-certs.pem`,
`MBEDTLS_SSL_VERIFY_REQUIRED`), with the SNI/verify hostname carried in the
socket open descriptor and applied via `mbedtls_ssl_set_hostname`. A TLS open
without a hostname is refused, and one made before the entropy pool and the
trust store are ready answers `WASMOS_ERR_NET_NOT_READY`. Certificate date
checks are off (no RTC wired to mbedTLS). The entropy pool is 256 bytes from the
`hrng` service, filled once at startup; after it drains, the entropy source falls
back to a generator that is not cryptographically strong. Refilling the pool is
future work.

Out of scope:
- TLS in the kernel
- high-throughput offload features (TSO/GSO/GRO/LRO)
- advanced firewall/NAT policy

### Current Baseline
- QEMU run targets take the network backend from Kconfig; the NIC is
  `virtio-net-pci`. See the bring-up contract below.
- The DMA capability and borrow-buffer DMA lifecycle are implemented. The
  driver-owned pinned `region_alloc` primitive supplies virtqueue ring and
  packet-pool memory; `virtio-net` uses the transport-neutral `vring` core
  shared by the other virtio drivers.
- `virtio-net` initializes RX/TX queues, binds MSI-X vectors, performs an ARP
  smoke exchange through QEMU SLIRP, and offers pull plus notification-hinted
  RX delivery.
- `net-stack` is a native lwIP service. It enumerates and subscribes to the
  `net.ifc` class -- its only discovery path, since both carry the provider's
  class instance -- reads its MAC/link state, and installs the interface
  (`eth0` for the first one). Addressing comes from
  `/wasmos/system/net/interfaces` (`iface eth0 inet dhcp` or `static`), which the
  build generates from the Kconfig "Networking" menu; the static defaults are
  the SLIRP values `10.0.2.15/24`, gateway `10.0.2.2`, DNS `10.0.2.3`. Its
  linkoutput flattens pbuf chains into a driver-granted transfer buffer; RX
  polling/notifications feed `ethernet_input`, and its main loop runs
  `sys_check_timeouts()`. Socket payload callbacks and TCP handshake delivery
  go through lwIP `altcp` (`src/services/net_stack/net_stack.c`).
- The bootstrap device-manager rule starts `net-stack` at boot. Its service
  registration, `net.ifc` discovery/subscription, and `hrng` lookup are
  asynchronous requests resolved by its control endpoint. The dedicated
  net-driver reply endpoint is a native event loop: each bounded interface slot
  owns its `NETDRV_IPC_LINK_GET` future, coroutine, stack, lwIP netif, and
  driver RX/TX transfer-buffer state, so independent link requests suspend and
  frame paths progress independently. RX/link notifications and RX/TX
  state-machine replies remain registered-handler/default-dispatch paths.
  `NET_IPC_IFADDR_*`, `NET_IPC_IF_SET_STATE`, and `NET_IPC_DHCP_SET` select an
  interface by index and maintain address/DHCP lifecycle in that interface's
  slot. The boot interface-config file applies to the default interface
  because its format has no interface selector.
  Startup does not perform blocking PM or driver request/reply calls.
- Networking opcodes occupy 0xA00–0xBFF: 0xA00–0xAFF for the driver protocol,
  0xB00–0xBFF for net-stack.

---

### QEMU Bring-Up Contract (Normative)
The developer and test profile uses explicit user-mode networking and a virtio
NIC:

```sh
-netdev user,id=net0
-device virtio-net-pci,netdev=net0
```

The interactive run targets take the backend from the Kconfig choice "Network
backend" (user-mode, vmnet shared/bridged, bridge, or none) and always attach
`virtio-net-pci,netdev=net0`. The test framework
(`scripts/qemu_test_framework.py`) reads `WASMOS_QEMU_NETDEV` (default
`user,id=net0`) and `WASMOS_QEMU_NIC_MODEL` (default `virtio-net-pci`; `none`
omits the NIC).

Policy:
- Never rely on implicit NIC defaults for validation targets.
- Keep a compatibility toggle to boot with a legacy model (`e1000`) when
  bisecting regressions. `WASMOS_QEMU_NIC_MODEL` is that toggle; there is no
  WASMOS driver for `e1000`.

---

### Device-Manager Match Rule

The rule in `scripts/system/devmgr/rules/default.<arch>.rules`:
```
SUBSYSTEM=="pci", ATTR{class}=="0x02", ATTR{subclass}=="0x00", ATTR{vendor}=="0x1AF4", ENV{RESTART}="on-failure", RUN+="system/drivers/virtio_net.wap"
```

`ENV{RESTART}` makes the driver a supervised unit (`virtio_net@pci:<function>`):
the kernel quiesces its function when it ends, and the supervisor spawns it
again. See "Driver Restart" under the net-stack broker for what carries over.

The rule matches by PCI class 0x02 (Network controller), subclass 0x00
(Ethernet), vendor 0x1AF4 (Red Hat / virtio), covering both the transitional
device ID (0x1000) and the modern-only ID (0x1041); both are driven over the
modern interface.

Capability profile supplied at spawn: the driver is spawned by path with
`PROC_IPC_SPAWN_WATCHED`, and its capability descriptor carries
- one memory-mapped register window: region 0 = BAR 4, the `[[regions]]`
  entry its manifest declares (`mmio.map`). PCI config access belongs to
  `pci-bus`; the driver may only READ its own function's config space, which is
  how it finds its virtio structures.
- `DEVMGR_CAP_IRQ`: IRQ line from PCI config 0x3C (typically 11 under QEMU),
  used only when MSI-X is unavailable
- `DEVMGR_CAP_DMA`: BIDIR, with the pinning budget the manifest's
  `dma.buffer` capability declares
- the PCI function (`DEVMGR_CAP_PCI_FUNCTION`), quiesced by the kernel when
  the driver ends

---

### Device Identity and Transport

The device manager resolves the device from its match rule and passes the
identity to the driver in its startup args:

```
pci=BB:SS.FF vendor=1AF4 device=1000 io=C020 irq=0B
```

That is the driver's sole source of device identity (`io=` is still passed
and ignored). It performs no PCI bus scan, and a spawn without a valid
identity fails with `WASMOS_ERR_DRIVER_NO_DEVICE_IDENTITY` instead of binding
to a device it discovered itself.

The device is driven over the virtio 1.x PCI transport
(`wasmos/virtio_modern.h`, virtio 1.2 §4.1): the common configuration,
notify, ISR and device-specific structures are located through the
vendor-specific capabilities in the function's config space and must all lie
in BAR 4, the granted window. A device that places one elsewhere is refused.
Every register access is an `io_region_*` host call on region 0.

virtio-net device-specific config (`struct virtio_net_config`, offsets into
the device structure):

| Offset | Width | Field          | Condition                    |
|--------|-------|----------------|------------------------------|
| 0x00   | 48    | mac[6]         | always                       |
| 0x06   | 16    | status         | VIRTIO_NET_F_STATUS set      |
| 0x08   | 16    | max_vq_pairs   | VIRTIO_NET_F_MQ set          |

The MAC is read as one snapshot under `config_generation`
(`virtio_modern_device_read`), so a configuration change mid-read is retried
rather than producing a torn address.

---

### Feature Negotiation

Negotiation runs through `virtio_modern_negotiate`: VIRTIO_F_VERSION_1 (bit
32) is always accepted, plus:

| Bit | Name                   | Value     | Notes                          |
|-----|------------------------|-----------|--------------------------------|
| 5   | VIRTIO_NET_F_MAC       | (1 << 5)  | device provides MAC            |
| 16  | VIRTIO_NET_F_STATUS    | (1 << 16) | link status field available    |

Do not negotiate: CSUM (0), GUEST_CSUM (1), MRG_RXBUF (15), or any GSO/offload
bits. Keeping negotiated features minimal prevents the device from expecting
extended ring semantics. Under VERSION_1 the per-buffer `virtio_net_hdr` is
always 12 bytes (it carries `num_buffers` even without MRG_RXBUF).

---

### Device Initialization Sequence

```
1.  virtio_modern_probe(bdf, BAR 4, region 0)   /* locate the structures */
2.  virtio_modern_negotiate(MAC | STATUS)       /* reset, ACK, DRIVER,
                                                   features, FEATURES_OK */
3.  bind MSI-X (pci-bus) and the config vector  /* or fall back to INTx */
4.  read MAC and link status                    /* device structure */
5.  enable queue 0 (RX) and queue 1 (TX)        /* size, ring addresses,
                                                   MSI-X entry, enable */
6.  set DRIVER_OK
7.  post the RX buffers and kick the RX queue
8.  fill the TX buffer free stack
```

If the device does not offer VERSION_1, does not offer `VIRTIO_NET_F_MAC`, or
refuses the negotiated subset by clearing FEATURES_OK, the driver sets FAILED
and aborts. `VIRTIO_NET_F_STATUS` is optional.

---

### Virtqueue Memory Layout

For queue index `q` with chosen size `N` (a power of 2; the device's maximum,
capped at `VIRTIO_NET_MAX_QUEUE` = 256):

```
Offset 0:
  Descriptor table: N × 16 bytes         = N × 16

Offset (N × 16), aligned to 2:
  Available ring:  6 + N × 2 bytes

Pad to next 4096-byte boundary:
  Used ring:       6 + N × 8 bytes
```

For N = 256:
- Descriptor table: 4096 bytes
- Available ring:   518 bytes (offset 4096)
- Pad to 8192
- Used ring:        2054 bytes (offset 8192)
- Total allocation: 10246 bytes → allocate 12288 (3 pages) per queue

Ring memory comes from a **driver-owned pinned DMA region**, not the borrow
path. The borrow path (`wasmos_buffer_borrow` + `dma_map_borrow`) maps a peer's
transient buffer and refuses the caller's own memory, so it cannot back a
persistent ring. The `region_alloc` primitive returns contiguous, page-aligned,
pinned memory mapped into the driver's linear memory (see
[DMA Transfers → Driver-Owned DMA Regions](12-dma-transfers.md#driver-owned-dma-regions)),
and its physical address is stable for the driver's lifetime.

Initialization for queue `q` (`setup_queue`):
```c
uint16_t qsz = virtio_modern_queue_size(&dev, q);  /* 0 = no such queue */
if (qsz > 256) qsz = 256;                          /* a smaller size is accepted */
/* ... allocate the ring, vring_layout() it ... */
virtio_modern_queue_enable(&dev, q, &vq, msix_entry, &q_notify);
/* writes queue_size, queue_desc/driver/device (64-bit), queue_msix_vector,
 * then queue_enable; q_notify is the queue's doorbell offset */
```

The ring types live in the shared vring core
(`src/libsys/wasm/include/wasmos/vring.h`):

```c
typedef struct __attribute__((packed)) {
    uint64_t addr;    /* physical buffer address */
    uint32_t len;     /* buffer length in bytes */
    uint16_t flags;   /* VRING_DESC_F_NEXT=1 | _WRITE=2 | _INDIRECT=4 */
    uint16_t next;    /* next descriptor index (valid if NEXT set) */
} vring_desc_t;

typedef struct __attribute__((packed)) {
    uint32_t id;      /* head descriptor of the completed chain */
    uint32_t len;     /* bytes the device wrote */
} vring_used_elem_t;
```

The available and used rings have no struct type. `vring_t` holds pointers to
their fields: `avail_flags`, `avail_idx`, `avail_ring` (driver → device) and
`used_flags`, `used_idx`, `used_ring` (device → driver), next to the region
address and size, the descriptor free list (`free_head`, `num_free`), the
consumer position `last_used_idx`, and the `notify` callback that rings the
doorbell. Both indices increase monotonically; ring slots are `idx % N`.

Queue index assignments:
- Queue 0: RX (receiveq0)
- Queue 1: TX (transmitq0)
- Queue 2+: control queues (not used in baseline)

---

### Virtio-Net Packet Header

Every packet in both directions is prefixed with the `virtio_net_hdr` of the
virtio specification. Under VERSION_1 it is 12 bytes
(`VIRTIO_NET_HDR_LEN`):

| Offset | Width | Field         | Value on TX            |
|--------|-------|---------------|------------------------|
| 0      | 8     | flags         | 0                      |
| 1      | 8     | gso_type      | 0 (`GSO_NONE`)         |
| 2      | 16    | hdr_len       | 0                      |
| 4      | 16    | gso_size      | 0                      |
| 6      | 16    | csum_start    | 0                      |
| 8      | 16    | csum_offset   | 0                      |
| 10     | 16    | num_buffers   | 0                      |

The driver negotiates no offload, so it defines no struct for the header: it
zeroes the 12 bytes in front of each transmitted frame and strips them from
each received one.

---

### Packet Buffer Pool

The driver allocates one fixed pool per direction at startup rather than
mapping per packet. Each pool is a single `region_alloc` region:

```c
#define VIRTIO_NET_RX_BUF_SIZE  2048u  /* header + up to 1514-byte frame */
#define VIRTIO_NET_RX_BUF_COUNT 64u    /* pre-posted receive buffers */
#define VIRTIO_NET_TX_BUF_SIZE  2048u
#define VIRTIO_NET_TX_BUF_COUNT 64u    /* in-flight transmit buffers */
#define VIRTIO_NET_MAX_FRAME    1514u  /* Ethernet frame without FCS */
```

Each pool is 64 × 2048 bytes = 128 KiB (32 pages). With two 3-page rings at
N = 256, the driver pins 70 pages, within the 80-page budget its manifest's
`dma.buffer` capability declares.

RX: `rx_arm` posts up to 64 device-writable buffers after DRIVER_OK and kicks
the queue. `net_drain_rx` copies each completed frame out and re-posts the
buffer.

TX: free buffers sit on a stack (`g_tx_buf_free`, `g_tx_buf_top`), and
`g_tx_desc_buf` maps a descriptor back to its buffer. `tx_reap` returns the
buffers of completed descriptors to the stack; it runs before each buffer is
taken and on the TX interrupt.

---

### Memory Barrier Rules

Ring updates require ordering between descriptor writes, ring entries, and
ring indices. The vring core provides it with directional atomics on the shared
index fields:

1. All descriptor fields and the ring slot are written before the
   release-store of `avail->idx` (`vring_publish`).
2. `used->idx` is acquire-loaded before the used ring entry is read
   (`vring_has_used`, `vring_get_used`).
3. A full fence (`vring_mb()`) separates the `avail->idx` store from the
   doorbell in `vring_kick`. The kick always notifies; it does not test the
   device's NO_NOTIFY flag in `used->flags`.

The atomics are on the index accesses themselves: a standalone fence next to
ordinary index loads and stores does not order them for the device.

---

### RX Processing Loop

Runs on the RX vector, or on the INTx fallback on the interrupt and on the
timed drain (`net_service_rx`):

```
net_drain_rx():
  while the RX used ring has an entry:
    strip the 12-byte header, bound the length
    copy the frame into the queue of every subscriber     (rx_queue_push)
    re-post the buffer
  kick the RX queue if anything was re-posted

net_notify_subscriber():
  send NETDRV_IPC_RX_FRAME_NOTIFY to each subscriber with queued frames,
  arg0 = frames queued for it
```

Frames drained before any consumer has subscribed are dropped. The driver's
`[virtio-net] irq rx=` marker names the first frame received (in practice the
reply to the boot ARP probe) and is printed once that frame has been drained
and a device interrupt (any of the driver's MSI-X vectors, or an INTx event
whose ISR has the queue bit) has been dispatched with that frame in hand,
whether or not a consumer has subscribed: a consumer's `RX_POLL` may drain the
frame before the interrupt that announced it is handled. An interrupt
dispatched before any frame was received does not count; one from another
source dispatched after it does, because an MSI event's `arg0` does not
identify the vector that fired (#1098), and an MSI event services every
source for the same reason. Under INTx the marker depends on an interrupt
after the frame, which QEMU's I/O APIC may not re-deliver (see "Interrupt
Delivery"); no test asserts it with `vectors=0`.

A consumer subscribes with its first `NETDRV_IPC_RX_POLL`. There are
`VIRTIO_NET_RX_SUBS_MAX` = 2 subscribers with `VIRTIO_NET_RXQ_DEPTH` = 8 frames
each; a frame that finds a subscriber's queue full is dropped for that
subscriber and counted in `rx_drops`. The notification is a hint and carries no
payload: the consumer pulls each frame with `NETDRV_IPC_RX_POLL`, whose reply
says how many frames are still queued.

---

### TX Path (handling NETDRV_IPC_TX_FRAME)

`handle_tx_frame` takes the frame length (`arg0`) and the ID of a transfer
buffer the client granted (`arg1`):

```
length <= 0 or > 1514           → NETDRV_IPC_ERROR, WASMOS_ERR_NET_INVALID
device or TX pool not ready     → NETDRV_IPC_ERROR, WASMOS_ERR_NET_NOT_READY
reap completions, take a buffer
  none free                     → NETDRV_IPC_ERROR, WASMOS_ERR_NET_QUEUE_FULL
zero the header, copy the frame out of the client's transfer buffer
  copy refused                  → NETDRV_IPC_ERROR, WASMOS_ERR_NET_IO_ERROR
add one device-readable descriptor, publish, kick
reply NETDRV_IPC_RESP, arg0 = 0
```

The reply means the frame is queued, not that it was transmitted.

---

### Net-Stack as Interface Broker

The net-stack service is the networking analog of the filesystem manager: the
single broker between NIC drivers below and applications above. Drivers stay
dumb frame movers; the net-stack owns everything policy.

Layering — who talks to whom:

```
apps ──NET_IPC_* sockets──▶ net-stack ──netdrv IPC──▶ virtio-net driver ──▶ device
        (open/send/recv)     (eth0, IPs, routes,        (dumb frame mover,
                              multiplexes N NICs)         one net.ifc instance)
```

- **Apps never look up drivers.** They open sockets against the net-stack, so no
  application is coupled to `virtio.net` (or any concrete driver). A
  program that needs raw frames opens a packet socket, as `net_smoke` does.
- **The net-stack discovers interfaces by class, not by name.** It calls
  `svc_lookup_class("net.ifc")` and `svc_subscribe_class("net.ifc")` (see
  [Process and IPC → Class-Based Discovery](09-process-and-ipc.md)); each NIC
  driver registers `class="net.ifc"` with an instance index. A second NIC or a
  different driver (e.g. `e1000`) appears as another instance with no net-stack
  change.
- **Interface storage is bounded and explicit.** The broker has eight fixed
  interface slots (`NET_STACK_MAX_INTERFACES`); a ninth provider is ignored.
  Each slot (`net_interface_slot_t`) owns stable lwIP `netif` storage plus the
  provider endpoint, class instance, carrier state, and binding lifecycle;
  this avoids a global singleton netif while preserving freestanding bounds.
  A slot has four TX buffers toward its driver (`NET_STACK_TX_QUEUE_DEPTH`),
  one frame each; a frame that finds none free is dropped and reported to lwIP
  as `ERR_MEM`.
- **Two event streams, two sources.** *Existence* events (a `net.ifc` provider
  registered / unregistered / died) come from the kernel registry's class
  subscription. *Domain* events (link up/down, media change) come from each
  bound driver over its own protocol (`NETDRV_IPC_LINK_NOTIFY`, alongside
  `NETDRV_IPC_LINK_GET`) — the registry stays networking-ignorant.
- **The class instance is the NIC's identity.** A driver registers the
  instance its device determines -- virtio-net the PCI function's bdf -- not
  one it allocates, so a restarted driver registers the instance its
  predecessor held, and two NICs never claim the same one.
- **Driver Restart: an interface outlives its driver.** When the provider of
  an installed interface ends (class REMOVE), net-stack DETACHES the interface:
  the lwIP `netif` keeps its addresses and every socket on it, its link goes
  down, and the buffers net-stack lends the driver stay net-stack's (the
  kernel revoked the dead driver's borrows of them). The class ADD of the same
  instance attaches the interface to the successor: net-stack lends it the
  buffers, asks for its link with `NETDRV_IPC_LINK_GET`, and brings the link up
  (`[net-stack] eth0 rebound to a new driver instance`). A frame sent while
  the interface is detached finds no route and is lost, which TCP retransmits
  and UDP tolerates; nothing is configured again
  (`tests/test_net_stack_driver_restart_e2e.py`).
- **The net-stack owns all policy:** human-facing interface naming (`eth0`),
  address assignment (`NET_IPC_IFADDR_*`), routing, and which interface a flow
  egresses. Drivers expose only a frame in/out path plus link state.

---

### Socket Data Plane — Shared-Memory Ring Transport (implemented, canonical)

The app↔net-stack **data plane** is a pair of shared-memory SPSC ring buffers
per socket. Socket payload never travels in an IPC message: IPC carries only the
**control plane** (open/bind/connect/close) and lightweight **doorbells**.

The reusable SPSC implementation is present in
`src/drivers/include/wasmos/ringbuf.h` (a shared ABI include reachable from both
userspace services and the kernel) and is covered by
`tests/unit/test_ringbuf.c`. The net-stack socket pool and versioned open
descriptor are implemented in `src/services/net_stack/socket.{h,c}` and covered
by `tests/unit/test_net_socket.c`. Connected UDP sockets drain complete TX-ring
datagram records into lwIP `pbuf`s and `udp_sendto`; the UDP receive callback
writes complete RX-ring records and sends `NET_IPC_RX_NOTIFY`. TCP payload is
implemented over the same rings: outbound data drains the TX ring via
`altcp_write`/`altcp_output` (with `altcp_sndbuf` backpressure) and inbound
segments are copied into the RX ring and acked with `altcp_recved`.

A **packet socket** (`NET_SOCKET_AF_PACKET`, `NET_SOCKET_RAW`) carries whole
Ethernet frames as ring records and bypasses lwIP. It has no pcb and is bound
from the moment it opens. Its TX goes to the first interface with a driver, and
every received frame is copied to every open packet socket. The client owns the
Ethernet header and reads its source address with `NET_IPC_IF_HWADDR`
(`examples/c/net_smoke`).

`ringbuf.h` is deliberately distinct from the virtio vring
(`wasmos/vring.h`): a vring is the descriptor ring virtio 1.2 §2.7 fixes, whose
entries point at buffers elsewhere for a device to read or write, while a
ringbuf carries its payload inside the ring between two software parties and
defines its own header. Neither is expressed in terms of the other.

**Rationale.** A persistent per-socket ring avoids per-datagram borrow/release
churn, generalizes to TCP byte streaming without an ABI change, and keeps the
app-facing contract stable across the UDP→TCP progression. The ring indices
double as flow control, so the producer cannot overrun the consumer regardless
of relative rate.

#### Ownership and direction

- The **app owns both rings** (TX and RX) as xfer-buffer objects and borrows
  both to net-stack at socket setup. net-stack is a pure grantee: it reads TX,
  writes RX. This mirrors, one layer up, how net-stack relates to the driver
  (the *client* owns the buffers; the *server* is a grantee). It also means a
  dead app cascade-revokes net-stack's borrows automatically — net-stack leaks
  nothing.
- **Ring lifetime.** The rings live exactly as long as the app's borrows. When
  the app exits, closes the rings' buffers or unborrows them, the kernel
  detaches net-stack's mappings at once (docs/architecture/12, "CPU windows"):
  net-stack then reads zeros, never the frames the app gave back. TX payload
  net-stack has not drained yet goes with the ring. An app that must have its
  last bytes sent waits until the TX ring's `read` reaches its `write` before
  it exits; drained bytes are lwIP's to deliver. `NET_IPC_CLOSE` does not end
  the borrows: a closed stream socket keeps them until its linger has taken
  the stream ("Closing a stream socket"). An app that exits before net-stack
  has taken every byte turns the linger into a reset.
- **Push, both directions.** The producer writes payload into its ring and
  rings a doorbell only on an empty→non-empty edge. A consumer drains the ring
  until it is empty instead of counting doorbells:
  - TX ring: app is producer → doorbell `app → net-stack`; room in a full
    ring → doorbell `net-stack → app` (`NET_IPC_TX_SPACE_NOTIFY`).
  - RX ring: net-stack is producer → doorbell `net-stack → app` (the app
    wakeup). The implementation does not meet the edge rule here: net-stack
    rings after every delivered datagram or segment.
  Because each producer respects the consumer's read index and only writes free
  space, push has **no overwrite hazard** — the ring indices *are* the flow
  control (TCP window backpressure / UDP drop fall out of "ring full").

At open time, the client writes this descriptor into a control transfer buffer,
grants that descriptor read access to net-stack, and sends its buffer/borrow IDs
with `NET_IPC_SOCKET_OPEN`. The descriptor's TX/RX grants remain live for the
socket lifetime:

```c
#define NET_SOCKET_OPEN_DESCRIPTOR_VERSION 1
#define NET_SOCKET_SNI_MAX                 256
#define NET_SOCKET_OPEN_FLAG_TLS           0x1

typedef struct __attribute__((packed)) {
    uint16_t version;  /* NET_SOCKET_OPEN_DESCRIPTOR_VERSION */
    uint16_t bytes;    /* sizeof(net_socket_open_descriptor_v1_t) */
    uint32_t family;
    uint32_t type;
    uint32_t stack_id;
    uint32_t flags;    /* NET_SOCKET_OPEN_FLAG_* */
    uint32_t tx_buffer_id;
    uint32_t tx_borrow_id;
    uint32_t tx_bytes; /* whole region: ring header + capacity */
    uint32_t rx_buffer_id;
    uint32_t rx_borrow_id;
    uint32_t rx_bytes; /* whole region: ring header + capacity */
    uint16_t sni_len;  /* TLS: hostname length, 0 = none */
    uint8_t sni[NET_SOCKET_SNI_MAX];
} net_socket_open_descriptor_v1_t;
```

| Constant | Value | Pairs with |
|---|---|---|
| `NET_SOCKET_AF_INET` | 2 | `STREAM`, `DGRAM` |
| `NET_SOCKET_AF_INET6` | 10 | refused (`WASMOS_ERR_NET_INVALID`) |
| `NET_SOCKET_AF_PACKET` | 17 | `RAW` |
| `NET_SOCKET_STREAM` / `_DGRAM` / `_RAW` | 1 / 2 / 3 | |

#### Ring layout

Each ring is one xfer-buffer object sized by the client: `sizeof(header) +
capacity`, with a power-of-two capacity. The default transfer-buffer size is
2 MiB (`PM_XFER_BUFFER_SIZE`), so a client passes the size explicitly; `curl`
uses 16 KiB of capacity and `net_smoke` 4 KiB. Layout:

```
+0            64-byte header (see below)
+64           data region (capacity bytes, power-of-two)
```

Header (fixed 64 bytes, with room reserved so the ABI is not re-cut for
close/reset/stats later), from `src/drivers/include/wasmos/ringbuf.h`:

```c
typedef struct __attribute__((packed, aligned(64))) wasmos_ringbuf_hdr {
    uint32_t magic;     /* +0  WASMOS_RINGBUF_MAGIC 0x474E5257, 'WRNG' */
    uint16_t version;   /* +4  1 */
    uint16_t hdr_bytes; /* +6  64 */
    uint32_t capacity;  /* +8  data-region bytes; power of two */
    uint32_t flags;     /* +12 PEER_CLOSED=1 | RESET=2 | OVERFLOW_DROPPED=4 */
    uint32_t write;          /* +16 producer-owned; free-running, NOT modulo */
    uint32_t space_wanted;   /* +20 producer-owned; bumped to wait for room */
    uint32_t _pad_w[6];      /* +24 */
    uint32_t read;           /* +48 consumer-owned; free-running, NOT modulo */
    uint32_t space_answered; /* +52 consumer-owned; space_wanted last answered */
    uint32_t _pad_r[2];      /* +56 */
} wasmos_ringbuf_hdr_t;
```

The padding keeps the two owners on different words. Every word but `flags`
has one writer, so neither party needs an atomic read-modify-write on it. Both words share the one
64-byte header, so the layout does not avoid false sharing on a machine with
64-byte cache lines.

#### Index and framing rules

- **Free-running u32 counters.** `write`/`read` are monotonic and never stored
  modulo; index into the data region with `pos & (capacity - 1)`. `empty =
  (write == read)`; `full = (write - read == capacity)`. Unsigned wrap at 2³² is
  harmless with power-of-two capacity. This removes the read==write full/empty
  ambiguity.
- **Ordering is directional acquire/release, not "a barrier".** Producer:
  write payload → *release*-store `write`. Consumer: *acquire*-load `write` →
  read payload; then *release*-store `read`. Symmetric on the other index. On
  x86 aligned u32 loads/stores are atomic and TSO supplies most ordering, so in
  practice this is compiler barriers plus doing the ops in that order — but the
  ordering discipline is what makes it correct, not the atomicity alone.
- **Neither party trusts the other's index.** The peer can write the whole
  region, so each handle keeps a private **shadow** of the index its party
  owns (the consumer's `read`, the producer's `write`), loaded at attach and
  only ever stored to publish it. Each call loads the peer's index once and
  checks it against the capacity cached at attach: the consumer needs
  `0 <= write - my_read <= capacity`, the producer
  `0 <= my_write - read <= capacity`. A span outside that is **corruption**,
  never an empty or full ring: it moves no bytes, so no call touches memory
  outside the data region, and a client that rewinds net-stack's index cannot
  make it replay or overwrite anything. `wasmos_ringbuf_read_record` returns
  the record length, or one of three named codes in the libsys domain:
  `WASMOS_ERR_LIBSYS_RING_EMPTY`, `WASMOS_ERR_LIBSYS_RING_CORRUPT`, and
  `WASMOS_ERR_LIBSYS_RING_RECORD_TOO_LARGE` (the record is longer than the
  caller's buffer; its length is reported and nothing is consumed). The record
  drains in net-stack stop on EMPTY and CORRUPT and drop a TOO_LARGE record.
  The full contract, and the index primitives completion channels build on
  (`wasmos_ringbuf_avail`/`_space`, `_produce`/`_consume`,
  `_publish`/`_publish_read`, `_write_record_deferred`), are in
  `src/drivers/include/wasmos/ringbuf.h`.
- **Framing:** a **byte-oriented ring**, not fixed slots. TCP is a raw byte
  stream (no framing). UDP and packet sockets prefix each record with a 4-byte
  length (`wasmos_ringbuf_write_record`), written all-or-nothing. Fixed
  equal-size slots are rejected: they waste space and cannot hold a datagram
  larger than one slot.
- **UDP record:** behind the length prefix, a UDP record is this header plus
  `payload_bytes` of payload, at most 1472:

  ```c
  typedef struct __attribute__((packed)) {
      uint16_t version;       /* NET_UDP_DATAGRAM_RECORD_VERSION = 1 */
      uint16_t flags;         /* NET_UDP_DATAGRAM_FLAG_DESTINATION = 1 */
      uint32_t addr_v4;       /* RX: source; TX: destination if flagged */
      uint16_t port;
      uint16_t payload_bytes;
  } net_udp_datagram_record_v1_t;
  ```

  Without the flag, a TX record goes to the connected peer.

#### Doorbells and wakeups

- **The TX doorbell is a notify grant (#1062).** net-stack owns one TX
  doorbell, a notification endpoint in its select set, and grants each
  client's process a ring of it on `NET_IPC_SOCKET_OPEN` and `NET_IPC_ACCEPT`,
  returning the endpoint in the reply's `arg1`
  ([Process Model and IPC](09-process-and-ipc.md), "Notify Grants: Peer
  Doorbells"). A client rings it (`ipc_notify`) after each write to a TX ring.
  A ring is never refused for room, so net-stack hears of every byte. On each
  turn of its main loop net-stack takes the bit and, when it was rung, drains
  every socket whose TX ring holds bytes; a ring names no socket. It never
  revokes: the kernel drops a grant when its client ends.
- net-stack's wakeups to the client are messages carrying no payload
  (`arg0` = socket ID): `NET_IPC_RX_NOTIFY` and `NET_IPC_TX_SPACE_NOTIFY`.
  Dropping one at a full client queue is safe, since a full queue already
  wakes its owner.
- net-stack drains a TCP TX ring only on a TX doorbell, on connect and
  accept, when lwIP reports sent bytes acknowledged, on `NET_IPC_CLOSE`
  (every socket type), and, while a closed stream socket lingers, on lwIP's
  poll of its pcb ("Closing a stream socket"). An open socket has no timer.
- `NET_IPC_TX_SPACE_NOTIFY` answers backpressure through a wait recorded in
  the ring header. A client that finds its TCP TX ring full with more to
  write arms a wait for room (`wasmos_ringbuf_arm_space`: it bumps
  `space_wanted`), reads the ring's free space again, and parks only when
  that read still finds it full. net-stack, after each drain that took bytes
  out of the ring, checks for an armed wait (`wasmos_ringbuf_space_waiter`:
  `space_wanted` differs from `space_answered`), answers it and sends the
  doorbell. The arm is a sequentially consistent store followed by a
  sequentially consistent load of `read`, and the check follows the store of
  `read` with a sequentially consistent fence and load of `space_wanted`, so
  either the client's re-read sees the room or net-stack sees the wait. A
  drain that was already running when the ring filled answers it too; which
  drain frees the room does not matter. The TLS close
  (`wasmos_tls_net_close`) waits the same way for the ring to empty.
  `wasmos_net_tcp_close` does not wait: it sends `NET_IPC_CLOSE` without
  awaiting the reply, and net-stack's linger sends what the ring still holds.
- net-stack wakes the client with `NET_IPC_RX_NOTIFY` whenever it marks a
  ring reset: on lwIP's error callback, and when lwIP refuses a write and
  only the TX ring is marked. A client parked for room or for bytes then
  sees the flag. A reset TX ring is never drained again.
- `wasmos_net_tcp_send` (`wasmos/net.h`) and the `wasmos/tls_net.h` helpers
  are the C clients of this protocol: each arms the wait before it parks on
  the socket's reply endpoint, and ends with `WASMOS_ERR_NET_RESET` on a
  reset ring.
- Edge-triggered with the standard lost-wakeup discipline: the producer
  publishes its index **then** checks was-empty-and-signals; the consumer
  re-checks the index **after** arming its wait.

#### Mapping baseline (implemented and validated)

Both endpoints must read/write the **same physical pages** for the life of the
socket. net-stack is a native service with a stable address space, so its
mapping never moves; all the volatility is on the WASM-app side, where the ring
must be overlaid into the app's linear memory. That overlay satisfies the
**pinned shared-window invariant** through the implemented WARP linear
address-space rework — see
[WARP Ring3 Implementation → Linear Memory: Reserve-and-Commit](31-warp-ring3-implementation.md#15--linear-memory-reserve-and-commit-no-relocation)
and [Memory Management → Pinned VA Arena](06-memory-management.md#pinned-va-arena-buffer-overlays-rings-and-any-stable-mapping).
The rings are one consumer of that arena, alongside window surfaces. The mapping
contract is a validated baseline: shared buffers remain coherent across
app-heap growth, and the fixed mapping is not relocated. The implementation
anchor is WARP's pinned shared-window mapping path
(`src/kernel/warp/link.cpp`). Socket-ring work may rely on this baseline; it
must not reopen it as a prerequisite unless the mapping implementation
changes.

### IPC Opcode Allocation

All networking opcodes occupy the 0xA00–0xBFF range. They are declared in
`abi/opcodes.yaml` and generated for C into
`abi/generated/c/wasmos_opcodes.h`.

```c
enum {
    /* virtio-net driver: 0xA00–0xAFF */
    NETDRV_IPC_LINK_GET          = 0xA00, /* arg0=buffer_id for the MAC; resp: link, status, MTU */
    NETDRV_IPC_TX_FRAME          = 0xA01, /* arg0=frame_len arg1=buffer_id holding the frame */
    NETDRV_IPC_RX_POLL           = 0xA02, /* arg0=buffer_id for the frame; resp: arg0=frame_len (0=empty) arg1=frames still queued */
    NETDRV_IPC_STATS_GET         = 0xA03, /* arg0=buffer_id for netdrv_stats_t */
    NETDRV_IPC_RX_FRAME_NOTIFY   = 0xA04, /* push driver→stack: arg0=frames queued; no payload */
    NETDRV_IPC_LINK_NOTIFY       = 0xA05, /* push driver→stack: arg0=link_up arg1=status word arg2=MTU */
    NETDRV_IPC_RESP              = 0xA80,
    NETDRV_IPC_ERROR             = 0xAFF,

    /* net-stack service: 0xB00–0xBFF */
    NET_IPC_SOCKET_OPEN          = 0xB00, /* arg0=descriptor buffer_id arg1=borrow_id arg2=bytes; resp: arg0=sock_id arg1=TX doorbell */
    NET_IPC_BIND                 = 0xB01, /* arg0=sock_id arg1=port arg2=addr_v4_nbo */
    NET_IPC_CONNECT              = 0xB02, /* arg0=sock_id arg1=port arg2=addr_v4_nbo */
    NET_IPC_SEND                 = 0xB03, /* not implemented; superseded by the rings */
    NET_IPC_RECV                 = 0xB04, /* not implemented; superseded by the rings */
    NET_IPC_CLOSE                = 0xB05, /* arg0=sock_id, arg1=TX write index */
    NET_IPC_POLL                 = 0xB06, /* not implemented */
    NET_IPC_IFADDR_ADD           = 0xB07, /* arg0=record buffer_id arg1=borrow_id arg2=bytes */
    NET_IPC_IFADDR_DEL           = 0xB08, /* arg0=if_idx */
    NET_IPC_IFADDR_LIST          = 0xB09, /* arg0=buffer_id arg1=borrow_id arg2=capacity bytes; resp: arg0=record count */
    NET_IPC_STACK_CREATE         = 0xB0A, /* not implemented (proposal) */
    NET_IPC_STACK_DESTROY        = 0xB0B, /* not implemented (proposal) */
    NET_IPC_STACK_SELECT         = 0xB0C, /* not implemented (proposal) */
    NET_IPC_DATA_NOTIFY          = 0xB0D, /* reserved; never sent, RX_NOTIFY replaces it */
    /* 0xB0E reserved: NET_IPC_TX_NOTIFY, retired; the TX doorbell is a notify grant */
    NET_IPC_RX_NOTIFY            = 0xB0F, /* push stack→client: arg0=sock_id */
    NET_IPC_IF_SET_STATE         = 0xB10, /* arg0=if_idx arg1=1 up / 0 down (admin state) */
    NET_IPC_DHCP_SET             = 0xB11, /* arg0=if_idx arg1=1 start / 0 stop DHCP client */
    NET_IPC_LISTEN               = 0xB12, /* arg0=sock_id; passive-open a bound stream socket */
    NET_IPC_ACCEPT               = 0xB13, /* arg0=listen_sock arg1=desc buffer_id arg2=borrow_id arg3=bytes; deferred resp arg0=accepted sock_id arg1=TX doorbell */
    NET_IPC_RESOLVE              = 0xB14, /* arg0=buffer_id arg1=borrow_id arg2=name_len; deferred resp arg0=status arg1=IPv4 (nbo) */
    NET_IPC_DNS_SET              = 0xB15, /* arg0=count(0..2) arg1/arg2=server IPv4 (nbo); count=0 clears; immediate resp */
    NET_IPC_DNS_LIST             = 0xB16, /* resp: arg0=status arg1=count arg2/arg3=server IPv4 (nbo); immediate */
    NET_IPC_IF_HWADDR            = 0xB17, /* arg0=if_idx (0=first up); resp: arg0=low four MAC bytes arg1=high two */
    NET_IPC_RESP                 = 0xB80,
    NET_IPC_ERROR                = 0xBFF
};
```

`NET_IPC_RESOLVE`/`NET_IPC_DNS_SET`/`NET_IPC_DNS_LIST` back the system-wide DNS
resolver (lwIP `LWIP_DNS`, deferred resolve reply on the DNS callback). At most
eight resolves may be pending.

Error codes are the `net` domain (ID 5) of `abi/errors.yaml`, packed as
`-((5 << 16) | code)` into arg0 of `NET_IPC_ERROR` and `NETDRV_IPC_ERROR`:

| Code | Symbol |
|---|---|
| 1 | `WASMOS_ERR_NET_WOULD_BLOCK` |
| 2 | `WASMOS_ERR_NET_INVALID` |
| 3 | `WASMOS_ERR_NET_NOT_READY` |
| 4 | `WASMOS_ERR_NET_DENIED` |
| 5 | `WASMOS_ERR_NET_IO_ERROR` |
| 6 | `WASMOS_ERR_NET_QUEUE_FULL` |
| 7 | `WASMOS_ERR_NET_NO_MEM` |
| 8 | `WASMOS_ERR_NET_ADDR_IN_USE` |
| 9 | `WASMOS_ERR_NET_TIMEOUT` |
| 10 | `WASMOS_ERR_NET_NO_REPLY` |
| 11 | `WASMOS_ERR_NET_UNEXPECTED_REPLY` |

Codes 10 and 11 are never sent: the client helpers of `wasmos/net.h` return
them for a reply that did not arrive or that is neither a response nor an error
reply. The helpers return every other failure as the code that produced it.

Success is `WASMOS_ERR_NONE` (0).

---

### Concrete IPC Field Layouts

Arg fields are 32-bit. Structures and payload go through transfer buffers the
client grants. Every socket opcode except open must come from the endpoint that
opened the socket; another sender gets `WASMOS_ERR_NET_DENIED`.

> **Note:** `NET_IPC_SEND`, `NET_IPC_RECV`, and `NET_IPC_POLL` were the original
> message-based data plane. The
> [Socket Data Plane — Shared-Memory Ring Transport](#socket-data-plane--shared-memory-ring-transport-implemented-canonical)
> replaces them: payload moves through the per-socket rings. The opcodes stay
> reserved.

#### NETDRV_IPC_LINK_GET
```
Request:
  arg0 = buffer_id of a transfer buffer granted for writing
Response (NETDRV_IPC_RESP):
  arg0 = link_state  (0=down, 1=up)
  arg1 = status_word (raw device status field, for diagnostics)
  arg2 = mtu         (1500)
  arg3 = 0
  xfer buf[0..5] = MAC address (6 bytes, network byte order)
```
The caller also becomes the recipient of `NETDRV_IPC_LINK_NOTIFY`. The driver
holds one such subscriber; the latest `LINK_GET` wins.

#### NETDRV_IPC_STATS_GET
```
Request:
  arg0 = buffer_id of a transfer buffer granted for writing
Response (NETDRV_IPC_RESP):
  arg0 = 0 (ok)
  xfer buf = netdrv_stats_t:
    uint32_t rx_packets
    uint32_t tx_packets
    uint32_t rx_drops
    uint32_t tx_drops
    uint32_t rx_errors
    uint32_t tx_errors
```

#### NET_IPC_SOCKET_OPEN
```
Request:
  arg0 = buffer_id of the net_socket_open_descriptor_v1_t
  arg1 = borrow_id of that buffer
  arg2 = sizeof(net_socket_open_descriptor_v1_t), exactly
  arg3 = 0
Response (NET_IPC_RESP):
  arg0 = socket_id (≥0 on success)
```

#### NET_IPC_BIND
```
Request:
  arg0 = socket_id
  arg1 = port (host byte order; 0=any)
  arg2 = IPv4 address in network byte order (0=INADDR_ANY)
Response (NET_IPC_RESP): arg0=0
```

#### NET_IPC_CONNECT
```
Request:
  arg0 = socket_id
  arg1 = remote port (host byte order)
  arg2 = remote IPv4 addr (network byte order)
Response (NET_IPC_RESP): arg0=0
  For TCP: deferred until the handshake (and the TLS handshake on a TLS socket)
  completes or fails
```

#### NET_IPC_IFADDR_ADD
```
Request:
  arg0 = buffer_id of one net_ifaddr_record_v1_t
  arg1 = borrow_id of that buffer
  arg2 = sizeof(net_ifaddr_record_v1_t), exactly
Response (NET_IPC_RESP): arg0=0
```
`IFADDR_ADD` replaces the interface's one IPv4 address and stops its DHCP
client. `IFADDR_DEL` clears it, and `IFADDR_LIST` fills an array of the same
record:

```c
typedef struct __attribute__((packed)) {
    uint32_t version;     /* NET_IFADDR_RECORD_VERSION = 1 */
    uint32_t if_index;
    uint32_t addr_v4;     /* network byte order, as the next two */
    uint32_t netmask_v4;
    uint32_t gateway_v4;
    uint32_t flags;       /* LINK_UP=1 | ADMIN_UP=2 | DHCP=4 */
} net_ifaddr_record_v1_t;
```

---

### Address and Stack-Instance Data Structures

These records are the design for multi-address interfaces and stack instances.
None of them exists in the source. The implementation keeps one IPv4 address in
the lwIP `netif` of each interface slot, and copies a socket's `stack_id`
without interpreting it.
```c
/* Address record (net-stack internal) */
#define NET_ADDR_FAMILY_V4  2
#define NET_ADDR_FAMILY_V6  10

#define NET_ADDR_ORIGIN_STATIC  0
#define NET_ADDR_ORIGIN_DHCP    1
#define NET_ADDR_ORIGIN_SLAAC   2

#define NET_ADDR_STATE_PREFERRED   0
#define NET_ADDR_STATE_TENTATIVE   1
#define NET_ADDR_STATE_DEPRECATED  2

typedef struct {
    uint8_t  in_use;
    uint8_t  family;
    uint8_t  prefix_len;
    uint8_t  origin;
    uint8_t  state;
    uint8_t  is_preferred_src;  /* 1 = default source for this family */
    union {
        uint32_t v4;            /* network byte order */
        uint8_t  v6[16];        /* network byte order */
    } addr;
} net_ifaddr_t;

#define NET_IFADDR_MAX 8        /* per interface */

/* Stack-instance record */
typedef struct {
    uint8_t      in_use;
    uint8_t      if_count;
    net_ifaddr_t addrs[NET_IFADDR_MAX];
    uint8_t      addr_count;
    /* lwIP struct netif netif; — one per instance for initial baseline */
    /* lwIP routing table and neighbor cache per instance */
} net_stack_instance_t;

#define NET_STACK_INSTANCE_MAX 4
```

Instance 0 is the default instance. The opcodes and the `stack_id` field of the
open descriptor reserve room for the extension.

---

### Socket State Machine

The socket table (`src/services/net_stack/socket.h`) tracks:

```c
typedef enum {
    NET_SOCKET_FREE = 0,
    NET_SOCKET_OPEN,        /* 1: created, no address */
    NET_SOCKET_BOUND,       /* 2: local address/port assigned */
    NET_SOCKET_CONNECTING,  /* 3: TCP handshake in progress */
    NET_SOCKET_CONNECTED,   /* 4: UDP connected or TCP established */
    NET_SOCKET_LISTENING,   /* 5: TCP listen */
    NET_SOCKET_ACCEPTING,   /* 6: rings posted by ACCEPT, awaiting a peer */
    NET_SOCKET_CLOSING,     /* 7: lwIP freed the pcb after a fatal error */
    NET_SOCKET_LINGER       /* 8: closed by the client, TX ring still draining */
} net_socket_state_t;

typedef struct {
    net_socket_state_t state;
    uint32_t owner_endpoint;      /* client endpoint; target of RX_NOTIFY */
    uint32_t family;
    uint32_t type;
    uint32_t stack_id;            /* carried, not interpreted */
    uint16_t local_port;          /* host byte order */
    uint16_t remote_port;
    uint32_t local_addr_v4;       /* network byte order */
    uint32_t remote_addr_v4;
    uint32_t tx_buffer_id;
    uint32_t tx_borrow_id;
    uint32_t rx_buffer_id;
    uint32_t rx_borrow_id;
    uint32_t connect_request_id;  /* deferred CONNECT/ACCEPT reply */
    uint8_t connect_pending;
    uint8_t rx_refused;           /* lwIP holds a segment the RX ring refused */
    uint8_t tls;                  /* pcb is an altcp_tls layer */
    uint32_t linger_progress_ms;  /* LINGER: sys_now() at its last progress */
    uint32_t linger_tx_end;       /* LINGER: TX write index at the close */
    uint32_t accept_listener_id;
    uint16_t sni_len;
    uint8_t sni[NET_SOCKET_SNI_MAX];
    void* pcb;                    /* udp_pcb or altcp_pcb; NULL for packet */
    wasmos_ringbuf_t tx_ring;
    wasmos_ringbuf_t rx_ring;
} net_socket_t;

#define NET_SOCKET_MAX 32u
```

A socket ID is the index into the table. Transitions:
- `FREE` → `OPEN` via `NET_IPC_SOCKET_OPEN`; a packet socket goes straight to
  `BOUND`
- `OPEN` → `BOUND` via `NET_IPC_BIND`
- `OPEN`/`BOUND` → `CONNECTED` via `NET_IPC_CONNECT` (UDP)
- `OPEN`/`BOUND` → `CONNECTING` → `CONNECTED` via `NET_IPC_CONNECT` (TCP), the
  second step in lwIP's connected callback, which also sends the reply
- `BOUND` → `LISTENING` via `NET_IPC_LISTEN`
- `FREE` → `ACCEPTING` via `NET_IPC_ACCEPT`, then `CONNECTED` when an inbound
  connection is paired with the slot
- any TCP state → `CLOSING` when lwIP reports a fatal error; the slot stays
  occupied until the client closes it
- `CONNECTED` (stream) → `LINGER` via `NET_IPC_CLOSE`, then `FREE` when the
  linger ends ("Closing a stream socket")
- any other state → `FREE` immediately via `NET_IPC_CLOSE`; lwIP finishes
  the close on its own pcb. The close first drains what the TX ring holds
  into the transport, because net-stack serves its request queue before it
  takes the TX doorbell, so a write announced just before the close is still
  pending. A record ring (UDP, packet socket) is drained in one pass, bounded
  by no send buffer; records beyond the driver's free TX slots are dropped,
  as in any drain (#1125)

The reply to `NET_IPC_CLOSE` is sent at once in every case.

#### Closing a stream socket

A TCP drain hands lwIP at most its free send buffer (`altcp_sndbuf`, at most
`TCP_SND_BUF`), and the client's TX ring may hold more: its capacity is the
client's choice. So `NET_IPC_CLOSE` of a connected stream socket (TCP or TLS)
hands the socket to net-stack instead of freeing it. The socket **lingers**
(`NET_SOCKET_LINGER`):

- **Handover.** Both rings are flagged `PEER_CLOSED` and `owner_endpoint` is
  cleared, so no client request can name the socket (net-stack refuses every
  request on a lingering slot) and no wakeup is sent for it. The slot, the
  pcb with its callbacks, and both ring borrows stay; `NET_IPC_SOCKET_OPEN`
  does not hand the slot out while it lingers. The pcb's priority drops to
  `TCP_PRIO_MIN`, so lwIP's pcb allocator may kill a lingering connection to
  make room for a new one (`tcp_kill_prio`; `MEMP_NUM_TCP_PCB` is 16), which
  ends the linger through the `err` callback.
- **The stream's end.** The linger sends the client's stream up to the TX
  ring's write index at the close (`linger_tx_end`), read from the ring when
  net-stack serves the close. A ring the kernel has already revoked by then
  (the client exited, or released or unborrowed it, so it reads zeros:
  docs/architecture/12, "CPU windows") cannot say, so the client sends the
  index with the close (`arg1`). Bytes written after the close are not sent.
- **Drain.** net-stack drains the ring on every lwIP `sent` callback (send
  buffer freed) and on lwIP's poll of the pcb, every 500 ms
  (`altcp_poll`, one TCP coarse-timer period). The poll also resumes a drain
  that no `sent` callback will (lwIP's segment pool was exhausted) and
  checks the deadline. The linger uses no timer of its own.
- **Graceful end.** Once net-stack's read position reaches the stream's end
  -- whether or not the ring can still be read: a ring revoked after its
  last byte was taken loses nothing -- and, on a TLS socket, mbedTLS has no
  record left in its output buffer (`out_left`; altcp_tls accepts a write
  whose record the TCP send queue refused and flushes it from its own `sent`
  and poll callbacks, and closing would free it unsent), net-stack closes
  the pcb (`altcp_close`), which queues the FIN behind the last byte; lwIP
  delivers the rest. `tcp_close` does not refuse a connected pcb: a FIN it
  cannot queue is retried from lwIP's timer (`TF_CLOSEPEND`). Then the
  borrows are unmapped and the slot freed.
- **Abort.** net-stack aborts the connection, so the peer sees a reset rather
  than a FIN after a truncated stream, when:
  - bytes of the stream can no longer be taken: the ring was revoked before
    net-stack took them -- zeroed indices look like an empty ring, so the
    ring's magic is checked after the indices, from the page they share --
    or the ring is corrupt, holds less than the stream's end, or is marked
    `RESET` because lwIP refused a write;
  - inbound data arrives: the client that would read it has closed
    (RFC 1122 §4.2.2.13; lwIP does the same once a pcb is closed,
    `TF_RXCLOSED`). The peer's FIN does not end the linger;
  - `NET_STACK_LINGER_MS`, 30 s, pass without progress, counted from the
    close or the last progress (a drain that took bytes, or lwIP reporting
    bytes acknowledged). That outlasts lwIP's first three retransmissions
    at TCP's initial 3 s retransmission timeout, which doubles per
    retransmission (sent 3, 9 and 21 s after the segment). A peer that has
    acknowledged nothing for that long is not draining the ring, and one
    that holds its window shut cannot pin a socket slot and the client's
    ring for longer. A peer that keeps acknowledging keeps the linger going,
    as it would keep an open connection going;
  - lwIP reports the connection dead (`err` callback), which ends the linger
    too.
- **A close is a full close.** A socket lwIP holds a refused inbound segment
  for (the RX ring was full, `rx_refused`) does not linger: it closes at
  once, and lwIP resets it (`tcp_close_shutdown`: `refused_data`, or a
  receive window short of its maximum), dropping what was drained -- the
  BSD behavior for a close with unread data (RFC 1122 §4.2.2.13). Bytes
  already in the client's RX ring were acknowledged when net-stack wrote
  them, and count as received.
- **Client side.** The rings are the client's (Ring lifetime), so the bytes
  net-stack has not taken need them to outlive the linger.
  `wasmos_net_tcp_close` sends `NET_IPC_CLOSE` with the ring's write index
  and without awaiting the reply, and unmaps the rings but does not release
  them (#1028), so they live until the process exits. A process that must
  have its last bytes delivered and exits right after the close waits
  before `wasmos_net_tcp_close` until the TX ring's `read` reaches its
  `write` (`wasmos_tls_net_close` does that wait); once net-stack has taken
  every byte, the exit loses nothing. The close's reply comes at once and
  does not say when the linger ends; a client that keeps the ring buffer
  can watch the ring's `read` through it after the close, as
  `examples/c/net_tcp_server` does in its `linger` mode, but
  `wasmos/net.h` unmaps it.

net-stack writes received payload into the RX ring from lwIP's receive callback
and sends `NET_IPC_RX_NOTIFY` to `owner_endpoint`.

---

### lwIP Integration Model

The `net-stack` service embeds lwIP compiled with `NO_SYS=1` (cooperative,
no RTOS integration). The netif glue:

```
net_stack_linkoutput(netif, pbuf)          /* lwIP → driver */
  flatten the pbuf chain into one frame
  net_stack_tx_frame_raw(slot, frame, len)
    take a free TX slot, or return ERR_MEM
    copy the frame into its transfer buffer
    send NETDRV_IPC_TX_FRAME arg0=len arg1=buffer_id
    /* the driver's reply frees the slot */

NETDRV_IPC_RESP to an RX_POLL              /* driver → lwIP */
  net_stack_deliver_rx(slot, len)
    copy the frame to every open packet socket
    pbuf_alloc, copy, ethernet_input
  poll again while frames remain
```

`lwipopts.h` key settings (abridged):
```c
#define NO_SYS                 1
#define SYS_LIGHTWEIGHT_PROT   0     /* single thread */
#define LWIP_NETCONN           0
#define LWIP_SOCKET            0     /* raw API only */
#define MEM_LIBC_MALLOC        0     /* lwIP heap and pools, not malloc */
#define MEMP_MEM_MALLOC        0
#define MEM_SIZE               (64 * 1024)
#define PBUF_POOL_SIZE         128
#define MEMP_NUM_UDP_PCB       16
#define MEMP_NUM_TCP_PCB       16
#define MEMP_NUM_TCP_SEG       64
#define TCP_WND                (4 * TCP_MSS)
#define TCP_SND_BUF            (4 * TCP_MSS)
#define LWIP_ARP               1
#define LWIP_IPV4              1
#define LWIP_ICMP              1
#define LWIP_UDP               1
#define LWIP_TCP               1
#define LWIP_IPV6              0
#define LWIP_DHCP              1
#define LWIP_DNS               1
#define LWIP_ALTCP             1
#define LWIP_ALTCP_TLS         1
#define LWIP_ALTCP_TLS_MBEDTLS 1
#define ALTCP_MBEDTLS_AUTHMODE MBEDTLS_SSL_VERIFY_REQUIRED
#define LWIP_NETIF_STATUS_CALLBACK 1
```

Default static configuration for QEMU user-mode networking (Kconfig
"Networking" menu):
- IP:      10.0.2.15 / 24
- Gateway: 10.0.2.2
- DNS:     10.0.2.3

---

### Buffer and DMA Model

- Virtqueue rings and packet pools: `region_alloc` regions owned by the driver
  for its lifetime. No borrow and no `dma_sync_borrow` is involved.
- Frames cross the driver↔net-stack boundary by copy, through transfer buffers
  net-stack owns and lends the driver.

A per-frame borrow that removes the RX copy is a proposal; see
[Deferred / Future Work](#deferred--future-work).

---

### Component Model

#### 1. `virtio-net` Driver Service
Responsibilities:
- bind the `virtio-net` PCI function named in its startup args, over the
  virtio 1.x transport in its BAR 4 window
- negotiate features (MAC + STATUS baseline only)
- initialize RX/TX virtqueues and post RX buffers
- handle interrupts: an MSI-X vector per source, or on the INTx fallback the
  ISR read-and-clear in the ISR structure, after asking pci-bus to arm the
  function for its pin (`PCI_IPC_INTX_ENABLE_REQ`; transmits wait for the
  answer)
- publish link/MAC info and packet ingress/egress IPC endpoints
- register as `virtio.net` in the `net.ifc` class, with the PCI function as
  the class instance

Non-responsibilities:
- no TCP retransmission logic
- no ARP/IP routing tables
- no socket lifecycle semantics

#### 2. `net-stack` Service
Responsibilities:
- own protocol state machines and packet classification (via lwIP)
- maintain ARP, IPv4 config (static or DHCP), ICMP, UDP, TCP, and DNS state
- expose socket-style IPC to clients
- mediate packet flow to/from `virtio-net` via `NETDRV_IPC_TX_FRAME`,
  `NETDRV_IPC_RX_FRAME_NOTIFY`, and `NETDRV_IPC_RX_POLL`
- discover its interfaces through the `net.ifc` class, and await each driver's
  `NETDRV_IPC_LINK_GET` reply through the native IPC-to-future adapter in a
  per-interface coroutine
- proposed: multiple addresses per interface, and isolated stack instances with
  explicit instance selection

Non-responsibilities:
- no direct PCI/virtqueue access
- no privileged hardware config outside driver IPC contract

Isolation note: the `net-stack` ships as a **native `.wap` service** — a C
binary embedding lwIP, linked against `libsys_native` and packed with
`native = true`, loaded like `gfx_compositor`. This avoids compiling lwIP to
WASM and reuses the native-service toolchain. It runs at ring 3 / EL0
(`native(..., ring3=True)` in `src/services/net_stack/BUILD.py`, every object
position-independent), since it parses untrusted network input with an
unaudited (subtree) lwIP and mbedTLS: each call it makes through
`wasmos_driver_api_t` is a system call the kernel checks against the net-stack
process, and a fault in it ends net-stack rather than the kernel, see
[Native Service Isolation](11-ring3-isolation-and-separation.md#native-service-isolation).
The transfer buffers it owns (the frame slots it lends the net driver, its
lookup records) and the client buffers it is lent (socket rings and request
descriptors, `xfer_buffer_map_borrowed`) are mapped into its device window.
lwIP's heap and its memp and pbuf pools are static (`MEM_LIBC_MALLOC` and
`MEMP_MEM_MALLOC` 0, `MEM_SIZE` 64 KiB in `lwipopts.h`) and lie in the
image's zero-filled writable segment; the slab heap mbedTLS allocates from
(`heap_native.c`) is `vm_map` anonymous memory. It needs no capability beyond
`ipc.basic`.

#### 3. Client Apps/Services
Responsibilities:
- use net-stack IPC APIs for open/bind/connect/listen/accept/close, and move
  payload through the socket rings
- handle the `NET_IPC_RX_NOTIFY` doorbell by draining the RX ring
- handle the packed `WASMOS_ERR_NET_*` codes

`src/libc/include/wasmos/net.h` is the C client library over this contract; the
`curl` and `host` utilities use it. The `ip` utility and the
`examples/c/net_udp_echo` and `examples/c/net_tcp_server` probes speak the
protocol directly: each request is an IPC future on a libsys event loop, and
the RX doorbell a loop handler.

---

### Driver Main Loop Structure

```
initialize():
  identity from startup args → bdf, irq
  look up pci-bus, init device (see the initialization sequence)
  INTx fallback: ask pci-bus to arm the pin, route the IRQ
  send one ARP probe to the SLIRP gateway
  register 'virtio.net' in class 'net.ifc', instance = bdf
  notify_ready()
  loop:
    drain every pending message from g_endpoint:
      WASMOS_IPC_MSI_EVENT_TYPE → net_handle_msi (link status + both rings)
      WASMOS_IPC_IRQ_EVENT_TYPE → net_handle_irq()
      NETDRV_IPC_LINK_GET       → handle_link_get
      NETDRV_IPC_TX_FRAME       → handle_tx_frame
      NETDRV_IPC_RX_POLL        → handle_rx_poll
      NETDRV_IPC_STATS_GET      → handle_stats_get
      default                   → NETDRV_IPC_ERROR
    wait on the select set (blocking under MSI-X, 10 ms bounded under INTx,
    draining the RX ring on expiry)
```

The driver does not look up net-stack; net-stack finds it through the class.

#### Interrupt Delivery

The driver takes three MSI-X vectors — RX queue (entry 0), TX queue (entry 1),
and config change (entry 2) — and falls back to the shared INTx line only when
the device or pci-bus cannot provide them. The two paths differ in more than
latency:

| | MSI-X (default) | INTx (fallback) |
|---|---|---|
| Event | `WASMOS_IPC_MSI_EVENT_TYPE` | `WASMOS_IPC_IRQ_EVENT_TYPE`, `arg0` = line |
| Source identification | none: every event services every source (#1098) | read the ISR structure |
| Epilogue | none | read ISR to de-assert, `irq_ack` to unmask |
| Idle wait | blocking | bounded timeout + ring drain |

The timed drain exists only on the fallback path. QEMU's legacy PCI-INTx path
re-delivers a reasserted level line unreliably on a steadily-unmasked RTE
(confirmed with `-d int`: the vector is injected once and never again), so
continuous RX could not depend on the interrupt. A message-signalled vector
re-delivers per notification, so under MSI-X the loop is a plain blocking wait.

Vectors are assigned through the common configuration: `config_msix_vector`
after feature negotiation, and `queue_msix_vector` as each queue is enabled.
Both are read back, and a refused assignment fails the setup: the device
reports a refusal only by reading back `VIRTIO_MSI_NO_VECTOR` (0xFFFF), with no
status bit (`virtio_modern.h`).

---

### Stack Service Main Loop Structure

```
wasmos_async_main():               /* root coroutine; ELF entry async_initialize */
  check the native ABI stamp, init the heap and lwIP
  create the public, control, and driver-reply endpoints
  notify_ready()                   /* before registration: device-manager
                                      starts bootstrap services synchronously */
  set up the fs loaders and their channel's client core
                                   /* net_stack_fs_init; hangups via the
                                      control loop */
  watch the three endpoints, the TX doorbell and the fs channel's doorbell
    with one select set
  loop:
    drain every pending message from the public endpoint
    poll the control and driver-reply event loops (budget 8 each)
    poll the fs channel's client core      /* net_stack_fs_poll */
    advance: registration as 'net.stack', entropy seeding, interface
             discovery and binding, interface config, CA trust store
             (net_stack_fs_advance: READ_PATH requests on the fs channel)
    sys_check_timeouts()           /* lwIP timers: ARP, TCP retransmit, etc. */
    log a DHCP timeout; send owed RX polls
    yield to the service pump
```

The pump's idle hook (`net_stack_idle`) blocks on the select set when no
coroutine is ready, until the earliest deadline of the work the main loop
does on a timer, and with none pending without a deadline
(`net_stack_idle_wait_ms`): lwIP's next timer (`sys_timeouts_sleeptime()`),
the fs channel's deadlines and its loaders' next steps
(`net_stack_fs_next_deadline`: a retry backoff, or now), the hrng lookup
backoff, the DHCP no-lease log, an owed RX poll, and the retry of a bring-up
step whose last attempt failed. That retry backs off: 20 ms after the first
failure, doubling with each failed retry up to 1 s
(`net_stack_idle.h`, `NET_STACK_BACKOFF_*`), so a step that cannot succeed
costs at most one wake a second. lwIP's timers run without a separate timer
service; idle, they wake net-stack a few times a second (the DHCP fine timer
every 500 ms, ARP, DNS and reassembly every second;
`tests/test_net_stack_idle_wakeups.py` bounds the rate through
`/sys/proc/<pid>/dispatches`).

A deadline that has come runs the main loop at once. Each deadline names work
the main loop's next turn does, which clears it or moves it later; one still
due after that turn is a defect, and the idle hook then blocks for 1 ms,
doubling with each such turn up to 100 ms, so it costs a bounded rate of
wakes rather than a CPU.

Received frames need no timer. The first `NETDRV_IPC_RX_POLL`, sent when an
interface comes up or is attached to a restarted driver, subscribes net-stack
to the driver's `NETDRV_IPC_RX_FRAME_NOTIFY`; after that a poll follows a
notification, or a reply whose `arg1` says frames remain. A notification the
driver cannot queue is never the last word: the endpoint it found full holds
earlier notifications, which wake net-stack. A poll the driver's endpoint
refuses, or answers with an error, is owed and sent again after
`NET_STACK_RX_POLL_RETRY_TICKS` (20 ms).

The interface-config and CA trust-store loaders, with their fs channel, the
fs-manager lookup and their retry bounds, are `net_stack_fs.c` (contract in
`net_stack_fs.h`); `net_stack.c` hands them the lookup, applies the parsed
config and keeps the CA bundle for the TLS config.

---

### Observability Markers

Boot-path markers (abridged; the sources hold the complete set):

```
[virtio-net] probe ok bus=%u slot=%u dev=0x%04X irq=%u
[virtio-net] features dev=0x%08X drv=0x%08X
[virtio-net] msix enabled vectors rx=%u tx=%u cfg=%u
[virtio-net] msix unavailable; falling back to intx line=%u
[virtio-net] mac %02X:%02X:%02X:%02X:%02X:%02X modern
[virtio-net] vq ready rx=%d tx=%d rx_phys=0x%08X tx_phys=0x%08X
[virtio-net] driver ok link=%s mtu=%u
[virtio-net] rx armed bufs=%d rx_pool=0x%08X
[virtio-net] tx armed bufs=%u tx_pool=0x%08X
[virtio-net] arp request sent len=%u
[virtio-net] irq rx=%u ethertype=0x%04X gw_mac=...
[net-stack] lwip_init ok
[net-stack] registered net.stack
[net-stack] link up
[net-stack] link down
[net-stack] dhcp: requesting lease
[net-stack] dhcp: no lease
[net-stack] eth0 <ip>/<prefix> ready
[net-stack] eth0 driver ended; interface held
[net-stack] eth0 rebound to a new driver instance
[net-stack] tls: entropy seeded
[net-stack] tls: CA trust store loaded
[net-stack] tls client config ready
```

---

### Stack Implementation Options

This records the choice of protocol stack. The implementation is `lwIP`.

#### Option A: `lwIP` (chosen)
Why:
- C-first integration fits current service/driver codebase
- mature IPv4/UDP/TCP behavior with clear raw/netif integration seams
- lower FFI friction for initial WASMOS service integration

Tradeoffs:
- requires disciplined memory/pbuf configuration
- weaker compile-time safety than Rust-first approach

#### Option B: `smoltcp` (Rust-First Alternative)
Why:
- memory-safe stack logic and explicit state-machine style
- good for constrained embedded networking experiments

Tradeoffs:
- Rust service integration and C ABI boundary increase initial complexity
- feature scope differs from full legacy stacks and may require protocol-policy
  adaptations

---

### Rollout History

Phases 0 through 3 are complete:

- Phase 0: explicit QEMU netdev and NIC model in the run and test targets.
- Phase 1: `virtio-net` transport on `region_alloc` and the vring core. The
  first version drove the legacy PCI registers; the modern transport replaced
  it. A boot-time ARP probe of the SLIRP gateway proves the path end to end
  (`tests/test_virtio_net_e2e.py`).
- Phase 2: net-stack with ARP, IPv4, ICMP echo, and UDP over socket rings.
- Phase 3: TCP. `connect` defers its reply to lwIP's connected/error callback.
  `NET_IPC_LISTEN` turns a bound stream socket into a listening pcb;
  `NET_IPC_ACCEPT` posts a client-owned ring pair as an accept slot. The lwIP
  accept callback pairs an inbound connection with a posted slot and rejects it
  when none is posted, so the posted ACCEPTs form the effective accept backlog.

DHCP, DNS, the verifying TLS client, packet sockets, and driver restart landed
on top of that baseline. The naming (`virtio.net`, `net.stack`), the addressing
profile (static or DHCP, by configuration), the phase of listen/accept, and the
lwIP timer source (a bounded select wait) are settled.

---

### Deferred / Future Work

IPv6, multi-address, and multi-instance enablement (phase 4):
- Set `LWIP_IPV6 1` in `lwipopts.h`; add NDP + ICMPv6 + SLAAC/static v6 config.
- Enable dual-stack sockets (`AF_INET` + `AF_INET6`) and family-aware
  bind/connect, with the 16-byte address in a transfer buffer.
- Enable multiple addresses per interface with explicit preferred-source rules.
- Enable multiple stack instances with `NET_IPC_STACK_CREATE/SELECT`.

Done gate:
- dual-stack UDP/TCP validation passes with at least two addresses on one NIC
  and at least two isolated stack instances.

Hardening and performance (phase 5):
- Negative-path tests: queue full, malformed frames, stack restart.
- Validation of retransmit and close-path behavior under loss.
- Backpressure instead of a drop when all four TX slots of an interface are in
  flight.
- Counters/diagnostics (`netstat`-style endpoint).
- Refill of the TLS entropy pool from the `hrng` service.
- DMA-backed fast path: forward an RX borrow handle to the stack, release the
  descriptor only after the stack returns the borrow, and use
  `dma_map_borrow`/`dma_unmap_borrow` in the TX completion path.

Done gate:
- regression matrix passes and no startup chain liveness regressions.

---

### Validation Matrix

The `networking` battery in `tests/batteries.json` covers:
- device detection, ARP over the interrupt path, and RX notification
  (`test_virtio_net_e2e.py`, `test_virtio_net_notify_e2e.py`)
- ARP, interface addressing, DHCP, link up/down, and driver restart
  (`test_net_stack_{arp,ifaddr,dhcp,link_notify,driver_restart}_e2e.py`)
- UDP echo, TCP client echo, and TCP server
  (`test_net_stack_{udp_echo,tcp_echo,tcp_server}_e2e.py`)
- DNS, HTTP, and verified HTTPS
  (`test_net_stack_{dns,dns_resolve,curl,https,https_verify}_e2e.py`)

Host unit tests cover the ring (`test_ringbuf.c`), the socket table
(`test_net_socket.c`), and the interface-config parser (`test_net_ifcfg.c`).

Not covered:
- ICMPv6, UDPv6/TCPv6, multiple addresses on one NIC, and stack instances
  (not implemented)
- queue saturation returning `WASMOS_ERR_NET_QUEUE_FULL`
- a driver without the `dma.buffer` capability failing at virtqueue init

---

### Risks and Mitigations
- Risk: ambiguous ownership between driver and stack.
  - Mitigation: lock clear transport-vs-protocol boundary at IPC opcode level.
- Risk: packet-side DMA introduces hard-to-debug faults.
  - Mitigation: copy-first correctness path; DMA only for driver-owned rings
    and pools.
- Risk: transfer-buffer contention between concurrent TX frames.
  - Mitigation: net-stack is the driver's only stack client and gives each
    in-flight frame its own TX slot.
